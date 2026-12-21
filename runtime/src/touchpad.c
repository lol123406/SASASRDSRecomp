/* On-screen touch controls for races, see sasr/touchpad.h.
 *
 * Game facts used (AGENT_LOG "touch controls"; human controller 0x0201AD64 decompiled):
 *   race layout (CONTROLS A/B/C)   byte at *(u32 *)0x027E0064 + 0x11D, as the controller reads it.
 *                                  Pad-manager button indices per layout: gas A/B/R, brake (drift)
 *                                  B or R / Y / L, item L / L / B.
 *   item behind                    the 5th flag of the racer controls setter 0x02027294 (racer
 *                                  +0x858) is pad index 12 = D-pad Down; the official Android
 *                                  port's STRacer::UpdateItems passes the same flag to
 *                                  STPickup::CanFireBackwards. So: Down held + the item button
 *                                  (Down from a frame before the item press until a few frames
 *                                  after it: the throw reads it late).
 *   race paused / hint box         byte at *(u32 *)0x027E006C + 0x78C (1 while the pause menu or a
 *                                  tutorial hint box is up; +0x78F is 1 for hint boxes only).
 *   pre-race flyover               byte at the same object + 0x784: 1 while the course flyover with
 *                                  its CONTINUE (A) prompt plays (state +0x77C is 1 there and in the
 *                                  countdown, 2 racing; +0x780 = countdown frames left).
 *   held item                      racer+0x938 (SetItem 0x020296B0), 0 = none. */
#include <math.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/portcfg.h"
#include "sasr/touchpad.h"

#define K_A      (1u << 0)
#define K_B      (1u << 1)
#define K_START  (1u << 3)
#define K_RIGHT  (1u << 4)
#define K_LEFT   (1u << 5)
#define K_UP     (1u << 6)
#define K_DOWN   (1u << 7)
#define K_R      (1u << 8)
#define K_L      (1u << 9)
#define K_Y      (1u << 11)

#define RACE_LAYOUT_PTR 0x027E0064u
#define RACE_LAYOUT_OFF 0x11Du
#define RACE_MGR_PTR    0x027E006Cu
#define RACE_PAUSED_OFF 0x78Cu
#define RACE_FLYOVER_OFF 0x784u
#define RACER_ITEM_OFF  0x938u

#define MAX_PTR 10

typedef struct { int id, used, steer; float x, y; } Ptr;

static SasrTouchState s_st;         /* layout + state for the renderer (input/render thread) */
static Ptr s_ptr[MAX_PTR];
static int s_size = -1, s_hud;
static volatile int s_mode;         /* read by the game thread */
static volatile u32 s_held;
static u32 s_tap;                   /* atomic: presses since the game last took its keys */
static volatile float s_steer;
static volatile int s_steering;
static volatile u32 s_racer;
static volatile u32 s_racer_seen, s_frames;

static int in_ram(u32 p) { return p >= 0x02000000u && p < 0x02400000u; }

int sasr_touchpad_enabled(void) { return sasr_portcfg_get(SASR_CFG_TOUCH + SASR_TC_ENABLED) == 1; }
int sasr_touchpad_active(void) { return s_mode != SASR_TP_OFF; }

static void set_rect(int b, int x, int y, int w, int h)
{
    s_st.rect[b][0] = x; s_st.rect[b][1] = y; s_st.rect[b][2] = w; s_st.rect[b][3] = h;
}

/* Controls are drawn in "control pixels" of `unit` output pixels (an integer, so the pixel art
 * stays even), about a DS pixel at the output's scale. All sizes below are in control pixels. */
