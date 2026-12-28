/* Android platform layer (NativeActivity, no Java code).
 *
 * Threads:
 *   - The glue thread (android_main) owns EGL and the GL renderer, handles lifecycle and input,
 *     and renders when the game thread posts a frame.
 *   - The game thread runs the recompiled ARM9 code; guest threads are coroutines on it. At each
 *     emulated VBlank it posts the frame and blocks until the glue thread has issued the GL work
 *     (the renderer reads live 2D/3D state, so the game must not run meanwhile), then paces itself
 *     to the DS rate (59.8261 Hz) on CLOCK_MONOTONIC.
 *   The game only advances while the activity is resumed, focused and has a surface: otherwise no
 *   frame is consumed and the game thread waits at its next VBlank. Java/JNI is never called from
 *   the game thread (coroutine stacks).
 *   - UI thread: only the wrapped ANativeActivity_onCreate / onWindowFocusChanged callbacks, which
 *     set immersive fullscreen through JNI (window/view calls must happen on the UI thread).
 *
 * Game folder (storage.h): <internal storage>/games/sasr/ = the ROM (the *.nds with game code CS3E),
 *   mods/, saves/ (sasr.sav, sasr.cfg), logs/ (session/crash/device reports, crash_report.h) and the
 *   optional official APK. Fallback: the same layout in the app's external files dir
 *   (/sdcard/Android/data/com.sasr.recomp/files). The game starts once the UI thread has storage
 *   access and a ROM (permission prompt and setup messages: storage.c).
 * Test automation: an input.txt next to the ROM is a frame-timed input script (sasr/inscript.h),
 *   applied on top of the controls; frame 0 = first VBlank.
 * Overrides: system properties debug.sasr.scale (3D = 192*N lines; default: the window height),
 *   debug.sasr.log (0-3),
 *   debug.sasr.audio (0 = no sound), debug.sasr.audiolat (queued sound target in ms, default 40),
 *   debug.sasr.sprof=HZ + sproffrom/sprofto (frames): game-thread sampling profile -> sprof.txt.
 *   debug.sasr.crashtest=N: deliberate crash at frame N (checks logs/crash-NNN.txt).
 * Sound: OpenSL ES (audio_sles.c) drains the runtime ring; paused with the activity.
 * Save: saves/sasr.sav (raw backup image, emulator-compatible; runtime/src/save.c writes it in the
 *   background after each in-game save and is flushed on pause). A save from older builds (next to
 *   the ROM, or in the app files dir) is copied in once. debug.sasr.nosave=1: blank, not persisted. */
#include <android/asset_manager.h>
#include <android/log.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include <dirent.h>
#include <dlfcn.h>
#include <EGL/egl.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>
#include "sasr/runtime.h"
#include "sasr/video.h"
#include "sasr/inscript.h"
#include "sasr/touchpad.h"
#include "sasr/romfs.h"
#include "sasr/save.h"
#include "sasr/sound.h"
#include "sasr/fidelity.h"
#include "sasr/frame_tick.h"
#include "sasr/gx_interp.h"
#include "sasr/cheats.h"
#include "sasr/apk.h"
#include "sasr/hq.h"
#include "sasr/scene_light.h"
#include "sasr/shiny.h"
#include "sasr/portcfg.h"
#include "sasr/analog.h"
#include "sasr/net.h"
#include "audio_sles.h"
#include "crash_report.h"
#include "storage.h"
#include "sprof.h"
#include "../gl/sasr_gl.h"
#include "../gl/gl_renderer.h"

static struct android_app *s_app;

/* ------------------------------------------------------------------ EGL */
static EGLDisplay s_dpy = EGL_NO_DISPLAY;
static EGLSurface s_surf = EGL_NO_SURFACE;
static EGLContext s_ctx = EGL_NO_CONTEXT;
static EGLConfig s_config;
static int s_win_w, s_win_h, s_renderer_ready;
static void *s_gles_lib;
static long s_hash_every;           /* debug.sasr.hash: state hash every N frames */
static long s_state_dump_at = -1;   /* debug.sasr.statedump: raw state dump at frame N */
static int s_sprof_hz;              /* debug.sasr.sprof: game-thread sampling profiler rate (sprof.c) */
static long s_sprof_from, s_sprof_to; /* debug.sasr.sproffrom / sprofto: sampled frame window */
static int s_sprof_thread;          /* debug.sasr.sprofthread: 0 game thread, 1 GL glue thread, 2 both */
static long s_crash_test;           /* debug.sasr.crashtest=N: deliberate null write at frame N (tests crash_report.c) */

static void *gl_getproc(const char *name)
{
    void *p = s_gles_lib ? dlsym(s_gles_lib, name) : NULL;
    if (!p) p = (void *)eglGetProcAddress(name);
    return p;
}

/* debug.sasr.framelog=N: every frame's times, written to <files>/frames.csv at frame N (scripts/frame_log.py). The
 * averages above hide single slow frames, which are what a player sees. */
#define FL_MAX 36000
typedef struct { float emu, stop, sleep, wake, latch, issue, swap; u32 list; u8 layout, pics; long long at; } FrameRec;
static FrameRec *s_fl;
static long s_fl_dump_at;

#ifdef SASR_PGO_GEN          /* build with -DSASR_PGO=gen: debug.sasr.pgo=N writes the profile at frame N */
extern void __llvm_profile_set_filename(const char *);
extern int __llvm_profile_write_file(void);
#endif
static long s_skip_to;       /* debug.sasr.skipto=N: run to frame N as fast as possible, drawing few frames (test runs) */
extern int g_sasr_sdk_native;   /* hle/sdk_load.c */
static int s_key_log;   /* debug.sasr.keylog=1: log controller keys + the DS keys the game gets */

static int prop_int(const char *name, int def)
{
    char v[PROP_VALUE_MAX] = { 0 };
    if (__system_property_get(name, v) > 0) return atoi(v);
    return def;
}

static int egl_init(void)
{
    s_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(s_dpy, NULL, NULL)) { SLOG_E("eglInitialize failed"); return 0; }
    const EGLint attrs[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8,
                             EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_DEPTH_SIZE, 0, EGL_NONE };
    EGLint n = 0;
    if (!eglChooseConfig(s_dpy, attrs, &s_config, 1, &n) || n < 1) { SLOG_E("eglChooseConfig failed"); return 0; }
    const EGLint ctx_attrs[] = { 0x3098 /* EGL_CONTEXT_CLIENT_VERSION */, 2, EGL_NONE };
    s_ctx = eglCreateContext(s_dpy, s_config, EGL_NO_CONTEXT, ctx_attrs);
    if (s_ctx == EGL_NO_CONTEXT) { SLOG_E("eglCreateContext failed"); return 0; }
    s_gles_lib = dlopen("libGLESv2.so", RTLD_NOW);
    return 1;
}

