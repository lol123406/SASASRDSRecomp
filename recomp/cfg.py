"""Per-function control-flow discovery (recursive descent) for the recompiler.

Starting from the function's entry points it follows branches to find which bytes are
instructions, which addresses need labels, and where the function writes pc indirectly
(returns, jump tables, tail jumps). Jump tables are recognised by pattern.
"""
from __future__ import annotations

from dataclasses import dataclass, field

from armv5 import PC, Insn, decode


@dataclass
class FuncCode:
    addr: int
    end: int
    thumb: bool
    entries: list[int]
    insns: dict[int, Insn] = field(default_factory=dict)
    # Lowest address code of this function may occupy (default: addr). Functions in hand-written
    # code regions (Mobiclip) may branch backward past their entry, so there lo = region start.
    lo: int = -1
    labels: set[int] = field(default_factory=set)
    # pc-writing instruction address -> list of possible local targets (jump table), or None
    jump_tables: dict[int, list[int]] = field(default_factory=dict)
    indirect: list[int] = field(default_factory=list)       # pc writes without a known table
    # Addresses reached only by falling through (typically after a call that never returns)
    # where no valid instruction follows. The emitter makes them fault if ever reached.
    dead_ends: set[int] = field(default_factory=set)
    # `bl` to the function's own interior (mwcc uses Thumb bl as a far branch inside big functions;
    # it may also be a genuine local subroutine): emitted as `lr = ret; goto target`. Their return
    # addresses are also dispatch targets for indirect jumps (a local subroutine's `bx lr`).
    local_calls: set[int] = field(default_factory=set)
    local_returns: set[int] = field(default_factory=set)
    # ARM `add/sub rX, pc, #imm` producing an address of code in this function (computed local
    # calls/returns, e.g. `add lr, pc, #0; bx r4`): code labels and local dispatch targets.
    adr_targets: set[int] = field(default_factory=set)
    problems: list[str] = field(default_factory=list)


def writes_pc(ins: Insn) -> bool:
    k, f = ins.kind, ins.f
    if k == 'dp':
        return f['rd'] == PC and f['op'] not in ('TST', 'TEQ', 'CMP', 'CMN')
    if k == 'mem':
        return f['load'] and f['rd'] == PC
    if k == 'block':
        return f['load'] and PC in f['regs']
    if k == 'bx':
        return not f['link']
    if k in ('mul', 'mull', 'clz', 'qarith', 'dspmul', 'mrs', 'swp', 'mrc'):
        return f.get('rd') == PC
    return False


def is_local_call(fc: FuncCode, ins: Insn) -> bool:
    """bl/blx-immediate into this function's interior (not recursion on the entry), same mode."""
    t = ins.f['target'] & 0xFFFFFFFF
    return (fc.thumb and ins.kind == 'b' and ins.f['link'] and fc.addr < (t & ~1) < fc.end
            and bool(t & 1))        # Thumb only: ARM bl reaches +-32 MB and is always a real call


