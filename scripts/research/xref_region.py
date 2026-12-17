"""Find ARM prologues inside a region and direct BL/BLX calls into it from anywhere in ARM9 main.

Caution: this scans raw bytes in BOTH modes, so Thumb code can decode as a fake ARM BL/BLX
(e.g. 0x020B0160 'bl 0x0209c564' in Thumb looked like an ARM BLX into 0x020EE118).
Confirm every hit with dis_at.py in the caller's real mode, or use dsd's relocs.txt.

Usage: python -I scripts/research/xref_region.py <start_hex> <end_hex> [extract_dir]
"""
import collections
import struct
import sys

lo, hi = int(sys.argv[1], 16), int(sys.argv[2], 16)
extract = sys.argv[3] if len(sys.argv) > 3 else 'extract'
base = 0x02000000
d = open(f'{extract}/arm9/arm9.bin', 'rb').read()

# ARM prologues: stmdb sp!, {..., lr}  (0xE92D4xxx)
pro = [base + o for o in range(lo - base, hi - base, 4)
       if (struct.unpack_from('<I', d, o)[0] & 0xFFFF4000) == 0xE92D4000]
print(f'ARM push-lr prologues in region: {len(pro)}  first={pro[:3] and hex(pro[0])} last={pro and hex(pro[-1])}')

calls = collections.defaultdict(list)
for o in range(0, len(d) - 3, 4):           # ARM BL / BLX imm
    w = struct.unpack_from('<I', d, o)[0]
    if (w >> 25) & 7 == 5 and ((w >> 28) == 0xE or (w >> 28) == 0xF):
        off = w & 0xFFFFFF
        off = off - (1 << 24) if off & 0x800000 else off
        t = base + o + 8 + off * 4 + (((w >> 24) & 1) * 2 if (w >> 28) == 0xF else 0)
        if lo <= t < hi:
            calls[t].append(('arm', base + o))
for o in range(0, len(d) - 3, 2):           # Thumb BL / BLX pair
    h1, h2 = struct.unpack_from('<HH', d, o)
    if (h1 >> 11) == 0x1E and (h2 >> 11) in (0x1F, 0x1D):
        off = ((h1 & 0x7FF) << 12) | ((h2 & 0x7FF) << 1)
        off = off - (1 << 23) if off & 0x400000 else off
        t = base + o + 4 + off
        if (h2 >> 11) == 0x1D:
            t &= ~3
        if lo <= t < hi:
            calls[t].append(('thumb', base + o))
inside = sum(1 for v in calls.values() for k, s in v if lo <= s < hi)
outside = [(t, s, k) for t, v in calls.items() for k, s in v if not lo <= s < hi]
print(f'distinct call targets in region: {len(calls)}; calls from inside: {inside}; from outside: {len(outside)}')
for t, s, k in sorted(outside)[:40]:
    print(f'  {k:5s} {s:08x} -> {t:08x}')
