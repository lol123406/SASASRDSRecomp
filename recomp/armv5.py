"""ARMv5TE (ARM946E-S) instruction decoder for ARM and Thumb.

Thumb is decoded into the same Insn kinds as ARM, so the emitter handles each
operation once. Only encodings valid on the DS ARM9 are accepted; anything else
returns kind 'undef' (code) or None (bytes that cannot be an instruction).
"""
from __future__ import annotations

import struct
from dataclasses import dataclass, field

COND = ['EQ', 'NE', 'CS', 'CC', 'MI', 'PL', 'VS', 'VC', 'HI', 'LS', 'GE', 'LT', 'GT', 'LE', 'AL', 'NV']
DP_OPS = ['AND', 'EOR', 'SUB', 'RSB', 'ADD', 'ADC', 'SBC', 'RSC',
          'TST', 'TEQ', 'CMP', 'CMN', 'ORR', 'MOV', 'BIC', 'MVN']
SHIFTS = ['LSL', 'LSR', 'ASR', 'ROR']
PC, LR, SP = 15, 14, 13


def sext(v: int, bits: int) -> int:
    m = 1 << (bits - 1)
    return (v ^ m) - m


# Branch/call targets ('b' kind) always carry the target's mode in bit 0 (1 = Thumb).


@dataclass
class Insn:
    addr: int
    size: int
    thumb: bool
    raw: int
    kind: str                 # dp, mul, mull, dspmul, clz, qarith, mem, memd, block, b, bx, swi,
                              # mrs, msr, swp, mcr, mrc, nop, undef, bkpt
    cond: str = 'AL'
    f: dict = field(default_factory=dict)

    @property
    def pc(self) -> int:
        """Value read from r15 by this instruction."""
        return self.addr + (4 if self.thumb else 8)

    @property
    def next(self) -> int:
        return self.addr + self.size

    def __repr__(self):
        return f'<{self.addr:08x} {"T" if self.thumb else "A"} {self.kind}{"" if self.cond == "AL" else "." + self.cond} {self.f}>'


# --------------------------------------------------------------------- ARM
def _shift_operand(ins: int) -> tuple:
    """Register operand 2: ('reg', rm, shift, ('imm', n) | ('reg', rs))."""
    rm = ins & 0xF
    st = SHIFTS[(ins >> 5) & 3]
    if ins & 0x10:
        return ('reg', rm, st, ('reg', (ins >> 8) & 0xF))
    amt = (ins >> 7) & 0x1F
    if amt == 0:
        if st == 'LSL':
            return ('reg', rm, 'LSL', ('imm', 0))
        if st == 'ROR':
            return ('reg', rm, 'RRX', ('imm', 1))
        amt = 32                                   # LSR/ASR #0 means #32
    return ('reg', rm, st, ('imm', amt))


