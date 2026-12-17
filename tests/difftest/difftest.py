"""Instruction-level differential test: recompiled C (recomp/emit.py) vs Unicorn ARM926.

Every unique non-control-flow instruction the CFG reaches is emitted as its own tiny C function
(exactly the statement the real recompiler produces), compiled into a DLL and run from the same
random register/flag state as Unicorn running the original instruction at its original address.
Registers, NZCVQ and a scratch memory window are compared.

Usage: .venv\\Scripts\\python.exe -I tests/difftest/difftest.py [--rounds 3] [--limit N] [--no-build]
"""
from __future__ import annotations

import argparse
import ctypes
import random
import subprocess
import sys
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'recomp'))
sys.path.insert(0, str(ROOT / 'scripts' / 'analysis'))

import emit  # noqa: E402
import recomp as R  # noqa: E402
from armv5 import PC  # noqa: E402
from cfg import analyze  # noqa: E402
from dsdproj import Project  # noqa: E402
from unicorn import UC_ARCH_ARM, UC_MODE_ARM, Uc, UcError  # noqa: E402
from unicorn import arm_const as A  # noqa: E402

BUILD = ROOT / 'build' / 'difftest'
ZIG = ROOT / 'toolchains' / 'zig-x86_64-windows-0.17.1' / 'zig.exe'
SCR_LO, SCR_SIZE = 0x02300000, 0x4000
CENTER = SCR_LO + 0x2000
UREGS = [getattr(A, f'UC_ARM_REG_R{i}') for i in range(13)] + [A.UC_ARM_REG_SP, A.UC_ARM_REG_LR]


class Cpu(ctypes.Structure):
    _fields_ = [('r', ctypes.c_uint32 * 16), ('n', ctypes.c_uint32), ('z', ctypes.c_uint32),
                ('c', ctypes.c_uint32), ('v', ctypes.c_uint32), ('q', ctypes.c_uint32),
                ('cpsr_ctl', ctypes.c_uint32), ('spsr', ctypes.c_uint32),
                ('bank_r13', ctypes.c_uint32 * 6), ('bank_r14', ctypes.c_uint32 * 6),
                ('bank_spsr', ctypes.c_uint32 * 6), ('ret', ctypes.c_uint32)]


def testable(ins) -> bool:
    k, f = ins.kind, ins.f
    if k in ('dp', 'mul', 'mull', 'dspmul', 'clz', 'qarith'):
        dst = f.get('rd', f.get('rdlo'))
        return dst != PC and f.get('rdhi') != PC
    if k in ('mem', 'memd'):
        if f['rd'] == PC or (k == 'memd' and f['rd'] + 1 == PC):
            return False
        if f['rn'] == PC:                 # literal loads: only pre-indexed immediate (what code uses)
            return f['off'][0] == 'imm'
        return True
    if k == 'block':
        return PC not in f['regs'] and not f.get('user') and f['rn'] != PC and f['regs']
    if k == 'swp':
        return PC not in (f['rd'], f['rn'], f['rm'])
    return False


def mem_regs(ins):
    """(base registers, offset register) that must point into the scratch window."""
    f = ins.f
    if ins.kind in ('mem', 'memd'):
        off = f['off']
        return ([f['rn']] if f['rn'] != PC else []), (off[1] if off[0] == 'reg' else None)
    if ins.kind == 'block':
        return [f['rn']], None
    if ins.kind == 'swp':
        return [f['rn']], None
    return [], None


def collect(p: Project, limit: int):
    seen, tests = set(), []
    for a in sorted(p.funcs):
        fn = p.funcs[a]
        if fn.size == 0:
            continue
        fc = analyze(p.read, a, fn.size, fn.thumb, [a])
        for ins in fc.insns.values():
            if not testable(ins):
                continue
            pcrel = ins.f.get('rn') == PC or ins.f.get('rm') == PC or (
                ins.kind == 'dp' and ins.f['op2'][0] == 'reg' and ins.f['op2'][1] == PC)
            key = (ins.thumb, ins.raw, ins.addr if pcrel else 0)
            if key in seen:
                continue
            seen.add(key)
            tests.append(ins)
    random.Random(1).shuffle(tests)
    return tests[:limit] if limit else tests


