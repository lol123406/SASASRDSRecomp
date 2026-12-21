/* ARM9 I/O registers (0x04000000-0x04001FFF, 0x04100000+). */
#include <string.h>
#include "sasr/runtime.h"

u8 g_io[0x2000];
volatile u32 g_sasr_keys;
volatile int g_sasr_touch_down, g_sasr_touch_x, g_sasr_touch_y;
extern Cpu *g_cpu;
u32 sasr_vcount(void);

void sasr_irq_raise(u32 bits)
{
    IO32(0x214) |= bits;
    sasr_irq_update();
}

/* ------------------------------------------------------------------ timers */
static const u32 k_presc_shift[4] = { 0, 6, 8, 10 };
static struct { u16 reload, counter; u64 start; } s_tm[4];

static int tm_running_free(int n) { u16 cnt = IO16(0x102 + 4 * n); return (cnt & 0x80u) && !(n > 0 && (cnt & 4u)); }

static u16 tm_counter(int n)
{
    if (!tm_running_free(n)) return s_tm[n].counter;
    u32 sh = k_presc_shift[IO16(0x102 + 4 * n) & 3u];
    return (u16)(s_tm[n].counter + ((sasr_now() - s_tm[n].start) >> sh));
}

static void tm_schedule(int n)
{
    if (!tm_running_free(n)) { sasr_unsched((SasrEvent)(EV_TIMER0 + n)); return; }
    u32 sh = k_presc_shift[IO16(0x102 + 4 * n) & 3u];
    u64 ticks = 0x10000u - s_tm[n].counter;
    sasr_sched((SasrEvent)(EV_TIMER0 + n), s_tm[n].start + (ticks << sh));
}

static void tm_overflowed(int n)
{
    if (IO16(0x102 + 4 * n) & 0x40u) sasr_irq_raise(IRQ_TIMER0 << n);
    if (n < 3) {
        u16 next = IO16(0x102 + 4 * (n + 1));
        if ((next & 0x80u) && (next & 4u)) {
            if (++s_tm[n + 1].counter == 0) { s_tm[n + 1].counter = s_tm[n + 1].reload; tm_overflowed(n + 1); }
        }
    }
}

void sasr_timer_overflow(int n)
{
    s_tm[n].counter = s_tm[n].reload;
    s_tm[n].start = sasr_now();
    tm_overflowed(n);
    tm_schedule(n);
}

static void tm_write_ctl(int n, u16 v)
{
    u16 old = IO16(0x102 + 4 * n);
    s_tm[n].counter = tm_counter(n);       /* freeze with the old settings */
    if (!(old & 0x80u) && (v & 0x80u)) s_tm[n].counter = s_tm[n].reload;
    s_tm[n].start = sasr_now();
    IO16(0x102 + 4 * n) = v & 0xC7u;
    tm_schedule(n);
}

/* ------------------------------------------------------------------ divider / square root */
int g_sasr_div_log;     /* debug: log this many divider operations */
/* The divider and square root units compute when the game reads a result (or DIVCNT's
 * divide-by-zero flag), not at every operand write: a division writes 3-5 registers. */
static int s_div_dirty, s_sqrt_dirty;

