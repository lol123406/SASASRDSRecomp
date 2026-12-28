/* Host (desktop) bring-up driver: boots the recompiled ARM9 code headless and reports progress.
 * Usage: sasr_host <rom.nds> [-v] [-regs] [-frames N] [-dump F1,F2,... | -dumpevery N] [-dumpdir DIR]
 *        [-input F:KEY[:DUR],...] [-window | -glhidden] [-scale N | -lines N] [-nothrottle] [-hide E:MASK] [-clearbd E]
 *        [-wav FILE] [-noaudio] [-nointerp] [-snddump N] [-apk PATH | -noapk] [-hq MASK]
 * -apk: the official Android APK (file or folder; default: the ROM's folder) for its high quality
 * assets (sasr/hq.h); -hq MASK overrides the asset switches (bit 0 tracks, 1 racers, 2 audio).
 * -wav writes the mixed sound to a 16-bit stereo WAV (48 kHz); -window plays it live (waveOut) unless -noaudio.
 * -window opens the GL preview (keys in win_gl.c); -glhidden renders GL offscreen so dumps also
 * write frame_N_gl.bmp (the GPU composite).
 * Dumps are BMPs of both screens stacked (top screen first), named frame_NNNNNN.bmp. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include "sasr/portcfg.h"
#include "sasr/runtime.h"
#include "sasr/video.h"
#include "sasr/gx.h"
#include "sasr/gx_interp.h"
#include "sasr/frame_tick.h"
#include "sasr/fidelity.h"
#include "sasr/cheats.h"
#include "sasr/inscript.h"
#include "sasr/touchpad.h"
#include "sasr/romfs.h"
#include "sasr/save.h"
#include "sasr/apk.h"
#include "sasr/hq.h"
#include "sasr/scene_light.h"
#include "sasr/shiny.h"
#include "sasr/net.h"
#include "win_gl.h"
#include "audio_win.h"
#include "sasr/sound.h"
#include "../gl/gl_renderer.h"

u64 sasr_gx_stat_commands(void);
u64 sasr_gx_stat_swaps(void);
void sasr_prof_report(int top, int reset);
static long s_prof_a, s_prof_b;
static int s_rep_log;

static long s_frames, s_max_frames = -1;
static int s_dump_regs;
static long s_regs_lo = -1, s_regs_hi = -1;     /* -regsrange A:B: log the registers every frame in [A, B] */
static long s_dump_list[64];
static int s_ndump;
static long s_dump_every;
static const char *s_dump_dir = "build/frames";

static int s_dump3d, s_dump_polys = 6;     /* -dump3d: raw 3D buffer + the first s_dump_polys polygons (-dumppolys N) */
static float s_cut[4][4];        /* -cutout: simulated display cutouts, window px */
static int s_ncut;
static int s_gl, s_gl_visible = 1, s_gl_scale = 3, s_gl_lines, s_throttle = 1, s_win_w = 1280, s_win_h = 720;

static void write_bmp(const char *path, const u32 *px, int w, int h)
{
    FILE *f = fopen(path, "wb");
    if (!f) { SLOG_W("cannot write %s", path); return; }
    unsigned char hdr[54] = { 'B', 'M' };
    unsigned size = 54u + (unsigned)(w * h * 4);
    #define PUT32(o, v) do { hdr[o] = (unsigned char)(v); hdr[o + 1] = (unsigned char)((v) >> 8); hdr[o + 2] = (unsigned char)((v) >> 16); hdr[o + 3] = (unsigned char)((v) >> 24); } while (0)
    PUT32(2, size); PUT32(10, 54u); PUT32(14, 40u); PUT32(18, (unsigned)w); PUT32(22, (unsigned)(-h));
    #undef PUT32
    hdr[26] = 1; hdr[28] = 32;
    fwrite(hdr, 1, sizeof hdr, f);
    for (int i = 0; i < w * h; i++) {
        u32 p = px[i];
        unsigned char b[4] = { (unsigned char)(p >> 16), (unsigned char)(p >> 8), (unsigned char)p, 255 };
        fwrite(b, 1, 4, f);
    }
    fclose(f);
}

/* The raw 3D buffer: colour where alpha > 0, magenta where nothing was drawn. */
static void dump_3d(long n)
{
    static u32 px[SASR_SCREEN_W * SASR_SCREEN_H];
    for (int y = 0; y < SASR_SCREEN_H; y++) {
        const u32 *l = sasr_raster3d_line(y);
        for (int x = 0; x < SASR_SCREEN_W; x++) {
            u32 c = l[x];
            if (!((c >> 18) & 31u)) { px[y * SASR_SCREEN_W + x] = 0xFF00FFu; continue; }
            u32 r = (c & 63u) << 2, g = ((c >> 6) & 63u) << 2, b = ((c >> 12) & 63u) << 2;
            px[y * SASR_SCREEN_W + x] = r | (g << 8) | (b << 16);
        }
    }
    char path[512];
    snprintf(path, sizeof path, "%s/frame_%06ld_3d.bmp", s_dump_dir, n);
    write_bmp(path, px, SASR_SCREEN_W, SASR_SCREEN_H);
}