static void surface_create(ANativeWindow *win)
{
    if (s_dpy == EGL_NO_DISPLAY && !egl_init()) return;
    EGLint fmt;
    eglGetConfigAttrib(s_dpy, s_config, EGL_NATIVE_VISUAL_ID, &fmt);
    ANativeWindow_setBuffersGeometry(win, 0, 0, fmt);
    s_surf = eglCreateWindowSurface(s_dpy, s_config, win, NULL);
    if (s_surf == EGL_NO_SURFACE || !eglMakeCurrent(s_dpy, s_surf, s_surf, s_ctx)) {
        SLOG_E("EGL surface/makeCurrent failed (0x%x)", eglGetError());
        s_surf = EGL_NO_SURFACE;
        return;
    }
    eglSwapInterval(s_dpy, 1);
    eglQuerySurface(s_dpy, s_surf, EGL_WIDTH, &s_win_w);
    eglQuerySurface(s_dpy, s_surf, EGL_HEIGHT, &s_win_h);
    if (!s_renderer_ready) {
        const char *missing = NULL;
        if (!sasr_gl_load(gl_getproc, &missing)) { SLOG_E("GL function %s missing", missing); return; }
        const char *ext = (const char *)p_glGetString(GL_EXTENSIONS);
        /* 3D height: the window height by default (1:1 with the output, the race's widened 3D
         * fills it exactly); debug.sasr.scale > 0 forces 192*scale lines. <= 0 = default: a
         * property can't be deleted on Android 4.4, and a leftover "0" once made the Shield draw
         * 3D at 1x (256x192 stretched to 720p). */
        int scale = prop_int("debug.sasr.scale", 0), lines = 0;
        if (scale <= 0) { scale = 1; lines = s_win_h > s_win_w ? s_win_w : s_win_h; }
        if (scale > 8) scale = 8;
        SasrGlConfig cfg = { .gles = 1, .scale = scale, .lines = lines, .depth24 = ext && strstr(ext, "GL_OES_depth24") != NULL };
        g_sasr_glr_probe = prop_int("debug.sasr.probe", 0);
        g_sasr_glr_exp = prop_int("debug.sasr.exp", 0);
        s_hash_every = prop_int("debug.sasr.hash", 0);
        s_state_dump_at = prop_int("debug.sasr.statedump", -1);
        if (s_state_dump_at == 0) s_state_dump_at = -1;   /* leftover "0" = off */
        s_sprof_hz = prop_int("debug.sasr.sprof", 0);
        s_sprof_from = prop_int("debug.sasr.sproffrom", 0);
        s_sprof_to = prop_int("debug.sasr.sprofto", 0);
        s_sprof_thread = prop_int("debug.sasr.sprofthread", 0);
        s_crash_test = prop_int("debug.sasr.crashtest", 0);
        g_sasr_div_log = prop_int("debug.sasr.divlog", 0);
        /* Video settings come from sasr.cfg (VIDEO SETTINGS screen); a property > 0 overrides it. */
        if (prop_int("debug.sasr.fidelity", 0) > 0) sasr_fidelity_set(prop_int("debug.sasr.fidelity", 0));
        g_sasr_fidelity_log = prop_int("debug.sasr.fidlog", 0);
        g_sasr_tick_log = prop_int("debug.sasr.ticklog", 0);
        g_sasr_interp_log = prop_int("debug.sasr.interplog", 0);
        g_sasr_io_cycles = (u32)prop_int("debug.sasr.iocycles", (int)g_sasr_io_cycles);
        s_key_log = prop_int("debug.sasr.keylog", 0);
        s_skip_to = prop_int("debug.sasr.skipto", 0);
        if (prop_int("debug.sasr.sdknative", 0) == 2) g_sasr_sdk_native = 0;
        s_fl_dump_at = prop_int("debug.sasr.framelog", 0);
        if (s_fl_dump_at > 0) s_fl = calloc(FL_MAX, sizeof *s_fl);
        g_sasr_cheats.item = prop_int("debug.sasr.item", 0);         /* sasr/cheats.h */
        g_sasr_cheats.rainbow = prop_int("debug.sasr.rainbow", 0) > 0;
        g_sasr_cheats.drive = prop_int("debug.sasr.drive", 0) > 0;   /* autopilot, as host -dbgdrive */
        {
            char v[PROP_VALUE_MAX] = { 0 };
            g_sasr_cheats.track[0] = 0;
            if (__system_property_get("debug.sasr.track", v) > 1)   /* a leftover "0" = off */
                snprintf(g_sasr_cheats.track, sizeof g_sasr_cheats.track, "%s", v);
        }
        if (prop_int("debug.sasr.fixedrtc", 0)) g_sasr_rtc_fixed = 1767268800u;   /* 2026-01-01 12:00 UTC */
        s_renderer_ready = sasr_glr_init(&cfg);
    }
    SLOG_I("surface %dx%d", s_win_w, s_win_h);
}

static void surface_destroy(void)
{
    if (s_surf == EGL_NO_SURFACE) return;
    eglMakeCurrent(s_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(s_dpy, s_surf);
    s_surf = EGL_NO_SURFACE;
}

/* ------------------------------------------------------------------ game thread + handoff */
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cv = PTHREAD_COND_INITIALIZER;
static int s_frame_pending;
static int s_resumed, s_focused;
static pthread_t s_game_thread;
static int s_game_started;
static u8 *s_rom;
static size_t s_rom_size;
static struct timespec s_next;
static long s_frames;
static double s_emu_ms, s_wait_ms, s_gl_ms, s_swap_ms;  /* s_gl/s_swap: glue thread, racy read is fine for stats */

static int s_late_log;                 /* debug.sasr.latelog: frames more than 20 ms behind, with the reason */
static double s_latch_last, s_issue_last;
static double s_posted_at, s_wake_last;    /* when the game thread posted its frame; how long until the GL thread took it */
static int s_seconds;       /* steps with more than one picture (120 fps), for the statistics */

static void framelog_dump(long upto)
{
    char path[512];
    snprintf(path, sizeof path, "%s/frames.csv", s_app->activity->externalDataPath);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "frame,start_ms,emu,stop,sleep,wake,latch,issue,swap,list,layout,pics\n");
    for (long i = upto > FL_MAX ? upto - FL_MAX + 1 : 1; i <= upto; i++) {
        const FrameRec *r = &s_fl[i % FL_MAX];
        fprintf(f, "%ld,%.3f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%u,%u,%u\n", i, (double)r->at / 1e6, r->emu, r->stop, r->sleep, r->wake, r->latch, r->issue,
                r->swap, r->list, r->layout, r->pics);
    }
    fclose(f);
    SLOG_I("framelog: %ld frames written to %s", upto, path);
}

/* s_btn_keys / s_axis_keys: held controller inputs (SASR_PAD_* bits, glue thread), turned into DS
 * keys through the player's controller map (sasr/portcfg.h); s_script_keys: DS keys (game thread).
 * s_btn_tap: buttons pressed since the game last took its keys, so a tap released within one frame
 * (the Shield's Back key sends down + up together) is still seen for a frame. */
static volatile u32 s_btn_keys, s_axis_keys, s_script_keys, s_btn_tap;
static volatile u32 s_touch_keys;   /* on-screen touch controls' DS keys (sasr/touchpad.h), game thread */
/* digital-only triggers (L2/R2 sent as keys, no axis): count as fully pressed analog triggers.
 * Pads that send both (a key past some pull plus the axis) use the axis once it has been seen. */
static volatile int s_lt_key, s_rt_key, s_trig_axis;
static volatile float s_lt_axis, s_rt_axis;

static s16 analog_s16(float v)
{
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    return (s16)(v * 4096.0f);
}

static void analog_triggers(void)
{
    g_sasr_analog.lt = analog_s16(s_lt_key && !s_trig_axis ? 1.0f : s_lt_axis);
    g_sasr_analog.rt = analog_s16(s_rt_key && !s_trig_axis ? 1.0f : s_rt_axis);
}
static int s_script_touch;

/* Game thread, once per VBlank: the live controls (taps since the last frame included, then
 * dropped) and scripted input on top. */
static void frame_input(void)
{
    u32 keys = 0;
    int touch = 0, tx = 0, ty = 0;
    int script = sasr_inscript_count() > 0;
    if (script) sasr_inscript_apply(s_frames, &keys, &touch, &tx, &ty);
    s_script_keys = keys;
    if (script) {   /* scripted finger on the touch controls (Px.y), as on the host */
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
    }
    s_touch_keys = sasr_touchpad_keys();
    u32 tap = __atomic_exchange_n(&s_btn_tap, 0u, __ATOMIC_ACQ_REL);
    g_sasr_keys = sasr_portcfg_pad_keys(s_btn_keys | s_axis_keys | tap) | keys | s_touch_keys;
    if (s_key_log && tap) SLOG_I("keys: frame %ld pad taps %08X -> DS %08X", s_frames, tap, g_sasr_keys);
    if (!script) return;
    if (touch) { g_sasr_touch_x = tx; g_sasr_touch_y = ty; g_sasr_touch_down = 1; }
    else if (s_script_touch) g_sasr_touch_down = 0;
    s_script_touch = touch;
}

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

/* ---- display timing (120 fps in races, sasr/gx_interp.h) */
/* Vsync times from the choreographer (API 24+, looked up at run time), asked for once per frame
 * while races run at 120 fps. */
static long long s_vsync_ns;            /* atomic: the latest */
static long long s_refresh_ns;          /* atomic: measured refresh time, 0 = not yet. The rate Android reports is the
                                         * nominal one: the Thor's "120.00 Hz" panel runs at 118.5 */
static int s_vsync_asked;
static long long now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000000LL + t.tv_nsec;
}
static void on_vsync(int64_t t, void *data)
{
    (void)data;
    static long long last, sum;
    static double hz;
    static int count;
    s_vsync_asked = 0;
    if (hz != g_sasr_glr_display_hz) {
        hz = g_sasr_glr_display_hz;
        sum = count = 0;
        __atomic_store_n(&s_refresh_ns, 0LL, __ATOMIC_RELAXED);
    }
    long long d = (long long)t - last;
    last = (long long)t;
    if (hz > 0.0 && d > 0 && d < 100000000LL) {
        sum += d;
        count += (int)(d * hz / 1e9 + 0.5);
        if (count >= 120) {
            long long ref = sum / count, old = __atomic_load_n(&s_refresh_ns, __ATOMIC_RELAXED);
            if (fabs(ref * hz / 1e9 - 1.0) < 0.03) __atomic_store_n(&s_refresh_ns, old ? old + (ref - old) / 4 : ref, __ATOMIC_RELAXED);
            sum = count = 0;
        }
    }
    __atomic_store_n(&s_vsync_ns, (long long)t, __ATOMIC_RELAXED);
}
static void on_vsync_long(long t, void *data) { on_vsync((int64_t)t, data); }     /* 64-bit devices */
static void vsync_ask(void)
{
    static void *(*get)(void);
    static void (*post64)(void *, void (*)(int64_t, void *), void *);
    static void (*post)(void *, void (*)(long, void *), void *);
    static int looked;
    if (!looked) {
        looked = 1;
        void *lib = dlopen("libandroid.so", RTLD_NOW);
        if (lib) {
            get = (void *(*)(void))dlsym(lib, "AChoreographer_getInstance");
            post64 = (void (*)(void *, void (*)(int64_t, void *), void *))dlsym(lib, "AChoreographer_postFrameCallback64");
            if (sizeof(long) == 8) post = (void (*)(void *, void (*)(long, void *), void *))dlsym(lib, "AChoreographer_postFrameCallback");
        }
    }
    void *c = !s_vsync_asked && get && (post64 || post) ? get() : NULL;
    if (!c) return;
    s_vsync_asked = 1;
    if (post64) post64(c, on_vsync, NULL); else post(c, on_vsync_long, NULL);
}

