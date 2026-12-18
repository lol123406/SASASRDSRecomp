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
 * ROM: the first *.nds found in the app's external files dir
 *   (/sdcard/Android/data/com.sasr.recomp/files, no permission needed), then /sdcard/games/sasr/.
 * Test automation: an input.txt next to the ROM is a frame-timed input script (sasr/inscript.h),
 *   applied on top of the controls; frame 0 = first VBlank.
 * Overrides: system properties debug.sasr.scale (3D = 192*N lines; default: the window height),
 *   debug.sasr.log (0-3),
 *   debug.sasr.audio (0 = no sound), debug.sasr.audiolat (queued sound target in ms, default 40),
 *   debug.sasr.sprof=HZ + sproffrom/sprofto (frames): game-thread sampling profile -> sprof.txt.
 * Sound: OpenSL ES (audio_sles.c) drains the runtime ring; paused with the activity.
 * Save: sasr.sav next to the ROM (raw backup image, emulator-compatible; runtime/src/save.c writes
 *   it in the background after each in-game save and is flushed on pause). debug.sasr.nosave=1:
 *   blank, not persisted. */
#include <android/log.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include <dirent.h>
#include <dlfcn.h>
#include <EGL/egl.h>
#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>
#include "sasr/runtime.h"
#include "sasr/video.h"
#include "sasr/inscript.h"
#include "sasr/romfs.h"
#include "sasr/save.h"
#include "sasr/sound.h"
#include "audio_sles.h"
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

static void *gl_getproc(const char *name)
{
    void *p = s_gles_lib ? dlsym(s_gles_lib, name) : NULL;
    if (!p) p = (void *)eglGetProcAddress(name);
    return p;
}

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
        g_sasr_div_log = prop_int("debug.sasr.divlog", 0);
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

static volatile u32 s_btn_keys, s_axis_keys, s_script_keys;  /* glue thread / game thread (script) */
static int s_script_touch;

/* Game thread, once per VBlank: scripted input on top of the live controls. */
static void apply_script(void)
{
    u32 keys = 0;
    int touch = 0, tx = 0, ty = 0;
    sasr_inscript_apply(s_frames, &keys, &touch, &tx, &ty);
    s_script_keys = keys;
    g_sasr_keys = s_btn_keys | s_axis_keys | keys;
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

static void game_vblank(void *user)
{
    (void)user;
    static double t_last;
    double t0 = now_ms();
    long frame = ++s_frames;            /* frame N = the Nth VBlank, as on the host */
    if (s_hash_every > 0 && frame % s_hash_every == 0) sasr_state_hash_log(frame);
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
    if (t_last > 0) s_emu_ms += t0 - t_last;
    pthread_mutex_lock(&s_mx);
    s_frame_pending = 1;
    ALooper_wake(s_app->looper);
    while (s_frame_pending) pthread_cond_wait(&s_cv, &s_mx);
    pthread_mutex_unlock(&s_mx);

    /* Pace to the DS frame rate. */
    const long period_ns = (long)(1e9 * 2130.0 * 263.0 / 33513982.0);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    s_next.tv_nsec += period_ns;
    while (s_next.tv_nsec >= 1000000000L) { s_next.tv_nsec -= 1000000000L; s_next.tv_sec++; }
    long long behind = ((long long)now.tv_sec - s_next.tv_sec) * 1000000000LL + (now.tv_nsec - s_next.tv_nsec);
    if (behind > 4LL * period_ns) s_next = now;                     /* paused or far behind: resync */
    else clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &s_next, NULL);
    t_last = now_ms();
    s_wait_ms += t_last - t0;
    if (sasr_inscript_count()) apply_script();
    if (frame % 600 == 0) {
        SLOG_I("frame %ld: emulation %.2f ms, handoff+pacing %.2f ms (latch while stopped %.2f ms, GL issue+present+swap %.2f ms) per frame; keys btn %03X axis %03X",
               s_frames, s_emu_ms / 600.0, s_wait_ms / 600.0, s_gl_ms / 600.0, s_swap_ms / 600.0, s_btn_keys, s_axis_keys);
        SLOG_I("audio: %d frames queued, %u underrun, %u dropped (frames, since start)", sasr_audio_queued(),
               g_sasr_audio_underrun, g_sasr_audio_dropped);
        s_emu_ms = s_wait_ms = s_gl_ms = s_swap_ms = 0;
    }
}