static void dump_gl(long n, const char *kind)
{
    int w, h;
    sasr_win_size(&w, &h);
    u32 *px = malloc((size_t)w * (size_t)h * 4u);
    if (!px) return;
    sasr_glr_read(px, w, h);
    char path[512];
    snprintf(path, sizeof path, "%s/frame_%06ld_%s.bmp", s_dump_dir, n, kind);
    write_bmp(path, px, w, h);
    free(px);
}

static void dump_frame(long n)
{
    if (s_dump3d) {
        dump_3d(n);
        extern u32 g_sasr_r3d_pixels, g_sasr_r3d_depthfail;
        const SasrGxFrame *F = sasr_gx_render_frame();
        SLOG_I("3D frame: %u polys, %u pixels written, %u depth-rejected, swap %u, DISP3DCNT %04X CLEAR %08X/%04X",
               F->npoly, g_sasr_r3d_pixels, g_sasr_r3d_depthfail, F->swap_param, IO16(0x060), IO32(0x350), IO16(0x354));
        extern int g_sasr_r3d_probe_poly;
        extern u32 g_sasr_r3d_probe_info[8];
        SLOG_I("  probe pixel: poly %d vtx %06X out %06X a %u st %d,%d", g_sasr_r3d_probe_poly, g_sasr_r3d_probe_info[0],
               g_sasr_r3d_probe_info[1], g_sasr_r3d_probe_info[2], (s32)g_sasr_r3d_probe_info[3], (s32)g_sasr_r3d_probe_info[4]);
        SLOG_I("  POWCNT %04X (engine A on %s)", IO16(0x304), (IO16(0x304) >> 15) & 1 ? "top" : "bottom");
        for (u32 k = 0; k < F->npoly && k < (u32)s_dump_polys; k++) {
            u32 i = s_dump_polys < 50 && k == 0 && g_sasr_r3d_probe_poly >= 0 ? (u32)g_sasr_r3d_probe_poly : k;
            const SasrGxPoly *P = &F->poly[i];
            const SasrGxVertex *v = &F->vtx[P->first];
            float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
            for (u32 j = 0; j < P->count; j++) {
                const SasrGxVertex *q = &v[j];
                float sx = ((float)q->x / (float)q->w + 1.0f) * 0.5f * (float)(P->vp[2] - P->vp[0] + 1) + P->vp[0];
                float sy = 192.0f - (((float)q->y / (float)q->w + 1.0f) * 0.5f * (float)(P->vp[3] - P->vp[1] + 1) + P->vp[1]);
                if (sx < bx0) bx0 = sx; if (sx > bx1) bx1 = sx; if (sy < by0) by0 = sy; if (sy > by1) by1 = sy;
            }
            SLOG_I("  poly %u: n %u box %.1f,%.1f-%.1f,%.1f fmt %u tex %05X %ux%u pltt %04X a %u id %u attr %08X w %d rgb %u %u %u flags %02X",
                   i, P->count, bx0, by0, bx1, by1, (P->tex >> 26) & 7u, (P->tex & 0xFFFFu) << 3, 8u << ((P->tex >> 20) & 7u),
                   8u << ((P->tex >> 23) & 7u), P->pltt, (P->attr >> 16) & 31u, (P->attr >> 24) & 63u, P->attr, v->w,
                   v->r, v->g, v->b, P->flags);
        }
    }
    char path[512];
    snprintf(path, sizeof path, "%s/frame_%06ld.bmp", s_dump_dir, n);
    FILE *f = fopen(path, "wb");
    if (!f) { SLOG_W("cannot write %s", path); return; }
    const int w = SASR_SCREEN_W, h = SASR_SCREEN_H * 2;
    unsigned char hdr[54] = { 'B', 'M' };
    unsigned size = 54u + (unsigned)(w * h * 4);
    #define PUT32(o, v) do { hdr[o] = (unsigned char)(v); hdr[o + 1] = (unsigned char)((v) >> 8); hdr[o + 2] = (unsigned char)((v) >> 16); hdr[o + 3] = (unsigned char)((v) >> 24); } while (0)
    PUT32(2, size); PUT32(10, 54u); PUT32(14, 40u); PUT32(18, (unsigned)w); PUT32(22, (unsigned)(-h));
    hdr[26] = 1; hdr[28] = 32;
    #undef PUT32
    fwrite(hdr, 1, sizeof hdr, f);
    int top = sasr_video_top_engine();
    for (int s = 0; s < 2; s++) {
        const u32 *fb = sasr_video_frame(s == 0 ? top : !top);
        for (int i = 0; i < SASR_SCREEN_W * SASR_SCREEN_H; i++) {
            u32 p = fb[i];
            unsigned char px[4] = { (unsigned char)(p >> 16), (unsigned char)(p >> 8), (unsigned char)p, 255 };
            fwrite(px, 1, 4, f);
        }
    }
    fclose(f);
}
static clock_t s_t0;
static volatile long s_wd_frames;     /* hang watchdog (Windows) */
static long s_snd_dump_at = -1;       /* -snddump N: sound channel state at frame N */
static long s_hash_every, s_state_dump_at = -1, s_oam_log_at = -1;