static void lay_out(int mode, int W, int H, int pause_x)
{
    static const float k_size[3] = { 0.8f, 1.0f, 1.25f };
    int sz = s_size < 0 ? 1 : s_size > 2 ? 2 : s_size;
    int u = (int)floorf((float)H / 192.0f * k_size[sz] + 0.5f);
    if (u < 1) u = 1;
    memset(s_st.rect, 0, sizeof s_st.rect);
    s_st.unit = u; s_st.W = W; s_st.H = H;
    int m = 5 * u;                                  /* from the screen edges (rounded corners, cutouts) */
    int sy = H - m - 30 * u;                        /* bottom-left block: steering bar / UP DOWN */
    /* PAUSE: top, right of the TIME / BEST strip (left of POS / LAP) */
    int px = pause_x > 0 && pause_x + 22 * u < W - (int)(0.2f * (float)H) ? pause_x : W / 2 + (int)(0.34f * (float)H);
    set_rect(SASR_TPB_PAUSE, px, 2 * u, 22 * u, 16 * u);
    if (mode == SASR_TP_DRIVE) {
        set_rect(SASR_TPB_STEER, m, sy, 96 * u, 30 * u);
        int gx = W - m - 40 * u, gy = H - m - 40 * u;
        set_rect(SASR_TPB_GAS, gx, gy, 40 * u, 40 * u);
        set_rect(SASR_TPB_BRAKE, gx - 34 * u, H - m - 34 * u, 34 * u, 34 * u);   /* touches GAS: a thumb on the seam holds both (drift) */
        set_rect(SASR_TPB_ITEM, gx + 2 * u, gy - 5 * u - 24 * u, 36 * u, 24 * u);
        set_rect(SASR_TPB_ITEM_BACK, gx - 34 * u, gy - 5 * u - 24 * u, 32 * u, 24 * u);
    } else if (mode == SASR_TP_MENU) {
        set_rect(SASR_TPB_UP, m, sy, 46 * u, 30 * u);
        set_rect(SASR_TPB_DOWN, m + 50 * u, sy, 46 * u, 30 * u);
        set_rect(SASR_TPB_OK, W - m - 40 * u, H - m - 30 * u, 40 * u, 30 * u);
        set_rect(SASR_TPB_BACK, W - m - 40 * u - 5 * u - 34 * u, H - m - 26 * u, 34 * u, 26 * u);
    }
}

static int inside(int b, float x, float y, int pad)
{
    const int *r = s_st.rect[b];
    return r[2] > 0 && x >= (float)(r[0] - pad) && x < (float)(r[0] + r[2] + pad) && y >= (float)(r[1] - pad) &&
           y < (float)(r[1] + r[3] + pad);
}

static u32 hit(float x, float y)
{
    u32 b = 0;
    int u = s_st.unit;
    for (int i = 0; i < SASR_TPB_COUNT; i++) {
        if (i == SASR_TPB_STEER) continue;
        int pad = (i == SASR_TPB_GAS || i == SASR_TPB_BRAKE) ? 4 * u : u;
        if (inside(i, x, y, pad)) b |= 1u << i;
    }
    return b;
}

/* Steering bar: its outer 30 of 96 control pixels on each side are the D-pad (full lock), the
 * middle is a slider (centre = straight, proportional out to the arrows), so a thumb held on an
 * arrow steers fully and a thumb sliding along the bar steers by degrees. */
static float steer_of(float x, float *pos)
{
    const int *r = s_st.rect[SASR_TPB_STEER];
    float half = (float)r[2] * 0.5f, v = (x - ((float)r[0] + half)) / half;
    if (v < -1.0f) v = -1.0f;
    if (v > 1.0f) v = 1.0f;
    *pos = v;
    const float arrow = 18.0f / 48.0f, dead = 0.06f;
    float a = fabsf(v);
    float s = a >= arrow ? 1.0f : a <= dead ? 0.0f : (a - dead) / (arrow - dead);
    return v < 0 ? -s : s;
}