static void math_div(void)
{
    s_div_dirty = 0;
    u32 mode = IO16(0x280) & 3u;
    s64 num = (s64)((u64)IO32(0x290) | ((u64)IO32(0x294) << 32));
    s64 den = (s64)((u64)IO32(0x298) | ((u64)IO32(0x29C) << 32));
    s64 q, r;
    if (mode == 0) { num = (s32)num; den = (s32)den; }
    else if (mode == 1 || mode == 3) { den = (s32)den; }
    IO16(0x280) = (u16)((IO16(0x280) & 3u) | ((IO32(0x298) | IO32(0x29C)) == 0 ? 0x4000u : 0));
    if (den == 0) {
        q = num < 0 ? 1 : -1;
        r = num;
        if (mode == 0) { q = (s64)(u64)(u32)(s32)q ^ ((u64)0xFFFFFFFFu << 32); }  /* hardware quirk: hi word inverted */
    } else if (num == INT64_MIN && den == -1) {
        q = num; r = 0;
    } else if (mode == 0 && num == INT32_MIN && den == -1) {
        q = (s64)(u64)0x80000000u; r = 0;
    } else if (num == (s32)num && den == (s32)den && !(num == INT32_MIN && den == -1)) {
        /* Both fit 32 bits (most fx32 divisions): same result, no 64-bit library divide on armv7. */
        s32 q32 = (s32)num / (s32)den;
        q = q32; r = (s32)num - q32 * (s32)den;
    } else {
        q = num / den; r = num % den;
    }
    if (g_sasr_div_log > 0) {
        g_sasr_div_log--;
        SLOG_I("div m%u %016llX / %016llX = %016llX", mode, (unsigned long long)num, (unsigned long long)den, (unsigned long long)q);
    }
    IO32(0x2A0) = (u32)q; IO32(0x2A4) = (u32)((u64)q >> 32);
    IO32(0x2A8) = (u32)r; IO32(0x2AC) = (u32)((u64)r >> 32);
}

static void math_sqrt(void)
{
    s_sqrt_dirty = 0;
    u64 v = (IO16(0x2B0) & 1u) ? ((u64)IO32(0x2B8) | ((u64)IO32(0x2BC) << 32)) : IO32(0x2B8);
    u64 res = 0, bit = (u64)1 << 62;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= res + bit) { v -= res + bit; res = (res >> 1) + bit; } else res >>= 1;
        bit >>= 2;
    }
    IO32(0x2B4) = (u32)res;
}

/* ------------------------------------------------------------------ DMA */
static struct { u32 src, dst, count; } s_dma[4];

/* A whole DMA block inside one host RAM block: main RAM (any 0x02 mirror, not wrapping) or
 * expansion RAM. Otherwise the word-by-word path runs. */
static int ram_block(u32 a, u32 n)
{
    if ((a >> 24) == 0x02)        /* DTCM overlays main RAM: such blocks go word by word */
        return (a & (SASR_MAIN_RAM_SIZE - 1u)) + n <= SASR_MAIN_RAM_SIZE &&
               (a + n <= SASR_DTCM_BASE || a >= SASR_DTCM_BASE + SASR_DTCM_SIZE);
    return (u32)(a - SASR_XRAM_BASE) < g_xram_size && (u32)(a - SASR_XRAM_BASE) + n <= g_xram_size;
}

