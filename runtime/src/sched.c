/* Hardware time and the event scheduler (video timing, timers). */
#include "sasr/runtime.h"
#include "sasr/video.h"
#include "sasr/sound.h"
#include "sasr/save.h"
#include "sasr/frame_tick.h"
#include "sasr/net.h"

#define NEVER (~(u64)0)

SasrPlatform g_sasr_platform;
static u64 s_now;
static u64 s_when[EV_COUNT];
static u64 s_next = NEVER;
static u32 s_line;              /* VCOUNT */
static u64 s_line_start;

void sasr_timer_overflow(int n);   /* io.c */

static void recompute_next(void)
{
    u64 m = NEVER;
    for (int i = 0; i < EV_COUNT; i++) if (s_when[i] < m) m = s_when[i];
    s_next = m;
}

void sasr_sched(SasrEvent ev, u64 when) { s_when[ev] = when; if (when < s_next) s_next = when; }
void sasr_unsched(SasrEvent ev) { s_when[ev] = NEVER; recompute_next(); }
u64 sasr_now(void) { return s_now; }
u32 sasr_vcount(void) { return s_line; }

static void on_vblank(void)
{
    IO16(0x004) |= 1u;
    if (IO16(0x004) & 8u) sasr_irq_raise(IRQ_VBLANK);
    sasr_gx_swap();
    sasr_dma_event(1);
    sasr_arm7_vblank();
    sasr_save_vblank();
    if (g_sasr_platform.vblank) g_sasr_platform.vblank(g_sasr_platform.user);
    sasr_frame_skip_done();
}

static void on_line(void)
{
    s_line = (s_line + 1) % SASR_LINES_PER_FRAME;
    s_line_start = s_when[EV_LINE];
    u16 stat = IO16(0x004) & ~2u;                       /* leave HBlank */
    if (s_line < 192) sasr_video_line((int)s_line);
    if (s_line == 192) { sasr_video_frame_done(); IO16(0x004) = stat; on_vblank(); stat = IO16(0x004); }
    if (s_line == SASR_LINES_PER_FRAME - 1) stat &= ~1u; /* VBlank flag clears on the last line */
    u32 cmp = ((stat >> 8) & 0xFFu) | ((stat & 0x80u) << 1);
    if (s_line == cmp) {
        stat |= 4u;
        if (stat & 0x20u) sasr_irq_raise(IRQ_VCOUNT);
    } else {
        stat &= ~4u;
    }
    IO16(0x004) = stat;
    IO16(0x006) = (u16)s_line;
    if (g_sasr_wm7_active) sasr_wm7_tick(s_line);   /* wireless service (wm7.c) */
    sasr_sched(EV_HBLANK, s_line_start + 1606u);
    s_when[EV_LINE] = s_line_start + SASR_CYCLES_PER_LINE;
}

static void on_hblank(void)
{
    IO16(0x004) |= 2u;
    if (IO16(0x004) & 0x10u) sasr_irq_raise(IRQ_HBLANK);
    if (s_line < 192) sasr_dma_event(2);
    s_when[EV_HBLANK] = NEVER;
}

void sasr_sched_init(void)
{
    s_now = 0;
    for (int i = 0; i < EV_COUNT; i++) s_when[i] = NEVER;
    s_line = 0;
    s_line_start = 0;
    s_when[EV_LINE] = SASR_CYCLES_PER_LINE;
    s_when[EV_HBLANK] = 1606u;
    recompute_next();
}

static void run_until(u64 target)
{
    while (s_next <= target) {
        u64 t = s_next;
        int ev = 0;
        for (int i = 0; i < EV_COUNT; i++) if (s_when[i] == t) { ev = i; break; }
        s_now = t;
        switch (ev) {
        case EV_LINE: on_line(); break;
        case EV_HBLANK: on_hblank(); break;
        case EV_SND_ALARM: s_when[ev] = NEVER; sasr_snd_alarm_event(); break;
        case EV_SND_FRAME: s_when[ev] = NEVER; sasr_snd_frame_event(); break;
        default: s_when[ev] = NEVER; sasr_timer_overflow(ev - EV_TIMER0); break;
        }
        recompute_next();
    }
    if (target > s_now) s_now = target;
}

int g_sasr_time_frozen;
void sasr_advance(u32 cycles) { if (!g_sasr_time_frozen) run_until(s_now + cycles); }

void sasr_idle(Cpu *c)
{
    /* Halt: wake when any enabled interrupt is requested (regardless of IME / CPSR.I). */
    double t0 = g_sasr_tick_log > 0 ? sasr_host_ms() : 0.0;
    while (!(IO32(0x210) & IO32(0x214))) {
        if (s_next == NEVER) sasr_panic("halt with no pending events: deadlock");
        run_until(s_next);
    }
    if (g_sasr_tick_log > 0) g_sasr_idle_ms += sasr_host_ms() - t0;
    sasr_irq_dispatch(c);
}