static long s_hq_flip_at = -1;

static int dump_wanted(void)
{
    if (s_dump_every > 0 && s_frames % s_dump_every == 0) return 1;
    for (int i = 0; i < s_ndump; i++) if (s_dump_list[i] == s_frames) return 1;
    return 0;
}
/* 120 fps: _gl = the frame's first picture (the only one at 60 fps), _gl2 = the second. */
static int s_two;
static void on_first_picture(void) { s_two = 1; if (dump_wanted()) dump_gl(s_frames, "gl"); }

static void on_vblank(void *user)
{
    (void)user;
    g_sasr_cheats_frame = ++s_frames;
    if (s_frames == s_hq_flip_at) {       /* debug: flip the APK music switch mid-run */
        int id = SASR_CFG_HQ + SASR_HQ_AUDIO;
        sasr_portcfg_set(id, !sasr_portcfg_get(id));
        SLOG_I("frame %ld: APK music switch -> %d", s_frames, sasr_portcfg_get(id));
    }
#ifdef _WIN32
    s_wd_frames = s_frames;
#endif
    if (s_hash_every > 0 && s_frames % s_hash_every == 0) sasr_state_hash_log(s_frames);
    if (s_state_dump_at == s_frames) sasr_state_dump("build/state_host.bin");
    { extern int g_sasr_minimap_log; static int mm_mode = -2; if (mm_mode == -2) mm_mode = g_sasr_minimap_log;
      if (mm_mode == 2) g_sasr_minimap_log = (s_oam_log_at == s_frames + 1) ? -1 : 2; }   /* -mmlog 2: dump with -oamlog */
    g_sasr_video_anchor_frame = s_frames;
    if (s_oam_log_at == s_frames) {
        g_sasr_video_oam_log = 1;   /* engine A: logged by the anchor grouping (with groups) */
        for (int i = 0; i < 128; i++) {   /* engine B: raw, every OBJ not disabled */
            const u8 *o = g_oam + 0x400 + i * 8;
            u16 a0 = (u16)(o[0] | o[1] << 8), a1 = (u16)(o[2] | o[3] << 8), a2 = (u16)(o[4] | o[5] << 8);
            if (!(a0 & 0x100u) && (a0 & 0x200u)) continue;
            SLOG_I("oam e1 #%3d attr %04X %04X %04X  x %3d y %3d", i, a0, a1, a2, a1 & 511u, a0 & 255u);
        }
    }
    if (s_rep_log) {
        static u32 last, run;
        u32 no = sasr_gx_render_frame()->frame_no;
        if (no == last) run++;
        else { if (run > 1) SLOG_I("no new 3D list for %u frames up to frame %ld", run, s_frames); run = 0; }
        last = no;
    }
    if (s_prof_a) {         /* -profframes A:B: where the guest spends emulated time, polls by loop branch */
        if (s_frames == s_prof_a) sasr_prof_report(0, 1);
        if (s_frames == s_prof_b) { SLOG_I("poll profile of frames %ld-%ld:", s_prof_a, s_prof_b); sasr_prof_report(24, 1); }
    }
    if (s_frames % 60 == 0 && !s_prof_a) {
        double sec = (double)(clock() - s_t0) / CLOCKS_PER_SEC;
        SLOG_I("frame %ld (%.1f fps host), gx cmds %llu, swaps %llu", s_frames, s_frames / (sec > 0 ? sec : 1),
               (unsigned long long)sasr_gx_stat_commands(), (unsigned long long)sasr_gx_stat_swaps());
        sasr_prof_report(5, 1);
        extern u32 g_sasr_gx_stat[5];
        SLOG_I("  3D: last list %u polys; since last report submitted %u, far-drop %u, clipped %u, culled %u, RAM-full drops %u",
               sasr_gx_render_frame()->npoly, g_sasr_gx_stat[0], g_sasr_gx_stat[1], g_sasr_gx_stat[2], g_sasr_gx_stat[3], g_sasr_gx_stat[4]);
        memset(g_sasr_gx_stat, 0, sizeof g_sasr_gx_stat);
    }
    if ((s_dump_regs && s_frames % 300 == 0) || (s_frames >= s_regs_lo && s_frames <= s_regs_hi)) {
        SLOG_I("frame %ld CAPCNT %08X", s_frames, IO32(0x064));
        SLOG_I("regs: DISPCNT A %08X B %08X  POWCNT %04X  3DCNT %04X  BRIGHT A %04X B %04X  VRAMCNT %02X %02X %02X %02X %02X %02X %02X %02X %02X",
               IO32(0x000), IO32(0x1000), IO16(0x304), IO16(0x060), IO16(0x06C), IO16(0x106C), g_io[0x240], g_io[0x241],
               g_io[0x242], g_io[0x243], g_io[0x244], g_io[0x245], g_io[0x246], g_io[0x248], g_io[0x249]);
        SLOG_I("      BGCNT A %04X %04X %04X %04X  B %04X %04X %04X %04X  BLD A %04X %04X  B %04X %04X", IO16(8), IO16(10),
               IO16(12), IO16(14), IO16(0x1008), IO16(0x100A), IO16(0x100C), IO16(0x100E), IO16(0x50), IO16(0x52),
               IO16(0x1050), IO16(0x1052));
    }
    sasr_host_wav_pump();
    if (s_snd_dump_at == s_frames) sasr_snd_debug_dump();
    {
        u32 keys = 0;
        int touch = 0, tx = 0, ty = 0;
        sasr_inscript_apply(s_frames, &keys, &touch, &tx, &ty);
        g_sasr_keys = keys;
        g_sasr_touch_x = tx; g_sasr_touch_y = ty; g_sasr_touch_down = touch;
    }
    if (s_gl) {
        int touch, tx, ty;
        u32 k = sasr_win_keys(&touch, &tx, &ty);
        g_sasr_keys |= k;
        if (touch && !g_sasr_touch_down) { g_sasr_touch_down = 1; g_sasr_touch_x = tx; g_sasr_touch_y = ty; }
        s_two = 0;
        g_sasr_win_first = on_first_picture;
        if (!sasr_win_frame(s_throttle, !g_sasr_frame_skip)) { SLOG_I("window closed at frame %ld", s_frames); exit(0); }
    }
    {
        /* On-screen touch controls: a scripted finger (Px.y, thousandths of the output), then the
         * controls' DS keys (the window's mouse finger arrives through win_gl.c). */
        static int s_script_finger;
        int px, py;
        SasrTouchState st;
        sasr_touchpad_get(&st);
        if (sasr_inscript_pointer(s_frames, &px, &py) && st.W > 0) {
            float x = (float)px * (float)st.W / 1000.0f, y = (float)py * (float)st.H / 1000.0f;
            if (s_script_finger) sasr_touchpad_pointer(9, SASR_TP_PTR_MOVE, x, y);
            else s_script_finger = sasr_touchpad_pointer(9, SASR_TP_PTR_DOWN, x, y);
        } else if (s_script_finger) {
            sasr_touchpad_pointer(9, SASR_TP_PTR_UP, 0.0f, 0.0f);
            s_script_finger = 0;
        }
        g_sasr_keys |= sasr_touchpad_keys();
    }
    if (dump_wanted()) { dump_frame(s_frames); if (s_gl) dump_gl(s_frames, s_two ? "gl2" : "gl"); }
    if (s_max_frames >= 0 && s_frames >= s_max_frames) {
        SLOG_I("reached %ld frames, exiting", s_frames);
        exit(0);
    }
}

