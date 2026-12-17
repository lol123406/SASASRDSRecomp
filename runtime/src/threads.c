/* Guest thread switching on host coroutines.
 *
 * A guest OS switches threads by loading a saved register context and jumping to its pc. Here the
 * C call chain of every guest thread lives on its own host coroutine, and the pc slots of saved
 * contexts hold resume tokens instead of code addresses:
 *   TOKEN(k)      thread k suspended in a context save (resumes by returning "1" from the save,
 *                 via a setjmp placed by the recompiler at the save call site);
 *   TOKEN(k) + 8  thread k suspended in an IRQ that switched threads (resumes by returning from
 *                 the interrupt dispatch).
 * Resuming to any other address starts a new thread (fresh or recycled coroutine) at that entry.
 * The resumer always loads the complete CPU state first; the resumed coroutine just continues. */
#include <stdint.h>
#include "sasr/coro.h"
#include "sasr/runtime.h"
#include "sasr/threads.h"

#define MAX_THREADS 64
#define STACK_SIZE (2u << 20)

typedef struct {
    SasrCoro *co;
    sasr_jmp_buf save_jb;       /* set at the guest's context-save call site */
    sasr_jmp_buf start_jb;      /* set at coroutine entry: restart point for recycling */
    int used;
    int saved;                  /* has a live save point */
    int irq_suspended;          /* suspended inside an interrupt that switched threads */
    int resume_kind;
    u32 start_pc, start_lr;
} GThread;

enum { RK_START = 1, RK_SAVE, RK_IRQ };

extern Cpu *g_cpu;
static GThread s_th[MAX_THREADS];
static int s_cur;

void sasr_threads_init(void)
{
    sasr_coro_init_main();
    for (int i = 0; i < MAX_THREADS; i++) s_th[i].used = 0;
    s_th[0].used = 1;
    s_th[0].co = sasr_coro_main();
    s_cur = 0;
}

u32 sasr_thread_save_token(void) { return SASR_THREAD_TOKEN_BASE + (u32)s_cur * 16u; }
u32 sasr_thread_irq_token(void) { return SASR_THREAD_TOKEN_BASE + (u32)s_cur * 16u + 8u; }
sasr_jmp_buf *sasr_thread_jmpbuf(void) { return &s_th[s_cur].save_jb; }
void sasr_thread_mark_saved(void) { s_th[s_cur].saved = 1; }
int sasr_thread_current(void) { return s_cur; }

static void thread_entry(void *arg)
{
    int k = (int)(intptr_t)arg;
    SASR_SETJMP(s_th[k].start_jb);          /* recycled coroutines restart here */
    GThread *t = &s_th[k];
    Cpu *c = g_cpu;
    u32 exit_lr = t->start_lr;
    SLOG_D("thread %d: start at %08X (lr %08X)", k, t->start_pc, exit_lr);
    c->ret = exit_lr;
    sasr_call(c, t->start_pc);
    /* The thread function returned to its lr (the OS's thread-exit routine): continue there. */
    c->ret = 0xFFFFFFFFu;
    sasr_call(c, exit_lr);
    sasr_panic("guest thread %d returned past its exit routine", k);
}

static int pick_thread_for_start(u32 pc, u32 lr)
{
    for (int i = 0; i < MAX_THREADS; i++) {
        GThread *t = &s_th[i];
        if (i == s_cur) continue;
        if (!t->used || t->used == 2) {     /* never used, or dead (switched away with no way back) */
            t->start_pc = pc;
            t->start_lr = lr;
            if (!t->co) {
                t->co = sasr_coro_create(thread_entry, (void *)(intptr_t)i, STACK_SIZE);
                t->resume_kind = 0;         /* fresh: runs thread_entry from the top */
            } else {
                t->resume_kind = RK_START;  /* recycled: longjmp to its start point */
            }
            t->used = 1;
            return i;
        }
    }
    sasr_panic("out of guest thread coroutines (%d)", MAX_THREADS);
}

void sasr_thread_resume(Cpu *c, u32 target, int irq_suspend)
{
    GThread *me = &s_th[s_cur];
    u32 t = target & ~1u;
    int k;
    if ((t & 0xFFFF0000u) == SASR_THREAD_TOKEN_BASE) {
        k = (int)((t - SASR_THREAD_TOKEN_BASE) >> 4);
        int irq = (t & 8u) != 0;
        if (k >= MAX_THREADS || !s_th[k].used || (irq ? !s_th[k].irq_suspended : !s_th[k].saved))
            sasr_panic("resume token %08X does not match a suspended thread", target);
        if (k == s_cur) {
            /* Switching to ourselves. */
            me->saved = 0; me->irq_suspended = 0;
            if (irq_suspend) return;            /* IRQ returning into the interrupted thread */
            if (irq) sasr_panic("thread %d: context load into its own IRQ suspension", k);
            SASR_LONGJMP(me->save_jb);
        }
        s_th[k].resume_kind = irq ? RK_IRQ : RK_SAVE;
    } else {
        k = pick_thread_for_start(target, c->r[14]);
    }
    if (irq_suspend) me->irq_suspended = 1;
    if (!me->saved && !me->irq_suspended) me->used = 2;     /* dead: may be recycled */
    s_cur = k;
    sasr_coro_switch(s_th[k].co);

    /* Resumed (s_cur was set to us by the switcher, CPU state already loaded). */
    me = &s_th[s_cur];
    int kind = me->resume_kind;
    me->saved = 0;
    me->irq_suspended = 0;
    me->used = 1;
    switch (kind) {
    case RK_SAVE: SASR_LONGJMP(me->save_jb);
    case RK_START: SASR_LONGJMP(me->start_jb);
    case RK_IRQ: return;
    default: sasr_panic("thread %d resumed with bad kind %d", s_cur, kind);
    }
}