static void dma_run(int n)
{
    u32 base = 0xB0 + 12 * n;
    u32 cnt = IO32(base + 8);
    u32 timing = (cnt >> 27) & 7u;
    int word = (cnt >> 26) & 1u;
    u32 step = word ? 4u : 2u;
    s32 ds = 0, ss = 0;
    switch ((cnt >> 21) & 3u) { case 0: case 3: ds = (s32)step; break; case 1: ds = -(s32)step; break; default: break; }
    switch ((cnt >> 23) & 3u) { case 0: ss = (s32)step; break; case 1: ss = -(s32)step; break; default: break; }
    u32 count = s_dma[n].count;
    u32 src = s_dma[n].src, dst = s_dma[n].dst;

    if (timing == 7) {
        /* GX FIFO DMA: the HLE FIFO has no capacity limit, so stream the whole block now. */
        u8 *p0 = (ss == 4 && count && !(src & 3u)) ? sasr_fast_ptr(src) : NULL;
        u8 *p1 = p0 ? sasr_fast_ptr(src + (count - 1u) * 4u) : NULL;
        u32 last = src + (count - 1u) * 4u;
        int spans_dtcm = src < SASR_DTCM_BASE + SASR_DTCM_SIZE && last >= SASR_DTCM_BASE &&
                         !(src >= SASR_DTCM_BASE && last < SASR_DTCM_BASE + SASR_DTCM_SIZE);
        if (p0 && p1 == p0 + (count - 1u) * 4u && !spans_dtcm && last > src - 1u) {
            /* One contiguous host block (main RAM or DTCM, no mirror wrap or DTCM edge inside): one
             * pass over the bytes. Command execution never writes guest memory, so this equals the
             * word-by-word stream. */
            sasr_gx_fifo_write_block(p0, count);
            src += count * 4u;
        } else {
            for (u32 i = 0; i < count; i++, src += (u32)ss) sasr_gx_fifo_write(sasr_read32(src));
        }
        s_dma[n].src = src;
    } else if (word && ss == 4 && ds == 4 && ram_block(src, count * 4u) && ram_block(dst, count * 4u)) {
        memmove(sasr_ram_ptr(dst), sasr_ram_ptr(src), count * 4u);
        s_dma[n].src = src + count * 4u;
        s_dma[n].dst = dst + count * 4u;
    } else {
        for (u32 i = 0; i < count; i++) {
            if (word) sasr_write32(dst, sasr_read32(src)); else sasr_write16(dst, sasr_read16(src));
            src += (u32)ss; dst += (u32)ds;
        }
        s_dma[n].src = src; s_dma[n].dst = dst;
    }
    if (((cnt >> 21) & 3u) == 3u) s_dma[n].dst = IO32(base + 4);
    if (!(cnt & (1u << 25)) || timing == 0 || timing == 7) IO32(base + 8) &= ~0x80000000u;
    if (cnt & (1u << 30)) sasr_irq_raise(IRQ_DMA0 << n);
}

static void dma_write_cnt(int n, u32 old)
{
    u32 base = 0xB0 + 12 * n;
    u32 cnt = IO32(base + 8);
    if (!(cnt & 0x80000000u) || (old & 0x80000000u)) return;
    s_dma[n].src = IO32(base) & 0x0FFFFFFEu;
    s_dma[n].dst = IO32(base + 4) & 0x0FFFFFFEu;
    s_dma[n].count = cnt & 0x1FFFFFu;
    if (!s_dma[n].count) s_dma[n].count = 0x200000u;
    u32 timing = (cnt >> 27) & 7u;
    if (timing == 0 || timing == 7) dma_run(n);
    else if (timing != 1 && timing != 2 && timing != 5)
        sasr_log_once(0xD0A0000u + timing, "DMA%d timing %u not supported", n, timing);
}

void sasr_dma_event(u32 timing)
{
    for (int n = 0; n < 4; n++) {
        u32 cnt = IO32(0xB0 + 12 * n + 8);
        if ((cnt & 0x80000000u) && ((cnt >> 27) & 7u) == timing) dma_run(n);
    }
}

/* ------------------------------------------------------------------ IPC */
#define FIFO_N 16
static struct { u32 q[FIFO_N]; int head, count; u32 last; } s_recv;   /* ARM7 -> ARM9 */

void sasr_ipc_set_sync_in(u32 bits4) { IO16(0x180) = (u16)((IO16(0x180) & ~0xFu) | (bits4 & 0xFu)); }

void sasr_ipc_sync_irq(void)
{
    if (IO16(0x180) & 0x4000u) sasr_irq_raise(IRQ_IPCSYNC);
}

void sasr_ipc_fifo_push_to_arm9(u32 word)
{
    if (s_recv.count == FIFO_N) { IO16(0x184) |= 0x4000u; SLOG_W("IPC recv FIFO overflow"); return; }
    s_recv.q[(s_recv.head + s_recv.count++) % FIFO_N] = word;
    if (s_recv.count == 1 && (IO16(0x184) & 0x8400u) == 0x8400u) sasr_irq_raise(IRQ_IPC_RECV);
}

