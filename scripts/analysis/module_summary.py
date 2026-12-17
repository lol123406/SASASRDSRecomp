"""Summarise functions in an address range: mode, size, callers, MMIO and strings.

Usage: python -I scripts/analysis/module_summary.py <start_hex> <end_hex>
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dsdproj import Project  # noqa: E402

p = Project()
lo, hi = int(sys.argv[1], 16), int(sys.argv[2], 16)
for a in sorted(p.funcs):
    if not lo <= a < hi:
        continue
    f = p.funcs[a]
    callers = ', '.join(p.funcs[c].name for c in sorted(f.callers)[:4])
    mmio = ' '.join(sorted(hex(x) for x in p.mmio_in(f))[:6])
    print(f'{f.name:22s} {"T" if f.thumb else "A"} {f.size:#7x} in={len(f.callers):3d} out={len(f.calls):3d} '
          f'callers[{callers}] mmio[{mmio}] {p.strings_in(f)[:2]}')