static void *game_main(void *arg)
{
    (void)arg;
    g_sasr_platform.vblank = game_vblank;
    g_sasr_video_gpu3d = 1;
    clock_gettime(CLOCK_MONOTONIC, &s_next);
    Cpu *c = sasr_boot(s_rom, s_rom_size);
    sasr_run(c);
    return NULL;
}

static int load_rom_from_dir(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    char path[1024] = { 0 };
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n > 4 && !strcasecmp(e->d_name + n - 4, ".nds")) { snprintf(path, sizeof path, "%s/%s", dir, e->d_name); break; }
    }
    closedir(d);
    if (!path[0]) return 0;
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
    /* Mod folder: <files dir>/mods/<NitroFS path> replaces ROM files (debug.sasr.nomods=1: off). */
    if (!prop_int("debug.sasr.nomods", 0)) {
        snprintf(path, sizeof path, "%s/mods", dir);
        sasr_romfs_apply_overrides(&s_rom, &s_rom_size, path);
    }
    if (!prop_int("debug.sasr.nosave", 0)) {
        snprintf(path, sizeof path, "%s/sasr.sav", dir);
        sasr_save_open(path);
    } else sasr_save_open(NULL);
    snprintf(path, sizeof path, "%s/input.txt", dir);
    if ((f = fopen(path, "rb"))) {
        static char script[16384];
        size_t n = fread(script, 1, sizeof script - 1, f);
        fclose(f);
        script[n] = 0;
        sasr_inscript_parse(script);
        SLOG_I("input script %s: %d events", path, sasr_inscript_count());
    }
    return 1;
}

static void start_game(void)
{
    if (s_game_started) return;
    const char *ext = s_app->activity->externalDataPath;
    if (!(ext && load_rom_from_dir(ext)) && !load_rom_from_dir("/sdcard/games/sasr") &&
        !load_rom_from_dir("/storage/emulated/0/games/sasr")) {
        SLOG_E("no .nds ROM found: adb push it to %s/ or /sdcard/games/sasr/", ext ? ext : "?");
        return;
    }
    s_game_started = 1;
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
}

/* ------------------------------------------------------------------ input */
/* g_sasr_keys bits: 0 A, 1 B, 2 Select, 3 Start, 4 Right, 5 Left, 6 Up, 7 Down, 8 R, 9 L, 10 X, 11 Y.
 * Face buttons map by position (Xbox/Shield layout -> DS layout): bottom = B, right = A,
 * left = Y, top = X. Sticks and hats drive the D-pad; analog triggers drive L/R. */

static u32 key_bit(int32_t code)
{
    switch (code) {
    case AKEYCODE_BUTTON_A: return 1u << 1;
    case AKEYCODE_BUTTON_B: return 1u << 0;
    case AKEYCODE_BUTTON_X: return 1u << 11;
    case AKEYCODE_BUTTON_Y: return 1u << 10;
    case AKEYCODE_BUTTON_L1: case AKEYCODE_BUTTON_L2: return 1u << 9;
    case AKEYCODE_BUTTON_R1: case AKEYCODE_BUTTON_R2: return 1u << 8;
    case AKEYCODE_BUTTON_START: case AKEYCODE_ENTER: return 1u << 3;
    case AKEYCODE_BUTTON_SELECT: case AKEYCODE_BACK: return 1u << 2;
    case AKEYCODE_DPAD_RIGHT: return 1u << 4;
    case AKEYCODE_DPAD_LEFT: return 1u << 5;
    case AKEYCODE_DPAD_UP: return 1u << 6;
    case AKEYCODE_DPAD_DOWN: return 1u << 7;
    default: return 0;
    }
}

static void update_keys(void) { g_sasr_keys = s_btn_keys | s_axis_keys | s_script_keys; }

