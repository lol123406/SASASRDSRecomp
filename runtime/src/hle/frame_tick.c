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
#include "sasr/video.h"
u32 sasr_vcount(void);
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

void O_02016788(Cpu *c);
void O_0205EB78(Cpu *c);
void O_02039290(Cpu *c);
void O_0203B2A0(Cpu *c);
void O_020392A0(Cpu *c);
void F_020D8474(Cpu *c);
void F_020D7DC4(Cpu *c);
void F_02043074(Cpu *c);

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

/* ---- 30 fps (g_sasr_half_rate). The game itself runs two logic steps per picture when the DS is behind, and
 * tells its render pass so (F_01FFF010's step count). Here the two steps stay one per VBlank, each with the
 * input of its own time: a tick without its render pass (geometry engine reset, state draw, scene loop, buffer
 * swap), then one that renders with the steps of both. Dual-screen 3D (menus) needs every pass, one per screen:
 * there the VBlank handler has started a display capture by now. */
int g_sasr_half_rate, g_sasr_frame_skip;
static int s_skip, s_skipped;
static u32 s_owed;

static void half_rate_begin(void)
{
    s_skip = g_sasr_half_rate && !s_skipped && sasr_vcount() >= 192u && !(IO32(0x64) >> 31);
    s_skipped = s_skip;
    g_sasr_frame_skip = s_skip;
}
void sasr_frame_skip_done(void) { g_sasr_frame_skip = 0; }
unsigned sasr_tick_owed_steps(void) { u32 n = s_owed; s_owed = 0; return n; }

/* The tick's own calls (by return address: loading loops inside a step call some of these too). */
void hle_tick_gx_reset(Cpu *c) { if (s_skip && c->ret == 0x0201688Du) return; O_02039290(c); }
void hle_tick_state_draw(Cpu *c) { if (s_skip && c->ret == 0x0201689Fu) return; O_0203B2A0(c); }
int sasr_tick_skip_scene(Cpu *c)
{
    if (!s_skip || c->ret != 0x020168A9u) return 0;
    s_owed += c->r[1];
    return 1;
}
/* F_020392A0: swap the buffers, wait for the VBlank, note its time, run what waits for it. Here without the swap. */
void hle_tick_swap(Cpu *c)
{
    if (!s_skip || c->ret != 0x020168CBu) { O_020392A0(c); return; }
    u32 obj = c->r[0], ret = c->ret;
    if (rd8(obj + 0x14u)) {                             /* one more VBlank asked for, as the original does */
        wr8(obj + 0x14u, 0);
        if (!rd32(obj + 0x18u)) { c->r[14] = c->ret = 0x020392EBu; F_020D8474(c); }
        wr32(obj + 0x18u, ~0u);
    }
    c->r[14] = c->ret = 0x020392C5u; F_020D8474(c);     /* OS_WaitVBlankIntr */
    c->r[14] = c->ret = 0x020392C9u; F_020D7DC4(c);     /* OS_GetTick */
    wr32(obj + 0x1Cu, c->r[0]);
    wr32(obj + 0x20u, c->r[1]);
    c->r[0] = rd32(0x027E018Cu);
    c->r[14] = c->ret = 0x020392D5u; F_02043074(c);
    c->r[14] = c->ret = ret;
}

void hle_frame_tick(Cpu *c)
{
    half_rate_begin();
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