HARNESS = r'''
#include <setjmp.h>
#include <string.h>
#include "sasr/cpu.h"
u8 g_main_ram[SASR_MAIN_RAM_SIZE];
u8 g_itcm[SASR_ITCM_SIZE];
u8 g_dtcm[SASR_DTCM_SIZE];
s32 g_sasr_poll;
static jmp_buf jb;
static int fault;
static void bad(int code) { fault = code; longjmp(jb, 1); }
u32 sasr_mem_slow_r32(u32 a) { (void)a; bad(1); return 0; }
u32 sasr_mem_slow_r16(u32 a) { (void)a; bad(1); return 0; }
u32 sasr_mem_slow_r8(u32 a) { (void)a; bad(1); return 0; }
void sasr_mem_slow_w32(u32 a, u32 v) { (void)a; (void)v; bad(2); }
void sasr_mem_slow_w16(u32 a, u32 v) { (void)a; (void)v; bad(2); }
void sasr_mem_slow_w8(u32 a, u32 v) { (void)a; (void)v; bad(2); }
void sasr_call(Cpu *c, u32 t) { (void)c; (void)t; bad(3); }
void sasr_fault_bad_target(Cpu *c, u32 f, u32 t) { (void)c; (void)f; (void)t; bad(4); for (;;) {} }
void sasr_fault_undefined(Cpu *c, u32 a, u32 o) { (void)c; (void)a; (void)o; bad(5); for (;;) {} }
void sasr_fault_unimplemented(Cpu *c, u32 a) { (void)c; (void)a; bad(6); for (;;) {} }
void sasr_swi(Cpu *c, u32 n, u32 a) { (void)c; (void)n; (void)a; bad(7); }
void sasr_mcr(Cpu *c, u32 a, u32 b, u32 d, u32 e, u32 f, u32 v, u32 at) { (void)c; (void)a; (void)b; (void)d; (void)e; (void)f; (void)v; (void)at; bad(8); }
u32 sasr_mrc(Cpu *c, u32 a, u32 b, u32 d, u32 e, u32 f, u32 at) { (void)c; (void)a; (void)b; (void)d; (void)e; (void)f; (void)at; bad(8); return 0; }
u32 sasr_get_cpsr(Cpu *c) { (void)c; bad(9); return 0; }
void sasr_set_cpsr(Cpu *c, u32 v, u32 m) { (void)c; (void)v; (void)m; bad(9); }
u32 sasr_get_spsr(Cpu *c) { (void)c; bad(9); return 0; }
void sasr_set_spsr(Cpu *c, u32 v, u32 m) { (void)c; (void)v; (void)m; bad(9); }
void sasr_poll(Cpu *c, u32 pc) { (void)c; (void)pc; }
typedef void (*TF)(Cpu *);
'''

TAIL = r'''
__declspec(dllexport) int dt_run(int i, Cpu *c) { fault = 0; if (!setjmp(jb)) tests[i](c); return fault; }
__declspec(dllexport) u8 *dt_ram(void) { return g_main_ram; }
__declspec(dllexport) u8 *dt_itcm(void) { return g_itcm; }
__declspec(dllexport) int dt_count(void) { return (int)(sizeof tests / sizeof tests[0]); }
'''