static int32_t on_input(struct android_app *app, AInputEvent *ev)
{
    (void)app;
    int32_t type = AInputEvent_getType(ev);
    if (type == AINPUT_EVENT_TYPE_KEY) {
        u32 bit = key_bit(AKeyEvent_getKeyCode(ev));
        if (!bit) return 0;
        int32_t act = AKeyEvent_getAction(ev);
        if (act == AKEY_EVENT_ACTION_DOWN) s_btn_keys |= bit;
        else if (act == AKEY_EVENT_ACTION_UP) s_btn_keys &= ~bit;
        update_keys();
        return 1;
    }
    if (type != AINPUT_EVENT_TYPE_MOTION) return 0;
    int32_t src = AInputEvent_getSource(ev);
    if ((src & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK || (src & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD) {
        float x = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_X, 0);
        float y = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_Y, 0);
        float hx = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_HAT_X, 0);
        float hy = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_HAT_Y, 0);
        float lt = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_LTRIGGER, 0);
        float rt = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_RTRIGGER, 0);
        float br = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_BRAKE, 0);
        float gs = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_GAS, 0);
        u32 k = 0;
        if (x > 0.5f || hx > 0.5f) k |= 1u << 4;
        if (x < -0.5f || hx < -0.5f) k |= 1u << 5;
        if (y < -0.5f || hy < -0.5f) k |= 1u << 6;
        if (y > 0.5f || hy > 0.5f) k |= 1u << 7;
        if (lt > 0.5f || br > 0.5f) k |= 1u << 9;
        if (rt > 0.5f || gs > 0.5f) k |= 1u << 8;
        s_axis_keys = k;
        update_keys();
        return 1;
    }
    if ((src & AINPUT_SOURCE_TOUCHSCREEN) == AINPUT_SOURCE_TOUCHSCREEN) {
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
    case APP_CMD_LOST_FOCUS: s_focused = 0; s_btn_keys = s_axis_keys = 0; update_keys(); g_sasr_touch_down = 0; break;
    default: break;
    }
}

static void render_if_pending(void)
{
    if (s_surf == EGL_NO_SURFACE || !s_renderer_ready || !s_resumed || !s_focused) return;
    pthread_mutex_lock(&s_mx);
    int pending = s_frame_pending;
    double t0 = 0;
    if (pending) {
        t0 = now_ms();
        static int gl_prof_armed;
        if (s_sprof_hz > 0 && s_sprof_thread >= 1 && !gl_prof_armed && s_frames >= s_sprof_from) {
            gl_prof_armed = 1;
            SLOG_I("sprof: GL thread %s", sasr_sprof_start(s_sprof_hz) ? "started" : "FAILED");
        }
        sasr_glr_latch(s_win_w, s_win_h);   /* reads guest state: the game thread is blocked */
        s_frame_pending = 0;
        pthread_cond_signal(&s_cv);
    }
    pthread_mutex_unlock(&s_mx);
    if (pending) {
        /* The game runs again: the GL work for the latched frame, the window blit and the swap
         * (which waits for display buffers) all overlap it. */
        double t1 = now_ms();
        sasr_glr_issue(s_win_w, s_win_h);
        sasr_glr_present(s_win_w, s_win_h);
        eglSwapBuffers(s_dpy, s_surf);
        sasr_glr_begin(s_win_w, s_win_h);   /* next present target: any driver throttle waits here */
        s_gl_ms += t1 - t0;
        s_swap_ms += now_ms() - t1;
    }
}

/* ---- UI thread: immersive fullscreen (no Java code, so JNI from the activity callbacks) ---- */

void sasr_glue_onCreate(ANativeActivity *activity, void *saved, size_t saved_size);
static void (*s_glue_focus)(ANativeActivity *, int);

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
}

JNIEXPORT void ANativeActivity_onCreate(ANativeActivity *activity, void *saved, size_t saved_size)
{
    sasr_glue_onCreate(activity, saved, saved_size);
    s_glue_focus = activity->callbacks->onWindowFocusChanged;
    activity->callbacks->onWindowFocusChanged = on_focus_ui;
    apply_immersive(activity);
}

void android_main(struct android_app *app)
{
    s_app = app;
    app->onAppCmd = on_cmd;
    app->onInputEvent = on_input;
    g_sasr_log_level = prop_int("debug.sasr.log", SASR_LOG_INFO);
    ANativeActivity_setWindowFlags(app->activity, AWINDOW_FLAG_KEEP_SCREEN_ON | AWINDOW_FLAG_FULLSCREEN, 0);
    SLOG_I("SASR starting (%s)", sizeof(void *) == 8 ? "arm64" : "armv7");
    for (;;) {
        int events;
        struct android_poll_source *src = NULL;
        int r = ALooper_pollOnce(-1, NULL, &events, (void **)&src);
        if (r >= 0 && src) src->process(app, src);
        if (app->destroyRequested) {
            SLOG_I("destroy requested: exiting");
            surface_destroy();
            exit(0);
        }
        render_if_pending();
    }
}
