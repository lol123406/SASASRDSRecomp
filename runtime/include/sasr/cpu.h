/* Guest CPU state, memory access and ALU helpers used by the recompiled ARM9 code.
 *
 * This header is the contract between recomp/ (which emits C) and runtime/.
 * Everything here is portable C11; no platform headers.
 */
#ifndef SASR_CPU_H
#define SASR_CPU_H

#include <stdint.h>
#include <string.h>

typedef uint8_t u8;
typedef int8_t s8;
typedef uint16_t u16;
typedef int16_t s16;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
typedef int64_t s64;

#if defined(__GNUC__) || defined(__clang__)
#define SASR_INLINE static inline __attribute__((always_inline))
#define SASR_LIKELY(x) __builtin_expect(!!(x), 1)
#define SASR_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define SASR_NORETURN __attribute__((noreturn))
#else
#define SASR_INLINE static inline
#define SASR_LIKELY(x) (x)
#define SASR_UNLIKELY(x) (x)
#define SASR_NORETURN
#endif

/* ARM processor modes (CPSR[4:0]). */
enum { MODE_USR = 0x10, MODE_FIQ = 0x11, MODE_IRQ = 0x12, MODE_SVC = 0x13,
       MODE_ABT = 0x17, MODE_UND = 0x1B, MODE_SYS = 0x1F };

typedef struct Cpu {
    u32 r[16];
    /* Condition flags, each 0 or 1. Kept separate so generated code can set them cheaply. */
    u32 n, z, c, v, q;
    /* CPSR without NZCVQ: mode (bits 0-4), T (5), F (6), I (7). */
    u32 cpsr_ctl;
    u32 spsr;
    /* Banked r13/r14/SPSR, indexed by sasr_mode_bank(mode). */
    u32 bank_r13[6], bank_r14[6], bank_spsr[6];
    /* Return target of the C call being entered: a recompiled function returns to its C caller
     * when guest control reaches this address. Calls set it to the new lr; tail jumps pass the
     * caller's own target down (the guest may have changed lr before jumping). */
    u32 ret;
} Cpu;

/* ---------------------------------------------------------------- memory */
/* Fixed guest regions with host backing (fast path). DTCM overlays main RAM. */
#define SASR_MAIN_RAM_SIZE 0x400000u
#define SASR_ITCM_SIZE 0x8000u
#define SASR_DTCM_BASE 0x027E0000u
#define SASR_DTCM_SIZE 0x4000u

extern u8 g_main_ram[SASR_MAIN_RAM_SIZE];
extern u8 g_itcm[SASR_ITCM_SIZE];
extern u8 g_dtcm[SASR_DTCM_SIZE];

/* Expansion RAM (port feature, not DS hardware; same address as the DSi's extra RAM window): extra
 * memory for the game heap so mods (imported tracks) are not bound by the DS's 4 MB. Size 0 = off,
 * the address range is then unmapped as on a DS. Enabled by sasr_xram_enable (runtime/src/heap.c). */
#define SASR_XRAM_BASE 0x0C000000u
extern u8 *g_xram;
extern u32 g_xram_size;
/* Guest memory for the port's own data (e.g. script strings), outside the game heap; 0 = expansion RAM off. */
u32 sasr_port_ram(u32 *size);

/* Slow path: I/O, VRAM, palette, OAM, GBA slot, BIOS... implemented by the runtime. */
u32 sasr_mem_slow_r32(u32 addr);
u32 sasr_mem_slow_r16(u32 addr);
u32 sasr_mem_slow_r8(u32 addr);
void sasr_mem_slow_w32(u32 addr, u32 val);
void sasr_mem_slow_w16(u32 addr, u32 val);
void sasr_mem_slow_w8(u32 addr, u32 val);

/* Returns a host pointer for a fast-path address, or NULL. `a` must be naturally aligned. */
SASR_INLINE u8 *sasr_fast_ptr(u32 a)
{
    if ((u32)(a - SASR_DTCM_BASE) < SASR_DTCM_SIZE) return g_dtcm + (a & (SASR_DTCM_SIZE - 1));
    if ((a >> 24) == 0x02) return g_main_ram + (a & (SASR_MAIN_RAM_SIZE - 1));
    if (a < 0x02000000u) return g_itcm + (a & (SASR_ITCM_SIZE - 1));
    if ((u32)(a - SASR_XRAM_BASE) < g_xram_size) return g_xram + (a - SASR_XRAM_BASE);
    return 0;
}

