"""Count instruction mnemonics (per mode) over every dsd function, using capstone.

Usage: python -I scripts/analysis/insn_census.py
"""
import collections
import sys
from pathlib import Path

import capstone

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dsdproj import Project  # noqa: E402

p = Project()
cs = {m: capstone.Cs(capstone.CS_ARCH_ARM, m) for m in (capstone.CS_MODE_ARM, capstone.CS_MODE_THUMB)}
cnt = {True: collections.Counter(), False: collections.Counter()}
total = 0
bad = collections.Counter()
for f in p.funcs.values():
    if f.size == 0:
        continue
    md = cs[capstone.CS_MODE_THUMB if f.thumb else capstone.CS_MODE_ARM]
    code = p.read(f.addr, f.size)
    off = 0
    while off < len(code):
        got = False
        for ins in md.disasm(code[off:], f.addr + off):
            cnt[f.thumb][ins.mnemonic] += 1
            off += ins.size
            total += 1
            got = True
        if off < len(code):   # data (pool) or undecodable: skip a unit
            bad[f.thumb] += 1
            off += 2 if f.thumb else 4
            if not got:
                continue
print('total insns', total, 'skipped units', dict(bad))
for mode in (False, True):
    print('THUMB' if mode else 'ARM', len(cnt[mode]), 'mnemonics')
    print('  ' + ' '.join(f'{k}:{v}' for k, v in cnt[mode].most_common()))