/* 120 fps: the moments a step's pictures show (g_sasr_interp_plan; game thread, when the step's 3D list is
 * complete). Every step owns the refreshes in the DS frame time that begins PLAN_DELAY after its start, and each
 * refresh gets the picture of its own moment: the game keeps the DS speed on every display (they really run at
 * 118.5 to 120.9 Hz) and the motion is even; a step has two pictures, now and then one or three. */
#define DS_FRAME_NS (1e9 * 2130.0 * 263.0 / 33513982.0)
#define PLAN_DELAY (DS_FRAME_NS * 0.5)
static int plan_refreshes(float *t, int max)
{
    static double last;                 /* the last refresh given to a step */
    double hz = g_sasr_glr_display_hz, ref = hz > 0.0 ? 1e9 / hz : 0.0;
    long long measured = __atomic_load_n(&s_refresh_ns, __ATOMIC_RELAXED), vs = __atomic_load_n(&s_vsync_ns, __ATOMIC_RELAXED);
    if (measured) ref = (double)measured;
    if (ref <= 0.0 || __atomic_load_n(&g_sasr_glr_late, __ATOMIC_RELAXED)) return 0;
    double start = (double)((long long)s_next.tv_sec * 1000000000LL + s_next.tv_nsec) + PLAN_DELAY, end = start + DS_FRAME_NS;
    if (!vs || start - (double)vs > 1e8) vs = (long long)start;         /* not known yet: any phase */
    double v = (double)vs + floor((last + ref - (double)vs) / ref + 0.5) * ref;
    if (v < start - 0.5 * ref || v > start + 1.5 * ref) v = (double)vs + ceil((start - (double)vs) / ref) * ref;
    int n = 0;
    for (; v < end && n < max; v += ref) {
        double x = (v - start) / DS_FRAME_NS;
        t[n++] = (float)(x < 0.001 ? 0.001 : x > 0.999 ? 0.999 : x);
        last = v;
    }
    return n;
}

/* 30 fps on fast displays: when a picture should appear, so that every one stays up equally long. Without it each
 * goes out as soon as it is ready, 1 to 8 ms into its step, and with 4 refreshes per picture every tenth got 3 or 5.
 * The time is on the steps' own clock: s_step_ns (its start) + the longest a picture took lately + what the display
 * chain takes at least. Measured 2026-12-24 (ready -> on screen): + 3 to 5 ms against no fixed time. For the next swap only. */
#define DISPLAY_CHAIN_NS 13500000.0      /* the GPU's share included; 11 was not enough on the RG Slide */
static long long s_step_ns;
static int s_pres_ofs = -1;         /* debug.sasr.presofs: a fixed offset in tenths of a ms, 0 = off, -1 = as above */
static void present_at_step(void)
{
    typedef unsigned (*Fn)(EGLDisplay, EGLSurface, long long);
    static Fn fn;
    static int looked;
    if (!g_sasr_half_rate || !s_pres_ofs || g_sasr_glr_display_hz < 100.0f) return;
    if (!looked) {
        looked = 1;
        const char *ext = eglQueryString(s_dpy, EGL_EXTENSIONS);
        if (ext && strstr(ext, "EGL_ANDROID_presentation_time")) fn = (Fn)eglGetProcAddress("eglPresentationTimeANDROID");
    }
    static double longest;              /* sinks by 0.02 ms per picture; single hitches do not count */
    double took = (double)(now_ns() - s_step_ns);
    longest -= 20000.0;
    if (took > longest && took < 14000000.0) longest = took;
    if (fn) fn(s_dpy, s_surf, s_step_ns + (s_pres_ofs > 0 ? s_pres_ofs * 100000LL : (long long)(longest + DISPLAY_CHAIN_NS)));
}

/* Waits for the next frame's time: the DS rate (59.83 Hz) on every display. */
static void pace(void)
{
    const double ds = DS_FRAME_NS;
    long long now = now_ns(), next = (long long)s_next.tv_sec * 1000000000LL + s_next.tv_nsec;
    double hz = g_sasr_glr_display_hz, ref = hz > 0.0 ? 1e9 / hz : 0.0;
    next += (long long)ds;
    /* Behind: the next steps go out as fast as they are ready (the sound needs them) and leave out the
     * pictures in between, or the display would keep the game behind for good. */
    if (s_late_log && now - next > 20000000LL)
        SLOG_I("late: frame %ld %.0f ms behind; stopped for the latch %.1f ms, GL after it %.1f ms, sound queued %d",
               s_frames, (now - next) / 1e6, s_latch_last, s_issue_last, sasr_audio_queued());
    if (now - next > (long long)(4.0 * ds)) next = now;         /* paused or far behind: resync */
    __atomic_store_n(&g_sasr_glr_late, ref > 0.0 && (double)(now - next) > ref * 0.5, __ATOMIC_RELAXED);
    s_next.tv_sec = (time_t)(next / 1000000000LL); s_next.tv_nsec = (long)(next % 1000000000LL);
    if (next > now) clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &s_next, NULL);
}

static void game_vblank(void *user)
{
    (void)user;
    static double t_last;
    double t0 = now_ms();
    long frame = ++s_frames;            /* frame N = the Nth VBlank, as on the host */
    if (s_hash_every > 0 && frame % s_hash_every == 0) sasr_state_hash_log(frame);
    if (s_crash_test > 0 && frame == s_crash_test) {
        SLOG_W("debug.sasr.crashtest: crashing on purpose at frame %ld", frame);
        *(volatile int *)(uintptr_t)16 = 1;
    }
    if (frame == s_state_dump_at) {
        char path[512];
        snprintf(path, sizeof path, "%s/state.bin", s_app->activity->externalDataPath);
        sasr_state_dump(path);
    }
    if (s_sprof_hz > 0 && s_sprof_thread != 1 && frame == (s_sprof_from > 0 ? s_sprof_from : 1))
        SLOG_I("sprof: %s at %d Hz from frame %ld", sasr_sprof_start(s_sprof_hz) ? "started" : "FAILED",
               s_sprof_hz, frame);
    if (s_sprof_hz > 0 && frame == s_sprof_to) {
        char path[512];
        snprintf(path, sizeof path, "%s/sprof.txt", s_app->activity->externalDataPath);
        SLOG_I("sprof: %d PCs written to %s", sasr_sprof_dump(path, 1), path);
    }
#ifdef SASR_PGO_GEN
    if (frame == prop_int("debug.sasr.pgo", 0)) {
        static char path[512];
        snprintf(path, sizeof path, "%s/sasr.profraw", s_app->activity->externalDataPath);
        __llvm_profile_set_filename(path);
        SLOG_I("pgo: profile written: %d", __llvm_profile_write_file());
    }
#endif
    if (t_last > 0) s_emu_ms += t0 - t_last;
    if (frame < s_skip_to && frame % 32) {
        clock_gettime(CLOCK_MONOTONIC, &s_next);
        frame_input();
        t_last = now_ms();
        return;
    }
    FrameRec *fl = s_fl ? &s_fl[frame % FL_MAX] : NULL;
    if (fl) { fl->emu = t_last > 0 ? (float)(t0 - t_last) : 0.0f; fl->list = sasr_gx_render_frame()->frame_no; }
    int show = !g_sasr_frame_skip;      /* 30 fps: every second step has no picture, only its time and its input */
    if (show) {
        pthread_mutex_lock(&s_mx);
        s_frame_pending = 1;
        s_posted_at = now_ms();
        s_step_ns = (long long)s_next.tv_sec * 1000000000LL + s_next.tv_nsec;
        ALooper_wake(s_app->looper);
        while (s_frame_pending) pthread_cond_wait(&s_cv, &s_mx);
        pthread_mutex_unlock(&s_mx);
    } else if (fl) { fl->issue = fl->swap = 0.0f; fl->pics = 0; }

    double t_run = now_ms();
    pace();
    t_last = now_ms();
    if (fl) {
        fl->stop = (float)(t_run - t0); fl->sleep = (float)(t_last - t_run); fl->latch = show ? (float)s_latch_last : 0.0f; fl->wake = show ? (float)s_wake_last : 0.0f; fl->layout = (u8)sasr_glr_layout();
        fl->at = (long long)(t_last * 1e6);
        if (frame == s_fl_dump_at) { framelog_dump(frame); s_fl_dump_at = 0; }
    }
    s_wait_ms += t_last - t0;
    frame_input();
    if (frame % 600 == 0) {
        SLOG_I("frame %ld: emulation %.2f ms, handoff+pacing %.2f ms (latch while stopped %.2f ms, GL issue+present+swap %.2f ms) per frame; keys btn %03X axis %03X",
               s_frames, s_emu_ms / 600.0, s_wait_ms / 600.0, s_gl_ms / 600.0, s_swap_ms / 600.0, s_btn_keys, s_axis_keys);
        if (s_seconds) SLOG_I("120 fps: %d of 600 frames with more than one picture, display %.2f Hz, measured %.2f", s_seconds, g_sasr_glr_display_hz,
                              s_refresh_ns ? 1e9 / (double)s_refresh_ns : 0.0);
        s_seconds = 0;
        SLOG_I("audio: %d frames queued, %u underrun, %u dropped (frames, since start)", sasr_audio_queued(),
               g_sasr_audio_underrun, g_sasr_audio_dropped);
        s_emu_ms = s_wait_ms = s_gl_ms = s_swap_ms = 0;
    }
}