/* Guest RAM (main RAM incl. mirrors, or expansion RAM) -> host pointer, else NULL. For native code
 * that follows guest pointers: never assume 0x02xxxxxx, the game heap may live in expansion RAM. */
SASR_INLINE u8 *sasr_ram_ptr(u32 a)
{
    if ((a >> 24) == 0x02) return g_main_ram + (a & (SASR_MAIN_RAM_SIZE - 1));
    if ((u32)(a - SASR_XRAM_BASE) < g_xram_size) return g_xram + (a - SASR_XRAM_BASE);
    return 0;
}
SASR_INLINE int sasr_is_ram(u32 a)
{
    return (a >= 0x02000000u && a < 0x02000000u + SASR_MAIN_RAM_SIZE) || (u32)(a - SASR_XRAM_BASE) < g_xram_size;
}

SASR_INLINE u32 sasr_rotr(u32 x, u32 n) { n &= 31; return n ? (x >> n) | (x << (32 - n)) : x; }

/* LDR: ARM9 rotates the aligned word for unaligned addresses. */
SASR_INLINE u32 rd32(u32 a)
{
    u32 al = a & ~3u, v;
    u8 *p = sasr_fast_ptr(al);
    if (SASR_LIKELY(p != 0)) memcpy(&v, p, 4);
    else v = sasr_mem_slow_r32(al);
    return (a & 3) ? sasr_rotr(v, (a & 3) * 8) : v;
}
/* Aligned word read without rotation (LDM, LDRD, SWP). */
SASR_INLINE u32 rd32a(u32 a)
{
    u32 v;
    u8 *p = sasr_fast_ptr(a & ~3u);
    if (SASR_LIKELY(p != 0)) { memcpy(&v, p, 4); return v; }
    return sasr_mem_slow_r32(a & ~3u);
}
SASR_INLINE u32 rd16(u32 a)
{
    u16 v;
    u8 *p = sasr_fast_ptr(a & ~1u);
    if (SASR_LIKELY(p != 0)) { memcpy(&v, p, 2); return v; }
    return sasr_mem_slow_r16(a & ~1u) & 0xFFFFu;
}
SASR_INLINE u32 rd8(u32 a)
{
    u8 *p = sasr_fast_ptr(a);
    if (SASR_LIKELY(p != 0)) return *p;
    return sasr_mem_slow_r8(a) & 0xFFu;
}
/* Debug write watch (build with -DSASR_WATCH=<word address>, best with SASR_TRACE): logs writes
 * to that word with the recent function entries. Free otherwise. */
#ifdef SASR_WATCH
void sasr_watch_hit(u32 addr, u32 val, int size);
#define SASR_WATCH_CHECK(a, v, sz) do { if (((a) & ~3u) == (u32)(SASR_WATCH)) sasr_watch_hit((a), (v), (sz)); } while (0)
#else
#define SASR_WATCH_CHECK(a, v, sz) ((void)0)
#endif

SASR_INLINE void wr32(u32 a, u32 v)
{
    SASR_WATCH_CHECK(a, v, 4);
    u8 *p = sasr_fast_ptr(a & ~3u);
    if (SASR_LIKELY(p != 0)) memcpy(p, &v, 4);
    else sasr_mem_slow_w32(a & ~3u, v);
}
SASR_INLINE void wr16(u32 a, u32 v)
{
    SASR_WATCH_CHECK(a, v, 2);
    u16 h = (u16)v;
    u8 *p = sasr_fast_ptr(a & ~1u);
    if (SASR_LIKELY(p != 0)) memcpy(p, &h, 2);
    else sasr_mem_slow_w16(a & ~1u, v & 0xFFFFu);
}
SASR_INLINE void wr8(u32 a, u32 v)
{
    SASR_WATCH_CHECK(a, v, 1);
    u8 *p = sasr_fast_ptr(a);
    if (SASR_LIKELY(p != 0)) *p = (u8)v;
    else sasr_mem_slow_w8(a, v & 0xFFu);
}

/* ------------------------------------------------------------------ flags */
#define SET_NZ(cpu, r) do { u32 _r = (r); (cpu)->n = _r >> 31; (cpu)->z = (_r == 0); } while (0)

