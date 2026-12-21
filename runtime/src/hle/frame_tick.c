/* Frame tick hook (func_02016788, docs/ENGINE_MAP.md "Boot and the frame loop"): the game runs its
 * logic steps, then its render pass (first call F_0205EB78 ... scene loop F_01FFF010 ...). The
 * original always runs unchanged. Future home of the 120 Hz extra render pass
 * (docs/FRAME_INTERPOLATION.md).
 *
 * Measurement (g_sasr_tick_log = N > 0: one log line per N ticks): host time of the logic part
 * (tick entry to the render's first call) and of the render part (to the tick's end), each without
 * the time spent idle (sasr_idle: waits for interrupts, which include the platform frame handoff). */
#include "sasr/runtime.h"
#include "sasr/frame_tick.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

void O_02016788(Cpu *c);
void O_0205EB78(Cpu *c);

int g_sasr_tick_log;
double g_sasr_idle_ms;

static int s_in_tick;
static double s_render_at, s_render_idle;
static double s_logic, s_render, s_idle, s_worst_logic, s_worst_render, s_out, s_last_end, s_last_idle;
static u32 s_ticks, s_rendered;

double sasr_host_ms(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#endif
}

void hle_frame_tick(Cpu *c)
{
    if (g_sasr_tick_log <= 0) { O_02016788(c); return; }
    double t0 = sasr_host_ms(), i0 = g_sasr_idle_ms;
    if (s_last_end > 0.0) s_out += (t0 - s_last_end) - (i0 - s_last_idle);   /* busy between ticks */
    s_in_tick = 1;
    s_render_at = 0.0;
    O_02016788(c);
    s_in_tick = 0;
    double t1 = sasr_host_ms(), i1 = g_sasr_idle_ms;
    if (s_render_at > 0.0) {
        double lg = (s_render_at - t0) - (s_render_idle - i0), rd = (t1 - s_render_at) - (i1 - s_render_idle);
        s_logic += lg; s_render += rd;
        if (lg > s_worst_logic) s_worst_logic = lg;
        if (rd > s_worst_render) s_worst_render = rd;
        s_rendered++;
    }
    s_idle += i1 - i0;
    s_last_end = t1; s_last_idle = i1;
    if (++s_ticks >= (u32)g_sasr_tick_log) {
        double n = s_rendered ? (double)s_rendered : 1.0;
        SLOG_I("frame tick: logic %.2f ms (worst %.2f), render %.2f ms (worst %.2f), idle in tick %.2f ms, busy between ticks %.2f ms, per tick over %u ticks (%u rendered)",
               s_logic / n, s_worst_logic, s_render / n, s_worst_render, s_idle / (double)s_ticks, s_out / (double)s_ticks, s_ticks, s_rendered);
        s_logic = s_render = s_idle = s_worst_logic = s_worst_render = s_out = 0.0;
        s_ticks = s_rendered = 0;
    }
}

/* The render pass's first call. */
void hle_render_begin(Cpu *c)
{
    if (s_in_tick && s_render_at == 0.0) { s_render_at = sasr_host_ms(); s_render_idle = g_sasr_idle_ms; }
    O_0205EB78(c);
}
