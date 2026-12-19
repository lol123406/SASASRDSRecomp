"""Symbolize a crash report the Android app wrote (games/sasr/logs/crash-NNN.txt).

Usage (from the repo root):
  .venv\\Scripts\\python.exe -I scripts\\crash_symbolize.py <crash-NNN.txt> [--lib libsasr.so | --symbols sasr-<ver>-symbols.zip]

The report's header names the ABI and the library's GNU build-id. By default the unstripped library
is looked up as build/android/symbols/<abi>/libsasr-<build-id>.so (every build_android.py run keeps
one); a beta's symbols zip (build/android/release/) or an explicit --lib works too, and its
build-id is checked. Every "libsasr.so+0x..." in the report gets function, file and line
(return addresses are looked up at offset-1, so the call line shows, not the next one)."""
import argparse
import re
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LLVM = ROOT / 'toolchains' / 'android-sdk' / 'android-ndk-r27d' / 'toolchains' / 'llvm' / 'prebuilt' / 'windows-x86_64' / 'bin'


def build_id(lib):
    out = subprocess.run([str(LLVM / 'llvm-readelf.exe'), '-n', str(lib)], capture_output=True, text=True).stdout
    return next((l.split(':')[-1].strip() for l in out.splitlines() if 'Build ID' in l), None)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('report')
    ap.add_argument('--lib', help='unstripped libsasr.so')
    ap.add_argument('--symbols', help='sasr-<version>-symbols.zip from a beta build')
    a = ap.parse_args()
    text = Path(a.report).read_text(encoding='utf-8', errors='replace')
    m = re.search(r'^app .*?, (arm64-v8a|armeabi-v7a), build-id ([0-9a-f]+|unknown)', text, re.M)
    if not m:
        sys.exit('no "app ..., <abi>, build-id <id>" header line in the report')
    abi, bid = m.groups()
    tmp = None
    if a.lib:
        lib = Path(a.lib)
    elif a.symbols:
        tmp = tempfile.TemporaryDirectory()
        with zipfile.ZipFile(a.symbols) as z:
            z.extract(f'{abi}/libsasr.so', tmp.name)
        lib = Path(tmp.name) / abi / 'libsasr.so'
    else:
        lib = ROOT / 'build' / 'android' / 'symbols' / abi / f'libsasr-{bid}.so'
        if not lib.exists():
            sys.exit(f'{lib} not found: pass --lib or --symbols (the build that crashed)')
    have = build_id(lib)
    if have != bid:
        print(f'WARNING: {lib} has build-id {have}, the report says {bid}: lines will be wrong', file=sys.stderr)
    print(f'{abi}, build-id {bid}, symbols {lib}\n')
    seen = {}
    out_lines = []
    for line in text.splitlines():
        out_lines.append(line)
        for off in re.findall(r'libsasr\.so\+0x([0-9a-f]+)', line):
            is_pc = line.startswith('pc ')
            addr = int(off, 16) - (0 if is_pc else 1)
            if addr not in seen:
                r = subprocess.run([str(LLVM / 'llvm-symbolizer.exe'), f'--obj={lib}', '--inlining', '--functions=linkage',
                                    hex(addr)], capture_output=True, text=True).stdout
                rows = [l for l in r.splitlines() if l.strip()]
                seen[addr] = [f'{rows[i]}  {Path(rows[i + 1]).name if i + 1 < len(rows) else ""}'
                              for i in range(0, len(rows), 2)]
            for s in seen[addr]:
                out_lines.append(f'        -> {s}')
    print('\n'.join(out_lines))
    if tmp:
        tmp.cleanup()


if __name__ == '__main__':
    sys.exit(main())
