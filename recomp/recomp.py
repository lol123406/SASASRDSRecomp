"""Static recompiler driver: dsd config + extracted ROM -> C sources in gen/.

Usage: .venv\\Scripts\\python.exe -I recomp/recomp.py [--out gen] [--per-file 160] [--only ADDR,...]

Outputs:
  gen/sasr_funcs.h        prototypes of every recompiled function (F_xxxxxxxx)
  gen/recomp_NNN.c        function bodies
  gen/sasr_functable.c    sorted {guest addr|thumb, fn} table for indirect calls (sasr_call)
  gen/recomp_report.txt   statistics and anything that needs attention
"""
from __future__ import annotations

import argparse
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(ROOT / 'scripts' / 'analysis'))

import emit  # noqa: E402
from cfg import analyze  # noqa: E402
from dsdproj import Project  # noqa: E402

# Guest ranges whose bytes never change at runtime: literal pools there are folded to constants.
READ_ONLY = [
    (0x02000000, 0x021028B4),      # ARM9 main .text/.init/.rodata (incl. the Mobiclip code in .rodata)
    (0x01FF8000, 0x01FFFF10),      # ITCM .text
]


def load_overrides(path: Path) -> tuple[dict[int, str], set[int]]:
    """overrides.txt: `0xADDR  c_function_name  [flags]  # comment` -> F_ADDR calls c_function_name.
    Flags: `setjmp` = the function saves a context that can later be resumed (call sites get a setjmp)."""
    out, setjmp = {}, set()
    if path.exists():
        for line in path.read_text().splitlines():
            line = line.split('#', 1)[0].strip()
            if line:
                a, name, *flags = line.split()
                out[int(a, 16)] = name
                if 'setjmp' in flags:
                    setjmp.add(int(a, 16))
    return out, setjmp


class RegionFunc:
    def __init__(self, name, addr, size, thumb):
        self.name, self.addr, self.size, self.thumb = name, addr, size, thumb
        self.lo = addr


def load_regions(path: Path):
    regions, seeds = [], []
    if path.exists():
        for line in path.read_text().splitlines():
            line = line.split('#', 1)[0].split()
            if not line:
                continue
            if line[0] == 'region':
                regions.append((int(line[1], 16), int(line[2], 16), line[3] == 'thumb'))
            elif line[0] == 'entry':
                seeds.append(int(line[1], 16) & ~1)
    return regions, seeds


