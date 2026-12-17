"""Run CFG discovery over every function and report problems and unresolved pc writes.

Usage: python -I recomp/survey.py [--show N]
"""
import collections
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / 'scripts' / 'analysis'))
from armv5 import LR, PC  # noqa: E402
from cfg import analyze  # noqa: E402
from dsdproj import Project  # noqa: E402

p = Project()
show = int(sys.argv[sys.argv.index('--show') + 1]) if '--show' in sys.argv else 15
labels_by_func = collections.defaultdict(list)
for addr, name in p.syms.items():
    if name.startswith('.L_'):
        f = p.func_at(addr)
        if f:
            labels_by_func[f.addr].append(addr)

kinds = collections.Counter()
patterns = collections.Counter()
examples = collections.defaultdict(list)
problems = 0
ninsn = 0
ntables = 0
for f in p.funcs.values():
    if f.size == 0:
        continue
    fc = analyze(p.read, f.addr, f.size, f.thumb, [f.addr] + labels_by_func[f.addr])
    ninsn += len(fc.insns)
    ntables += len(fc.jump_tables)
    if fc.problems:
        problems += 1
        if problems <= show:
            print('PROBLEM', f.name, fc.problems[:3])
    for a in fc.indirect:
        ins = fc.insns[a]
        k, ff = ins.kind, ins.f
        if k == 'bx':
            key = f'bx r{ff["rm"]}' if ff['rm'] != LR else 'bx lr'
        elif k == 'block':
            key = 'ldm/pop {..pc}'
        elif k == 'dp':
            key = f'dp {ff["op"]} pc, ' + ('lr' if ff['op2'][0] == 'reg' and ff['op2'][1] == LR else str(ff['op2'][:2]))
        elif k == 'mem':
            key = 'ldr pc, [' + ('pc' if ff['rn'] == PC else f'r{ff["rn"]}') + ']'
        else:
            key = k
        key = ('T ' if f.thumb else 'A ') + key
        patterns[key] += 1
        if len(examples[key]) < 3:
            examples[key].append(f'{f.name}@{a:#x}')
print(f'insns reached {ninsn}, jump tables {ntables}, functions with problems {problems}')
for k, v in patterns.most_common():
    print(f'  {v:6d} {k:40s} e.g. {examples[k]}')