SASR_INLINE u32 op_adds(Cpu *c, u32 a, u32 b)
{
    u32 r = a + b;
    c->n = r >> 31; c->z = r == 0; c->c = r < a; c->v = ((a ^ r) & (b ^ r)) >> 31;
    return r;
}
SASR_INLINE u32 op_adcs(Cpu *c, u32 a, u32 b)
{
    u64 w = (u64)a + b + c->c;
    u32 r = (u32)w;
    c->n = r >> 31; c->z = r == 0; c->c = (u32)(w >> 32); c->v = ((a ^ r) & (b ^ r)) >> 31;
    return r;
}
SASR_INLINE u32 op_subs(Cpu *c, u32 a, u32 b)
{
    u32 r = a - b;
    c->n = r >> 31; c->z = r == 0; c->c = a >= b; c->v = ((a ^ b) & (a ^ r)) >> 31;
    return r;
}
SASR_INLINE u32 op_sbcs(Cpu *c, u32 a, u32 b)
{
    u32 borrow = c->c ^ 1u;
    u32 r = a - b - borrow;
    c->n = r >> 31; c->z = r == 0; c->c = (u64)a >= (u64)b + borrow; c->v = ((a ^ b) & (a ^ r)) >> 31;
    return r;
}

/* Shifter with carry-out (only used by flag-setting logical ops). */
SASR_INLINE u32 shc_lsl(Cpu *c, u32 x, u32 n)
{
    if (n == 0) return x;
    if (n < 32) { c->c = (x >> (32 - n)) & 1; return x << n; }
    c->c = (n == 32) ? (x & 1) : 0;
    return 0;
}
SASR_INLINE u32 shc_lsr(Cpu *c, u32 x, u32 n)
{
    if (n == 0) return x;
    if (n < 32) { c->c = (x >> (n - 1)) & 1; return x >> n; }
    c->c = (n == 32) ? (x >> 31) : 0;
    return 0;
}
SASR_INLINE u32 shc_asr(Cpu *c, u32 x, u32 n)
{
    if (n == 0) return x;
    if (n < 32) { c->c = ((u32)((s32)x >> (n - 1))) & 1; return (u32)((s32)x >> n); }
    c->c = x >> 31;
    return (u32)((s32)x >> 31);
}
SASR_INLINE u32 shc_ror(Cpu *c, u32 x, u32 n)
{
    if (n == 0) return x;
    n &= 31;
    if (n == 0) { c->c = x >> 31; return x; }
    c->c = (x >> (n - 1)) & 1;
    return (x >> n) | (x << (32 - n));
}
SASR_INLINE u32 shc_rrx(Cpu *c, u32 x)
{
    u32 r = (c->c << 31) | (x >> 1);
    c->c = x & 1;
    return r;
}
/* Register-specified shifts without carry (amount = Rs & 0xFF). */
SASR_INLINE u32 sh_lsl(u32 x, u32 n) { return n < 32 ? x << n : 0; }
SASR_INLINE u32 sh_lsr(u32 x, u32 n) { return n < 32 ? x >> n : 0; }
SASR_INLINE u32 sh_asr(u32 x, u32 n) { return (u32)((s32)x >> (n < 32 ? n : 31)); }

/* Saturating arithmetic (QADD family) */
SASR_INLINE u32 op_qadd(Cpu *c, u32 a, u32 b)
{
    s64 r = (s64)(s32)a + (s32)b;
    if (r > 0x7FFFFFFF) { c->q = 1; return 0x7FFFFFFFu; }
    if (r < -0x80000000LL) { c->q = 1; return 0x80000000u; }
    return (u32)r;
}
SASR_INLINE u32 op_qsub(Cpu *c, u32 a, u32 b)
{
    s64 r = (s64)(s32)a - (s32)b;
    if (r > 0x7FFFFFFF) { c->q = 1; return 0x7FFFFFFFu; }
    if (r < -0x80000000LL) { c->q = 1; return 0x80000000u; }
    return (u32)r;
}
SASR_INLINE u32 op_clz(u32 x)
{
#if defined(__GNUC__) || defined(__clang__)
    return x ? (u32)__builtin_clz(x) : 32;
#else
    u32 n = 0; if (!x) return 32; while (!(x & 0x80000000u)) { x <<= 1; n++; } return n;
#endif
}
/* Signed add that sets Q on overflow (SMLAxy / SMLAWy accumulate). */
SASR_INLINE u32 op_add_q(Cpu *c, u32 a, u32 b)
{
    u32 r = a + b;
    if (((a ^ r) & (b ^ r)) >> 31) c->q = 1;
    return r;
}