def analyze(read, addr: int, size: int, thumb: bool, entries: list[int], lo: int | None = None) -> FuncCode:
    fc = FuncCode(addr, addr + size, thumb, sorted(set(entries)))
    fc.lo = addr if lo is None else lo
    work = [(e, False) for e in fc.entries]
    fc.labels.update(fc.entries)
    while work:
        a, via_fallthrough = work.pop()
        prev_call = False
        while fc.lo <= a < fc.end and a not in fc.insns:
            ins = decode(read, a, thumb)
            if ins is None or ins.kind == 'undef':
                if via_fallthrough and prev_call:
                    fc.dead_ends.add(a)                 # after a call that does not return
                else:
                    fc.problems.append(f'undecodable at {a:#010x}')
                    if ins is not None:
                        fc.insns[a] = ins
                break
            via_fallthrough = True
            is_nop = ins.kind == 'dp' and ins.f['op'] == 'MOV' and ins.f['op2'][0] == 'reg' \
                and ins.f['op2'][1] == ins.f['rd'] and ins.f['op2'][3] == ('imm', 0) and not ins.f['s']
            if ins.kind == 'b' and ins.f['link']:
                prev_call = True
            elif not is_nop:
                prev_call = False
            fc.insns[a] = ins
            k, f = ins.kind, ins.f
            if k == 'b' and f['link'] and is_local_call(fc, ins):
                tgt = f['target'] & ~1
                fc.labels.add(tgt)
                work.append((tgt, False))
                fc.local_calls.add(a)
                fc.local_returns.add(ins.next)
                fc.labels.add(ins.next)
                prev_call = True        # usually a far branch: what follows may be data
            if (not thumb and k == 'dp' and f['op'] in ('ADD', 'SUB') and f['rn'] == PC
                    and f['op2'][0] == 'imm' and f['rd'] != PC):
                t = (ins.pc + f['op2'][1]) if f['op'] == 'ADD' else (ins.pc - f['op2'][1])
                t &= 0xFFFFFFFF
                cands = [t]
                # Long ADR: `add rd, pc, #a ; add/sub rd, rd, #b` (Mobiclip: `movle pc, r4`).
                n2 = decode(read, ins.next, False)
                if (n2 is not None and n2.kind == 'dp' and n2.f['op'] in ('ADD', 'SUB')
                        and n2.f['rd'] == f['rd'] and n2.f['rn'] == f['rd'] and n2.f['op2'][0] == 'imm'):
                    k2 = n2.f['op2'][1]
                    cands.append((t + k2 if n2.f['op'] == 'ADD' else t - k2) & 0xFFFFFFFF)
                for t in cands:
                    if fc.lo <= t < fc.end and t % 4 == 0 and t not in fc.adr_targets:
                        tins = decode(read, t, False)
                        if tins is not None and tins.kind not in ('undef', 'bkpt'):
                            fc.adr_targets.add(t)
                            fc.labels.add(t)
                            work.append((t, False))
            if k == 'b' and not f['link']:
                tgt = f['target'] & ~1
                if fc.lo <= tgt < fc.end and bool(f['target'] & 1) == thumb:
                    fc.labels.add(tgt)
                    work.append((tgt, False))
                if ins.cond == 'AL':
                    break
            elif writes_pc(ins):
                table = _jump_table(fc, ins, read)
                if table is not None:
                    table = [t for t in table if fc.lo <= t < fc.end]
                    fc.jump_tables[a] = table
                    for t in table:
                        fc.labels.add(t)
                        work.append((t, False))
                else:
                    fc.indirect.append(a)
                if ins.cond == 'AL':
                    break
            elif k in ('undef', 'bkpt'):
                break
            a = ins.next
    return fc


def _prev(fc: FuncCode, ins: Insn, n: int):
    """Up to n previously decoded instructions immediately before ins (straight-line)."""
    out, a = [], ins.addr
    for _ in range(n):
        step = 2 if fc.thumb else 4
        p = fc.insns.get(a - step) or (fc.insns.get(a - 4) if fc.thumb else None)
        if p is None or p.next != a:
            break
        out.append(p)
        a = p.addr
    return out


def _cmp_bound(prev, reg, user=None):
    """Upper bound N (max index) from the nearest `cmp reg, #imm` whose flags are used as an upper
    bound check. prev is nearest-first; prev[k-1] is the instruction right after prev[k], and
    `user` (the dispatch itself) follows prev[0]. Lower-bound checks (blt/bmi/bcc) are skipped."""
    seq = list(reversed(prev)) + ([user] if user is not None else [])     # program order
    for idx in range(len(seq) - 1 - (user is not None), -1, -1):
        p = seq[idx]
        if not (p.kind == 'dp' and p.f['op'] == 'CMP' and p.f['rn'] == reg and p.f['op2'][0] == 'imm'):
            continue
        n = p.f['op2'][1]
        # The flag consumer: first conditional instruction after the cmp (no flag writes between).
        q = None
        for cand in seq[idx + 1:]:
            if cand.cond != 'AL':
                q = cand
                break
            if cand.kind == 'dp' and cand.f.get('s'):
                break
        if q is None:
            continue
        cond = q.cond
        if q is user:                                   # conditional dispatch (ARM addls pc / ldrls pc)
            into = True
        elif q.kind == 'b' and not q.f['link']:
            t = q.f['target'] & ~1
            into = user is not None and q.addr < t <= user.addr   # branch towards the dispatch
        else:
            continue
        if into:
            if cond in ('LS', 'LE'):
                return n
            if cond in ('CC', 'LT'):
                return n - 1
        else:
            if cond in ('HI', 'GT'):
                return n                                # exits when idx > N
            if cond in ('CS', 'GE'):
                return n - 1                            # exits when idx >= N
        # lower-bound check or unrelated: keep looking further back
    return None


