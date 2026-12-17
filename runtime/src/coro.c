/* Coroutine backends. */
#include <stdlib.h>
#include "sasr/coro.h"
#include "sasr/runtime.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

struct SasrCoro { void *fiber; void (*fn)(void *); void *arg; };
static SasrCoro s_main;

static void WINAPI fiber_entry(void *p)
{
    SasrCoro *co = p;
    co->fn(co->arg);
    sasr_panic("coroutine entry returned");
}

void sasr_coro_init_main(void)
{
    s_main.fiber = ConvertThreadToFiber(NULL);
    if (!s_main.fiber) s_main.fiber = GetCurrentFiber();
}

SasrCoro *sasr_coro_create(void (*fn)(void *), void *arg, size_t stack_size)
{
    SasrCoro *co = calloc(1, sizeof *co);
    co->fn = fn;
    co->arg = arg;
    /* Reserve `stack_size`, commit on demand. */
    co->fiber = CreateFiberEx(64 * 1024, stack_size, 0, fiber_entry, co);
    if (!co->fiber) sasr_panic("CreateFiberEx failed (%lu)", (unsigned long)GetLastError());
    return co;
}

void sasr_coro_switch(SasrCoro *to) { SwitchToFiber(to->fiber); }

#elif defined(__ANDROID__)
#error "Android coroutine backend not written yet (planned: small armv7/aarch64 register-swap routine)"

#else
#include <ucontext.h>

struct SasrCoro { ucontext_t ctx; void (*fn)(void *); void *arg; };
static SasrCoro s_main;
static SasrCoro *s_cur = &s_main;

static void uc_entry(unsigned lo, unsigned hi)
{
    SasrCoro *co = (SasrCoro *)(((unsigned long)hi << 32) | lo);
    co->fn(co->arg);
    sasr_panic("coroutine entry returned");
}

void sasr_coro_init_main(void) { s_cur = &s_main; }

SasrCoro *sasr_coro_create(void (*fn)(void *), void *arg, size_t stack_size)
{
    SasrCoro *co = calloc(1, sizeof *co);
    co->fn = fn;
    co->arg = arg;
    getcontext(&co->ctx);
    co->ctx.uc_stack.ss_sp = malloc(stack_size);
    co->ctx.uc_stack.ss_size = stack_size;
    co->ctx.uc_link = NULL;
    unsigned long p = (unsigned long)co;
    makecontext(&co->ctx, (void (*)(void))uc_entry, 2, (unsigned)p, (unsigned)(p >> 32));
    return co;
}

void sasr_coro_switch(SasrCoro *to)
{
    SasrCoro *from = s_cur;
    s_cur = to;
    swapcontext(&from->ctx, &to->ctx);
}
#endif

SasrCoro *sasr_coro_main(void) { return &s_main; }