/* Held controls from the pointers; new presses are latched for the game (taps = 1 frame min). */
static void recompute(int taps)
{
    u32 held = 0;
    int steering = 0;
    float steer = 0.0f, pos = 0.0f;
    for (int i = 0; i < MAX_PTR; i++) {
        const Ptr *p = &s_ptr[i];
        if (!p->used) continue;
        if (p->steer) {
            if (s_st.rect[SASR_TPB_STEER][2] <= 0) continue;
            steering = 1;
            steer = steer_of(p->x, &pos);
            held |= 1u << SASR_TPB_STEER;
        } else held |= hit(p->x, p->y);
    }
    u32 fresh = held & ~s_held;
    s_held = held;
    s_steer = steer;
    s_steering = steering;
    s_st.held = held; s_st.steer = steer; s_st.steer_x = steering ? pos : 0.0f;
    if (taps && fresh) __atomic_fetch_or(&s_tap, fresh, __ATOMIC_ACQ_REL);
}

int sasr_touchpad_frame(int race, int hud, int W, int H, int pause_x)
{
    s_frames++;
    int mode = SASR_TP_OFF;
    if (race && sasr_touchpad_enabled()) {
        int paused = 0;
        u32 mgr = rd32(RACE_MGR_PTR);
        if (in_ram(mgr)) paused = rd8(mgr + RACE_PAUSED_OFF) != 0 || rd8(mgr + RACE_FLYOVER_OFF) != 0;
        mode = hud && !paused ? SASR_TP_DRIVE : SASR_TP_MENU;
    }
    s_hud = race && hud;
    /* item buttons: lit while the player holds an item (lit when unknown) */
    u32 racer = s_racer;
    s_st.has_item = 1;
    if (mode == SASR_TP_DRIVE && racer && s_frames - s_racer_seen < 4 && in_ram(racer)) {
        static u32 s_last_item;
        u32 item = rd32(racer + RACER_ITEM_OFF);
        if (item != s_last_item) SLOG_D("touchpad: render %u player item %u -> %u", (unsigned)s_frames, s_last_item, item);
        s_last_item = item;
        s_st.has_item = item != 0;
    }
    int size = sasr_portcfg_get(SASR_CFG_TOUCH + SASR_TC_SIZE);
    static int s_pause_x;
    if (mode != s_st.mode || W != s_st.W || H != s_st.H || size != s_size || pause_x != s_pause_x) {
        s_size = size;
        s_pause_x = pause_x;
        lay_out(mode, W, H, pause_x);
        if (mode == SASR_TP_OFF) memset(s_ptr, 0, sizeof s_ptr);
        /* fingers already down keep what they now cover, without a new press; a finger on the
         * steering bar stays the steering finger only in DRIVE */
        for (int i = 0; i < MAX_PTR; i++) if (s_ptr[i].used && s_ptr[i].steer && mode != SASR_TP_DRIVE) s_ptr[i].steer = 0;
        s_st.mode = mode;
        s_mode = mode;
        recompute(0);
    }
    return mode;
}

int sasr_touchpad_map_band(int *y0, int *y1)
{
    if (s_st.mode == SASR_TP_OFF || !s_hud) return 0;
    int u = s_st.unit;
    *y0 = (int)(0.29f * (float)s_st.H);             /* below the held-item icon (top left) */
    *y1 = s_st.H - 5 * u - 30 * u - 5 * u;          /* above the steering bar / UP DOWN */
    return *y1 > *y0;
}

void sasr_touchpad_get(SasrTouchState *out) { *out = s_st; }

int sasr_touchpad_pointer(int id, int action, float x, float y)
{
    int slot = -1;
    for (int i = 0; i < MAX_PTR; i++) if (s_ptr[i].used && s_ptr[i].id == id) { slot = i; break; }
    if (action == SASR_TP_PTR_DOWN) {
        if (s_mode == SASR_TP_OFF) return 0;
        if (slot < 0)
            for (int i = 0; i < MAX_PTR; i++) if (!s_ptr[i].used) { slot = i; break; }
        if (slot < 0) return 1;
        int steer = s_mode == SASR_TP_DRIVE && inside(SASR_TPB_STEER, x, y, 3 * s_st.unit);
        if (!steer && !hit(x, y) && s_mode != SASR_TP_DRIVE) return 0;   /* MENU: free taps reach the DS screen */
        Ptr p = { id, 1, steer, x, y };
        s_ptr[slot] = p;
        recompute(1);
        return 1;
    }
    if (slot < 0) return 0;
    if (action == SASR_TP_PTR_MOVE) { s_ptr[slot].x = x; s_ptr[slot].y = y; }
    else s_ptr[slot].used = 0;
    recompute(1);
    return 1;
}