def decode_arm(addr: int, ins: int) -> Insn:
    cond = COND[ins >> 28]
    mk = lambda kind, **f: Insn(addr, 4, False, ins, kind, cond, f)  # noqa: E731
    if cond == 'NV':
        if (ins & 0xFE000000) == 0xFA000000:                                       # BLX imm
            off = sext(ins & 0xFFFFFF, 24) << 2
            return Insn(addr, 4, False, ins, 'b', 'AL',
                        dict(target=(addr + 8 + off + ((ins >> 23) & 2)) | 1, link=True))
        if (ins & 0xFD70F000) == 0xF550F000:                                       # PLD
            return Insn(addr, 4, False, ins, 'nop', 'AL', {})
        return mk('undef')
    top = (ins >> 25) & 7
    if top == 0:
        if (ins & 0x0FFFFFD0) == 0x012FFF10:                                       # BX / BLX reg
            return mk('bx', rm=ins & 0xF, link=bool(ins & 0x20))
        if (ins & 0x0FFF0FF0) == 0x016F0F10:
            return mk('clz', rd=(ins >> 12) & 0xF, rm=ins & 0xF)
        if (ins & 0x0F900FF0) == 0x01000050:
            return mk('qarith', op=['QADD', 'QSUB', 'QDADD', 'QDSUB'][(ins >> 21) & 3],
                      rd=(ins >> 12) & 0xF, rm=ins & 0xF, rn=(ins >> 16) & 0xF)
        if (ins & 0x0F900090) == 0x01000080:
            op = (ins >> 21) & 3
            x, y = (ins >> 5) & 1, (ins >> 6) & 1
            f = dict(rd=(ins >> 16) & 0xF, rn=(ins >> 12) & 0xF, rs=(ins >> 8) & 0xF, rm=ins & 0xF, x=x, y=y)
            if op == 0:
                return mk('dspmul', op='SMLAxy', **f)
            if op == 1:
                return mk('dspmul', op='SMULWy' if x else 'SMLAWy', **f)
            if op == 2:
                return mk('dspmul', op='SMLALxy', **f)
            return mk('dspmul', op='SMULxy', **f)
        if (ins & 0x0FB00FF0) == 0x01000090:
            return mk('swp', byte=bool(ins & 0x400000), rd=(ins >> 12) & 0xF, rm=ins & 0xF, rn=(ins >> 16) & 0xF)
        if (ins & 0x0FC000F0) == 0x00000090:
            return mk('mul', acc=bool(ins & 0x200000), s=bool(ins & 0x100000), rd=(ins >> 16) & 0xF,
                      rn=(ins >> 12) & 0xF, rs=(ins >> 8) & 0xF, rm=ins & 0xF)
        if (ins & 0x0F8000F0) == 0x00800090:
            return mk('mull', signed=bool(ins & 0x400000), acc=bool(ins & 0x200000), s=bool(ins & 0x100000),
                      rdhi=(ins >> 16) & 0xF, rdlo=(ins >> 12) & 0xF, rs=(ins >> 8) & 0xF, rm=ins & 0xF)
        if (ins & 0x0E000090) == 0x00000090 and (ins & 0x60):
            return _arm_halfword(mk, ins)
        if (ins & 0x0FBF0FFF) == 0x010F0000:
            return mk('mrs', rd=(ins >> 12) & 0xF, spsr=bool(ins & 0x400000))
        if (ins & 0x0FB0FFF0) == 0x0120F000:
            return mk('msr', spsr=bool(ins & 0x400000), mask=(ins >> 16) & 0xF, src=('reg', ins & 0xF))
        if (ins & 0x01900000) == 0x01000000:           # TST/TEQ/CMP/CMN without S: misc space
            return mk('undef')
        return _arm_dp(mk, ins, _shift_operand(ins))
    if top == 1:
        if (ins & 0x0FB0F000) == 0x0320F000:
            imm = sasr_ror(ins & 0xFF, ((ins >> 8) & 0xF) * 2)
            return mk('msr', spsr=bool(ins & 0x400000), mask=(ins >> 16) & 0xF, src=('imm', imm))
        if (ins & 0x01900000) == 0x01000000:
            return mk('undef')
        rot = ((ins >> 8) & 0xF) * 2
        imm = sasr_ror(ins & 0xFF, rot)
        return _arm_dp(mk, ins, ('imm', imm, rot != 0))
    if top in (2, 3):
        if top == 3 and ins & 0x10:
            return mk('undef')
        p, u, b, w, l = (ins >> 24) & 1, (ins >> 23) & 1, (ins >> 22) & 1, (ins >> 21) & 1, (ins >> 20) & 1
        if top == 2:
            off = ('imm', ins & 0xFFF)
        else:
            _, rm, st, amt = _shift_operand(ins & ~0x10)
            off = ('reg', rm, st, amt[1])
        return mk('mem', load=bool(l), size=1 if b else 4, signed=False, rd=(ins >> 12) & 0xF,
                  rn=(ins >> 16) & 0xF, off=off, add=bool(u), pre=bool(p), wb=bool(w) or not p)
    if top == 4:
        regs = [r for r in range(16) if ins & (1 << r)]
        mode = ['DA', 'IA', 'DB', 'IB'][(ins >> 23) & 3]
        return mk('block', load=bool(ins & 0x100000), rn=(ins >> 16) & 0xF, regs=regs, mode=mode,
                  wb=bool(ins & 0x200000), user=bool(ins & 0x400000))
    if top == 5:
        off = sext(ins & 0xFFFFFF, 24) << 2
        return mk('b', target=(addr + 8 + off) & 0xFFFFFFFF, link=bool(ins & 0x1000000))
    if top == 6:
        return mk('undef')                                                          # LDC/STC
    if ins & 0x1000000:
        return mk('swi', imm=ins & 0xFFFFFF)
    if ins & 0x10:
        f = dict(cp=(ins >> 8) & 0xF, opc1=(ins >> 21) & 7, crn=(ins >> 16) & 0xF, rd=(ins >> 12) & 0xF,
                 opc2=(ins >> 5) & 7, crm=ins & 0xF)
        return mk('mrc' if ins & 0x100000 else 'mcr', **f)
    return mk('undef')                                                              # CDP


def sasr_ror(v: int, n: int) -> int:
    n &= 31
    return ((v >> n) | (v << (32 - n))) & 0xFFFFFFFF if n else v


def _arm_dp(mk, ins, op2) -> Insn:
    op = DP_OPS[(ins >> 21) & 0xF]
    return mk('dp', op=op, s=bool(ins & 0x100000), rd=(ins >> 12) & 0xF, rn=(ins >> 16) & 0xF, op2=op2)