def _jump_table(fc: FuncCode, ins: Insn, read):
    f = ins.f
    prev = _prev(fc, ins, 12)
    # ARM: cmp rX,#N ; addls pc, pc, rX, lsl #2 ; b default ; b case0 ; ...
    if (not fc.thumb and ins.kind == 'dp' and f['op'] == 'ADD' and f['rn'] == PC
            and f['op2'][0] == 'reg' and f['op2'][2] == 'LSL' and f['op2'][3] == ('imm', 2)):
        n = _cmp_bound(prev, f['op2'][1], ins)
        if n is not None:
            return [ins.addr + 8 + 4 * i for i in range(n + 1)]
    # ARM: ldr pc, [pc, rX, lsl #2] ; (pool of absolute addresses)
    if (not fc.thumb and ins.kind == 'mem' and f['rn'] == PC and f['off'][0] == 'reg'
            and f['off'][2] == 'LSL' and f['off'][3] == 2):
        n = _cmp_bound(prev, f['off'][1], ins)
        if n is not None:
            base = ins.addr + 8
            import struct
            return [struct.unpack('<I', read(base + 4 * i, 4))[0] & ~1 for i in range(n + 1)]
    # Thumb (mwcc): cmp rX,#N ; bhi default ; add rX,rX ; add rX,pc ; ldrh rX,[rX,#k] ;
    #               lsls rX,#16 ; asrs rX,#16 ; add pc, rX
    if fc.thumb and ins.kind == 'dp' and f['op'] == 'ADD' and f['rd'] == PC and f['op2'][0] == 'reg':
        rx = f['op2'][1]
        ldrh = next((p for p in prev if p.kind == 'mem' and p.f['load'] and p.f['size'] in (1, 2)
                     and p.f['rd'] == rx and p.f['off'][0] == 'imm'), None)
        addpc = next((p for p in prev if p.kind == 'dp' and p.f['op'] == 'ADD' and p.f['rd'] == rx
                      and p.f['op2'][0] == 'reg' and p.f['op2'][1] == PC), None)
        if ldrh is not None and addpc is not None:
            import struct
            esz = ldrh.f['size']
            # Index register: `adds rx, rY, #0` (copy) or `adds rx, rx, rx` (doubling).
            idx_reg = rx
            for p in prev:
                if p.kind != 'dp' or p.f['op'] != 'ADD' or p.f['rd'] != rx:
                    continue
                if p.f['op2'] == ('imm', 0, False):
                    idx_reg = p.f['rn']
                    break
                if p.f['op2'][0] == 'reg' and p.f['op2'][1] != PC:
                    idx_reg = p.f['op2'][1]
                    break
            n = _cmp_bound(prev, idx_reg, ins)
            if n is None:
                n = _cmp_bound(prev, rx, ins)
            base = addpc.addr + 4 + ldrh.f['off'][1]
            signed = any(p.kind == 'dp' and p.f['op'] == 'MOV' and p.f['op2'][0] == 'reg'
                         and p.f['op2'][2] == 'ASR' for p in prev)

            def entry(i):
                if esz == 2:
                    v = struct.unpack('<H', read(base + 2 * i, 2))[0]
                    if signed and v & 0x8000:
                        v -= 0x10000
                else:
                    v = read(base + i, 1)[0]
                return (ins.addr + 4 + v) & ~1

            if n is not None:
                return [entry(i) for i in range(n + 1)]
            # No usable bound: the table sits right after `add pc`; it cannot extend past the
            # first code it points to.
            out, lowest = [], fc.end
            for i in range(256):
                if base + esz * i >= lowest:
                    break
                t = entry(i)
                if not (fc.lo <= t < fc.end) or t <= ins.addr:
                    break
                out.append(t)
                lowest = min(lowest, t)
            return out or None
    # ARM relative offset table (Mobiclip decoder): adr rB, table ; ldr rX, [rB, rI(, lsl #2)] ;
    # add pc, rX, rB   (or: add rT, rB, rX ; ... ; mov pc, rT)  -> target = table + table[i].
    # No bound check exists: read entries while they point at code in this function.
    if not fc.thumb:
        t = _rel_offset_table(fc, ins, prev, read)
        if t:
            return t
    # ARM computed entry into unrolled code: add pc, pc, rX, lsl #s (Duff's device).
    if (not fc.thumb and ins.kind == 'dp' and f['op'] == 'ADD' and f['rn'] == PC and f['op2'][0] == 'reg'
            and f['op2'][2] == 'LSL' and f['op2'][3][0] == 'imm'):
        out = []
        a = ins.addr + 8
        while a < fc.end and len(out) < 1024:
            nxt = decode(read, a, False)
            if nxt is None or nxt.kind == 'undef':
                break
            out.append(a)
            if nxt.cond == 'AL' and (writes_pc(nxt) or (nxt.kind == 'b' and not nxt.f['link'])):
                break
            a += 4
        return out or None
    return None