/* Tegra 4 (Shield): the kernel's cpuquiet governor turns cores off by the average number of runnable
 * threads and brings the second one up only above about 1.75. The game thread and the GL thread, made
 * to overlap, average 1.2: the game ran on ONE core, the GL work (2-4 ms) after the emulation instead of
 * beside it, and races missed 60 fps (measured 2026-12-23: /sys/devices/system/cpu/online = 0). There is
 * no interface an app could ask for a core with, so this thread, of the lowest priority, counts as the
 * missing runnable one while the game runs. It gives way to everything else. debug.sasr.keepcore=0: off. */
static void *core_keeper(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "sasr-core2");
    setpriority(PRIO_PROCESS, (id_t)gettid(), 19);
    int fd = open("/sys/devices/system/cpu/online", O_RDONLY), alone = 1, n = 0;
    for (;;) {
        struct timespec t = { 0, 1000000 };
        if (!s_resumed || !s_focused) { t.tv_nsec = 50000000; nanosleep(&t, NULL); continue; }
        if (n++ % 64 == 0) {
            char v[16] = { 0 };
            alone = fd < 0 || pread(fd, v, sizeof v - 1, 0) <= 0 || !strpbrk(v, ",-");
        }
        /* Up needs > 1.75 runnable threads, staying up > 1.25: half the time will do then. ISB: a loop that
         * keeps the core waiting for itself, for little power (CPU and GPU share one budget: a plain loop took
         * the clock from 1.8 to 1.5 GHz). Not WFE: this kernel then loses other threads' FP registers. */
        double end = now_ms() + 1.0;
        do {
#ifdef __arm__
            for (int i = 0; i < 1000; i++) __asm__ volatile("isb" ::: "memory");
#endif
        } while (now_ms() < end);
        if (!alone) nanosleep(&t, NULL);
    }
    return NULL;
}
static void core_keeper_start(void)
{
#ifndef __arm__
    return;                 /* Tegra 4 is 32-bit only */
#endif
    pthread_t t;
    if (access("/sys/devices/system/cpu/cpuquiet", F_OK) || !prop_int("debug.sasr.keepcore", 1)) return;
    if (!pthread_create(&t, NULL, core_keeper, NULL)) SLOG_I("cpuquiet kernel: keeping a second core online");
}

static jobject call_obj(JNIEnv *env, jobject o, const char *name, const char *sig);

/* Local multiplayer: a Wi-Fi multicast lock while the wireless service runs, so LAN broadcasts
 * (game beacons) reach the app on devices that filter them. The game thread only records the
 * wish; the glue thread (attached to the VM, net_lock_poll) makes the JNI calls: JNI from the game
 * thread crashed (SIGSEGV on attach/call there, Odin 3). */
static volatile int s_net_lock_want, s_net_lock_have;
static void net_power(int on) { __atomic_store_n(&s_net_lock_want, on, __ATOMIC_RELEASE); }

static void net_lock_poll(JNIEnv *env)
{
    static jobject lock;
    static int failed;
    int want = __atomic_load_n(&s_net_lock_want, __ATOMIC_ACQUIRE);
    if (want == s_net_lock_have || failed) return;
    ANativeActivity *a = s_app->activity;
    if ((*env)->PushLocalFrame(env, 16) != 0) { (*env)->ExceptionClear(env); return; }
    if (!lock) {
        jobject app = call_obj(env, a->clazz, "getApplicationContext", "()Landroid/content/Context;");
        jclass cc = app ? (*env)->GetObjectClass(env, app) : NULL;
        jmethodID gs = cc ? (*env)->GetMethodID(env, cc, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;") : NULL;
        jobject wifi = gs ? (*env)->CallObjectMethod(env, app, gs, (*env)->NewStringUTF(env, "wifi")) : NULL;
        if (wifi && !(*env)->ExceptionCheck(env)) {
            jclass wc = (*env)->GetObjectClass(env, wifi);
            jmethodID cm = (*env)->GetMethodID(env, wc, "createMulticastLock", "(Ljava/lang/String;)Landroid/net/wifi/WifiManager$MulticastLock;");
            jobject l = cm ? (*env)->CallObjectMethod(env, wifi, cm, (*env)->NewStringUTF(env, "sasr-multiplayer")) : NULL;
            if (l && !(*env)->ExceptionCheck(env)) {
                jclass lc = (*env)->GetObjectClass(env, l);
                jmethodID rc = (*env)->GetMethodID(env, lc, "setReferenceCounted", "(Z)V");
                if (rc) (*env)->CallVoidMethod(env, l, rc, JNI_FALSE);
                lock = (*env)->NewGlobalRef(env, l);
            }
        }
    }
    if (lock && !(*env)->ExceptionCheck(env)) {
        jclass lc = (*env)->GetObjectClass(env, lock);
        jmethodID m = (*env)->GetMethodID(env, lc, want ? "acquire" : "release", "()V");
        if (m) (*env)->CallVoidMethod(env, lock, m);
    }
    if ((*env)->ExceptionCheck(env) || !lock) {
        (*env)->ExceptionClear(env);
        failed = 1;
        SLOG_W("net: no Wi-Fi multicast lock (LAN games may not be found on this device; peer addresses still work)");
    } else {
        s_net_lock_have = want;
        SLOG_I("net: Wi-Fi multicast lock %s", want ? "held" : "released");
    }
    (*env)->PopLocalFrame(env, NULL);
}

static void net_setup(const char *dir)
{
    char path[512], v[PROP_VALUE_MAX] = { 0 };
    snprintf(path, sizeof path, "%s/network.txt", dir);
    sasr_net_load(path);
    if (__system_property_get("debug.sasr.netpeer", v) > 0) {      /* comma separated, for tests */
        for (char *t = strtok(v, ","); t; t = strtok(NULL, ",")) sasr_net_add_peer(t);
    }
    if (prop_int("debug.sasr.netlock", 1)) g_sasr_net_power = net_power;
    g_sasr_wm7_trace = prop_int("debug.sasr.wm7trace", 0);   /* 0 = no multicast lock (tests) */
}

static void *game_main(void *arg)
{
    (void)arg;
    sasr_crash_thread();
    pthread_setname_np(pthread_self(), "sasr-game");
    g_sasr_platform.vblank = game_vblank;
    g_sasr_interp_plan = plan_refreshes;
    g_sasr_video_gpu3d = 1;
    clock_gettime(CLOCK_MONOTONIC, &s_next);
    Cpu *c = sasr_boot(s_rom, s_rom_size);
    sasr_crash_set_guest(c, (const volatile long *)&s_frames);
    sasr_run(c);
    return NULL;
}

/* ------------------------------------------------------------------ built-in port data */
/* The port's own game-file changes (menus: VIDEO SETTINGS, CONTROLS, EXTRAS, the GP cup grid; built
 * by scripts/ui/build_fe.py) ship inside the APK as assets/port/<NitroFS path>, listed in
 * assets/port/index.txt ("stamp <hash>" then one path a line). They are unpacked to
 * <internal data>/port once per stamp and applied like a mod folder, before the player's own
 * <files>/mods (which can still replace any of them). debug.sasr.noportdata=1: off. */
static void rm_tree(const char *path)
{
    DIR *d = opendir(path);
    if (!d) { unlink(path); return; }
    struct dirent *e;
    char sub[1024];
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(sub, sizeof sub, "%s/%s", path, e->d_name);
        rm_tree(sub);
    }
    closedir(d);
    rmdir(path);
}

static void mkdirs_for(char *file)
{
    for (char *q = file + 1; *q; q++)
        if (*q == '/') { *q = 0; mkdir(file, 0700); *q = '/'; }
}

static char *asset_text(AAssetManager *am, const char *name)
{
    AAsset *a = AAssetManager_open(am, name, AASSET_MODE_BUFFER);
    if (!a) return NULL;
    off_t n = AAsset_getLength(a);
    char *t = malloc((size_t)n + 1);
    if (t && AAsset_read(a, t, (size_t)n) == n) t[n] = 0;
    else { free(t); t = NULL; }
    AAsset_close(a);
    return t;
}