static u32 ipc_fifocnt(void)
{
    u16 v = IO16(0x184) & 0xC40Cu;           /* enables + error; send FIFO is always drained (bit0) */
    v |= 1u;
    if (s_recv.count == 0) v |= 0x100u;
    if (s_recv.count == FIFO_N) v |= 0x200u;
    return v;
}

static u32 ipc_recv(void)
{
    if (!(IO16(0x184) & 0x8000u)) return s_recv.last;
    if (s_recv.count == 0) { IO16(0x184) |= 0x4000u; return s_recv.last; }
    s_recv.last = s_recv.q[s_recv.head];
    s_recv.head = (s_recv.head + 1) % FIFO_N;
    s_recv.count--;
    return s_recv.last;
}

/* ------------------------------------------------------------------ registers */
void sasr_io_reset(void)
{
    memset(g_io, 0, sizeof g_io);
    memset(s_tm, 0, sizeof s_tm);
    memset(s_dma, 0, sizeof s_dma);
    memset(&s_recv, 0, sizeof s_recv);
    s_div_dirty = s_sqrt_dirty = 0;
    IO16(0x184) = 0x0101u;
    IO16(0x304) = 0x0001u;      /* POWCNT1: LCDs on */
    sasr_vram_remap();
}

static u32 io_read32(u32 off)
{
    switch (off) {
    case 0x004: return IO16(0x004) | ((u32)sasr_vcount() << 16);
    case 0x100: case 0x104: case 0x108: case 0x10C: {
        int n = (int)((off - 0x100) >> 2);
        return tm_counter(n) | ((u32)IO16(off + 2) << 16);
    }
    case 0x130: return ((~g_sasr_keys) & 0x3FFu) | ((u32)IO16(0x132) << 16);
    case 0x184: return ipc_fifocnt();
    case 0x280: case 0x2A0: case 0x2A4: case 0x2A8: case 0x2AC: if (s_div_dirty) math_div(); break;
    case 0x2B4: if (s_sqrt_dirty) math_sqrt(); break;
    default: break;
    }
    return IO32(off);
}

u32 sasr_io_read(u32 addr, int size)
{
    sasr_advance(SASR_IO_CYCLES);
    if (addr >= 0x04100000u) {
        if (addr == 0x04100000u) return ipc_recv();
        if (addr == 0x04100010u) return sasr_card_read_data();
        sasr_log_once(addr, "read%d from unknown I/O %08X", size * 8, addr);
        return 0;
    }
    u32 off = addr & 0x00FFFFFFu;
    if (off >= 0x2000) {
        sasr_log_once(addr, "read%d from unknown I/O %08X", size * 8, addr);
        return 0;
    }
    if (off >= 0x600 && off < 0x6A4) return sasr_gx_read(addr, size);
    u32 v = io_read32(off & ~3u);
    if (size == 4) return v;
    v >>= (off & 3u) * 8u;
    return size == 2 ? (v & 0xFFFFu) : (v & 0xFFu);
}

