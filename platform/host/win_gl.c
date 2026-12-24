/* Host preview window: Win32 + WGL context driving the shared GL renderer (platform/gl).
 * Keys (a controller, through the player's controller map; DS keys with the default map): arrows = D-pad,
 * X = A, Z = B, S = X, A = Y, Q = L, W = R, Enter = Start, Backspace = Select, 1/2 = LT/RT, 3/4 = L3/R3,
 * TFGH = left stick, IJKL = right stick,
 * left mouse on the bottom screen = touch, Tab (held) = run unthrottled, Esc = quit,
 * F7 = official APK music on/off (settings stub until the settings screen has it, sasr/hq.h),
 * F8 = scene lighting off / low / high (sasr/scene_light.h). */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/portcfg.h"
#include "sasr/touchpad.h"
#include "sasr/analog.h"
#include "sasr/hq.h"
#include "sasr/scene_light.h"
#include "sasr/shiny.h"
#include "../gl/sasr_gl.h"
#include "../gl/gl_renderer.h"
#include "win_gl.h"

static HWND s_hwnd;
static HDC s_hdc;
static HGLRC s_ctx;
static int s_w, s_h, s_closed, s_fast;
static u32 s_keys;
static int s_touch, s_tx, s_ty;
static LARGE_INTEGER s_freq, s_next;

/* The keyboard stands in for a standard controller (SASR_PAD_* bits; the player's controller map
 * in sasr/portcfg.h turns them into DS keys). With the default map the DS keys are where they
 * always were: X = A, Z = B, A = Y, S = X, Q = L, W = R, Enter = Start, Backspace = Select. */
static u32 key_bit(WPARAM vk)
{
    switch (vk) {
    case 'Z': return 1u << SASR_PAD_A;
    case 'X': return 1u << SASR_PAD_B;
    case 'A': return 1u << SASR_PAD_X;
    case 'S': return 1u << SASR_PAD_Y;
    case 'Q': return 1u << SASR_PAD_LB;
    case 'W': return 1u << SASR_PAD_RB;
    case '1': return 1u << SASR_PAD_LT;
    case '2': return 1u << SASR_PAD_RT;
    case '3': return 1u << SASR_PAD_L3;
    case '4': return 1u << SASR_PAD_R3;
    case VK_RETURN: return 1u << SASR_PAD_START;
    case VK_BACK: return 1u << SASR_PAD_BACK;
    case VK_UP: return 1u << SASR_PAD_DUP;
    case VK_DOWN: return 1u << SASR_PAD_DDOWN;
    case VK_LEFT: return 1u << SASR_PAD_DLEFT;
    case VK_RIGHT: return 1u << SASR_PAD_DRIGHT;
    case 'T': return 1u << SASR_PAD_LS_UP;
    case 'G': return 1u << SASR_PAD_LS_DOWN;
    case 'F': return 1u << SASR_PAD_LS_LEFT;
    case 'H': return 1u << SASR_PAD_LS_RIGHT;
    case 'I': return 1u << SASR_PAD_RS_UP;
    case 'K': return 1u << SASR_PAD_RS_DOWN;
    case 'J': return 1u << SASR_PAD_RS_LEFT;
    case 'L': return 1u << SASR_PAD_RS_RIGHT;
    default: return 0;
    }
}