#include <signal.h>
void sasr_trace_dump(int n);
extern Cpu *g_cpu;
static void on_crash(int sig)
{
    SLOG_E("host signal %d", sig);
    sasr_trace_dump(32);
    if (g_cpu)
        for (int i = 0; i < 16; i += 4)
            SLOG_E("  r%-2d %08X  r%-2d %08X  r%-2d %08X  r%-2d %08X", i, g_cpu->r[i], i + 1, g_cpu->r[i + 1],
                   i + 2, g_cpu->r[i + 2], i + 3, g_cpu->r[i + 3]);
    _Exit(128 + sig);
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static LONG CALLBACK on_seh(EXCEPTION_POINTERS *ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code < 0x80000000u) return EXCEPTION_CONTINUE_SEARCH;   /* informational (debug strings etc.) */
    HMODULE mod = GetModuleHandleA(NULL);
    SLOG_E("host exception %08lX at %p (exe+0x%llx)", (unsigned long)code, ep->ExceptionRecord->ExceptionAddress,
           (unsigned long long)((char *)ep->ExceptionRecord->ExceptionAddress - (char *)mod));
    if (code == EXCEPTION_ACCESS_VIOLATION)
        SLOG_E("  access %s %p", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
               (void *)ep->ExceptionRecord->ExceptionInformation[1]);
    on_crash(11);
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

#ifdef _WIN32
/* Hang watchdog: if no VBlank arrives for 5 s, sample the game thread's instruction pointer
 * (exe-relative; symbolize with llvm-symbolizer --obj=sasr_host.exe) a few times, then exit. */
static HANDLE s_main_thread;

static DWORD WINAPI watchdog(LPVOID arg)
{
    (void)arg;
    long last = -1;
    int still = 0;
    for (;;) {
        Sleep(1000);
        long f = s_wd_frames;
        if (f != last) { last = f; still = 0; continue; }
        if (++still < 5) continue;
        HMODULE mod = GetModuleHandleA(NULL);
        SLOG_E("watchdog: no frame for %d s at frame %ld; game thread samples:", still, f);
        for (int i = 0; i < 8; i++) {
            CONTEXT ctx;
            memset(&ctx, 0, sizeof ctx);
            ctx.ContextFlags = CONTEXT_CONTROL;
            SuspendThread(s_main_thread);
            if (GetThreadContext(s_main_thread, &ctx))
                SLOG_E("  rip exe+0x%llx", (unsigned long long)((char *)(uintptr_t)ctx.Rip - (char *)mod));
            ResumeThread(s_main_thread);
            Sleep(37);
        }
        sasr_snd_debug_dump();
        _Exit(3);
    }
    return 0;
}
#endif

static float s_interp_at;
static int plan_at(float *t, int max) { (void)max; t[0] = 0.0f; t[1] = s_interp_at; return 2; }

int main(int argc, char **argv)
{
#ifdef _WIN32
    AddVectoredExceptionHandler(1, on_seh);
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &s_main_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
    CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
#endif
    signal(SIGSEGV, on_crash);
    signal(SIGILL, on_crash);
    signal(SIGFPE, on_crash);
    const char *path = NULL, *wav = NULL, *mods = NULL, *portdata = NULL, *save = NULL, *cfg = NULL, *apk = NULL, *lightdir = NULL;
    const char *netcfg = NULL, *netpeers[8];
    int n_netpeers = 0, netport = 0, netid = 0;
    int light = -1, shiny = -1, night = 0, bloom = -1, msaa = -1, aniso = -1, res3d = 0;
    int audio = 1, hq_mask = -1, fps120 = -1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) g_sasr_log_level = SASR_LOG_DEBUG;
        else if (!strcmp(argv[i], "-regs")) s_dump_regs = 1;
        else if (!strcmp(argv[i], "-regsrange") && i + 1 < argc) {
            char *e;
            s_regs_lo = strtol(argv[++i], &e, 10);
            s_regs_hi = *e ? strtol(e + 1, NULL, 10) : s_regs_lo;
        }
        else if (!strcmp(argv[i], "-dump3d")) s_dump3d = 1;
        else if (!strcmp(argv[i], "-exp") && i + 1 < argc) g_sasr_glr_exp = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-nowidesrc")) g_sasr_wide_src = 0;
        else if (!strcmp(argv[i], "-light") && i + 1 < argc) light = atoi(argv[++i]);   /* scene lighting 0-2 (F8) */
        else if (!strcmp(argv[i], "-msaa") && i + 1 < argc) msaa = atoi(argv[++i]);     /* 0, 2, 4 samples */
        else if (!strcmp(argv[i], "-aniso") && i + 1 < argc) aniso = atoi(argv[++i]);   /* 0, 2, 4, 8, 16 */
        else if (!strcmp(argv[i], "-res3d") && i + 1 < argc) res3d = atoi(argv[++i]);   /* 3D size divisor 1, 2, 4 (VIDEO > 3D RESOLUTION) */
        else if (!strcmp(argv[i], "-bloom") && i + 1 < argc) bloom = atoi(argv[++i]);   /* glow in races, percent (VIDEO > BLOOM = 80) */
        else if (!strcmp(argv[i], "-night")) night = 1;       /* MOOD NIGHT, with -light 1 or 2 */
        else if (!strcmp(argv[i], "-shiny") && i + 1 < argc) shiny = atoi(argv[++i]);   /* shiny mode: sum of 1 racer shadows, 2 track shadows, 4 reflections, 8 filtered (F9) */
        else if (!strcmp(argv[i], "-lightdiv") && i + 1 < argc) g_sasr_light_div = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-lightbench")) { g_sasr_light_bench = 1; light = 2; }
        else if (!strcmp(argv[i], "-lightdir") && i + 1 < argc) lightdir = argv[++i];
        else if (!strcmp(argv[i], "-lightpick") && i + 1 < argc) g_sasr_glr_pick = argv[++i];        /* F:X,Y;... -> world positions */
        else if (!strcmp(argv[i], "-dbgitem") && i + 1 < argc) g_sasr_cheats.item = atoi(argv[++i]);   /* sasr/cheats.h */
        else if (!strcmp(argv[i], "-dbgrainbow")) g_sasr_cheats.rainbow = 1;
        else if (!strcmp(argv[i], "-dbgdrive")) g_sasr_cheats.drive = 1;       /* autopilot along the AI racers' trail */
        else if (!strcmp(argv[i], "-camrec") && i + 1 < argc) g_sasr_cheats.cam_rec = argv[++i];               /* sasr/cheats.h */
        else if (!strcmp(argv[i], "-camplay") && i + 2 < argc) { g_sasr_cheats.cam_play = argv[++i]; g_sasr_cheats.cam_from = atol(argv[++i]); }
        else if (!strcmp(argv[i], "-camsection") && i + 1 < argc) g_sasr_cheats.cam_section = atoi(argv[++i]) + 1;
        else if (!strcmp(argv[i], "-dbgtrack") && i + 1 < argc) snprintf(g_sasr_cheats.track, sizeof g_sasr_cheats.track, "%s", argv[++i]);
        else if (!strcmp(argv[i], "-fidelity") && i + 1 < argc) sasr_fidelity_set(atoi(argv[++i]));   /* 1 = high fidelity scene */
        else if (!strcmp(argv[i], "-fidlog") && i + 1 < argc) g_sasr_fidelity_log = atoi(argv[++i]);  /* scene culling stats every N frames */
        else if (!strcmp(argv[i], "-ticklog") && i + 1 < argc) g_sasr_tick_log = atoi(argv[++i]);     /* frame tick logic/render ms every N ticks */
        else if (!strcmp(argv[i], "-fidparts") && i + 1 < argc) {   /* level 1 with only some parts: 1 sections 2 LOD 4 radius 8 distance 16 budget */
            int m = atoi(argv[++i]);
            sasr_fidelity_set(1);
            if (!(m & 1)) g_sasr_fidelity.all_sections = 0;
            if (!(m & 2)) g_sasr_fidelity.max_lod = 0;
            if (!(m & 4)) g_sasr_fidelity.radius_grow = 4096;
            if (!(m & 8)) g_sasr_fidelity.draw_dist = 4096;
            if (!(m & 16)) g_sasr_fidelity.geom_budget = 1;
        }
        else if (!strcmp(argv[i], "-mmlog") && i + 1 < argc) { extern int g_sasr_minimap_log; g_sasr_minimap_log = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "-cardlog")) { extern int g_sasr_card_log; g_sasr_card_log = 1; }
        else if (!strcmp(argv[i], "-dumppolys") && i + 1 < argc) { s_dump3d = 1; s_dump_polys = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "-window")) s_gl = 1;
        else if (!strcmp(argv[i], "-glhidden")) { s_gl = 1; s_gl_visible = 0; s_throttle = 0; }
        else if (!strcmp(argv[i], "-profframes") && i + 1 < argc) sscanf(argv[++i], "%ld:%ld", &s_prof_a, &s_prof_b);
        else if (!strcmp(argv[i], "-sdkverify")) { extern int g_sasr_sdk_native; g_sasr_sdk_native = 2; }
        else if (!strcmp(argv[i], "-pollcycles") && i + 1 < argc) g_sasr_poll_cycles = (u32)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-iocycles") && i + 1 < argc) g_sasr_io_cycles = (u32)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-replog")) s_rep_log = 1;     /* stretches of frames without a new 3D list (the picture stands still) */
        else if (!strcmp(argv[i], "-nosdknative")) { extern int g_sasr_sdk_native; g_sasr_sdk_native = 0; }
        else if (!strcmp(argv[i], "-nothrottle")) s_throttle = 0;
        else if (!strcmp(argv[i], "-hash") && i + 1 < argc) s_hash_every = atol(argv[++i]);   /* state hash every N frames */
        else if (!strcmp(argv[i], "-statedump") && i + 1 < argc) s_state_dump_at = atol(argv[++i]);
        else if (!strcmp(argv[i], "-oamlog") && i + 1 < argc) s_oam_log_at = atol(argv[++i]);
        else if (!strcmp(argv[i], "-anchorwatch")) g_sasr_video_anchor_watch = 1;   /* log HUD OBJs that change anchor, cutout shift changes */
        else if (!strcmp(argv[i], "-divlog") && i + 1 < argc) g_sasr_div_log = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-fixedrtc")) g_sasr_rtc_fixed = 1767268800u;                /* 2026-01-01 12:00 UTC */
        else if (!strcmp(argv[i], "-hide") && i + 1 < argc) {      /* debug: -hide E:MASK (E 0=A 1=B) */
            const char *a = argv[++i];
            g_sasr_video_layout[a[0] == '1' || a[0] == 'B'].hide = (u32)strtoul(a + 2, NULL, 0);
        }
        else if (!strcmp(argv[i], "-clearbd") && i + 1 < argc) { const char *a = argv[++i]; g_sasr_video_layout[a[0] == '1' || a[0] == 'B'].clear_backdrop = 1; }
        else if (!strcmp(argv[i], "-scale") && i + 1 < argc) s_gl_scale = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-winsize") && i + 1 < argc) {   /* output size WxH (other device aspects) */
            const char *v = argv[++i];
            s_win_w = atoi(v);
            const char *x = strchr(v, 'x');
            s_win_h = x ? atoi(x + 1) : s_win_h;
            if (s_win_w < 256 || s_win_h < 192) { s_win_w = 1280; s_win_h = 720; }
        }
        else if (!strcmp(argv[i], "-lines") && i + 1 < argc) s_gl_lines = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-cutout") && i + 1 < argc && s_ncut < 4) {   /* simulated camera hole x0,y0,x1,y1 (window px) */
            int v[4] = { 0 };
            if (sscanf(argv[++i], "%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3]) == 4)
                for (int k = 0; k < 4; k++) s_cut[s_ncut][k] = v[k];
            s_ncut++;
        }
        else if (!strcmp(argv[i], "-input") && i + 1 < argc) { if (!sasr_inscript_parse(argv[++i])) return 2; }
        else if (!strcmp(argv[i], "-dumpevery") && i + 1 < argc) s_dump_every = atol(argv[++i]);
        else if (!strcmp(argv[i], "-dumpdir") && i + 1 < argc) s_dump_dir = argv[++i];
        else if (!strcmp(argv[i], "-dump") && i + 1 < argc) {
            for (char *t = strtok(argv[++i], ","); t && s_ndump < 64; t = strtok(NULL, ",")) s_dump_list[s_ndump++] = atol(t);
        }
        else if (!strcmp(argv[i], "-frames") && i + 1 < argc) s_max_frames = atol(argv[++i]);
        else if (!strcmp(argv[i], "-mods") && i + 1 < argc) mods = argv[++i];
        else if (!strcmp(argv[i], "-nomods")) mods = "";
        else if (!strcmp(argv[i], "-portdata") && i + 1 < argc) portdata = argv[++i];
        else if (!strcmp(argv[i], "-noportdata")) portdata = "";
        else if (!strcmp(argv[i], "-save") && i + 1 < argc) save = argv[++i];
        else if (!strcmp(argv[i], "-nosave")) save = "";
        else if (!strcmp(argv[i], "-cfg") && i + 1 < argc) cfg = argv[++i];   /* port settings file */
        /* Local multiplayer (sasr/net.h): -netcfg FILE (MAC, port, peers; default: a random MAC each
         * run), -netpeer HOST[:PORT] (repeatable), -netport N (discovery port), -netid N (second
         * instance on one PC: a different MAC). */
        else if (!strcmp(argv[i], "-netcfg") && i + 1 < argc) netcfg = argv[++i];
        else if (!strcmp(argv[i], "-netpeer") && i + 1 < argc) { if (n_netpeers < 8) netpeers[n_netpeers++] = argv[++i]; else i++; }
        else if (!strcmp(argv[i], "-netport") && i + 1 < argc) netport = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-netid") && i + 1 < argc) netid = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-nocfg")) cfg = "";
        else if (!strcmp(argv[i], "-apk") && i + 1 < argc) apk = argv[++i];
        else if (!strcmp(argv[i], "-noapk")) apk = "";
        else if (!strcmp(argv[i], "-hq") && i + 1 < argc) hq_mask = (int)strtol(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "-hqflip") && i + 1 < argc) s_hq_flip_at = atol(argv[++i]);   /* flip APK music at frame F */
        else if (!strcmp(argv[i], "-interplog") && i + 1 < argc) g_sasr_interp_log = atoi(argv[++i]);     /* statistics every N lists */
        else if (!strcmp(argv[i], "-interptest")) g_sasr_interp_test = 1;
        else if (!strcmp(argv[i], "-interpat") && i + 1 < argc) { s_interp_at = (float)atof(argv[++i]); g_sasr_interp_plan = plan_at; }  /* second picture at T, not 0.5 */
        else if (!strcmp(argv[i], "-interpdump") && i + 1 < argc) g_sasr_interp_dump = atol(argv[++i]);  /* log 3D list N */
        else if (!strcmp(argv[i], "-fps120")) fps120 = 1;        /* as on a 120 Hz display */
        else if (!strcmp(argv[i], "-fps60")) fps120 = 0;
        else if (!strcmp(argv[i], "-fps30")) fps120 = 2;
        else if (!strcmp(argv[i], "-ds2dref")) g_sasr_video_ref = 1;
        else if (!strcmp(argv[i], "-wav") && i + 1 < argc) wav = argv[++i];
        else if (!strcmp(argv[i], "-noaudio")) audio = 0;
        else if (!strcmp(argv[i], "-nointerp")) g_sasr_audio_interp = 0;
        else if (!strcmp(argv[i], "-snddump") && i + 1 < argc) s_snd_dump_at = atol(argv[++i]);
        else path = argv[i];
    }
    /* Dumps write sasr_video_frame for every screen, split or not. */
    g_sasr_video_keep_frames = s_ndump > 0 || s_dump_every > 0;
    if (!path) { fprintf(stderr, "usage: %s <rom.nds> [-v] [-frames N]\n", argv[0]); return 2; }
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *rom = malloc((size_t)size);
    if (!rom || fread(rom, 1, (size_t)size, f) != (size_t)size) { fprintf(stderr, "read failed\n"); return 1; }
    fclose(f);
    setvbuf(stderr, NULL, _IONBF, 0);
    /* Mod folder (files replacing ROM files by NitroFS path): -mods DIR, default <ROM folder>/mods. */
    char mods_default[1024];
    if (!mods) {
        const char *slash = strrchr(path, '/'), *bs = strrchr(path, '\\');
        if (bs > slash) slash = bs;
        snprintf(mods_default, sizeof mods_default, "%.*smods", slash ? (int)(slash - path + 1) : 0, path);
        mods = mods_default;
    }
    /* Built-in port data (the port's menus, scripts/ui/build_fe.py --out build/portdata; the APK
     * carries the same files): -portdata DIR, -noportdata; default <exe folder>/../portdata in a
     * visible window only, so headless input scripts keep the original menus. Applied first, the
     * mod folder goes on top. */
    char portdata_default[1024];
    if (!portdata) {
        portdata = "";
        if (s_gl && s_gl_visible) {
            const char *slash = strrchr(argv[0], '/'), *bs = strrchr(argv[0], '\\');
            if (bs > slash) slash = bs;
            snprintf(portdata_default, sizeof portdata_default, "%.*s../portdata", slash ? (int)(slash - argv[0] + 1) : 0, argv[0]);
            portdata = portdata_default;
        }
    }
    {
        size_t rsize = (size_t)size;
        if (*portdata) sasr_romfs_apply_overrides(&rom, &rsize, portdata);
        sasr_romfs_apply_overrides(&rom, &rsize, mods);
        size = (long)rsize;
    }

    /* Save file (raw .sav, emulator-compatible): -save FILE, -nosave; default <ROM name>.sav next to
     * the ROM in a visible window, blank and not persisted in headless runs (input scripts assume a
     * fresh save). */
    char save_default[1024];
    if (!save) {
        save = "";
        if (s_gl && s_gl_visible) {
            const char *dot = strrchr(path, '.'), *slash = strrchr(path, '/'), *bs = strrchr(path, '\\');
            if (bs > slash) slash = bs;
            int n = dot && dot > slash ? (int)(dot - path) : (int)strlen(path);
            snprintf(save_default, sizeof save_default, "%.*s.sav", n, path);
            save = save_default;
        }
    }
    if (sasr_save_open(save)) atexit(sasr_save_flush);
    /* Port settings (video, controller map; sasr/portcfg.h): -cfg FILE, -nocfg; default <ROM name>.cfg
     * next to the ROM in a visible window, defaults (not persisted) in headless runs. */
    char cfg_default[1024];
    if (!cfg) {
        cfg = "";
        if (s_gl && s_gl_visible) {
            const char *dot = strrchr(path, '.'), *slash = strrchr(path, '/'), *bs = strrchr(path, '\\');
            if (bs > slash) slash = bs;
            int n = dot && dot > slash ? (int)(dot - path) : (int)strlen(path);
            snprintf(cfg_default, sizeof cfg_default, "%.*s.cfg", n, path);
            cfg = cfg_default;
        }
    }
    g_sasr_video_apply = sasr_glr_apply_settings;
    if (cfg[0]) sasr_portcfg_load(cfg);
    /* Official Android APK (high quality assets): -apk PATH, -noapk; default the ROM's folder. */
    char apk_default[1024];
    if (!apk) {
        const char *slash = strrchr(path, '/'), *bs = strrchr(path, '\\');
        if (bs > slash) slash = bs;
        snprintf(apk_default, sizeof apk_default, "%.*s", slash ? (int)(slash - path) : 1, slash ? path : ".");
        apk = apk_default;
    }
    if (apk[0]) sasr_apk_open(apk);
    if (hq_mask >= 0)
        for (int k = 0; k < SASR_HQ_COUNT; k++) sasr_portcfg_set(SASR_CFG_HQ + k, (hq_mask >> k) & 1);
    sasr_hq_report();
    /* Scene lighting data: -lightdir DIR, default <exe folder>/../../data/lights (the repository's). */
    {
        char def[1024];
        const char *slash = strrchr(argv[0], '/'), *bs = strrchr(argv[0], '\\');
        if (bs > slash) slash = bs;
        snprintf(def, sizeof def, "%.*s../../data/lights", slash ? (int)(slash - argv[0] + 1) : 0, argv[0]);
        sasr_light_init(NULL, lightdir ? lightdir : def);
        sasr_shiny_init(NULL, lightdir ? lightdir : def);
        if (shiny >= 0) g_sasr_shiny = shiny;
        if (light >= 0) g_sasr_light_level = light;     /* over the settings file, not saved */
        if (night) g_sasr_light_night = 1;
        if (bloom >= 0) g_sasr_bloom = bloom;
        if (msaa >= 0) g_sasr_glr_msaa = msaa;
        if (aniso >= 0) g_sasr_glr_aniso = aniso;
        if (res3d > 0) g_sasr_glr_res3d = res3d;
    }

    if (s_gl) {
        if (!sasr_win_open(s_win_w, s_win_h, s_gl_visible, s_gl_scale, s_gl_lines)) { fprintf(stderr, "GL window failed\n"); return 1; }
        g_sasr_video_gpu3d = 1;
        if (fps120 >= 0) { g_sasr_glr_want120 = fps120 == 1; g_sasr_glr_want30 = fps120 == 2; g_sasr_glr_display_hz = 120.0f; }
        if (s_ncut) {
            float r[4][4];
            for (int k = 0; k < s_ncut; k++)
                for (int j = 0; j < 4; j++) r[k][j] = s_cut[k][j] / (float)(j & 1 ? s_win_h : s_win_w);
            sasr_glr_set_cutouts(&r[0][0], s_ncut);
        }
    }
    /* Sound: a WAV file (offline, every sample kept) or live playback in the visible window. */
    if (wav) { sasr_audio_config(48000, 0); if (sasr_host_wav_open(wav, 48000)) atexit(sasr_host_wav_close); }
    else if (s_gl && s_gl_visible && audio && s_throttle) { sasr_audio_config(48000, 2400); sasr_host_audio_open(48000); }
    g_sasr_platform.vblank = on_vblank;
    s_t0 = clock();
    sasr_net_load(netcfg);
    if (netid) sasr_net_set_mac_salt((u32)netid * 0x010101u);
    if (netport > 0) sasr_net_set_port((u16)netport);
    for (int i = 0; i < n_netpeers; i++) sasr_net_add_peer(netpeers[i]);
    Cpu *c = sasr_boot(rom, (size_t)size);
    sasr_run(c);
    return 0;
}
