/* CPU-side runtime contract: mode banking, CP15, indirect calls, faults, poll points, IRQ entry. */
#include <stdlib.h>
#include "sasr/cpu.h"
#include "sasr/functable.h"
#include "sasr/runtime.h"
#include "sasr/threads.h"

u8 g_main_ram[SASR_MAIN_RAM_SIZE];
u8 g_itcm[SASR_ITCM_SIZE];
u8 g_dtcm[SASR_DTCM_SIZE];
s32 g_sasr_poll = SASR_POLL_PERIOD;
u32 g_sasr_poll_cycles = 256, g_sasr_io_cycles = 8;
SasrCp15 g_cp15;
Cpu *g_cpu;

/* Return address the HLE BIOS IRQ vector gives the SDK handler (the real BIOS's is in 0xFFFF0xxx). */
#define BIOS_IRQ_RETURN 0xFFFF0290u

/* ------------------------------------------------------------------ PSR / banking */
static int mode_bank(u32 mode)
{
    switch (mode & 0x1F) {
    case MODE_FIQ: return 1;
    case MODE_IRQ: return 2;
    case MODE_SVC: return 3;
    case MODE_ABT: return 4;
    case MODE_UND: return 5;
    default: return 0;      /* USR, SYS */
    }
}

u32 sasr_get_cpsr(Cpu *c)
{
    return (c->n << 31) | (c->z << 30) | (c->c << 29) | (c->v << 28) | (c->q << 27) | c->cpsr_ctl;
}

static void switch_mode(Cpu *c, u32 new_ctl)
{
    int ob = mode_bank(c->cpsr_ctl), nb = mode_bank(new_ctl);
    if (ob != nb) {
        c->bank_r13[ob] = c->r[13];
        c->bank_r14[ob] = c->r[14];
        c->bank_spsr[ob] = c->spsr;
        c->r[13] = c->bank_r13[nb];
        c->r[14] = c->bank_r14[nb];
        c->spsr = c->bank_spsr[nb];
    }
    c->cpsr_ctl = new_ctl;
}

void sasr_set_cpsr(Cpu *c, u32 val, u32 mask)
{
    if (mask & 0xFF000000u) {
        c->n = (val >> 31) & 1; c->z = (val >> 30) & 1; c->c = (val >> 29) & 1;
        c->v = (val >> 28) & 1; c->q = (val >> 27) & 1;
    }
    if (mask & 0xFFu) {
        /* The T bit is not writable by MSR; keep the current one. */
        u32 ctl = (val & 0xDFu) | (c->cpsr_ctl & 0x20u);
        u32 was_masked = c->cpsr_ctl & 0x80u;
        if ((ctl & 0x1Fu) == 0) ctl |= MODE_SYS;
        switch_mode(c, ctl);
        if (was_masked && !(ctl & 0x80u)) sasr_irq_update();
    }
}

u32 sasr_get_spsr(Cpu *c) { return c->spsr; }

void sasr_set_spsr(Cpu *c, u32 val, u32 mask)
{
    u32 m = 0;
    if (mask & 0xFF000000u) m |= 0xFF000000u;
    if (mask & 0xFFu) m |= 0xFFu;
    c->spsr = (c->spsr & ~m) | (val & m);
}

/* ------------------------------------------------------------------ CP15 */
void sasr_mcr(Cpu *c, u32 cp, u32 opc1, u32 crn, u32 crm, u32 opc2, u32 val, u32 at)
{
    if (cp != 15 || opc1 != 0) {
        sasr_log_once(at, "MCR p%u op1=%u c%u c%u %u at %08X ignored", cp, opc1, crn, crm, opc2, at);
        return;
    }
    switch (crn) {
    case 1: g_cp15.control = val; return;
    case 7:
        /* Cache maintenance is meaningless here. Wait-for-interrupt = halt. */
        if ((crm == 0 && opc2 == 4) || (crm == 8 && opc2 == 2)) { sasr_idle(c); return; }
        return;
    case 9:
        if (crm == 1 && opc2 == 0) {
            g_cp15.dtcm_region = val;
            if ((val & 0xFFFFF000u) != SASR_DTCM_BASE)
                sasr_panic("DTCM moved to %08X (fast path assumes %08X)", val & 0xFFFFF000u, SASR_DTCM_BASE);
            return;
        }
        if (crm == 1 && opc2 == 1) { g_cp15.itcm_region = val; return; }
        break;
    default: break;
    }
    g_cp15.regs[crn & 15][crm & 15][opc2 & 7] = val;
}