static void mouse_touch(LPARAM lp, int down)
{
    int mx = (short)LOWORD(lp), my = (short)HIWORD(lp);
    int tx, ty;
    /* The mouse is one finger for the on-screen touch controls (sasr/touchpad.h) when they are
     * shown; what they own never becomes a DS touch. */
    static int s_tp_finger;
    if (s_tp_finger) {
        sasr_touchpad_pointer(0, down ? SASR_TP_PTR_MOVE : SASR_TP_PTR_UP, (float)mx, (float)my);
        s_tp_finger = down;
        s_touch = 0;
        return;
    }
    if (down && !s_touch && sasr_touchpad_pointer(0, SASR_TP_PTR_DOWN, (float)mx, (float)my)) {
        s_tp_finger = 1;
        return;
    }
    s_touch = 0;
    if (!down || !sasr_glr_touch((float)mx, (float)my, &tx, &ty)) return;
    s_touch = 1; s_tx = tx; s_ty = ty;
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CLOSE: s_closed = 1; return 0;
    case WM_SIZE: s_w = LOWORD(lp); s_h = HIWORD(lp); return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) s_closed = 1;
        if (wp == VK_TAB) s_fast = 1;
        if (wp == VK_F7 && !(lp & (1 << 30))) {      /* first press, not auto-repeat */
            int id = SASR_CFG_HQ + SASR_HQ_AUDIO;
            sasr_portcfg_set(id, !sasr_portcfg_get(id));
            sasr_portcfg_save();
            SLOG_I("F7: APK music %s%s", sasr_portcfg_get(id) ? "on" : "off",
                   sasr_hq_available(SASR_HQ_AUDIO) ? "" : " (no official APK found: DS music either way)");
        }
        if (wp == VK_F8 && !(lp & (1 << 30))) {      /* scene lighting: off / low / high; re-reads its data */
            static const char *const k_name[] = { "off", "low", "high" };
            sasr_portcfg_set(SASR_VID_LIGHTING, (g_sasr_light_level + 1) % SASR_LIGHT_LEVELS);
            sasr_portcfg_save();
            sasr_light_reload();
            SLOG_I("F8: scene lighting %s", k_name[g_sasr_light_level]);
        }
        if (wp == VK_F9 && !(lp & (1 << 30))) {      /* shiny mode: off, + racer shadows, + track shadows, + reflections, + their filter; re-reads its data */
            int m = g_sasr_shiny == 0 ? 1 : g_sasr_shiny == 1 ? 3 : g_sasr_shiny == 3 ? 7 : g_sasr_shiny == 7 ? 15 : 0;
            sasr_portcfg_set(SASR_VID_SHADOW_RACERS, m & 1);
            sasr_portcfg_set(SASR_VID_SHADOW_TRACK, m >> 1 & 1);
            sasr_portcfg_set(SASR_VID_REFLECTIONS, m >> 2 & 1);
            sasr_portcfg_set(SASR_VID_REFL_FILTER, m >> 3 & 1);
            sasr_portcfg_save();
            sasr_shiny_reload();
            SLOG_I("F9: racer shadows %s, track shadows %s, reflections %s%s", m & 1 ? "on" : "off", m & 2 ? "on" : "off", m & 4 ? "on" : "off", m & 8 ? ", filtered" : "");
        }
        s_keys |= key_bit(wp);
        return 0;
    case WM_KEYUP:
        if (wp == VK_TAB) s_fast = 0;
        s_keys &= ~key_bit(wp);
        return 0;
    case WM_KILLFOCUS: s_keys = 0; s_fast = 0; s_touch = 0; sasr_touchpad_reset(); return 0;
    case WM_LBUTTONDOWN: SetCapture(hwnd); mouse_touch(lp, 1); return 0;
    case WM_MOUSEMOVE: if (wp & MK_LBUTTON) mouse_touch(lp, 1); return 0;
    case WM_LBUTTONUP: ReleaseCapture(); mouse_touch(lp, 0); return 0;
    default: return DefWindowProcA(hwnd, msg, wp, lp);
    }
}

static void *gl_getproc(const char *name)
{
    void *p = (void *)wglGetProcAddress(name);
    if (!p || p == (void *)1 || p == (void *)2 || p == (void *)3 || p == (void *)-1)
        p = (void *)GetProcAddress(GetModuleHandleA("opengl32.dll"), name);
    return p;
}

int sasr_win_open(int w, int h, int visible, int scale, int lines)
{
    WNDCLASSA wc = { 0 };
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "SASRHost";
    RegisterClassA(&wc);
    RECT r = { 0, 0, w, h };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    s_hwnd = CreateWindowA("SASRHost", "SASR host preview", WS_OVERLAPPEDWINDOW | (visible ? WS_VISIBLE : 0), CW_USEDEFAULT,
                           CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!s_hwnd) { SLOG_E("CreateWindow failed"); return 0; }
    s_w = w; s_h = h;
    s_hdc = GetDC(s_hwnd);
    PIXELFORMATDESCRIPTOR pfd;
    memset(&pfd, 0, sizeof pfd);
    pfd.nSize = sizeof pfd; pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA; pfd.cColorBits = 32;
    int pf = ChoosePixelFormat(s_hdc, &pfd);
    if (!pf || !SetPixelFormat(s_hdc, pf, &pfd)) { SLOG_E("SetPixelFormat failed"); return 0; }
    s_ctx = wglCreateContext(s_hdc);
    if (!s_ctx || !wglMakeCurrent(s_hdc, s_ctx)) { SLOG_E("wglCreateContext failed"); return 0; }
    const char *missing = NULL;
    if (!sasr_gl_load(gl_getproc, &missing)) { SLOG_E("GL function %s missing", missing); return 0; }
    typedef BOOL(WINAPI * PFNSWAP)(int);
    PFNSWAP swap_interval = (PFNSWAP)gl_getproc("wglSwapIntervalEXT");
    if (swap_interval) swap_interval(0);   /* pacing comes from the emulated frame clock */
    SasrGlConfig cfg = { .gles = 0, .scale = scale, .lines = lines, .depth24 = 1 };
    if (!sasr_glr_init(&cfg)) return 0;
    if (visible) g_sasr_glr_display_hz = (float)GetDeviceCaps(s_hdc, VREFRESH);
    QueryPerformanceFrequency(&s_freq);
    QueryPerformanceCounter(&s_next);
    return 1;
}