static void io_write32(u32 off, u32 v, u32 mask)
{
    u32 old = IO32(off);
    u32 nv = (old & ~mask) | (v & mask);
    switch (off) {
    case 0x004: IO16(0x004) = (u16)((IO16(0x004) & 7u) | (nv & 0xFFB8u)); return;  /* VCOUNT is read-only */
    case 0x0B8: case 0x0C4: case 0x0D0: case 0x0DC:
        IO32(off) = nv; dma_write_cnt((int)((off - 0xB8) / 12), old); return;
    case 0x100: case 0x104: case 0x108: case 0x10C: {
        int n = (int)((off - 0x100) >> 2);
        if (mask & 0xFFFFu) s_tm[n].reload = (u16)nv;
        if (mask & 0xFFFF0000u) tm_write_ctl(n, (u16)(nv >> 16));
        IO16(off) = s_tm[n].reload;
        return;
    }
    case 0x180:
        IO16(0x180) = (u16)((IO16(0x180) & 0xFu) | (nv & 0x4F00u));
        sasr_arm7_ipcsync((nv >> 8) & 0xFu, (nv & 0x2000u) != 0);
        return;
    case 0x184:
        if (nv & 0x4000u) nv &= ~0x4000u;                     /* write 1 clears error */
        else nv |= IO16(0x184) & 0x4000u;
        IO16(0x184) = (u16)(nv & 0xC40Cu);
        if ((nv & 0x8004u) == 0x8004u) sasr_irq_raise(IRQ_IPC_SEND_EMPTY);
        if ((nv & 0x8400u) == 0x8400u && s_recv.count) sasr_irq_raise(IRQ_IPC_RECV);
        return;
    case 0x188:
        if (IO16(0x184) & 0x8000u) {
            sasr_arm7_fifo_recv(v);
            if (IO16(0x184) & 4u) sasr_irq_raise(IRQ_IPC_SEND_EMPTY);
        }
        return;
    case 0x1A4:
        IO32(0x1A4) = nv;
        if ((nv & 0x80000000u) && (mask & 0x80000000u)) sasr_card_write_romctrl(nv);
        return;
    case 0x208: IO32(0x208) = nv & 1u; sasr_irq_update(); return;
    case 0x210: IO32(0x210) = nv; sasr_irq_update(); return;
    case 0x214: IO32(0x214) &= ~(v & mask); return;            /* IF: write 1 to acknowledge */
    case 0x240: case 0x244: case 0x248:
        IO32(off) = nv; sasr_vram_remap(); return;
    case 0x280: IO32(off) = nv; s_div_dirty = 1; return;
    case 0x290: case 0x294: case 0x298: case 0x29C: IO32(off) = nv; s_div_dirty = 1; return;
    case 0x2B0: case 0x2B8: case 0x2BC: IO32(off) = nv; s_sqrt_dirty = 1; return;
    case 0x2A0: case 0x2A4: case 0x2A8: case 0x2AC: case 0x2B4: return;   /* results are read-only */
    default: break;
    }
    IO32(off) = nv;
}

void sasr_io_write(u32 addr, u32 val, int size)
{
    sasr_advance(SASR_IO_CYCLES);
    if (addr >= 0x04100000u) { sasr_log_once(addr, "write to unknown I/O %08X", addr); return; }
    u32 off = addr & 0x00FFFFFFu;
    if (off >= 0x2000) { sasr_log_once(addr, "write%d %08X to unknown I/O %08X", size * 8, val, addr); return; }
    /* 3D: geometry FIFO and command ports are pure streams; handle them before the store. */
    if (off >= 0x400 && off < 0x600) {
        if (size != 4) sasr_log_once(addr, "GX write%d at %08X", size * 8, addr);
        if (off < 0x440) sasr_gx_fifo_write(val);
        else sasr_gx_port_write(addr & ~3u, val);
        return;
    }
    if (off >= 0x600 && off < 0x6A4) {          /* GXSTAT etc. */
        u32 sh = (off & 3u) * 8u;
        u32 mask = size == 4 ? 0xFFFFFFFFu : size == 2 ? (0xFFFFu << sh) : (0xFFu << sh);
        u32 v = size == 4 ? val : val << sh;
        if ((off & ~3u) == 0x600) {
            if (v & mask & 0x8000u) IO32(0x600) &= ~0x8000u;  /* ack matrix stack error */
            IO32(0x600) = (IO32(0x600) & ~(mask & 0xC0000000u)) | (v & mask & 0xC0000000u);
        }
        return;
    }
    u32 sh = (off & 3u) * 8u;
    u32 mask = size == 4 ? 0xFFFFFFFFu : size == 2 ? (0xFFFFu << sh) : (0xFFu << sh);
    io_write32(off & ~3u, size == 4 ? val : val << sh, mask);
}