u32 sasr_mrc(Cpu *c, u32 cp, u32 opc1, u32 crn, u32 crm, u32 opc2, u32 at)
{
    (void)c;
    if (cp != 15 || opc1 != 0) {
        sasr_log_once(at, "MRC p%u at %08X -> 0", cp, at);
        return 0;
    }
    switch (crn) {
    case 0: return opc2 == 1 ? 0x0F0D2112u : 0x41059461u;  /* cache type / main ID (ARM946E-S) */
    case 1: return g_cp15.control;
    case 9:
        if (crm == 1 && opc2 == 0) return g_cp15.dtcm_region;
        if (crm == 1 && opc2 == 1) return g_cp15.itcm_region;
        break;
    default: break;
    }
    return g_cp15.regs[crn & 15][crm & 15][opc2 & 7];
}

/* ------------------------------------------------------------------ calls and faults */
SasrFn sasr_lookup(u32 target)
{
    unsigned lo = 0, hi = g_sasr_functable_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) >> 1;
        u32 a = g_sasr_functable[mid].addr;
        if (a == target) return g_sasr_functable[mid].fn;
        if (a < target) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

#ifdef SASR_TRACE
u32 g_sasr_trace[256];
u32 g_sasr_trace_pos;
#endif

#ifdef SASR_WATCH
void sasr_trace_dump(int n);
void sasr_watch_hit(u32 addr, u32 val, int size)
{
    SLOG_W("watch: write%d %08X = %08X", size * 8, addr, val);
    sasr_trace_dump(12);
}
#endif

void sasr_trace_dump(int n)
{
#ifdef SASR_TRACE
    SLOG_E("last %d function entries (oldest first):", n);
    for (int i = n; i > 0; i--) SLOG_E("  %08X", g_sasr_trace[(g_sasr_trace_pos - (u32)i) & 255u]);
#else
    (void)n;
#endif
}

static void dump(Cpu *c)
{
    sasr_trace_dump(24);
    for (int i = 0; i < 16; i += 4)
        SLOG_E("  r%-2d %08X  r%-2d %08X  r%-2d %08X  r%-2d %08X", i, c->r[i], i + 1, c->r[i + 1],
               i + 2, c->r[i + 2], i + 3, c->r[i + 3]);
    SLOG_E("  cpsr %08X spsr %08X", sasr_get_cpsr(c), c->spsr);
}

void sasr_call(Cpu *c, u32 target)
{
    SasrFn fn = sasr_lookup(target);
    if (SASR_LIKELY(fn != NULL)) { fn(c); return; }
    if ((target & ~1u) == 0xFFFF0000u) sasr_panic("game jumped to the BIOS reset vector");
    if (sasr_lookup(target ^ 1u)) {
        SLOG_E("call to %08X: function exists in the other instruction set", target);
        dump(c);
        sasr_panic("bad interworking target %08X", target);
    }
    SLOG_E("indirect call/jump to %08X: no recompiled function there", target);
    dump(c);
    sasr_panic("unknown target %08X", target);
}

void sasr_fault_bad_target(Cpu *c, u32 from, u32 target)
{
    SLOG_E("bad control flow at %08X -> %08X", from, target);
    dump(c);
    sasr_panic("bad target");
}

void sasr_fault_undefined(Cpu *c, u32 at, u32 opcode)
{
    SLOG_E("undefined instruction %08X at %08X", opcode, at);
    dump(c);
    sasr_panic("undefined instruction");
}

void sasr_fault_unimplemented(Cpu *c, u32 func)
{
    SLOG_E("called function %08X, which has no recompiled body (needs an override)", func);
    dump(c);
    sasr_panic("unimplemented function");
}

