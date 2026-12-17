"""Print the call tree (downwards) from a function, with strings, MMIO and SWI use.

Usage: python -I scripts/analysis/calltree.py <hex_addr|name> [depth] [max_children]
"""
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dsdproj import Project  # noqa: E402

p = Project()
arg = sys.argv[1]
start = p.funcs.get(p.by_name[arg]) if arg in p.by_name else p.func_at(int(arg, 16))
depth = int(sys.argv[2]) if len(sys.argv) > 2 else 3
maxc = int(sys.argv[3]) if len(sys.argv) > 3 else 40
seen = set()


def swis(f):
    """SWI numbers used by the function (Thumb 'svc #n' = 0xDFnn, ARM 'svc' = 0xEFnnnnnn)."""
    b = p.read(f.addr, f.size)
    out = set()
    if f.thumb:
        for i in range(0, len(b) - 1, 2):
            h = struct.unpack_from('<H', b, i)[0]
            if h >> 8 == 0xDF:
                out.add(h & 0xFF)
    else:
        for i in range(0, len(b) - 3, 4):
            w = struct.unpack_from('<I', b, i)[0]
            if w >> 24 == 0xEF:
                out.add((w >> 16) & 0xFF)
    return out


def walk(f, d):
    rep = f.addr in seen
    extra = []
    s = p.strings_in(f)[:3]
    if s:
        extra.append(f'str={s}')
    m = sorted(hex(x) for x in p.mmio_in(f) if x != 0x04000000)[:4]
    if m:
        extra.append(f'io={m}')
    w = swis(f)
    if w:
        extra.append(f'swi={sorted(hex(x) for x in w)}')
    print(f'{"  " * d}{f.name} [{"T" if f.thumb else "A"} {f.size:#x} in={len(f.callers)}]'
          f'{" (seen)" if rep else ""} {" ".join(extra)}')
    if rep or d >= depth:
        return
    seen.add(f.addr)
    for c in sorted(f.calls)[:maxc]:
        walk(p.funcs[c], d + 1)


walk(start, 0)
