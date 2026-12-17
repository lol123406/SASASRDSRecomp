"""Print the caller tree (upwards) of a function, with strings found in each caller.

Usage: python -I scripts/analysis/callers.py <hex_addr> [depth]
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dsdproj import Project  # noqa: E402

p = Project()
start = p.func_at(int(sys.argv[1], 16))
depth = int(sys.argv[2]) if len(sys.argv) > 2 else 4
seen = set()


def walk(f, d):
    tag = '' if f.addr not in seen else ' (seen)'
    strs = p.strings_in(f)[:4]
    print(f'{"  " * d}{f.name} [{"T" if f.thumb else "A"} {f.size:#x}] callers={len(f.callers)}{tag} {strs}')
    if f.addr in seen or d >= depth:
        return
    seen.add(f.addr)
    for c in sorted(f.callers)[:8]:
        walk(p.funcs[c], d + 1)


walk(start, 0)