/* Scene lighting data (assets/lights, from data/lights): unpacked at every start, a few KB. */
static const char *light_data_dir(void)
{
    static char root[512];
    AAssetManager *am = s_app->activity->assetManager;
    const char *base = s_app->activity->internalDataPath;
    AAssetDir *d = am && base ? AAssetManager_openDir(am, "lights") : NULL;
    if (!d) return "";
    snprintf(root, sizeof root, "%s/lights", base);
    mkdir(base, 0700);
    mkdir(root, 0700);
    int n = 0;
    for (const char *name; (name = AAssetDir_getNextFileName(d)); ) {
        char src[256], dst[800];
        snprintf(src, sizeof src, "lights/%s", name);
        snprintf(dst, sizeof dst, "%s/%s", root, name);
        char *text = asset_text(am, src);
        FILE *o = text ? fopen(dst, "wb") : NULL;
        if (o) { fputs(text, o); fclose(o); n++; }
        free(text);
    }
    AAssetDir_close(d);
    SLOG_I("lighting: %d track file(s) in the APK", n);
    return root;
}

/* -> the unpacked folder (static buffer), NULL when the APK has none or unpacking failed */
static const char *port_data_dir(void)
{
    static char root[512];
    AAssetManager *am = s_app->activity->assetManager;
    const char *base = s_app->activity->internalDataPath;
    if (!am || !base) return NULL;
    char *index = asset_text(am, "port/index.txt");
    if (!index) { SLOG_I("port data: none in the APK"); return NULL; }
    snprintf(root, sizeof root, "%s/port", base);
    char stamp_path[600], have[128] = { 0 };
    snprintf(stamp_path, sizeof stamp_path, "%s/port.stamp", base);
    char *nl = strchr(index, '\n');
    if (!nl) { free(index); return NULL; }
    *nl = 0;
    FILE *f = fopen(stamp_path, "rb");
    if (f) { if (!fgets(have, sizeof have, f)) have[0] = 0; fclose(f); }
    if (!strcmp(have, index)) { free(index); return root; }
    /* new or changed: unpack every listed file again (stamp written last, so an interrupted
     * unpack is redone next start) */
    unlink(stamp_path);
    rm_tree(root);
    mkdir(base, 0700);
    mkdir(root, 0700);
    int n = 0, ok = 1;
    char *save = NULL;
    for (char *line = strtok_r(nl + 1, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        if (!*line || strstr(line, "..")) continue;
        char src[600], dst[1024];
        snprintf(src, sizeof src, "port/%s", line);
        snprintf(dst, sizeof dst, "%s/%s", root, line);
        mkdirs_for(dst);
        AAsset *a = AAssetManager_open(am, src, AASSET_MODE_STREAMING);
        FILE *o = a ? fopen(dst, "wb") : NULL;
        if (!a || !o) { SLOG_W("port data: cannot unpack %s", line); ok = 0; if (a) AAsset_close(a); continue; }
        char buf[16384];
        int r;
        while ((r = AAsset_read(a, buf, sizeof buf)) > 0) if (fwrite(buf, 1, (size_t)r, o) != (size_t)r) { ok = 0; break; }
        fclose(o);
        AAsset_close(a);
        n++;
    }
    if (ok && (f = fopen(stamp_path, "wb"))) { fputs(index, f); fclose(f); }
    SLOG_I("port data: unpacked %d file(s) (%s)%s", n, index, ok ? "" : ", with errors");
    free(index);
    return ok ? root : NULL;
}

static int copy_file(const char *src, const char *dst)
{
    FILE *i = fopen(src, "rb");
    if (!i) return 0;
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", dst);
    FILE *o = fopen(tmp, "wb");
    int ok = o != NULL;
    char buf[16384];
    size_t n;
    while (ok && (n = fread(buf, 1, sizeof buf, i)) > 0) ok = fwrite(buf, 1, n, o) == n;
    fclose(i);
    if (o) { ok = !fflush(o) && !fsync(fileno(o)) && ok; fclose(o); }
    if (ok) ok = !rename(tmp, dst);
    if (!ok) unlink(tmp);
    return ok;
}

/* Saves and settings of older builds (next to the ROM, or in the app files dir) are copied into
 * saves/ once, when saves/ has none; the originals stay where they were. */
static void migrate_saves(const char *dir, const char *saves)
{
    static const char *const names[] = { "sasr.sav", "sasr.sav.bak", "sasr.cfg" };
    const char *from[] = { dir, s_app->activity->externalDataPath };
    for (int k = 0; k < 3; k++) {
        char dst[1024], src[1024];
        snprintf(dst, sizeof dst, "%s/%s", saves, names[k]);
        if (!access(dst, F_OK)) continue;
        for (int j = 0; j < 2; j++) {
            if (!from[j]) continue;
            snprintf(src, sizeof src, "%s/%s", from[j], names[k]);
            if (access(src, F_OK)) continue;
            SLOG_I("saves: %s %s -> %s", copy_file(src, dst) ? "copied" : "FAILED to copy", src, dst);
            break;
        }
    }
}

static int load_rom_from_dir(const char *dir)
{
    char path[1024] = { 0 }, logs[700], saves[700];
    if (sasr_find_rom(dir, path, sizeof path) <= 0) return 0;
    snprintf(logs, sizeof logs, "%s/logs", dir);
    if (sasr_mkdirs(logs)) sasr_crash_set_dir(logs);
    FILE *f = fopen(path, "rb");
    if (!f) { SLOG_W("cannot open %s (%s)", path, strerror(errno)); return 0; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    s_rom = malloc((size_t)size);
    if (!s_rom || fread(s_rom, 1, (size_t)size, f) != (size_t)size) { fclose(f); free(s_rom); s_rom = NULL; return 0; }
    fclose(f);
    s_rom_size = (size_t)size;
    SLOG_I("ROM %s (%ld bytes)", path, size);
    /* Built-in port data (APK assets, see port_data_dir), then the player's mod folder on top:
     * <files dir>/mods/<NitroFS path> replaces ROM files (debug.sasr.nomods=1: off). */
    if (!prop_int("debug.sasr.noportdata", 0)) {
        const char *pd = port_data_dir();
        if (pd) sasr_romfs_apply_overrides(&s_rom, &s_rom_size, pd);
    }
    if (!prop_int("debug.sasr.nomods", 0)) {
        snprintf(path, sizeof path, "%s/mods", dir);
        sasr_romfs_apply_overrides(&s_rom, &s_rom_size, path);
    }
    snprintf(saves, sizeof saves, "%s/saves", dir);
    if (!sasr_mkdirs(saves)) SLOG_E("saves: cannot create %s (%s)", saves, strerror(errno));
    if (!prop_int("debug.sasr.nosave", 0)) {
        migrate_saves(dir, saves);
        snprintf(path, sizeof path, "%s/sasr.sav", saves);
        sasr_save_open(path);
    } else sasr_save_open(NULL);
    /* Port settings (video, controller map): sasr.cfg next to the save; defaults, not persisted,
     * with debug.sasr.nosave=1 (scripted runs stay reproducible). */
    g_sasr_video_apply = sasr_glr_apply_settings;
    snprintf(path, sizeof path, "%s/sasr.cfg", saves);
    sasr_portcfg_load(prop_int("debug.sasr.nosave", 0) ? NULL : path);
    /* Official Android APK next to the ROM (any *.apk; its high quality assets, sasr/hq.h).
     * debug.sasr.noapk=1: ignore it; debug.sasr.hq=MASK overrides the switches (bit 0 tracks,
     * 1 racers, 2 audio) until the settings screen has them. */
    if (!prop_int("debug.sasr.noapk", 0)) sasr_apk_open(dir);
    int hq_mask = prop_int("debug.sasr.hq", -1);
    if (hq_mask >= 0)
        for (int k = 0; k < SASR_HQ_COUNT; k++) sasr_portcfg_set(SASR_CFG_HQ + k, (hq_mask >> k) & 1);
    sasr_hq_report();
    /* Scene lighting (sasr/scene_light.h), VIDEO SETTINGS; debug.sasr.light=1 low, 2 high overrides it,
     * debug.sasr.night=1 the mood, debug.sasr.bloom=PERCENT the glow, msaa / aniso the samples, res3d 1/2/4 the 3D size divisor.
     * Data files: <ROM folder>/lights if the player put any there, else the APK's. */
    if (prop_int("debug.sasr.light", 0) > 0) g_sasr_light_level = prop_int("debug.sasr.light", 0);
    if (prop_int("debug.sasr.night", 0) > 0) g_sasr_light_night = 1;
    if (prop_int("debug.sasr.msaa", -1) >= 0) g_sasr_glr_msaa = prop_int("debug.sasr.msaa", 0);
    if (prop_int("debug.sasr.aniso", -1) >= 0) g_sasr_glr_aniso = prop_int("debug.sasr.aniso", 0);
    if (prop_int("debug.sasr.res3d", 0) > 0) g_sasr_glr_res3d = prop_int("debug.sasr.res3d", 1);
    if (prop_int("debug.sasr.bloom", -1) >= 0) g_sasr_bloom = prop_int("debug.sasr.bloom", 0);
    g_sasr_light_div = prop_int("debug.sasr.lightdiv", 0);
    s_late_log = prop_int("debug.sasr.latelog", 0);
    g_sasr_light_bench = prop_int("debug.sasr.lightbench", 0);
    if (g_sasr_light_bench > 0) g_sasr_light_level = SASR_LIGHT_HIGH;
    else g_sasr_light_bench = 0;
    snprintf(path, sizeof path, "%s/lights", dir);
    const char *lights = light_data_dir();
    sasr_light_init(path, lights);
    /* Shiny mode (sasr/shiny.h), VIDEO SETTINGS; debug.sasr.shiny = 1 racer shadows + 2 track shadows + 4 reflections + 8 filtered. Data in the same folders. */
    if (prop_int("debug.sasr.shiny", 0) > 0) g_sasr_shiny = prop_int("debug.sasr.shiny", 0) & SASR_SHINY_ALL;
    sasr_shiny_init(path, lights);
    snprintf(path, sizeof path, "%s/input.txt", dir);
    if ((f = fopen(path, "rb"))) {
        static char script[16384];
        size_t n = fread(script, 1, sizeof script - 1, f);
        fclose(f);
        script[n] = 0;
        sasr_inscript_parse(script);
        SLOG_I("input script %s: %d events", path, sasr_inscript_count());
    }
    sasr_crash_device_report(logs, sasr_app_version(), sasr_display_hz(), s_win_w, s_win_h, dir, s_rom, (unsigned long)s_rom_size);
    return 1;
}

/* Glue thread, with the surface (GL current) once storage.c has found the game folder. */
static void start_game(void)
{
    if (s_game_started || s_surf == EGL_NO_SURFACE || !s_renderer_ready) return;
    const char *dir = sasr_storage_game_dir();
    if (!dir) return;
    if (!load_rom_from_dir(dir)) {
        SLOG_E("cannot load the ROM from %s; checking again at the next focus", dir);
        sasr_storage_retry();
        return;
    }
    s_game_started = 1;
    net_setup(dir);
    if (prop_int("debug.sasr.audio", 1)) {
        int lat_ms = prop_int("debug.sasr.audiolat", 40);
        if (lat_ms < 10) lat_ms = 10;
        sasr_audio_config(48000, 48 * lat_ms);
        sasr_android_audio_start(48000, 480);
        sasr_android_audio_pause(!s_resumed);
    }
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 8u << 20);
    pthread_create(&s_game_thread, &a, game_main, NULL);
    core_keeper_start();
}

/* ------------------------------------------------------------------ input */
/* Controller -> SASR_PAD_* bits (a standard modern pad, Xbox names: A = bottom face button); the
 * player's map (CONTROLS screen, sasr/portcfg.h) turns them into DS keys. Sticks, hats and analog
 * triggers report as their digital directions / buttons, and the sticks and triggers also go to
 * g_sasr_analog (sasr/analog.h: analog steering, gas and the camera stick). The Back key is the
 * pad's Back/Select (DS Select by default): the Shield has no Select button. */

static u32 key_bit(int32_t code)
{
    switch (code) {
    case AKEYCODE_BUTTON_A: case AKEYCODE_DPAD_CENTER: return 1u << SASR_PAD_A;
    case AKEYCODE_BUTTON_B: return 1u << SASR_PAD_B;
    case AKEYCODE_BUTTON_X: return 1u << SASR_PAD_X;
    case AKEYCODE_BUTTON_Y: return 1u << SASR_PAD_Y;
    case AKEYCODE_BUTTON_L1: return 1u << SASR_PAD_LB;
    case AKEYCODE_BUTTON_R1: return 1u << SASR_PAD_RB;
    case AKEYCODE_BUTTON_L2: return 1u << SASR_PAD_LT;
    case AKEYCODE_BUTTON_R2: return 1u << SASR_PAD_RT;
    case AKEYCODE_BUTTON_THUMBL: return 1u << SASR_PAD_L3;
    case AKEYCODE_BUTTON_THUMBR: return 1u << SASR_PAD_R3;
    case AKEYCODE_BUTTON_START: case AKEYCODE_ENTER: return 1u << SASR_PAD_START;
    case AKEYCODE_BUTTON_SELECT: case AKEYCODE_BACK: return 1u << SASR_PAD_BACK;
    case AKEYCODE_DPAD_UP: return 1u << SASR_PAD_DUP;
    case AKEYCODE_DPAD_DOWN: return 1u << SASR_PAD_DDOWN;
    case AKEYCODE_DPAD_LEFT: return 1u << SASR_PAD_DLEFT;
    case AKEYCODE_DPAD_RIGHT: return 1u << SASR_PAD_DRIGHT;
    default: return 0;
    }
}

static u32 axis_dirs(float x, float y, int up, int down, int left, int right)
{
    u32 k = 0;
    if (x > 0.5f) k |= 1u << right;
    if (x < -0.5f) k |= 1u << left;
    if (y < -0.5f) k |= 1u << up;
    if (y > 0.5f) k |= 1u << down;
    return k;
}

static float stronger(float a, float b) { return (a < 0 ? -a : a) >= (b < 0 ? -b : b) ? a : b; }

static void update_keys(void) { g_sasr_keys = sasr_portcfg_pad_keys(s_btn_keys | s_axis_keys | s_btn_tap) | s_script_keys | s_touch_keys; }

/* Touch screen while the on-screen touch controls are shown (sasr/touchpad.h): every finger goes
 * to them; one finger they do not own (MENU mode only) can still be the DS touch. */
static int32_t s_ds_finger = -1;
static void ds_touch_at(float x, float y)
{
    int tx, ty;
    if (sasr_glr_touch(x, y, &tx, &ty)) { g_sasr_touch_x = tx; g_sasr_touch_y = ty; g_sasr_touch_down = 1; }
    else g_sasr_touch_down = 0;
}

static void touch_controls_event(AInputEvent *ev, int32_t act)
{
    int32_t a = act & AMOTION_EVENT_ACTION_MASK;
    size_t idx = (size_t)((act & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT);
    if (a == AMOTION_EVENT_ACTION_CANCEL) {
        sasr_touchpad_reset();
        s_ds_finger = -1; g_sasr_touch_down = 0;
        return;
    }
    if (a == AMOTION_EVENT_ACTION_MOVE) {
        for (size_t i = 0; i < AMotionEvent_getPointerCount(ev); i++) {
            int32_t id = AMotionEvent_getPointerId(ev, i);
            float x = AMotionEvent_getX(ev, i), y = AMotionEvent_getY(ev, i);
            if (id == s_ds_finger) ds_touch_at(x, y);
            else sasr_touchpad_pointer(id, SASR_TP_PTR_MOVE, x, y);
        }
        return;
    }
    if (idx >= AMotionEvent_getPointerCount(ev)) return;
    int32_t id = AMotionEvent_getPointerId(ev, idx);
    float x = AMotionEvent_getX(ev, idx), y = AMotionEvent_getY(ev, idx);
    if (a == AMOTION_EVENT_ACTION_DOWN || a == AMOTION_EVENT_ACTION_POINTER_DOWN) {
        if (!sasr_touchpad_pointer(id, SASR_TP_PTR_DOWN, x, y) && s_ds_finger < 0) { s_ds_finger = id; ds_touch_at(x, y); }
    } else if (a == AMOTION_EVENT_ACTION_UP || a == AMOTION_EVENT_ACTION_POINTER_UP) {
        if (id == s_ds_finger) { s_ds_finger = -1; g_sasr_touch_down = 0; }
        else sasr_touchpad_pointer(id, SASR_TP_PTR_UP, x, y);
        if (a == AMOTION_EVENT_ACTION_UP) sasr_touchpad_reset();   /* last finger up: nothing can stay held */
    }
}

static int32_t on_input(struct android_app *app, AInputEvent *ev)
{
    (void)app;
    int32_t type = AInputEvent_getType(ev);
    if (type == AINPUT_EVENT_TYPE_KEY) {
        u32 bit = key_bit(AKeyEvent_getKeyCode(ev));
        if (s_key_log)
            SLOG_I("keys: code %d action %d source %08X -> pad %08X", AKeyEvent_getKeyCode(ev), AKeyEvent_getAction(ev),
                   AInputEvent_getSource(ev), bit);
        if (!bit) return 0;
        int32_t act = AKeyEvent_getAction(ev);
        int down = act == AKEY_EVENT_ACTION_DOWN;
        if (down) { s_btn_keys |= bit; __atomic_fetch_or(&s_btn_tap, bit, __ATOMIC_ACQ_REL); }
        else if (act == AKEY_EVENT_ACTION_UP) s_btn_keys &= ~bit;
        if (bit == 1u << SASR_PAD_LT) { s_lt_key = down; analog_triggers(); }
        if (bit == 1u << SASR_PAD_RT) { s_rt_key = down; analog_triggers(); }
        update_keys();
        return 1;
    }
    if (type != AINPUT_EVENT_TYPE_MOTION) return 0;
    int32_t src = AInputEvent_getSource(ev);
    if ((src & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK || (src & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD) {
        float x = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_X, 0);
        float y = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_Y, 0);
        /* right stick: Z / RZ on the standard mapping, RX / RY on some pads */
        float rx = stronger(AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_Z, 0), AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_RX, 0));
        float ry = stronger(AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_RZ, 0), AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_RY, 0));
        float hx = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_HAT_X, 0);
        float hy = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_HAT_Y, 0);
        float lt = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_LTRIGGER, 0);
        float rt = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_RTRIGGER, 0);
        float br = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_BRAKE, 0);
        float gs = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_GAS, 0);
        u32 k = axis_dirs(x, y, SASR_PAD_LS_UP, SASR_PAD_LS_DOWN, SASR_PAD_LS_LEFT, SASR_PAD_LS_RIGHT)
              | axis_dirs(rx, ry, SASR_PAD_RS_UP, SASR_PAD_RS_DOWN, SASR_PAD_RS_LEFT, SASR_PAD_RS_RIGHT)
              | axis_dirs(hx, hy, SASR_PAD_DUP, SASR_PAD_DDOWN, SASR_PAD_DLEFT, SASR_PAD_DRIGHT);
        if (lt > 0.5f || br > 0.5f) k |= 1u << SASR_PAD_LT;
        if (rt > 0.5f || gs > 0.5f) k |= 1u << SASR_PAD_RT;
        s_axis_keys = k;
        g_sasr_analog.lx = analog_s16(x); g_sasr_analog.ly = analog_s16(y);
        g_sasr_analog.rx = analog_s16(rx); g_sasr_analog.ry = analog_s16(ry);
        s_lt_axis = lt > br ? lt : br;
        if (s_lt_axis > 0.05f || s_rt_axis > 0.05f || rt > 0.05f || gs > 0.05f) s_trig_axis = 1;
        s_rt_axis = rt > gs ? rt : gs;
        analog_triggers();
        update_keys();
        return 1;
    }
    if ((src & AINPUT_SOURCE_TOUCHSCREEN) == AINPUT_SOURCE_TOUCHSCREEN) {
        if (sasr_touchpad_active() || s_ds_finger >= 0) {
            touch_controls_event(ev, AMotionEvent_getAction(ev));
            return 1;
        }
        int32_t act = AMotionEvent_getAction(ev) & AMOTION_EVENT_ACTION_MASK;
        if (act == AMOTION_EVENT_ACTION_UP || act == AMOTION_EVENT_ACTION_CANCEL) { g_sasr_touch_down = 0; return 1; }
        int tx, ty;
        if (sasr_glr_touch(AMotionEvent_getX(ev, 0), AMotionEvent_getY(ev, 0), &tx, &ty)) {
            g_sasr_touch_x = tx; g_sasr_touch_y = ty; g_sasr_touch_down = 1;
        } else g_sasr_touch_down = 0;
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ lifecycle */
static void on_cmd(struct android_app *app, int32_t cmd)
{
    switch (cmd) {
    case APP_CMD_INIT_WINDOW:
        if (app->window) { surface_create(app->window); start_game(); }
        break;
    case APP_CMD_TERM_WINDOW: surface_destroy(); break;
    case APP_CMD_WINDOW_RESIZED: case APP_CMD_CONFIG_CHANGED:
        if (s_surf != EGL_NO_SURFACE) {
            eglQuerySurface(s_dpy, s_surf, EGL_WIDTH, &s_win_w);
            eglQuerySurface(s_dpy, s_surf, EGL_HEIGHT, &s_win_h);
        }
        break;
    case APP_CMD_RESUME: s_resumed = 1; sasr_android_audio_pause(0); break;
    case APP_CMD_PAUSE: s_resumed = 0; sasr_android_audio_pause(1); sasr_save_flush(); break;
    case APP_CMD_STOP: case APP_CMD_DESTROY: sasr_save_flush(); break;
    case APP_CMD_GAINED_FOCUS: s_focused = 1; break;
    case APP_CMD_LOST_FOCUS: s_focused = 0; s_btn_keys = s_axis_keys = s_btn_tap = 0; s_lt_key = s_rt_key = 0;
        s_lt_axis = s_rt_axis = 0; memset((void *)&g_sasr_analog, 0, sizeof g_sasr_analog); update_keys(); g_sasr_touch_down = 0;
        sasr_touchpad_reset(); s_ds_finger = -1; break;
    default: break;
    }
}

static void render_if_pending(void)
{
    if (s_surf == EGL_NO_SURFACE || !s_renderer_ready || !s_resumed || !s_focused) return;
    pthread_mutex_lock(&s_mx);
    int pending = s_frame_pending;
    double t0 = 0;
    FrameRec *fl = NULL;
    if (pending) {
        t0 = now_ms();
        s_wake_last = t0 - s_posted_at;
        static int gl_prof_armed;
        if (s_sprof_hz > 0 && s_sprof_thread >= 1 && !gl_prof_armed && s_frames >= s_sprof_from) {
            gl_prof_armed = 1;
            SLOG_I("sprof: GL thread %s", sasr_sprof_start(s_sprof_hz) ? "started" : "FAILED");
        }
        sasr_glr_latch(s_win_w, s_win_h);   /* reads guest state: the game thread is blocked */
        s_latch_last = now_ms() - t0;
        fl = s_fl ? &s_fl[s_frames % FL_MAX] : NULL;
        s_frame_pending = 0;
        pthread_cond_signal(&s_cv);
    }
    pthread_mutex_unlock(&s_mx);
    if (pending) {
        /* The game runs again: the GL work for the latched frame, the window blit and the swap
         * (which waits for display buffers) all overlap it. */
        double t1 = now_ms(), t_issued;
        int pics = 1;
        sasr_glr_issue(s_win_w, s_win_h);
        sasr_glr_present(s_win_w, s_win_h);
        t_issued = now_ms() - t1;
        present_at_step();
        eglSwapBuffers(s_dpy, s_surf);
        while (sasr_glr_second()) {     /* 120 fps: queued for the refreshes after the first one's */
            pics++;
            sasr_glr_issue_second(s_win_w, s_win_h);
            sasr_glr_present(s_win_w, s_win_h);
            eglSwapBuffers(s_dpy, s_surf);
        }
        if (pics > 1) s_seconds++;
        if (g_sasr_interp) vsync_ask();
        sasr_glr_begin(s_win_w, s_win_h);   /* next present target: any driver throttle waits here */
        s_gl_ms += t1 - t0;
        s_issue_last = now_ms() - t1;
        if (fl) { fl->issue = (float)t_issued; fl->swap = (float)(s_issue_last - t_issued); fl->pics = (u8)pics; }
        s_swap_ms += now_ms() - t1;
    }
}

/* ---- UI thread: immersive fullscreen (no Java code, so JNI from the activity callbacks) ---- */

void sasr_glue_onCreate(ANativeActivity *activity, void *saved, size_t saved_size);
static void (*s_glue_focus)(ANativeActivity *, int);
static void (*s_glue_resume)(ANativeActivity *);

static jobject call_obj(JNIEnv *env, jobject o, const char *name, const char *sig)
{
    jclass c = (*env)->GetObjectClass(env, o);
    jmethodID m = (*env)->GetMethodID(env, c, name, sig);
    (*env)->DeleteLocalRef(env, c);
    return m ? (*env)->CallObjectMethod(env, o, m) : NULL;
}

static void apply_immersive(ANativeActivity *a)
{
    JNIEnv *env = a->env;
    if (a->sdkVersion < 19) return;  /* IMMERSIVE_STICKY is API 19 */
    jobject win = call_obj(env, a->clazz, "getWindow", "()Landroid/view/Window;");
    if (!win) goto out;
    jobject decor = call_obj(env, win, "getDecorView", "()Landroid/view/View;");
    if (decor) {
        jclass vc = (*env)->GetObjectClass(env, decor);
        jmethodID set = (*env)->GetMethodID(env, vc, "setSystemUiVisibility", "(I)V");
        /* LAYOUT_STABLE|LAYOUT_HIDE_NAVIGATION|LAYOUT_FULLSCREEN|HIDE_NAVIGATION|FULLSCREEN|IMMERSIVE_STICKY */
        if (set) (*env)->CallVoidMethod(env, decor, set, 0x100 | 0x200 | 0x400 | 0x2 | 0x4 | 0x1000);
        (*env)->DeleteLocalRef(env, vc);
        (*env)->DeleteLocalRef(env, decor);
    }
    if (a->sdkVersion >= 28 && !(*env)->ExceptionCheck(env)) {
        /* Draw under the display cutout too (LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES). */
        jobject lp = call_obj(env, win, "getAttributes", "()Landroid/view/WindowManager$LayoutParams;");
        if (lp) {
            jclass lc = (*env)->GetObjectClass(env, lp);
            jfieldID f = (*env)->GetFieldID(env, lc, "layoutInDisplayCutoutMode", "I");
            jclass wc = (*env)->GetObjectClass(env, win);
            jmethodID sa = (*env)->GetMethodID(env, wc, "setAttributes", "(Landroid/view/WindowManager$LayoutParams;)V");
            if (f && sa && (*env)->GetIntField(env, lp, f) != 1) {
                (*env)->SetIntField(env, lp, f, 1);
                (*env)->CallVoidMethod(env, win, sa, lp);
            }
            (*env)->DeleteLocalRef(env, wc);
            (*env)->DeleteLocalRef(env, lc);
            (*env)->DeleteLocalRef(env, lp);
        }
    }
    (*env)->DeleteLocalRef(env, win);
out:
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        SLOG_W("immersive mode setup threw; leaving system bars");
    }
}