def build(p: Project, tests):
    BUILD.mkdir(parents=True, exist_ok=True)
    emit.READ_ONLY[:] = R.READ_ONLY

    class FakeFc:
        jump_tables = {}
        addr = end = 0
        thumb = False
        labels = set()
    em = emit.FuncEmitter(FakeFc(), p.read, {}, {}, set())
    body = [HARNESS]
    for i, ins in enumerate(tests):
        body.append(f'static void T_{i}(Cpu *c) {{ {em.insn(ins)} }} /* {ins.addr:08X} */')
    body.append('static const TF tests[] = {' + ','.join(f'T_{i}' for i in range(len(tests))) + '};')
    body.append(TAIL)
    src = BUILD / 'dt.c'
    src.write_text('\n'.join(body) + '\n')
    dll = BUILD / 'dt.dll'
    cmd = [str(ZIG), 'cc', '-shared', '-O1', '-std=c11', '-w', f'-I{ROOT / "runtime" / "include"}',
           str(src), '-o', str(dll)]
    subprocess.run(cmd, check=True)
    return dll


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--rounds', type=int, default=3)
    ap.add_argument('--limit', type=int, default=0)
    ap.add_argument('--no-build', action='store_true')
    ap.add_argument('--show', type=int, default=25)
    args = ap.parse_args()

    p = Project()
    tests = collect(p, args.limit)
    print(f'{len(tests)} unique testable instructions')
    dll_path = BUILD / 'dt.dll' if args.no_build else build(p, tests)
    dll = ctypes.CDLL(str(dll_path))
    dll.dt_ram.restype = ctypes.POINTER(ctypes.c_uint8)
    dll.dt_itcm.restype = ctypes.POINTER(ctypes.c_uint8)
    assert dll.dt_count() == len(tests)

    image = p.read(0x02000000, 0x113A00)
    itcm = p.read(0x01FF8000, 0x7F20)
    ram = dll.dt_ram()
    ctypes.memmove(ram, image, len(image))
    ctypes.memmove(dll.dt_itcm(), itcm, len(itcm))

    uc = Uc(UC_ARCH_ARM, UC_MODE_ARM, A.UC_CPU_ARM_926)
    uc.mem_map(0x01FF8000, 0x8000)
    uc.mem_map(0x02000000, 0x400000)
    uc.mem_write(0x02000000, bytes(image))
    uc.mem_write(0x01FF8000, bytes(itcm))

    rng = random.Random(1234)
    fails, faults, kinds = [], Counter(), Counter()
    for i, ins in enumerate(tests):
        for _ in range(args.rounds):
            regs = [rng.getrandbits(32) for _ in range(15)]
            if rng.random() < 0.3:      # small values hit more edge cases (zero, shifts >= 32, ...)
                regs = [rng.choice((0, 1, 31, 32, 33, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, rng.getrandbits(8)))
                        for _ in range(15)]
            bases, offr = mem_regs(ins)
            if offr is not None:
                regs[offr] = rng.randrange(0, 0x100) * 4
            for b in bases:
                regs[b] = CENTER + rng.randrange(-0x100, 0x100) * 4
            # Keep accesses aligned: unaligned behaviour differs between the ARM946E-S (LDR rotates,
            # LDRH/STR/STRH force-align; what cpu.h implements) and QEMU/Unicorn (v6-style unaligned).
            f = ins.f
            if ins.kind in ('mem', 'memd') and f['rn'] != PC and f['off'][0] == 'imm' and f['pre']:
                off = f['off'][1] if f['add'] else -f['off'][1]
                regs[f['rn']] -= off % (4 if ins.kind == 'memd' else f['size'])
            flags = rng.getrandbits(5)  # n z c v q
            window = rng.randbytes(SCR_SIZE)

            c = Cpu()
            for k in range(15):
                c.r[k] = regs[k]
            c.r[15] = ins.addr
            c.n, c.z, c.c, c.v, c.q = (flags >> 4) & 1, (flags >> 3) & 1, (flags >> 2) & 1, (flags >> 1) & 1, flags & 1
            c.cpsr_ctl = 0x1F | (0x20 if ins.thumb else 0)
            ctypes.memmove(ctypes.addressof(ram.contents) + (SCR_LO - 0x02000000), window, SCR_SIZE)
            fcode = dll.dt_run(i, ctypes.byref(c))
            if fcode:
                faults[(ins.kind, fcode)] += 1
                break
            nat_regs = [c.r[k] for k in range(15)]
            nat_flags = (c.n, c.z, c.c, c.v, c.q)
            nat_win = ctypes.string_at(ctypes.addressof(ram.contents) + (SCR_LO - 0x02000000), SCR_SIZE)

            # CPSR first: a mode change swaps the banked r13/r14.
            cpsr = 0x1F | ((flags >> 4) & 1) << 31 | ((flags >> 3) & 1) << 30 | ((flags >> 2) & 1) << 29 \
                | ((flags >> 1) & 1) << 28 | (flags & 1) << 27
            uc.reg_write(A.UC_ARM_REG_CPSR, cpsr)
            for k, ur in enumerate(UREGS):
                uc.reg_write(ur, regs[k])
            uc.mem_write(SCR_LO, window)
            try:
                uc.emu_start(ins.addr | (1 if ins.thumb else 0), 0xFFFFFFFF, count=1)
            except UcError as e:
                faults[(ins.kind, 'uc:' + str(e))] += 1
                break
            uc_regs = [uc.reg_read(ur) for ur in UREGS]
            ucp = uc.reg_read(A.UC_ARM_REG_CPSR)
            uc_flags = ((ucp >> 31) & 1, (ucp >> 30) & 1, (ucp >> 29) & 1, (ucp >> 28) & 1, (ucp >> 27) & 1)
            uc_win = bytes(uc.mem_read(SCR_LO, SCR_SIZE))
            if nat_regs != uc_regs or nat_flags != uc_flags or nat_win != uc_win:
                diff = [f'r{k}: c={nat_regs[k]:08X} uc={uc_regs[k]:08X}' for k in range(15) if nat_regs[k] != uc_regs[k]]
                if nat_flags != uc_flags:
                    diff.append(f'nzcvq c={nat_flags} uc={uc_flags}')
                if nat_win != uc_win:
                    off = next(j for j in range(SCR_SIZE) if nat_win[j] != uc_win[j])
                    diff.append(f'mem @{SCR_LO + off:08X}')
                fails.append((ins, regs, flags, diff))
                kinds[(ins.kind, ins.f.get('op', ''))] += 1
                break
    print(f'failures: {len(fails)} / {len(tests)}; faults: {sum(faults.values())}')
    for k, n in kinds.most_common():
        print(f'  fail {k}: {n}')
    for k, n in faults.most_common(10):
        print(f'  fault {k}: {n}')
    for ins, regs, flags, diff in fails[:args.show]:
        mode = 'thumb' if ins.thumb else 'arm'
        print(f'{ins.addr:08X} {mode} {ins.raw:08X} {ins.kind} {ins.cond} {ins.f} :: {"; ".join(diff)}')
    out = BUILD / 'failures.txt'
    out.write_text('\n'.join(f'{i.addr:08X} {"T" if i.thumb else "A"} {i.raw:08X} {i.kind} {i.cond} {i.f} :: {"; ".join(d)}'
                             for i, _, _, d in fails) + '\n')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