void (*g_sasr_win_first)(void);

int sasr_win_frame(int throttle, int show)
{
    MSG m;
    while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
    if (s_closed) return 0;
    if (!show) goto pace;               /* 30 fps: a step without a picture */
    sasr_glr_frame(s_w > 0 ? s_w : 1, s_h > 0 ? s_h : 1);
    sasr_glr_present(s_w > 0 ? s_w : 1, s_h > 0 ? s_h : 1);
    SwapBuffers(s_hdc);
    if (sasr_glr_second()) {
        if (g_sasr_win_first) g_sasr_win_first();
        if (throttle && !s_fast) {      /* half a frame after the first picture's time */
            LARGE_INTEGER now;
            LONGLONG half = (LONGLONG)((double)s_freq.QuadPart * (2130.0 * 263.0) / 33513982.0 * 0.5);
            do {
                QueryPerformanceCounter(&now);
                if ((s_next.QuadPart + half - now.QuadPart) * 1000 / s_freq.QuadPart > 1) Sleep(1);
            } while (now.QuadPart < s_next.QuadPart + half && now.QuadPart > s_next.QuadPart - half);
        }
        sasr_glr_issue_second(s_w > 0 ? s_w : 1, s_h > 0 ? s_h : 1);
        sasr_glr_present(s_w > 0 ? s_w : 1, s_h > 0 ? s_h : 1);
        SwapBuffers(s_hdc);
    }
    sasr_glr_begin(s_w > 0 ? s_w : 1, s_h > 0 ? s_h : 1);
pace:
    if (throttle && !s_fast) {
        /* DS frame rate: 33513982 Hz / (2130 * 263) = 59.8261 Hz. */
        LONGLONG period = (LONGLONG)((double)s_freq.QuadPart * (2130.0 * 263.0) / 33513982.0);
        s_next.QuadPart += period;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (now.QuadPart > s_next.QuadPart + period * 4) s_next = now;     /* fell far behind: resync */
        while (now.QuadPart < s_next.QuadPart) {
            LONGLONG left_ms = (s_next.QuadPart - now.QuadPart) * 1000 / s_freq.QuadPart;
            if (left_ms > 1) Sleep((DWORD)(left_ms - 1));
            QueryPerformanceCounter(&now);
        }
    }
    return 1;
}

/* the stick / trigger keys also drive g_sasr_analog at full deflection (analog steering, gas on a
 * trigger and the camera stick); written only while one is or was just held, so a script's analog
 * events (sasr/inscript.h) are left alone otherwise */
static void keys_to_analog(void)
{
    static u32 s_prev;
    const u32 m = (1u << SASR_PAD_LS_UP) | (1u << SASR_PAD_LS_DOWN) | (1u << SASR_PAD_LS_LEFT)
                | (1u << SASR_PAD_LS_RIGHT) | (1u << SASR_PAD_RS_UP) | (1u << SASR_PAD_RS_DOWN)
                | (1u << SASR_PAD_RS_LEFT) | (1u << SASR_PAD_RS_RIGHT) | (1u << SASR_PAD_LT) | (1u << SASR_PAD_RT);
    u32 k = s_keys & m;
    if (!k && !s_prev) return;
    s_prev = k;
#define AX(neg, pos) (s16)((k >> SASR_PAD_##pos & 1) * 4096 - (k >> SASR_PAD_##neg & 1) * 4096)
    g_sasr_analog.lx = AX(LS_LEFT, LS_RIGHT); g_sasr_analog.ly = AX(LS_UP, LS_DOWN);
    g_sasr_analog.rx = AX(RS_LEFT, RS_RIGHT); g_sasr_analog.ry = AX(RS_UP, RS_DOWN);
#undef AX
    g_sasr_analog.lt = (s16)((k >> SASR_PAD_LT & 1) * 4096);
    g_sasr_analog.rt = (s16)((k >> SASR_PAD_RT & 1) * 4096);
}

u32 sasr_win_keys(int *touch, int *tx, int *ty)
{
    *touch = s_touch; *tx = s_tx; *ty = s_ty;
    keys_to_analog();
    return sasr_portcfg_pad_keys(s_keys);
}

void sasr_win_size(int *w, int *h) { *w = s_w; *h = s_h; }
#endif