static void on_focus_ui(ANativeActivity *a, int focused)
{
    if (focused) apply_immersive(a);
    if (s_glue_focus) s_glue_focus(a, focused);
    if (focused) sasr_storage_on_focus(a);   /* permission prompt / setup messages, then game folder */
}

static void on_resume_ui(ANativeActivity *a)
{
    sasr_storage_on_resume(a);
    if (s_glue_resume) s_glue_resume(a);
}

JNIEXPORT void ANativeActivity_onCreate(ANativeActivity *activity, void *saved, size_t saved_size)
{
    g_sasr_log_level = prop_int("debug.sasr.log", SASR_LOG_INFO);
    sasr_storage_on_create(activity);              /* paths, app version (JNI, UI thread) */
    sasr_crash_install(sasr_app_version());        /* before the glue starts the app thread */
    sasr_glue_onCreate(activity, saved, saved_size);
    s_glue_focus = activity->callbacks->onWindowFocusChanged;
    activity->callbacks->onWindowFocusChanged = on_focus_ui;
    s_glue_resume = activity->callbacks->onResume;
    activity->callbacks->onResume = on_resume_ui;
    apply_immersive(activity);
}

/* Display cutouts (API 28+): the camera hole / notch rectangles from DisplayCutout.getBoundingRects,
 * as fractions of the decor view, for the race HUD (sasr_glr_set_cutouts). Polled about once a
 * second from this thread: sensorLandscape flips by 180 degrees (the hole changes sides) without a
 * configuration change or focus event. JNI getters only; this thread stays attached. */