void sasr_touchpad_reset(void)
{
    memset(s_ptr, 0, sizeof s_ptr);
    recompute(0);
}

u32 sasr_touchpad_keys(void)
{
    static int s_back_frames, s_back_tail;   /* ITEM BEHIND sequence: frames run, Down frames left */
    int mode = s_mode;
    u32 held = s_held | __atomic_exchange_n(&s_tap, 0u, __ATOMIC_ACQ_REL);
    if (mode != SASR_TP_DRIVE) s_back_frames = s_back_tail = 0;
    if (mode == SASR_TP_OFF || (!held && !s_back_frames && !s_back_tail)) return 0;
    u32 k = 0;
#define HELD(b) (held & (1u << (b)))
    if (HELD(SASR_TPB_PAUSE)) k |= K_START;
    if (mode == SASR_TP_DRIVE) {
        /* the player's race layout A/B/C (CONTROLS screen), as the human controller reads it */
        static const u32 gas[3] = { K_A, K_B, K_R }, brake[3] = { K_B, K_Y, K_L }, item[3] = { K_L, K_L, K_B };
        int lay = 0;
        u32 p = rd32(RACE_LAYOUT_PTR);
        if (in_ram(p)) lay = rd8(p + RACE_LAYOUT_OFF);
        if (lay < 0 || lay > 2) lay = 0;
        if (HELD(SASR_TPB_GAS)) k |= gas[lay];
        if (HELD(SASR_TPB_BRAKE)) k |= brake[lay];
        if (HELD(SASR_TPB_ITEM)) k |= item[lay];
        /* ITEM BEHIND: the game reads Down when the throw happens, a few frames after the item
         * press (host tests, Icicle Valley bomb: Down from one frame before the press up to 1 frame
         * after the 2-frame press throws ahead, up to 4 frames after throws back; Down only on the
         * press frame throws ahead). So: Down first, the item button from the next frame (2 frames
         * minimum, so a short tap runs the whole sequence), then Down for 8 more frames. */
        if (HELD(SASR_TPB_ITEM_BACK) || (s_back_frames > 0 && s_back_frames < 3)) {
            k |= K_DOWN;
            if (s_back_frames > 0) k |= item[lay];
            s_back_frames++;
            s_back_tail = 8;
        } else {
            s_back_frames = 0;
            if (s_back_tail > 0) { k |= K_DOWN; s_back_tail--; }
        }
        float s = s_steer;
        if (HELD(SASR_TPB_STEER) && s < 0.0f) k |= K_LEFT;
        if (HELD(SASR_TPB_STEER) && s > 0.0f) k |= K_RIGHT;
    } else {
        if (HELD(SASR_TPB_UP)) k |= K_UP;
        if (HELD(SASR_TPB_DOWN)) k |= K_DOWN;
        if (HELD(SASR_TPB_OK)) k |= K_A;
        if (HELD(SASR_TPB_BACK)) k |= K_B;
    }
#undef HELD
    return k;
}

int sasr_touchpad_steer(s32 *fx)
{
    if (s_mode != SASR_TP_DRIVE || !s_steering) return 0;
    float s = s_steer;
    if (s == 0.0f) return 0;
    *fx = (s32)lrintf(s * 4096.0f);
    return 1;
}

void sasr_touchpad_player(u32 racer)
{
    s_racer = racer;
    s_racer_seen = s_frames;
}