def _writes(p: Insn, r: int) -> bool:
    k, f = p.kind, p.f
    if k in ('dp', 'mul', 'clz', 'qarith', 'dspmul', 'mrs'):
        return f.get('rd') == r and not (k == 'dp' and f['op'] in ('TST', 'TEQ', 'CMP', 'CMN'))
    if k == 'mem':
        return (f['load'] and f['rd'] == r) or (f.get('wb') and f['rn'] == r)
    if k == 'block':
        return (f['load'] and r in f['regs']) or (f.get('wb') and f['rn'] == r)
    if k == 'b' and f['link']:
        return r == 14
    return False


def _rel_offset_table(fc: FuncCode, ins: Insn, prev, read):
    import struct
    f = ins.f
    add = None
    if ins.kind == 'dp' and f['op'] == 'ADD' and f['rd'] == PC:
        add, before = ins, prev
    elif ((ins.kind == 'dp' and f['op'] == 'MOV' and f['rd'] == PC) or (ins.kind == 'bx' and not f['link'])):
        src = f['op2'] if ins.kind == 'dp' else ('reg', f['rm'], 'LSL', ('imm', 0))
        if src[0] != 'reg' or src[2] != 'LSL' or src[3] != ('imm', 0):
            return None
        for i, p in enumerate(prev):
            if _writes(p, src[1]):
                if p.kind == 'dp' and p.f['op'] == 'ADD' and p.f['rd'] == src[1]:
                    add, before = p, prev[i + 1:]
                break
    if add is None or add.cond != 'AL':
        return None
    a = add.f
    if not (a['op2'][0] == 'reg' and a['op2'][2] == 'LSL' and a['op2'][3] == ('imm', 0)):
        return None
    regs = {a['rn'], a['op2'][1]}
    ld = next((p for p in before if p.kind == 'mem' and p.f['load'] and p.f['size'] == 4
               and p.f['rd'] in regs and p.f['off'][0] == 'reg' and p.f['off'][2] == 'LSL'
               and p.f['off'][3] in (0, 2) and p.f['pre'] and p.f['add']), None)
    if ld is None or ld.f['rn'] not in regs or ld.f['rn'] == ld.f['rd']:
        return None
    rb = ld.f['rn']
    adr = next((p for p in before if _writes(p, rb)), None)
    if not (adr is not None and adr.kind == 'dp' and adr.f['rn'] == PC and adr.f['op'] in ('ADD', 'SUB')
            and adr.f['op2'][0] == 'imm'):
        return None
    base = (adr.pc + adr.f['op2'][1]) if adr.f['op'] == 'ADD' else (adr.pc - adr.f['op2'][1])
    base &= 0xFFFFFFFF
    out = []
    for i in range(256):
        e = base + 4 * i
        if out and min(out) <= e <= max(out):
            break                       # ran into code the table points at
        off = struct.unpack('<i', read(e, 4))[0]
        if off == 0:
            continue                    # unused slot (points at the table itself)
        t = (base + off) & 0xFFFFFFFF
        if not (fc.lo <= t < fc.end) or t & 3 or t == e:
            break
        tins = decode(read, t, False)
        if tins is None or tins.kind in ('undef', 'bkpt'):
            break
        out.append(t)
    return out or None
