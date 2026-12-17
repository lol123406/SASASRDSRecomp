"""C emitter: turns one analysed function (cfg.FuncCode) into C source.

Conventions (see runtime/include/sasr/cpu.h):
  * every guest function F at address A becomes `void F_AAAAAAAA(Cpu *c)`;
  * branches inside a function are `goto L_xxxxxxxx`;
  * a write to pc compares the target with the lr the function was entered with
    (that is a return), then tries the function's own labels (jump tables),
    otherwise performs an indirect tail call through sasr_call();
  * calls set r14 and call the target's C function directly.
"""
from __future__ import annotations

from armv5 import LR, PC, SP, Insn

READ_ONLY = []          # list of (lo, hi) guest ranges whose contents never change (literal folding)
SETJMP_FUNCS = set()    # guest functions with setjmp-like semantics (call sites get a host setjmp)


def fname(addr: int) -> str:
    return f'F_{addr & ~1:08X}'


class FuncEmitter:
    def __init__(self, fc, read, funcs: dict[int, bool], entries_map: dict[int, int], func_starts: set[int]):
        """funcs: guest addr -> thumb for every known function; entries_map: extra-entry addr -> owner addr."""
        self.fc = fc
        self.read = read
        self.funcs = funcs
        self.entries_map = entries_map
        self.func_starts = func_starts
        self.out: list[str] = []
        self.need_dispatch = False

    # ------------------------------------------------------------ helpers
    def w(self, s: str):
        self.out.append(s)

    def reg(self, ins: Insn, r: int) -> str:
        if r == PC:
            return f'0x{(ins.pc) & 0xFFFFFFFF:08X}u'
        return f'c->r[{r}]'

    def set_reg(self, r: int, expr: str) -> str:
        return f'c->r[{r}] = {expr};'

    def callee(self, target: int) -> str | None:
        """C function to call for a direct call/tail call to target (with mode bit), or None."""
        a, thumb = target & ~1, bool(target & 1)
        if a in self.funcs and self.funcs[a] == thumb:
            return fname(a)
        if a in self.entries_map and self.funcs.get(self.entries_map[a]) == thumb:
            return fname(a)
        return None

    def jump(self, ins: Insn, expr: str, thumb_mode_bit: str | None = None) -> str:
        """Indirect write to pc. thumb_mode_bit: override bit 0 of the target (None = interworking)."""
        t = f'({expr})' if thumb_mode_bit is None else f'((({expr}) & ~1u) | {thumb_mode_bit})'
        if ins.addr in self.fc.jump_tables:
            cases = ' '.join(f'case 0x{x:08X}u: goto L_{x:08X};' for x in sorted(set(self.fc.jump_tables[ins.addr])))
            return (f'{{ u32 t_ = {t} & ~1u; switch (t_) {{ {cases} default: break; }} '
                    f'sasr_fault_bad_target(c, 0x{ins.addr:08X}u, t_); }}')
        local = ''
        local_targets = (self.fc.local_returns | self.fc.adr_targets) & set(self.fc.insns)
        if local_targets:
            cases = ' '.join(f'case 0x{x:08X}u: goto L_{x:08X};' for x in sorted(local_targets))
            local = f'switch (t_ & ~1u) {{ {cases} default: break; }} '
        return (f'{{ u32 t_ = {t}; if ((t_ ^ entry_lr) <= 1u) return; {local}'
                f'c->ret = entry_lr; sasr_call(c, t_); return; }}')

    # ------------------------------------------------------------ operand 2
    def op2(self, ins: Insn, op2, want_carry: bool) -> str:
        if op2[0] == 'imm':
            v = op2[1] & 0xFFFFFFFF
            if want_carry and len(op2) > 2 and op2[2]:
                return f'(c->c = {v >> 31}u, 0x{v:08X}u)'
            return f'0x{v:08X}u'
        _, rm, st, amt = op2
        x = self.reg(ins, rm)
        if rm == PC and amt[0] == 'reg':
            x = f'0x{(ins.addr + 12) & 0xFFFFFFFF:08X}u'
        if amt[0] == 'imm':
            n = amt[1]
            if want_carry:
                if st == 'RRX':
                    return f'shc_rrx(c, {x})'
                if st == 'LSL' and n == 0:
                    return x
                return f'shc_{st.lower()}(c, {x}, {n}u)'
            if st == 'LSL':
                return x if n == 0 else f'({x} << {n})'
            if st == 'LSR':
                return '0u' if n == 32 else f'({x} >> {n})'
            if st == 'ASR':
                return f'(u32)((s32){x} >> {31 if n == 32 else n})'
            if st == 'ROR':
                return f'sasr_rotr({x}, {n}u)'
            if st == 'RRX':
                return f'((c->c << 31) | ({x} >> 1))'
        rs = f'({self.reg(ins, amt[1])} & 0xFFu)'
        if want_carry:
            return f'shc_{st.lower()}(c, {x}, {rs})'
        if st == 'ROR':
            return f'sasr_rotr({x}, {rs})'
        return f'sh_{st.lower()}({x}, {rs})'

    # ------------------------------------------------------------ per kind
    def e_dp(self, ins: Insn) -> str:
        f = ins.f
        op, s, rd = f['op'], f['s'], f['rd']
        logical = op in ('AND', 'EOR', 'TST', 'TEQ', 'ORR', 'MOV', 'BIC', 'MVN')
        if s and rd == PC and op not in ('TST', 'TEQ', 'CMP', 'CMN'):
            # Exception return (SUBS pc, lr, #4 / MOVS pc, lr): CPSR <- SPSR, flags are not computed.
            b = self.op2(ins, f['op2'], want_carry=False)
            a = self.reg(ins, f['rn'])
            res = {'AND': 'a_ & b_', 'EOR': 'a_ ^ b_', 'ORR': 'a_ | b_', 'BIC': 'a_ & ~b_', 'MOV': 'b_',
                   'MVN': '~b_', 'ADD': 'a_ + b_', 'SUB': 'a_ - b_', 'RSB': 'b_ - a_', 'ADC': 'a_ + b_ + c->c',
                   'SBC': 'a_ - b_ - (c->c ^ 1u)', 'RSC': 'b_ - a_ - (c->c ^ 1u)'}[op]
            return (f'{{ u32 a_ = {a}; u32 b_ = {b}; (void)a_; u32 r_ = {res}; '
                    f'{self.jump(ins, "sasr_exception_return(c, r_)")} }}')
        b = self.op2(ins, f['op2'], want_carry=s and logical)
        a = self.reg(ins, f['rn'])
        if op in ('MOV', 'MVN'):
            body = f'u32 b_ = {b};'
            res = 'b_' if op == 'MOV' else '~b_'
        else:
            body = f'u32 a_ = {a}; u32 b_ = {b};'
            res = None
        if s and not logical:
            fn = {'ADD': 'op_adds(c, a_, b_)', 'ADC': 'op_adcs(c, a_, b_)', 'SUB': 'op_subs(c, a_, b_)',
                  'SBC': 'op_sbcs(c, a_, b_)', 'RSB': 'op_subs(c, b_, a_)', 'RSC': 'op_sbcs(c, b_, a_)',
                  'CMP': 'op_subs(c, a_, b_)', 'CMN': 'op_adds(c, a_, b_)'}[op]
            if op in ('CMP', 'CMN'):
                return f'{{ {body} (void){fn}; }}'
            res = fn
        elif res is None:
            res = {'AND': 'a_ & b_', 'EOR': 'a_ ^ b_', 'ORR': 'a_ | b_', 'BIC': 'a_ & ~b_',
                   'TST': 'a_ & b_', 'TEQ': 'a_ ^ b_', 'ADD': 'a_ + b_', 'SUB': 'a_ - b_', 'RSB': 'b_ - a_',
                   'ADC': 'a_ + b_ + c->c', 'SBC': 'a_ - b_ - (c->c ^ 1u)', 'RSC': 'b_ - a_ - (c->c ^ 1u)',
                   'CMP': 'a_ - b_', 'CMN': 'a_ + b_'}[op]
        if op in ('TST', 'TEQ'):
            return f'{{ {body} u32 r_ = {res}; SET_NZ(c, r_); }}'
        tail = ' SET_NZ(c, r_);' if s and logical else ''
        if rd == PC:
            mode = '1u' if ins.thumb else '0u'
            return f'{{ {body} u32 r_ = {res};{tail} {self.jump(ins, "r_", mode)} }}'
        return f'{{ {body} u32 r_ = {res};{tail} c->r[{rd}] = r_; }}'

    def e_mul(self, ins: Insn) -> str:
        f = ins.f
        expr = f'{self.reg(ins, f["rm"])} * {self.reg(ins, f["rs"])}'
        if f['acc']:
            expr += f' + {self.reg(ins, f["rn"])}'
        nz = ' SET_NZ(c, r_);' if f['s'] else ''
        return f'{{ u32 r_ = {expr};{nz} c->r[{f["rd"]}] = r_; }}'

    def e_mull(self, ins: Insn) -> str:
        f = ins.f
        if f['signed']:
            prod = f'(u64)((s64)(s32){self.reg(ins, f["rm"])} * (s64)(s32){self.reg(ins, f["rs"])})'
        else:
            prod = f'((u64){self.reg(ins, f["rm"])} * (u64){self.reg(ins, f["rs"])})'
        if f['acc']:
            prod += f' + (((u64)c->r[{f["rdhi"]}] << 32) | c->r[{f["rdlo"]}])'
        nz = ' c->n = (u32)(r_ >> 63); c->z = (r_ == 0);' if f['s'] else ''
        return f'{{ u64 r_ = {prod};{nz} c->r[{f["rdlo"]}] = (u32)r_; c->r[{f["rdhi"]}] = (u32)(r_ >> 32); }}'

    def e_dspmul(self, ins: Insn) -> str:
        f = ins.f
        half = lambda r, top: f'(s32)(s16)({self.reg(ins, r)} >> 16)' if top else f'(s32)(s16){self.reg(ins, r)}'  # noqa: E731
        op = f['op']
        if op == 'SMULxy':
            return f'c->r[{f["rd"]}] = (u32)({half(f["rm"], f["x"])} * {half(f["rs"], f["y"])});'
        if op == 'SMLAxy':
            return (f'c->r[{f["rd"]}] = op_add_q(c, (u32)({half(f["rm"], f["x"])} * {half(f["rs"], f["y"])}), '
                    f'{self.reg(ins, f["rn"])});')
        w = f'(u32)(((s64)(s32){self.reg(ins, f["rm"])} * {half(f["rs"], f["y"])}) >> 16)'
        if op == 'SMULWy':
            return f'c->r[{f["rd"]}] = {w};'
        if op == 'SMLAWy':
            return f'c->r[{f["rd"]}] = op_add_q(c, {w}, {self.reg(ins, f["rn"])});'
        # SMLALxy: RdHi = rd field, RdLo = rn field
        return (f'{{ s64 p_ = (s64){half(f["rm"], f["x"])} * {half(f["rs"], f["y"])}; '
                f'u64 r_ = (((u64)c->r[{f["rd"]}] << 32) | c->r[{f["rn"]}]) + (u64)p_; '
                f'c->r[{f["rn"]}] = (u32)r_; c->r[{f["rd"]}] = (u32)(r_ >> 32); }}')

    def e_qarith(self, ins: Insn) -> str:
        f = ins.f
        m, n = self.reg(ins, f['rm']), self.reg(ins, f['rn'])
        expr = {'QADD': f'op_qadd(c, {m}, {n})', 'QSUB': f'op_qsub(c, {m}, {n})',
                'QDADD': f'op_qadd(c, {m}, op_qadd(c, {n}, {n}))',
                'QDSUB': f'op_qsub(c, {m}, op_qadd(c, {n}, {n}))'}[f['op']]
        return f'c->r[{f["rd"]}] = {expr};'

    def _addr(self, ins: Insn):
        """(setup C, effective address expr, writeback C or '') for mem/memd."""
        f = ins.f
        if f['rn'] == PC:
            base = f'0x{((ins.addr + 4) & ~3 if ins.thumb else ins.addr + 8):08X}u'
        else:
            base = f'c->r[{f["rn"]}]'
        off = f['off']
        if off[0] == 'imm':
            o = f'0x{off[1]:X}u'
        else:
            _, rm, st, n = off          # decoder already normalised (#0 -> #32 / RRX)
            o = self.op2(ins, ('reg', rm, st, ('imm', n)), False)
        sign = '+' if f['add'] else '-'
        setup = f'u32 b_ = {base}; u32 o_ = b_ {sign} {o};'
        ea = 'o_' if f['pre'] else 'b_'
        wb = f'c->r[{f["rn"]}] = o_;' if f['wb'] and f['rn'] != PC else ''
        return setup, ea, wb

    def fold_literal(self, ins: Insn):
        f = ins.f
        if not (f['rn'] == PC and f['off'][0] == 'imm' and f['pre'] and not f['wb']):
            return None
        base = (ins.addr + 4) & ~3 if ins.thumb else ins.addr + 8
        a = base + f['off'][1] if f['add'] else base - f['off'][1]
        if not any(lo <= a and a + f['size'] <= hi for lo, hi in READ_ONLY):
            return None
        b = self.read(a, f['size'])
        if len(b) != f['size']:
            return None
        v = int.from_bytes(b, 'little')
        if f['signed']:
            bits = f['size'] * 8
            v = (v ^ (1 << (bits - 1))) - (1 << (bits - 1))
            v &= 0xFFFFFFFF
        if f['size'] == 4 and a & 3:
            return None
        return v

    def e_mem(self, ins: Insn) -> str:
        f = ins.f
        rd = f['rd']
        if f['load']:
            k = self.fold_literal(ins)
            if k is not None:
                if rd == PC:
                    return self.jump(ins, f'0x{k:08X}u')
                return f'c->r[{rd}] = 0x{k:08X}u;'
        setup, ea, wb = self._addr(ins)
        if f['load']:
            sz, sg = f['size'], f['signed']
            rdexpr = {(4, False): f'rd32({ea})', (2, False): f'rd16({ea})', (1, False): f'rd8({ea})',
                      (2, True): f'(u32)(s32)(s16)rd16({ea})', (1, True): f'(u32)(s32)(s8)rd8({ea})'}[(sz, sg)]
            if rd == PC:
                return f'{{ {setup} u32 v_ = {rdexpr}; {wb} {self.jump(ins, "v_")} }}'
            return f'{{ {setup} u32 v_ = {rdexpr}; {wb} c->r[{rd}] = v_; }}'
        val = f'0x{(ins.addr + 12) & 0xFFFFFFFF:08X}u' if rd == PC else f'c->r[{rd}]'
        wr = {4: 'wr32', 2: 'wr16', 1: 'wr8'}[f['size']]
        return f'{{ {setup} u32 v_ = {val}; {wr}({ea}, v_); {wb} }}'

    def e_memd(self, ins: Insn) -> str:
        f = ins.f
        rd = f['rd']
        setup, ea, wb = self._addr(ins)
        if f['load']:
            return (f'{{ {setup} u32 v0_ = rd32a({ea}); u32 v1_ = rd32a({ea} + 4u); {wb} '
                    f'c->r[{rd}] = v0_; c->r[{rd + 1}] = v1_; }}')
        return f'{{ {setup} u32 v0_ = c->r[{rd}]; u32 v1_ = c->r[{rd + 1}]; wr32({ea}, v0_); wr32({ea} + 4u, v1_); {wb} }}'

    def e_block(self, ins: Insn) -> str:
        f = ins.f
        regs, n, rn = f['regs'], len(f['regs']), f['rn']
        if n == 0:
            return f'sasr_fault_undefined(c, 0x{ins.addr:08X}u, 0x{ins.raw:08X}u);'
        start = {'IA': 'b_', 'IB': 'b_ + 4u', 'DA': f'b_ - {4 * n - 4}u', 'DB': f'b_ - {4 * n}u'}[f['mode']]
        newb = f'b_ + {4 * n}u' if f['mode'] in ('IA', 'IB') else f'b_ - {4 * n}u'
        parts = [f'u32 b_ = c->r[{rn}]; u32 a_ = {start};']
        wb = f['wb'] and not (f['load'] and rn in regs)
        # LDM/STM with ^ and no pc: user-bank registers. LDM ^ with pc: exception return.
        user = f.get('user') and not (f['load'] and PC in regs)

        def R(r):
            return f'(*sasr_ureg(c, {r}))' if user and r >= 13 else f'c->r[{r}]'
        if f['load']:
            for i, r in enumerate(regs):
                if r == PC:
                    parts.append(f'u32 pc_ = rd32a(a_ + {4 * i}u);')
                else:
                    parts.append(f'{R(r)} = rd32a(a_ + {4 * i}u);')
            if wb:
                parts.append(f'c->r[{rn}] = {newb};')
            if PC in regs:
                parts.append(self.jump(ins, 'sasr_exception_return(c, pc_)' if f.get('user') else 'pc_'))
        else:
            for i, r in enumerate(regs):
                v = f'0x{(ins.addr + 12) & 0xFFFFFFFF:08X}u' if r == PC else R(r)
                if r == rn:
                    v = 'b_'
                parts.append(f'wr32(a_ + {4 * i}u, {v});')
            if wb:
                parts.append(f'c->r[{rn}] = {newb};')
        return '{ ' + ' '.join(parts) + ' }'

    def e_b(self, ins: Insn) -> str:
        f = ins.f
        tgt = f['target'] & 0xFFFFFFFF
        a, tthumb = tgt & ~1, bool(tgt & 1)
        if f['link'] and ins.addr in self.fc.local_calls:
            ret = f'0x{ins.next | (1 if ins.thumb else 0):08X}u'
            poll = f'RT_POLL(c, 0x{ins.addr:08X}u); ' if a <= ins.addr else ''
            return f'c->r[14] = {ret}; {poll}goto L_{a:08X}; /* bl inside own function */'
        if f['link']:
            ret = f'0x{ins.next | (1 if ins.thumb else 0):08X}u'
            fn = self.callee(tgt)
            call = f'{fn}(c);' if fn else f'sasr_call(c, 0x{tgt:08X}u);'
            if a in SETJMP_FUNCS:
                # Guest context save: a later context load resumes here with the save "returning" again.
                return (f'c->r[14] = c->ret = {ret}; {{ sasr_jmp_buf *jb_ = sasr_thread_jmpbuf(); '
                        f'if (SASR_SETJMP(*jb_) == 0) {{ {call} }} }}')
            return f'c->r[14] = c->ret = {ret}; {call}'
        if self.fc.lo <= a < self.fc.end and tthumb == self.fc.thumb and a in self.fc.labels:
            poll = f'RT_POLL(c, 0x{ins.addr:08X}u); ' if a <= ins.addr else ''
            return f'{poll}goto L_{a:08X};'
        fn = self.callee(tgt)
        if fn:
            return f'c->ret = entry_lr; {fn}(c); return;'
        return f'c->ret = entry_lr; sasr_call(c, 0x{tgt:08X}u); return;'

    def e_bx(self, ins: Insn) -> str:
        f = ins.f
        if f['link']:
            ret = f'0x{ins.next | (1 if ins.thumb else 0):08X}u'
            return f'{{ u32 t_ = {self.reg(ins, f["rm"])}; c->r[14] = c->ret = {ret}; sasr_call(c, t_); }}'
        return self.jump(ins, self.reg(ins, f['rm']))

    def e_misc(self, ins: Insn) -> str:
        k, f = ins.kind, ins.f
        if k == 'clz':
            return f'c->r[{f["rd"]}] = op_clz({self.reg(ins, f["rm"])});'
        if k == 'swi':
            num = f['imm'] if ins.thumb else (f['imm'] >> 16) & 0xFF
            return f'sasr_swi(c, 0x{num:02X}u, 0x{ins.addr:08X}u);'
        if k == 'mrs':
            return f'c->r[{f["rd"]}] = {"sasr_get_spsr(c)" if f["spsr"] else "sasr_get_cpsr(c)"};'
        if k == 'msr':
            m = f['mask']
            mask = ((0xFF if m & 1 else 0) | (0xFF00 if m & 2 else 0) | (0xFF0000 if m & 4 else 0)
                    | (0xFF000000 if m & 8 else 0))
            src = f'0x{f["src"][1]:08X}u' if f['src'][0] == 'imm' else self.reg(ins, f['src'][1])
            fn = 'sasr_set_spsr' if f['spsr'] else 'sasr_set_cpsr'
            return f'{fn}(c, {src}, 0x{mask:08X}u);'
        if k == 'swp':
            rd8_, wr = ('rd8', 'wr8') if f['byte'] else ('rd32', 'wr32')
            return (f'{{ u32 a_ = {self.reg(ins, f["rn"])}; u32 v_ = {rd8_}(a_); {wr}(a_, {self.reg(ins, f["rm"])}); '
                    f'c->r[{f["rd"]}] = v_; }}')
        if k == 'mcr':
            return (f'sasr_mcr(c, {f["cp"]}u, {f["opc1"]}u, {f["crn"]}u, {f["crm"]}u, {f["opc2"]}u, '
                    f'{self.reg(ins, f["rd"])}, 0x{ins.addr:08X}u);')
        if k == 'mrc':
            call = f'sasr_mrc(c, {f["cp"]}u, {f["opc1"]}u, {f["crn"]}u, {f["crm"]}u, {f["opc2"]}u, 0x{ins.addr:08X}u)'
            if f['rd'] == PC:
                return f'{{ u32 v_ = {call}; c->n = v_ >> 31; c->z = (v_ >> 30) & 1; c->c = (v_ >> 29) & 1; c->v = (v_ >> 28) & 1; }}'
            return f'c->r[{f["rd"]}] = {call};'
        if k == 'nop':
            return ';'
        return f'sasr_fault_undefined(c, 0x{ins.addr:08X}u, 0x{ins.raw:08X}u);'

    def insn(self, ins: Insn) -> str:
        k = ins.kind
        if k == 'dp':
            s = self.e_dp(ins)
        elif k == 'mul':
            s = self.e_mul(ins)
        elif k == 'mull':
            s = self.e_mull(ins)
        elif k == 'dspmul':
            s = self.e_dspmul(ins)
        elif k == 'qarith':
            s = self.e_qarith(ins)
        elif k == 'mem':
            s = self.e_mem(ins)
        elif k == 'memd':
            s = self.e_memd(ins)
        elif k == 'block':
            s = self.e_block(ins)
        elif k == 'b':
            s = self.e_b(ins)
        elif k == 'bx':
            s = self.e_bx(ins)
        else:
            s = self.e_misc(ins)
        if ins.cond != 'AL':
            s = f'if (CC_{ins.cond}) {{ {s} }}'
        return s

    # ------------------------------------------------------------ function
    def emit_body(self) -> list[str]:
        fc = self.fc
        addrs = sorted(fc.insns)
        lines = []
        for i, a in enumerate(addrs):
            ins = fc.insns[a]
            if a in fc.labels:
                lines.append(f'L_{a:08X}:')
            lines.append(f'    {self.insn(ins)} /* {a:08X} */')
            # Fall-through into something that is not the next decoded instruction.
            nxt = ins.next
            falls = not (ins.cond == 'AL' and (
                (ins.kind == 'b' and not ins.f['link']) or ins.kind in ('undef', 'bkpt')
                or _writes_pc(ins)))
            if falls and (i + 1 >= len(addrs) or addrs[i + 1] != nxt):
                if nxt in fc.insns:
                    lines.append(f'    goto L_{nxt:08X};')
                    fc.labels.add(nxt)
                elif nxt in fc.dead_ends or not (fc.lo <= nxt < fc.end):
                    fn = self.callee(nxt | (1 if fc.thumb else 0)) if nxt not in fc.dead_ends else None
                    if fn:
                        lines.append(f'    c->ret = entry_lr; {fn}(c); return; /* falls into next function */')
                    else:
                        lines.append(f'    sasr_fault_bad_target(c, 0x{a:08X}u, 0x{nxt:08X}u); /* no code follows */')
                else:
                    lines.append(f'    sasr_fault_bad_target(c, 0x{a:08X}u, 0x{nxt:08X}u);')
        return lines

    def emit(self, extra_entries: list[int], override: str | None) -> list[str]:
        fc = self.fc
        body = self.emit_body()
        out = []
        own = fname(fc.addr)
        impl = own if not extra_entries else f'B_{fc.addr:08X}'
        if override:
            impl_name = f'O_{fc.addr:08X}' if not extra_entries else impl
        else:
            impl_name = impl
        sig = f'static void {impl_name}(Cpu *c, u32 entry)' if extra_entries else (
            f'void {impl_name}(Cpu *c)')
        out.append(sig)
        out.append('{')
        out.append('    const u32 entry_lr = c->ret;')
        out.append('    (void)entry_lr;')
        out.append(f'    SASR_ENTER(0x{fc.addr | (1 if fc.thumb else 0):08X}u);')
        if extra_entries:
            cases = ' '.join(f'case 0x{e:08X}u: goto L_{e:08X};' for e in sorted(extra_entries))
            out.append(f'    switch (entry) {{ {cases} default: break; }}')
        if fc.insns and min(fc.insns) < fc.addr:
            out.append(f'    goto L_{fc.addr:08X};   /* code below the entry precedes it */')
        out.extend(body)
        out.append('}')
        if extra_entries:
            for e in [fc.addr] + sorted(extra_entries):
                if e == fc.addr and override:
                    out.append(f'void O_{e:08X}(Cpu *c) {{ {impl}(c, 0x{e:08X}u); }}')
                else:
                    out.append(f'void {fname(e)}(Cpu *c) {{ {impl}(c, 0x{e:08X}u); }}')
        if override:
            out.append(f'void {own}(Cpu *c) {{ {override}(c); }}')
        return out


def _writes_pc(ins: Insn) -> bool:
    from cfg import writes_pc
    return writes_pc(ins)