/* ------------------------------------------------------------ conditions */
#define CC_EQ (c->z)
#define CC_NE (!c->z)
#define CC_CS (c->c)
#define CC_CC (!c->c)
#define CC_MI (c->n)
#define CC_PL (!c->n)
#define CC_VS (c->v)
#define CC_VC (!c->v)
#define CC_HI (c->c && !c->z)
#define CC_LS (!c->c || c->z)
#define CC_GE (c->n == c->v)
#define CC_LT (c->n != c->v)
#define CC_GT (!c->z && c->n == c->v)
#define CC_LE (c->z || c->n != c->v)

/* --------------------------------------------------------- runtime hooks */
typedef void (*SasrFn)(Cpu *);

/* Indirect call/jump to a guest address (bit 0 = Thumb). Looks up the recompiled function. */
void sasr_call(Cpu *c, u32 target);
/* Faults (strict stop with a report). */
SASR_NORETURN void sasr_fault_bad_target(Cpu *c, u32 from, u32 target);
SASR_NORETURN void sasr_fault_undefined(Cpu *c, u32 at, u32 opcode);
SASR_NORETURN void sasr_fault_unimplemented(Cpu *c, u32 func);
void sasr_swi(Cpu *c, u32 num, u32 at);
void sasr_mcr(Cpu *c, u32 cp, u32 opc1, u32 crn, u32 crm, u32 opc2, u32 val, u32 at);
u32 sasr_mrc(Cpu *c, u32 cp, u32 opc1, u32 crn, u32 crm, u32 opc2, u32 at);
u32 sasr_get_cpsr(Cpu *c);
void sasr_set_cpsr(Cpu *c, u32 val, u32 mask);
u32 sasr_get_spsr(Cpu *c);
void sasr_set_spsr(Cpu *c, u32 val, u32 mask);

/* User-bank r13/r14 for LDM/STM with ^ (FIQ r8-r12 banking is not modelled: the DS never uses FIQ). */
SASR_INLINE u32 *sasr_ureg(Cpu *c, int r)
{
    u32 m = c->cpsr_ctl & 0x1Fu;
    if (m == MODE_USR || m == MODE_SYS || r < 13) return &c->r[r];
    return r == 13 ? &c->bank_r13[0] : &c->bank_r14[0];
}

/* Exception return (SUBS pc, ... / MOVS pc, ...): CPSR <- SPSR. Returns the target with the T bit. */
SASR_INLINE u32 sasr_exception_return(Cpu *c, u32 target)
{
    u32 spsr = c->spsr;
    sasr_set_cpsr(c, spsr, 0xFF0000FFu);
    c->cpsr_ctl = (c->cpsr_ctl & ~0x20u) | (spsr & 0x20u);
    return (target & ~1u) | ((spsr >> 5) & 1u);
}

/* Context-save call sites (guest setjmp-like functions, see runtime/src/threads.c).
 * The CRT setjmp is used everywhere: clang's __builtin_setjmp mis-restores the frame pointer on
 * Win64 when the frame has an offset (spilled locals reload from wrong slots). Only thread
 * switches pay for it. */
#include <setjmp.h>
typedef jmp_buf sasr_jmp_buf;
#define SASR_SETJMP(b) setjmp(b)
#define SASR_LONGJMP(b) longjmp(b, 1)
sasr_jmp_buf *sasr_thread_jmpbuf(void);

/* Debug trace of function entries (build with -DSASR_TRACE=1); free otherwise. */
#ifdef SASR_TRACE
extern u32 g_sasr_trace[256];
extern u32 g_sasr_trace_pos;
#define SASR_ENTER(a) (g_sasr_trace[g_sasr_trace_pos++ & 255u] = (a))
#else
#define SASR_ENTER(a) ((void)0)
#endif

/* Poll point, emitted on backward branches. g_sasr_poll is a countdown budget: when it runs out
 * the runtime advances hardware time (so loops spinning on IRQ-set RAM flags make progress) and
 * delivers pending interrupts. The runtime zeroes it to request a prompt poll. Game thread only. */
extern s32 g_sasr_poll;
void sasr_poll(Cpu *c, u32 pc);   /* pc: guest address of the branch (sampling profiler for free) */
#define RT_POLL(c, pc) do { if (SASR_UNLIKELY(--g_sasr_poll <= 0)) sasr_poll(c, pc); } while (0)

#endif /* SASR_CPU_H */