/* ------------------------------------------------------------------ IRQ entry (HLE BIOS vector) */
static int irq_deliverable(Cpu *c)
{
    return !(c->cpsr_ctl & 0x80u) && (IO32(0x208) & 1u) && (IO32(0x210) & IO32(0x214));
}

void sasr_irq_update(void)
{
    if (g_cpu && irq_deliverable(g_cpu)) g_sasr_poll = 0;
}

void sasr_irq_dispatch(Cpu *c)
{
    if (!irq_deliverable(c)) return;
    u32 old_cpsr = sasr_get_cpsr(c);
    switch_mode(c, (c->cpsr_ctl & ~0x3Fu) | 0x80u | MODE_IRQ);
    c->spsr = old_cpsr;
    /* BIOS: stmfd sp!, {r0-r3, r12, lr}; the SDK's thread switch reads/rewrites this frame. */
    u32 sp = c->r[13] - 24u;
    /* Frame lr = "interrupted pc + 4": a per-thread resume token (see threads.c). */
    const u32 token = sasr_thread_irq_token() + 4u;
    u32 saved[6] = { c->r[0], c->r[1], c->r[2], c->r[3], c->r[12], token };
    for (int i = 0; i < 6; i++) wr32(sp + 4u * (u32)i, saved[i]);
    c->r[13] = sp;
    u32 handler = rd32(SASR_DTCM_BASE + 0x3FFCu);
    c->r[14] = c->ret = BIOS_IRQ_RETURN;
    sasr_call(c, handler);
    /* BIOS: ldmfd sp!, {r0-r3, r12, lr}; subs pc, lr, #4 */
    sp = c->r[13];
    c->r[0] = rd32(sp); c->r[1] = rd32(sp + 4u); c->r[2] = rd32(sp + 8u); c->r[3] = rd32(sp + 12u);
    c->r[12] = rd32(sp + 16u);
    u32 lr = rd32(sp + 20u);
    c->r[13] = sp + 24u;
    u32 target = sasr_exception_return(c, lr - 4u);
    if (lr != token) {
        /* The handler switched threads (rewrote the frame/registers/SPSR): continue as the new
         * thread; we come back here when this one is resumed, with its state already loaded. */
        sasr_thread_resume(c, target, 1);
    }
}

/* Poll-site histogram: open-addressed table of guest branch addresses -> hits. */
#define PROF_N 4096
static u32 s_prof_pc[PROF_N], s_prof_hits[PROF_N];

static void prof_hit(u32 pc)
{
    u32 h = (pc * 2654435761u) >> 20;
    for (u32 i = 0; i < PROF_N; i++) {
        u32 s = (h + i) & (PROF_N - 1);
        if (s_prof_pc[s] == pc) { s_prof_hits[s]++; return; }
        if (!s_prof_pc[s]) { s_prof_pc[s] = pc; s_prof_hits[s] = 1; return; }
    }
}

void sasr_prof_report(int top, int reset)
{
    u64 total = 0;
    for (u32 i = 0; i < PROF_N; i++) total += s_prof_hits[i];
    for (int k = 0; k < top; k++) {
        u32 best = 0, bi = 0;
        for (u32 i = 0; i < PROF_N; i++) if (s_prof_hits[i] > best) { best = s_prof_hits[i]; bi = i; }
        if (!best) break;
        SLOG_I("  poll %08X  %5.1f%%", s_prof_pc[bi], 100.0 * best / (double)(total ? total : 1));
        s_prof_hits[bi] = 0;  /* (report is destructive for the listed entries) */
    }
    if (reset) { for (u32 i = 0; i < PROF_N; i++) { s_prof_hits[i] = 0; s_prof_pc[i] = 0; } }
}

void sasr_poll(Cpu *c, u32 pc)
{
    prof_hit(pc);
    g_sasr_poll = SASR_POLL_PERIOD;
    sasr_advance(SASR_POLL_CYCLES);
    if (irq_deliverable(c)) sasr_irq_dispatch(c);
}