static JNIEnv *s_main_env;
static double s_cutout_next;

static void cutout_poll(void)
{
    ANativeActivity *a = s_app->activity;
    if (a->sdkVersion < 28 || !s_renderer_ready) return;
    double t = now_ms();
    if (t < s_cutout_next) return;
    s_cutout_next = t + 1000.0;
    if (!s_main_env && (*a->vm)->AttachCurrentThread(a->vm, &s_main_env, NULL) != 0) { s_main_env = NULL; return; }
    JNIEnv *env = s_main_env;
    if ((*env)->PushLocalFrame(env, 32) != 0) { (*env)->ExceptionClear(env); return; }
    float rects[4][4];
    int n = 0, ok = 0;
    jobject win = call_obj(env, a->clazz, "getWindow", "()Landroid/view/Window;");
    jobject decor = win ? call_obj(env, win, "getDecorView", "()Landroid/view/View;") : NULL;
    jobject ins = decor ? call_obj(env, decor, "getRootWindowInsets", "()Landroid/view/WindowInsets;") : NULL;
    if (decor && !(*env)->ExceptionCheck(env)) {
        jclass vc = (*env)->GetObjectClass(env, decor);
        jmethodID gw = (*env)->GetMethodID(env, vc, "getWidth", "()I"), gh = (*env)->GetMethodID(env, vc, "getHeight", "()I");
        int vw = gw ? (*env)->CallIntMethod(env, decor, gw) : 0, vh = gh ? (*env)->CallIntMethod(env, decor, gh) : 0;
        jobject dc = ins ? call_obj(env, ins, "getDisplayCutout", "()Landroid/view/DisplayCutout;") : NULL;
        ok = ins != NULL && vw > 0 && vh > 0;
        jobject list = dc ? call_obj(env, dc, "getBoundingRects", "()Ljava/util/List;") : NULL;
        if (ok && list && !(*env)->ExceptionCheck(env)) {
            jclass lc = (*env)->FindClass(env, "java/util/List");
            jclass rc = (*env)->FindClass(env, "android/graphics/Rect");
            jmethodID size = (*env)->GetMethodID(env, lc, "size", "()I");
            jmethodID get = (*env)->GetMethodID(env, lc, "get", "(I)Ljava/lang/Object;");
            jfieldID fl = (*env)->GetFieldID(env, rc, "left", "I"), ft = (*env)->GetFieldID(env, rc, "top", "I");
            jfieldID fr = (*env)->GetFieldID(env, rc, "right", "I"), fb = (*env)->GetFieldID(env, rc, "bottom", "I");
            int cnt = (*env)->CallIntMethod(env, list, size);
            for (int i = 0; i < cnt && n < 4 && !(*env)->ExceptionCheck(env); i++) {
                jobject r = (*env)->CallObjectMethod(env, list, get, i);
                if (!r) continue;
                rects[n][0] = (float)(*env)->GetIntField(env, r, fl) / (float)vw;
                rects[n][1] = (float)(*env)->GetIntField(env, r, ft) / (float)vh;
                rects[n][2] = (float)(*env)->GetIntField(env, r, fr) / (float)vw;
                rects[n][3] = (float)(*env)->GetIntField(env, r, fb) / (float)vh;
                n++;
                (*env)->DeleteLocalRef(env, r);
            }
        }
    }
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); ok = 0; }
    (*env)->PopLocalFrame(env, NULL);
    if (ok) sasr_glr_set_cutouts(&rects[0][0], n);   /* insets not known yet (not laid out): keep the last */
}