def discover_regions(read, regions, seeds) -> dict:
    """Functions in code regions dsd does not know: each spans to the region end (recursive descent
    keeps only reachable code); bl targets and branches leaving a function become new functions."""
    found, work = {}, list(seeds)
    while work:
        a = work.pop()
        reg = next((r for r in regions if r[0] <= a < r[1]), None)
        if reg is None or a in found:
            continue
        lo, hi, thumb = reg
        found[a] = rf = RegionFunc(f'code_{a:08x}', a, hi - a, thumb)
        rf.lo = lo
        fc = analyze(read, a, hi - a, thumb, [a], lo)
        for ins in fc.insns.values():
            if ins.kind != 'b':
                continue
            t = (ins.f['target'] & 0xFFFFFFFF) & ~1
            if lo <= t < hi and (ins.f['link'] or not (fc.lo <= t < fc.end)):
                work.append(t)
    return found


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=str(ROOT / 'gen'))
    ap.add_argument('--per-file', type=int, default=160)
    ap.add_argument('--only', default='')
    args = ap.parse_args()
    t0 = time.time()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    emit.READ_ONLY[:] = READ_ONLY

    p = Project()
    overrides, setjmp_funcs = load_overrides(HERE / 'overrides.txt')
    emit.SETJMP_FUNCS.clear()
    emit.SETJMP_FUNCS.update(setjmp_funcs)
    regions, seeds = load_regions(HERE / 'code_regions.txt')
    region_funcs = discover_regions(p.read, regions, seeds)
    allf = {a: f for a, f in p.funcs.items()
            if not any(lo <= a < hi for lo, hi, _ in regions)}   # drop dsd placeholders in regions
    allf.update(region_funcs)
    print(f'code regions: {len(region_funcs)} functions discovered')
    funcs = {a: f.thumb for a, f in allf.items()}
    # Mid-function entry points (dsd `.L_` labels inside a function) -> owning function.
    entries_map, extra = {}, {}

    def add_entry(a: int, why: str) -> bool:
        f = p.func_at(a)
        if not f or a == f.addr or a in entries_map:
            return False
        entries_map[a] = f.addr
        extra.setdefault(f.addr, []).append(a)
        return True

    for a, name in p.syms.items():
        if name.startswith('.L_'):
            add_entry(a, 'dsd label')

    # Pre-pass: direct branches/calls that land inside *another* function (e.g. the soft-float
    # add/sub helpers jump into each other) become secondary entries of the owning function.
    cache = {}
    for a, f in p.funcs.items():
        if f.size:
            cache[a] = analyze(p.read, a, f.size, f.thumb, [a] + extra.get(a, []))
    cross = 0
    for a, fc in cache.items():
        for ins in fc.insns.values():
            if ins.kind != 'b':
                continue
            t = ins.f['target'] & 0xFFFFFFFF
            ta = t & ~1
            if fc.addr <= ta < fc.end:
                continue
            owner = p.func_at(ta)
            if owner and owner.size and owner.addr != ta and owner.thumb == bool(t & 1):
                cross += add_entry(ta, 'cross-function branch')
    for owner in {entries_map[e] for e in entries_map}:
        cache.pop(owner, None)          # re-analyse with the new entries below
    print(f'secondary entries: {len(entries_map)} ({cross} from cross-function branches)')

    only = {int(x, 16) for x in args.only.split(',') if x}
    report, protos, table, files = [], [], [], {}
    stats = dict(funcs=0, insns=0, tables=0, stubs=0, overrides=0, dead_ends=0)
    order = sorted(allf)
    chunk, chunk_idx = [], 0

    def flush():
        nonlocal chunk, chunk_idx
        if not chunk:
            return
        fn = out / f'recomp_{chunk_idx:03d}.c'
        text = '/* Generated by recomp/recomp.py. Do not edit. */\n#include "sasr_funcs.h"\n\n' + '\n\n'.join(chunk) + '\n'
        if not fn.exists() or fn.read_text() != text:
            fn.write_text(text)
        files[fn.name] = True
        chunk, chunk_idx = [], chunk_idx + 1

    for a in order:
        f = allf[a]
        if only and a not in only:
            continue
        stats['funcs'] += 1
        protos.append(f'void {emit.fname(a)}(Cpu *c);')
        for e in extra.get(a, []):
            protos.append(f'void {emit.fname(e)}(Cpu *c);')
            table.append((e | (1 if f.thumb else 0), emit.fname(e)))
        table.append((a | (1 if f.thumb else 0), emit.fname(a)))
        if f.size == 0:
            # dsd placeholder (e.g. entries into the Mobiclip code in .rodata): not recompiled yet.
            stats['stubs'] += 1
            ov = overrides.get(a)
            body = f'{ov}(c);' if ov else f'sasr_fault_unimplemented(c, 0x{a:08X}u);'
            chunk.append(f'/* {f.name}: placeholder (no code analysed) */\nvoid {emit.fname(a)}(Cpu *c) {{ {body} }}')
            report.append(f'stub {f.name} {a:#010x}')
        else:
            fc = cache.get(a) or analyze(p.read, a, f.size, f.thumb, [a] + extra.get(a, []), getattr(f, 'lo', None))
            for prob in fc.problems:
                report.append(f'problem {f.name}: {prob}')
            stats['insns'] += len(fc.insns)
            stats['tables'] += len(fc.jump_tables)
            stats['dead_ends'] += len(fc.dead_ends)
            em = emit.FuncEmitter(fc, p.read, funcs, entries_map, set(allf))
            ov = overrides.get(a)
            if ov:
                stats['overrides'] += 1
                protos.append(f'void {ov}(Cpu *c);')
                protos.append(f'void O_{a:08X}(Cpu *c);')
            lines = em.emit(extra.get(a, []), ov)
            chunk.append(f'/* {f.name} [{"Thumb" if f.thumb else "ARM"} {a:#010x}+{f.size:#x}] */\n' + '\n'.join(lines))
        if len(chunk) >= args.per_file:
            flush()
    flush()

    hdr = ['/* Generated by recomp/recomp.py. Do not edit. */', '#ifndef SASR_FUNCS_H', '#define SASR_FUNCS_H',
           '#include "sasr/cpu.h"', '#if defined(__clang__) || defined(__GNUC__)',
           '#pragma GCC diagnostic ignored "-Wunused-label"', '#endif'] + protos + ['#endif']
    (out / 'sasr_funcs.h').write_text('\n'.join(hdr) + '\n')
    table.sort()
    tab = ['/* Generated by recomp/recomp.py. Do not edit. */', '#include "sasr_funcs.h"',
           '#include "sasr/functable.h"', 'const SasrFuncEntry g_sasr_functable[] = {']
    tab += [f'    {{0x{t:08X}u, {fn}}},' for t, fn in table]
    tab += ['};', f'const unsigned g_sasr_functable_count = {len(table)}u;']
    (out / 'sasr_functable.c').write_text('\n'.join(tab) + '\n')
    # Remove stale chunk files from an earlier run with more chunks.
    for old in out.glob('recomp_*.c'):
        if old.name not in files:
            old.unlink()
    stats['files'] = len(files)
    stats['seconds'] = round(time.time() - t0, 1)
    (out / 'recomp_report.txt').write_text('\n'.join([str(stats)] + report) + '\n')
    print(stats)
    for r in report[:20]:
        print(' ', r)


if __name__ == '__main__':
    main()
