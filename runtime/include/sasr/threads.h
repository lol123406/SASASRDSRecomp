/* Guest thread switching on host coroutines (see runtime/src/threads.c). */
#ifndef SASR_THREADS_H
#define SASR_THREADS_H

#include "sasr/cpu.h"

#define SASR_THREAD_TOKEN_BASE 0xFFFE0000u

void sasr_threads_init(void);
u32 sasr_thread_save_token(void);   /* goes in a saved context's resume pc */
u32 sasr_thread_irq_token(void);    /* goes in the BIOS IRQ frame's lr (minus the +4) */
void sasr_thread_mark_saved(void);  /* the current thread now has a live save point */
int sasr_thread_current(void);
/* Continue at `target` (bit 0 = Thumb) with the CPU state already loaded: a token resumes that
 * thread's coroutine, anything else starts a thread there. irq_suspend: the current thread is
 * being preempted inside an interrupt (it resumes by returning from this call). */
void sasr_thread_resume(Cpu *c, u32 target, int irq_suspend);

#endif
