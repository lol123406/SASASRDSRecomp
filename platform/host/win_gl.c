/* Host preview window: Win32 + WGL context driving the shared GL renderer (platform/gl).
 * Keys: arrows = D-pad, X = A, Z = B, S = X, A = Y, Q = L, W = R, Enter = Start, Backspace = Select,
 * left mouse on the bottom screen = touch, Tab (held) = run unthrottled, Esc = quit. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "sasr/runtime.h"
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

static u32 key_bit(WPARAM vk)
{
    switch (vk) {
    case 'X': return 1u << 0;
    case 'Z': return 1u << 1;
    case VK_BACK: return 1u << 2;
    case VK_RETURN: return 1u << 3;
    case VK_RIGHT: return 1u << 4;
    case VK_LEFT: return 1u << 5;
    case VK_UP: return 1u << 6;
    case VK_DOWN: return 1u << 7;
    case 'W': return 1u << 8;
    case 'Q': return 1u << 9;
    case 'S': return 1u << 10;
    case 'A': return 1u << 11;
    default: return 0;
    }
}

static void mouse_touch(LPARAM lp, int down)
{
    int mx = (short)LOWORD(lp), my = (short)HIWORD(lp);
    int x, y, w, h;
    sasr_glr_screen_rect(1, &x, &y, &w, &h);   /* the physical bottom screen */
    s_touch = 0;
    if (!down || w <= 0 || h <= 0) return;
    int tx = (mx - x) * 256 / w, ty = (my - y) * 192 / h;
    if (tx < 0 || ty < 0 || tx >= 256 || ty >= 192) return;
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
        s_keys |= key_bit(wp);
        return 0;
    case WM_KEYUP:
        if (wp == VK_TAB) s_fast = 0;
        s_keys &= ~key_bit(wp);
        return 0;
    case WM_KILLFOCUS: s_keys = 0; s_fast = 0; s_touch = 0; return 0;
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

int sasr_win_open(int w, int h, int visible, int scale)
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
    SasrGlConfig cfg = { 0, scale, 1 };
    if (!sasr_glr_init(&cfg)) return 0;
    QueryPerformanceFrequency(&s_freq);
    QueryPerformanceCounter(&s_next);
    return 1;
}

int sasr_win_frame(int throttle)
{
    MSG m;
    while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
    if (s_closed) return 0;
    sasr_glr_frame(s_w > 0 ? s_w : 1, s_h > 0 ? s_h : 1);
    sasr_glr_present(s_w > 0 ? s_w : 1, s_h > 0 ? s_h : 1);
    SwapBuffers(s_hdc);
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

u32 sasr_win_keys(int *touch, int *tx, int *ty)
{
    *touch = s_touch; *tx = s_tx; *ty = s_ty;
    return s_keys;
}

void sasr_win_size(int *w, int *h) { *w = s_w; *h = s_h; }
#endif