/* The display's refresh rate, once a second, and the wish for a fast one while FRAME RATE is set to
 * 120 (ANativeWindow_setFrameRate, API 30+: devices that idle at 60 Hz switch over). */
static void display_poll(void)
{
    static double t_next;
    static float asked;
    static ANativeWindow *asked_win;
    ANativeActivity *a = s_app->activity;
    double t = now_ms();
    if (t < t_next || s_surf == EGL_NO_SURFACE || !s_renderer_ready) return;
    t_next = t + 1000.0;
    int force = prop_int("debug.sasr.fps", 0);      /* 30 / 60 / 120: over the setting */
    if (force > 0) { g_sasr_glr_want120 = force >= 120; g_sasr_glr_want30 = force == 30; }
    s_pres_ofs = prop_int("debug.sasr.presofs", -1);
    if (a->sdkVersion >= 30) {
        static int32_t (*set_rate)(ANativeWindow *, float, int8_t);
        static int looked;
        if (!looked) {
            looked = 1;
            void *lib = dlopen("libandroid.so", RTLD_NOW);
            if (lib) set_rate = (int32_t (*)(ANativeWindow *, float, int8_t))dlsym(lib, "ANativeWindow_setFrameRate");
        }
        float want = g_sasr_glr_want120 ? 120.0f : 0.0f;
        if (set_rate && (want != asked || (want > 0.0f && s_app->window != asked_win))) {
            set_rate(s_app->window, want, 0);
            asked = want; asked_win = s_app->window;
        }
    }
    if (!s_main_env && (*a->vm)->AttachCurrentThread(a->vm, &s_main_env, NULL) != 0) { s_main_env = NULL; return; }
    JNIEnv *env = s_main_env;
    if ((*env)->PushLocalFrame(env, 16) != 0) { (*env)->ExceptionClear(env); return; }
    jobject wm = call_obj(env, a->clazz, "getWindowManager", "()Landroid/view/WindowManager;");
    jobject disp = wm ? call_obj(env, wm, "getDefaultDisplay", "()Landroid/view/Display;") : NULL;
    if (disp && !(*env)->ExceptionCheck(env)) {
        jmethodID m = (*env)->GetMethodID(env, (*env)->GetObjectClass(env, disp), "getRefreshRate", "()F");
        float hz = m ? (*env)->CallFloatMethod(env, disp, m) : 0.0f;
        if (!(*env)->ExceptionCheck(env) && hz > 0.0f && hz != g_sasr_glr_display_hz) {
            SLOG_I("display: %.2f Hz", hz);
            g_sasr_glr_display_hz = hz;
        }
    }
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->PopLocalFrame(env, NULL);
}

void android_main(struct android_app *app)
{
    s_app = app;
    app->onAppCmd = on_cmd;
    app->onInputEvent = on_input;
    sasr_crash_thread();
    pthread_setname_np(pthread_self(), "sasr-main");
    ANativeActivity_setWindowFlags(app->activity, AWINDOW_FLAG_KEEP_SCREEN_ON | AWINDOW_FLAG_FULLSCREEN, 0);
    SLOG_I("SASR %s starting (%s)", sasr_app_version(), sizeof(void *) == 8 ? "arm64" : "armv7");
    for (;;) {
        int events;
        struct android_poll_source *src = NULL;
        /* Until the game runs, wake up regularly: the UI thread may have found the game folder. */
        int r = ALooper_pollOnce(s_game_started ? -1 : 100, NULL, &events, (void **)&src);
        if (r >= 0 && src) src->process(app, src);
        if (!s_game_started) start_game();
        if (app->destroyRequested) {
            SLOG_I("destroy requested: exiting");
            surface_destroy();
            exit(0);
        }
        render_if_pending();
        cutout_poll();
        display_poll();
        if (s_net_lock_want != s_net_lock_have) {
            ANativeActivity *na = app->activity;
            if (s_main_env || (*na->vm)->AttachCurrentThread(na->vm, &s_main_env, NULL) == 0) net_lock_poll(s_main_env);
            else s_main_env = NULL;
        }
    }
}
