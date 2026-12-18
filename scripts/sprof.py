"""Symbolize a game-thread sampling profile from the Android build (platform/android/sprof.c).

Usage: .venv\\Scripts\\python.exe -I scripts\\sprof.py <sprof.txt> [--abi armeabi-v7a|arm64-v8a] [--top N]
                                                      [--files]

Pull the file first: adb -s <serial> pull /sdcard/Android/data/com.sasr.recomp/files/sprof.txt
Prints functions by sample share (libsasr.so symbolized with llvm-symbolizer against the unstripped
library in build/android/symbols/<abi>/, other modules by name), then the same grouped by source
file (--files), which separates guest code (gen/recomp_*.c) from ds2d, gx, sound and the renderer.
The symbols must come from the same build that ran (check the build-id printed by build_android.py;
--lib picks an older one).
"""
import argparse
import collections
import pathlib
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[1]
SYMBOLIZER = ROOT / 'toolchains/android-sdk/android-ndk-r27d/toolchains/llvm/prebuilt/windows-x86_64/bin/llvm-symbolizer.exe'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('profile')
    ap.add_argument('--abi', default='armeabi-v7a')
    ap.add_argument('--top', type=int, default=40)
    ap.add_argument('--files', action='store_true')
    ap.add_argument('--leaf', action='store_true', help='attribute to the innermost inlined function')
    ap.add_argument('--lines', metavar='FUNC', help='also list the hottest source lines inside FUNC')
    ap.add_argument('--callers', metavar='FUNC', help='for samples whose innermost function starts with FUNC, '
                    'list the inline chain above it (where an inlined helper such as memcpy is used)')
    ap.add_argument('--lib', help='unstripped libsasr.so (default: newest build/android/symbols/<abi>/libsasr-*.so)')
    a = ap.parse_args()

    rows = []
    for line in open(a.profile, encoding='utf-8'):
        if line.startswith('#'):
            print(line.strip())
            continue
        mod, off, n = line.split()
        rows.append((mod, int(off, 16), int(n)))
    total = sum(n for _, _, n in rows) or 1

    lib = a.lib or max((ROOT / 'build/android/symbols' / a.abi).glob('libsasr-*.so'), key=lambda p: p.stat().st_mtime)
    print(f'symbols: {lib}')
    ours = [off for mod, off, _ in rows if mod == 'libsasr.so']
    names = {}
    chains = {}
    if ours:
        # LLVM style with inlining: per address a block of (function, file:line:col) pairs, innermost
        # first. Default = the outermost frame (the real symbol: inlined guest memory accessors count
        # as guest code); --leaf = the innermost (where inside the inlined helpers the time goes).
        inp = '\n'.join(hex(o) for o in ours) + '\n'
        out = subprocess.run([str(SYMBOLIZER), f'--obj={lib}', '--inlines', '--output-style=LLVM'],
                             input=inp, capture_output=True, text=True, check=True).stdout.split('\n\n')
        for off, blk in zip(ours, out):
            ls = [l.strip() for l in blk.strip().splitlines() if l.strip()]
            pairs = [(ls[i], ls[i + 1] if i + 1 < len(ls) else '??') for i in range(0, len(ls), 2)] or [('??', '??')]
            fn, loc = pairs[0] if a.leaf else pairs[-1]
            names[off] = (fn, loc.rsplit(':', 2)[0], pairs[0][1])
            chains[off] = pairs

    by_fn = collections.Counter()
    by_file = collections.Counter()
    for mod, off, n in rows:
        if mod == 'libsasr.so':
            fn, f, _ = names.get(off, ('??', '??', '??'))
            f = pathlib.PurePath(f.replace('\\', '/')).name
            if f.startswith('recomp_'):
                f = 'gen/recomp_*.c (guest code)'
            by_fn[f'{fn}  [{f}]'] += n
            by_file[f] += n
        else:
            by_fn[f'({mod})'] += n
            by_file[f'({mod})'] += n

    print(f'{total} samples')
    for k, n in by_fn.most_common(a.top):
        print(f'{100.0 * n / total:6.2f}%  {k}')
    if a.lines:
        by_line = collections.Counter()
        for mod, off, n in rows:
            if mod == 'libsasr.so' and names.get(off, ('',))[0] == a.lines:
                by_line[pathlib.PurePath(names[off][2].replace('\\', '/')).name] += n
        print(f'\nhot lines in {a.lines} (innermost source line):')
        for k, n in by_line.most_common(30):
            print(f'{100.0 * n / total:6.2f}%  {k}')
    if a.callers:
        by_chain = collections.Counter()
        for mod, off, n in rows:
            ch = chains.get(off) if mod == 'libsasr.so' else None
            if ch and ch[0][0].startswith(a.callers):
                by_chain[' <- '.join(f'{f} {pathlib.PurePath(l.replace(chr(92), "/")).name}' for f, l in ch[1:4]) or '(top)'] += n
        print(f'\ncallers of {a.callers} (inline chain, innermost first):')
        for k, n in by_chain.most_common(20):
            print(f'{100.0 * n / total:6.2f}%  {k}')
    if a.files:
        print('\nby file:')
        for k, n in by_file.most_common():
            print(f'{100.0 * n / total:6.2f}%  {k}')


if __name__ == '__main__':
    main()
