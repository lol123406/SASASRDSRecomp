/* NitroSDK OS high-level replacements (this game's build: SDK 5.3, addresses in overrides.txt).
 *
 * OSContext layout (this SDK): +0x00 cpsr, +0x04 r0..r14 (15 words), +0x40 pc+4, +0x44 sp_svc,
 * +0x48 CPContext (divider/sqrt unit state). */
#include "sasr/runtime.h"
#include "sasr/threads.h"

/* Recompiled SDK functions used here. */
void F_020CA5A8(Cpu *c);   /* CP_SaveContext(CPContext*) */
void F_020CA5E8(Cpu *c);   /* CP_RestoreContext(CPContext*) */

void hle_os_save_context(Cpu *c)
{
    u32 ctx = c->r[0], lr = c->r[14];
    c->r[0] = ctx + 0x48u;
    c->r[14] = c->ret = 0x020D7030u;
    F_020CA5A8(c);
    c->r[0] = ctx;
    c->r[14] = lr;
    u32 cpsr = sasr_get_cpsr(c);
    u32 sp_svc = ((c->cpsr_ctl & 0x1Fu) == MODE_SVC) ? c->r[13] : c->bank_r13[3];
    wr32(ctx + 0x00u, cpsr);
    wr32(ctx + 0x04u, 1u);                  /* r0: the save "returns" 1 when resumed */
    wr32(ctx + 0x08u, ctx + 4u);            /* r1, r2 as the original leaves them */
    wr32(ctx + 0x0Cu, cpsr);
    for (u32 r = 3; r <= 14; r++) wr32(ctx + 4u + 4u * r, c->r[r]);
    wr32(ctx + 0x40u, sasr_thread_save_token() + 4u);
    wr32(ctx + 0x44u, sp_svc);
    sasr_thread_mark_saved();
    c->r[0] = 0;
    c->r[1] = ctx + 4u;
    c->r[2] = cpsr;
}

void hle_os_load_context(Cpu *c)
{
    u32 ctx = c->r[0];
    c->r[0] = ctx + 0x48u;
    c->r[14] = c->ret = 0x020D707Cu;
    F_020CA5E8(c);
    u32 cpsr = rd32(ctx), pc = rd32(ctx + 0x40u), sp_svc = rd32(ctx + 0x44u);
    /* msr cpsr_c, SVC|I|F; spsr = ctx cpsr; sp_svc; ldm {r0-r14}^; subs pc, lr, #4 */
    sasr_set_cpsr(c, (sasr_get_cpsr(c) & ~0xFFu) | 0xD3u, 0xFFu);
    c->spsr = cpsr;
    c->r[13] = sp_svc;
    for (int r = 0; r <= 14; r++) *sasr_ureg(c, r) = rd32(ctx + 4u + 4u * (u32)r);
    u32 target = sasr_exception_return(c, pc - 4u);
    SLOG_D("OS_LoadContext %08X -> %08X (cpsr %08X)", ctx, target, cpsr);
    sasr_thread_resume(c, target, 0);
    sasr_panic("OS_LoadContext returned");
}