def _arm_halfword(mk, ins) -> Insn:
    p, u, i, w, l = (ins >> 24) & 1, (ins >> 23) & 1, (ins >> 22) & 1, (ins >> 21) & 1, (ins >> 20) & 1
    sh = (ins >> 5) & 3
    rd, rn = (ins >> 12) & 0xF, (ins >> 16) & 0xF
    off = ('imm', ((ins >> 4) & 0xF0) | (ins & 0xF)) if i else ('reg', ins & 0xF, 'LSL', 0)
    common = dict(rn=rn, off=off, add=bool(u), pre=bool(p), wb=bool(w) or not p)
    if l:
        size, signed = {1: (2, False), 2: (1, True), 3: (2, True)}[sh]
        return mk('mem', load=True, size=size, signed=signed, rd=rd, **common)
    if sh == 1:
        return mk('mem', load=False, size=2, signed=False, rd=rd, **common)
    return mk('memd', load=(sh == 2), rd=rd, **common)                            # LDRD / STRD


# ------------------------------------------------------------------- Thumb
def decode_thumb(addr: int, h: int, h2: int | None) -> Insn | None:
    """Decode one Thumb instruction. h2 is the following halfword (for BL/BLX pairs)."""
    mk = lambda kind, cond='AL', **f: Insn(addr, 2, True, h, kind, cond, f)  # noqa: E731
    reg = lambda rm: ('reg', rm, 'LSL', ('imm', 0))  # noqa: E731
    top3 = h >> 13
    if top3 == 0:
        rd, rs = h & 7, (h >> 3) & 7
        if (h >> 11) & 3 == 3:                                                      # add/sub
            v = (h >> 6) & 7
            op2 = ('imm', v, False) if h & 0x400 else reg(v)
            return mk('dp', op='SUB' if h & 0x200 else 'ADD', s=True, rd=rd, rn=rs, op2=op2)
        st = SHIFTS[(h >> 11) & 3]
        amt = (h >> 6) & 0x1F
        if amt == 0 and st != 'LSL':
            amt = 32
        return mk('dp', op='MOV', s=True, rd=rd, rn=0, op2=('reg', rs, st, ('imm', amt)))
    if top3 == 1:
        op = ['MOV', 'CMP', 'ADD', 'SUB'][(h >> 11) & 3]
        rd = (h >> 8) & 7
        return mk('dp', op=op, s=True, rd=rd, rn=rd, op2=('imm', h & 0xFF, False))
    if (h >> 10) == 0x10:                                                           # ALU
        op = (h >> 6) & 0xF
        rd, rs = h & 7, (h >> 3) & 7
        if op in (2, 3, 4, 7):                                                      # LSL LSR ASR ROR by reg
            st = {2: 'LSL', 3: 'LSR', 4: 'ASR', 7: 'ROR'}[op]
            return mk('dp', op='MOV', s=True, rd=rd, rn=0, op2=('reg', rd, st, ('reg', rs)))
        if op == 9:                                                                 # NEG
            return mk('dp', op='RSB', s=True, rd=rd, rn=rs, op2=('imm', 0, False))
        if op == 13:                                                                # MUL
            return mk('mul', acc=False, s=True, rd=rd, rn=0, rs=rd, rm=rs)
        name = {0: 'AND', 1: 'EOR', 5: 'ADC', 6: 'SBC', 8: 'TST', 10: 'CMP', 11: 'CMN',
                12: 'ORR', 14: 'BIC', 15: 'MVN'}[op]
        return mk('dp', op=name, s=True, rd=rd, rn=rd, op2=reg(rs))
    if (h >> 10) == 0x11:                                                           # hi-reg ops / BX
        op = (h >> 8) & 3
        rd = (h & 7) | ((h >> 4) & 8)
        rs = (h >> 3) & 0xF
        if op == 3:
            return mk('bx', rm=rs, link=bool(h & 0x80))
        name = ['ADD', 'CMP', 'MOV'][op]
        return mk('dp', op=name, s=(name == 'CMP'), rd=rd, rn=rd, op2=reg(rs))
    if (h >> 11) == 0x09:                                                           # LDR pc-relative
        return mk('mem', load=True, size=4, signed=False, rd=(h >> 8) & 7, rn=PC,
                  off=('imm', (h & 0xFF) * 4), add=True, pre=True, wb=False)
    if (h >> 12) == 0x5:                                                            # reg offset
        rd, rb, ro = h & 7, (h >> 3) & 7, (h >> 6) & 7
        off = ('reg', ro, 'LSL', 0)
        common = dict(rd=rd, rn=rb, off=off, add=True, pre=True, wb=False)
        if not h & 0x200:
            return mk('mem', load=bool(h & 0x800), size=1 if h & 0x400 else 4, signed=False, **common)
        sh = (h >> 10) & 3
        load, size, signed = {0: (False, 2, False), 1: (True, 1, True), 2: (True, 2, False), 3: (True, 2, True)}[sh]
        return mk('mem', load=load, size=size, signed=signed, **common)
    if top3 == 3:                                                                   # imm offset
        byte = bool(h & 0x1000)
        imm = (h >> 6) & 0x1F
        return mk('mem', load=bool(h & 0x800), size=1 if byte else 4, signed=False, rd=h & 7, rn=(h >> 3) & 7,
                  off=('imm', imm if byte else imm * 4), add=True, pre=True, wb=False)
    if (h >> 12) == 0x8:                                                            # halfword imm
        return mk('mem', load=bool(h & 0x800), size=2, signed=False, rd=h & 7, rn=(h >> 3) & 7,
                  off=('imm', ((h >> 6) & 0x1F) * 2), add=True, pre=True, wb=False)
    if (h >> 12) == 0x9:                                                            # sp-relative
        return mk('mem', load=bool(h & 0x800), size=4, signed=False, rd=(h >> 8) & 7, rn=SP,
                  off=('imm', (h & 0xFF) * 4), add=True, pre=True, wb=False)
    if (h >> 12) == 0xA:                                                            # ADD rd, pc/sp, #imm
        rd = (h >> 8) & 7
        if h & 0x800:
            return mk('dp', op='ADD', s=False, rd=rd, rn=SP, op2=('imm', (h & 0xFF) * 4, False))
        return mk('dp', op='MOV', s=False, rd=rd, rn=0, op2=('imm', ((addr + 4) & ~3) + (h & 0xFF) * 4, False))
    if (h >> 12) == 0xB:
        if (h >> 8) == 0xB0:                                                        # ADD/SUB sp, #imm
            return mk('dp', op='SUB' if h & 0x80 else 'ADD', s=False, rd=SP, rn=SP,
                      op2=('imm', (h & 0x7F) * 4, False))
        if (h & 0x600) == 0x400:                                                    # PUSH / POP
            regs = [r for r in range(8) if h & (1 << r)]
            if h & 0x800:
                if h & 0x100:
                    regs.append(PC)
                return mk('block', load=True, rn=SP, regs=regs, mode='IA', wb=True, user=False)
            if h & 0x100:
                regs.append(LR)
            return mk('block', load=False, rn=SP, regs=regs, mode='DB', wb=True, user=False)
        if (h >> 8) == 0xBE:
            return mk('bkpt', imm=h & 0xFF)
        return mk('undef')
    if (h >> 12) == 0xC:                                                            # LDMIA / STMIA
        rb = (h >> 8) & 7
        regs = [r for r in range(8) if h & (1 << r)]
        load = bool(h & 0x800)
        return mk('block', load=load, rn=rb, regs=regs, mode='IA', wb=not (load and rb in regs), user=False)
    if (h >> 12) == 0xD:
        c = (h >> 8) & 0xF
        if c == 0xF:
            return mk('swi', imm=h & 0xFF)
        if c == 0xE:
            return mk('undef')
        return mk('b', cond=COND[c], target=(addr + 4 + (sext(h & 0xFF, 8) << 1)) | 1, link=False)
    if (h >> 11) == 0x1C:
        return mk('b', target=(addr + 4 + (sext(h & 0x7FF, 11) << 1)) | 1, link=False)
    if (h >> 11) == 0x1E:                                                           # BL/BLX prefix
        if h2 is None or (h2 >> 11) not in (0x1F, 0x1D):
            return None
        off = (sext(h & 0x7FF, 11) << 12) + ((h2 & 0x7FF) << 1)
        target = (addr + 4 + off) & 0xFFFFFFFF
        if (h2 >> 11) == 0x1D:                                                      # BLX: to ARM
            if h2 & 1:
                return None
            return Insn(addr, 4, True, h | (h2 << 16), 'b', 'AL', dict(target=target & ~3, link=True))
        return Insn(addr, 4, True, h | (h2 << 16), 'b', 'AL', dict(target=target | 1, link=True))
    return None                                                                     # lone BL suffix


def decode(mem_read, addr: int, thumb: bool) -> Insn | None:
    """mem_read(addr, n) -> bytes."""
    if thumb:
        b = mem_read(addr, 4)
        if len(b) < 2:
            return None
        h = struct.unpack_from('<H', b)[0]
        h2 = struct.unpack_from('<H', b, 2)[0] if len(b) >= 4 else None
        return decode_thumb(addr, h, h2)
    b = mem_read(addr, 4)
    if len(b) < 4:
        return None
    return decode_arm(addr, struct.unpack('<I', b)[0])
