/* Coroutine backends. */
#include <stdint.h>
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

#elif defined(__aarch64__) || defined(__arm__)
/* Hand-written switch for Android (bionic has no usable ucontext). sasr_ctx_swap saves the
 * callee-saved registers (AAPCS / AAPCS64, including d8-d15) on the current stack, stores sp, loads
 * the target's sp and restores. A new coroutine's stack is pre-built so that the first switch
 * "returns" into a trampoline that calls sasr_coro_entry(co). Stacks are mmap'd with a guard page. */
#include <sys/mman.h>
#include <string.h>

struct SasrCoro { void *sp; void (*fn)(void *); void *arg; void *stack; size_t stack_size; };
static SasrCoro s_main;
static SasrCoro *s_cur = &s_main;

void sasr_ctx_swap(void **save_sp, void *load_sp);
void sasr_ctx_trampoline(void);

__attribute__((used, noreturn)) void sasr_coro_entry(SasrCoro *co)
{
    co->fn(co->arg);
    sasr_panic("coroutine entry returned");
}

#if defined(__aarch64__)
/* Frame: x19-x28, x29, x30, d8-d15 = 20 slots, 160 bytes (16-byte aligned). */
#define FRAME_SLOTS 20
#define SLOT_CO 0           /* x19 */
#define SLOT_LR 11          /* x30 */
__asm__(
    ".text\n.balign 16\n.global sasr_ctx_swap\n.type sasr_ctx_swap, %function\n"
    "sasr_ctx_swap:\n"
    "  sub sp, sp, #160\n"
    "  stp x19, x20, [sp, #0]\n  stp x21, x22, [sp, #16]\n  stp x23, x24, [sp, #32]\n"
    "  stp x25, x26, [sp, #48]\n  stp x27, x28, [sp, #64]\n  stp x29, x30, [sp, #80]\n"
    "  stp d8, d9, [sp, #96]\n  stp d10, d11, [sp, #112]\n  stp d12, d13, [sp, #128]\n  stp d14, d15, [sp, #144]\n"
    "  mov x2, sp\n  str x2, [x0]\n  mov sp, x1\n"
    "  ldp x19, x20, [sp, #0]\n  ldp x21, x22, [sp, #16]\n  ldp x23, x24, [sp, #32]\n"
    "  ldp x25, x26, [sp, #48]\n  ldp x27, x28, [sp, #64]\n  ldp x29, x30, [sp, #80]\n"
    "  ldp d8, d9, [sp, #96]\n  ldp d10, d11, [sp, #112]\n  ldp d12, d13, [sp, #128]\n  ldp d14, d15, [sp, #144]\n"
    "  add sp, sp, #160\n  ret\n"
    ".size sasr_ctx_swap, .-sasr_ctx_swap\n"
    ".global sasr_ctx_trampoline\n.type sasr_ctx_trampoline, %function\n"
    "sasr_ctx_trampoline:\n  mov x29, #0\n  mov x0, x19\n  bl sasr_coro_entry\n  brk #0\n"
    ".size sasr_ctx_trampoline, .-sasr_ctx_trampoline\n");
#else
/* armv7 (ARM state): vpush d8-d15 (64 bytes) below push {r3-r11, lr} (40 bytes; r3 pads the frame
 * to a multiple of 8). Slots are 4 bytes: d-regs occupy slots 0-15, r3 = 16, r4 = 17, lr = 25. */
#define FRAME_SLOTS 26
#define SLOT_CO 17          /* r4 */
#define SLOT_LR 25          /* lr */
__asm__(
    ".text\n.balign 4\n.arm\n.global sasr_ctx_swap\n.type sasr_ctx_swap, %function\n"
    "sasr_ctx_swap:\n"
    "  push {r3-r11, lr}\n  vpush {d8-d15}\n"
    "  str sp, [r0]\n  mov sp, r1\n"
    "  vpop {d8-d15}\n  pop {r3-r11, lr}\n  bx lr\n"
    ".size sasr_ctx_swap, .-sasr_ctx_swap\n"
    ".global sasr_ctx_trampoline\n.type sasr_ctx_trampoline, %function\n"
    "sasr_ctx_trampoline:\n  mov r11, #0\n  mov r0, r4\n  bl sasr_coro_entry\n  udf #0\n"
    ".size sasr_ctx_trampoline, .-sasr_ctx_trampoline\n");
#endif

void sasr_coro_init_main(void) { s_cur = &s_main; }

SasrCoro *sasr_coro_create(void (*fn)(void *), void *arg, size_t stack_size)
{
    SasrCoro *co = calloc(1, sizeof *co);
    const size_t page = 4096;
    stack_size = (stack_size + page - 1) & ~(page - 1);
    co->fn = fn;
    co->arg = arg;
    co->stack_size = stack_size + page;
    co->stack = mmap(NULL, co->stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (co->stack == MAP_FAILED) sasr_panic("coroutine stack mmap failed");
    mprotect(co->stack, page, PROT_NONE);                     /* guard page at the low end */
    uintptr_t top = ((uintptr_t)co->stack + co->stack_size) & ~(uintptr_t)15;
    uintptr_t *frame = (uintptr_t *)(top - FRAME_SLOTS * sizeof(uintptr_t));
    memset(frame, 0, FRAME_SLOTS * sizeof(uintptr_t));
    frame[SLOT_CO] = (uintptr_t)co;
    frame[SLOT_LR] = (uintptr_t)sasr_ctx_trampoline;
    co->sp = frame;
    return co;
}

void sasr_coro_switch(SasrCoro *to)
{
    SasrCoro *from = s_cur;
    if (from == to) return;
    s_cur = to;
    sasr_ctx_swap(&from->sp, to->sp);
}

#elif defined(__ANDROID__)
#error "no coroutine backend for this Android ABI (armeabi-v7a and arm64-v8a are supported)"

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
