/* On-screen touch controls, see touch_overlay.h.
 *
 * Every control is a small RGBA image drawn here at its size in control pixels (the layout's
 * rect / unit), in two states (normal, held), uploaded once and drawn with GL_NEAREST. */
#include "touch_overlay.h"
#include "sasr/runtime.h"

#include <string.h>

typedef struct { float x, y, z, w; u8 r, g, b, a; float s, t; } TVtx;

static GLuint s_prog;
static GLint s_ucfg, s_ubr;

#define RGBA(r, g, b, a) ((u32)(r) | ((u32)(g) << 8) | ((u32)(b) << 16) | ((u32)(a) << 24))
#define IMG_MAX 128

/* ------------------------------------------------------------------ pixel art */
typedef struct { u32 *px; int w, h; } Img;

static void put(Img *im, int x, int y, u32 c)
{
    if (x >= 0 && y >= 0 && x < im->w && y < im->h) im->px[y * im->w + x] = c;
}

static u32 mix(u32 a, u32 b, int t, int n)   /* a..b at t/n */
{
    u32 o = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        int ca = (int)((a >> sh) & 255u), cb = (int)((b >> sh) & 255u);
        o |= (u32)(ca + (cb - ca) * t / (n > 0 ? n : 1)) << sh;
    }
    return o;
}

/* Palette (the game's menu buttons: blue with a white rim, orange when selected). */
static const u32 k_outline = RGBA(8, 16, 40, 255);
static const u32 k_rim = RGBA(248, 248, 248, 255);
static const u32 k_body[2][2] = { { RGBA(72, 136, 248, 255), RGBA(16, 48, 168, 255) },    /* top, bottom */
                                  { RGBA(255, 224, 64, 255), RGBA(240, 104, 0, 255) } };
static const u32 k_shine[2] = { RGBA(160, 200, 255, 255), RGBA(255, 248, 176, 255) };
static const u32 k_ink = RGBA(248, 248, 248, 255);
static const u32 k_shadow[2] = { RGBA(8, 24, 88, 255), RGBA(120, 40, 0, 255) };

/* Rounded button: 1 px dark outline, 1 px white rim, vertical gradient body, light top line. */
static void button(Img *im, int x0, int y0, int w, int h, int held)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int dx = x < w / 2 ? x : w - 1 - x, dy = y < h / 2 ? y : h - 1 - y;
            int d = dx < dy ? dx : dy;
            /* 3-step rounded corners */
            if ((dx == 0 && dy < 3) || (dy == 0 && dx < 3) || (dx == 1 && dy == 1)) continue;
            u32 c;
            if (d == 0 || (dx == 1 && dy == 2) || (dx == 2 && dy == 1) || (dx == 1 && dy == 1)) c = k_outline;
            else if (d == 1 || (dx == 2 && dy == 2)) c = k_rim;
            else if (d == 2 && y < h / 2 && dy == 2) c = k_shine[held];
            else c = mix(k_body[held][0], k_body[held][1], y - 2, h - 5);
            put(im, x0 + x, y0 + y, c);
        }
}

/* 5x7 font: the letters the labels use. */
static const struct { char ch; u8 rows[7]; } k_font[] = {
    { 'A', { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 } }, { 'B', { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E } },
    { 'C', { 0x0F, 0x10, 0x10, 0x10, 0x10, 0x10, 0x0F } }, { 'E', { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F } },
    { 'G', { 0x0F, 0x10, 0x10, 0x13, 0x11, 0x11, 0x0F } }, { 'I', { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x1F } },
    { 'K', { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 } }, { 'M', { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 } },
    { 'O', { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } }, { 'R', { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 } },
    { 'S', { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E } }, { 'T', { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 } },
};

/* Text with a drop shadow, scale k, centred on (cx, y). Glyphs are 5 wide, 1 apart. */
static void text(Img *im, const char *s, int cx, int y, int k, int held)
{
    int n = (int)strlen(s), w = (n * 6 - 1) * k, x = cx - w / 2;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < n; i++) {
            const u8 *g = NULL;
            for (size_t f = 0; f < sizeof k_font / sizeof k_font[0]; f++) if (k_font[f].ch == s[i]) g = k_font[f].rows;
            if (!g) continue;
            for (int r = 0; r < 7; r++)
                for (int c = 0; c < 5; c++)
                    if (g[r] & (0x10 >> c))
                        for (int a = 0; a < k; a++)
                            for (int b = 0; b < k; b++)
                                put(im, x + (i * 6 + c) * k + b + (pass ? 0 : 1), y + r * k + a + (pass ? 0 : 1),
                                    pass ? k_ink : k_shadow[held]);
        }
}

/* Solid triangle pointing dir (0 up, 1 down, 2 left, 3 right), size s (height of an up arrow),
 * centred on (cx, cy), with a drop shadow. */
static void arrow(Img *im, int cx, int cy, int s, int dir, int held)
{
    for (int pass = 0; pass < 2; pass++) {
        int o = pass ? 0 : 1;
        for (int i = 0; i < s; i++) {
            int half = i;      /* row i of the tip: 2i+1 wide */
            for (int j = -half; j <= half; j++) {
                int a = i - s / 2, b = j;
                int x, y;
                switch (dir) {
                case 0: x = cx + b; y = cy + a; break;
                case 1: x = cx + b; y = cy - a; break;
                case 2: x = cx + a; y = cy + b; break;
                default: x = cx - a; y = cy + b; break;
                }
                put(im, x + o, y + o, pass ? k_ink : k_shadow[held]);
            }
        }
    }
}

static void bars(Img *im, int cx, int cy, int held)  /* pause "II" */
{
    for (int pass = 0; pass < 2; pass++)
        for (int y = -4; y <= 4; y++)
            for (int x = -4; x <= 4; x++)
                if (x < -1 || x > 1) {
                    if (x < -3 || x > 3) continue;
                    put(im, cx + x + (pass ? 0 : 1), cy + y + (pass ? 0 : 1), pass ? k_ink : k_shadow[held]);
                }
}

/* The steering bar: arrow zones at both ends (30 of 96 px), a slider groove between them. */
static void steer_bar(Img *im, int held)
{
    int w = im->w, h = im->h, z = w * 30 / 96;
    button(im, 0, 0, w, h, held);
    for (int y = 3; y < h - 3; y++) { put(im, z, y, k_outline); put(im, w - 1 - z, y, k_outline); }
    arrow(im, z / 2 + 1, h / 2, h / 3, 2, held);
    arrow(im, w - 1 - z / 2 - 1, h / 2, h / 3, 3, held);
    int gy = h / 2;
    for (int x = z + 4; x <= w - 1 - z - 4; x++) { put(im, x, gy, k_shadow[held]); put(im, x, gy - 1, k_shadow[held]); }
    for (int y = gy - 4; y <= gy + 3; y++) { put(im, w / 2, y, k_shadow[held]); put(im, w / 2 - 1, y, k_shadow[held]); }
}

static void knob(Img *im, int held)
{
    button(im, 0, 0, im->w, im->h, held);
    for (int y = 5; y < im->h - 5; y += 3) for (int x = 3; x < im->w - 3; x++) put(im, x, y, k_shadow[held]);
}

/* Image of control b at w x h control pixels. */
static void paint(int b, Img *im, int held)
{
    int w = im->w, h = im->h, cx = w / 2;
    memset(im->px, 0, (size_t)w * (size_t)h * 4u);
    if (b == SASR_TPB_STEER) { steer_bar(im, held); return; }
    button(im, 0, 0, w, h, held);
    switch (b) {
    case SASR_TPB_GAS:
        arrow(im, cx, h / 2 - 7, 7, 0, held);
        arrow(im, cx, h / 2 - 1, 7, 0, held);
        text(im, "GAS", cx, h - 13, 1, held);
        break;
    case SASR_TPB_BRAKE:
        arrow(im, cx, h / 2 - 5, 6, 1, held);
        text(im, "BRAKE", cx, h - 12, 1, held);
        break;
    case SASR_TPB_ITEM:
        arrow(im, cx, 8, 6, 0, held);
        text(im, "ITEM", cx, h - 11, 1, held);
        break;
    case SASR_TPB_ITEM_BACK:
        arrow(im, cx, 8, 6, 1, held);
        text(im, "ITEM", cx, h - 11, 1, held);
        break;
    case SASR_TPB_PAUSE: bars(im, cx, h / 2, held); break;
    case SASR_TPB_UP: arrow(im, cx, h / 2, h / 3, 0, held); break;
    case SASR_TPB_DOWN: arrow(im, cx, h / 2, h / 3, 1, held); break;
    case SASR_TPB_OK: text(im, "OK", cx, h / 2 - 7, 2, held); break;
    case SASR_TPB_BACK: text(im, "BACK", cx, h / 2 - 4, 1, held); break;
    default: break;
    }
}

/* ------------------------------------------------------------------ textures */
#define KNOB SASR_TPB_COUNT
static struct { GLuint tex[2]; int w, h; } s_img[SASR_TPB_COUNT + 1];

static GLuint upload(GLuint tex, const u32 *px, int w, int h)
{
    if (!tex) p_glGenTextures(1, &tex);
    p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    return tex;
}

/* Makes sure image i exists at w x h control pixels. */
static int ensure(int i, int w, int h)
{
    if (w <= 0 || h <= 0 || w > IMG_MAX || h > IMG_MAX) return 0;
    if (s_img[i].w == w && s_img[i].h == h && s_img[i].tex[0]) return 1;
    static u32 px[IMG_MAX * IMG_MAX];
    for (int held = 0; held < 2; held++) {
        Img im = { px, w, h };
        if (i == KNOB) { memset(px, 0, sizeof px); knob(&im, held); }
        else paint(i, &im, held);
        s_img[i].tex[held] = upload(s_img[i].tex[held], px, w, h);
    }
    s_img[i].w = w; s_img[i].h = h;
    return 1;
}

/* ------------------------------------------------------------------ drawing */
static void quad(float x0, float y0, float x1, float y1, int W, int H, float s0, float t0, float s1, float t1, u8 a)
{
    TVtx v[4];
    const float px[4] = { x0, x0, x1, x1 }, py[4] = { y0, y1, y0, y1 };
    const float ss[4] = { s0, s0, s1, s1 }, tt[4] = { t0, t1, t0, t1 };
    for (int i = 0; i < 4; i++) {
        TVtx q = { px[i] / (float)W * 2.0f - 1.0f, 1.0f - py[i] / (float)H * 2.0f, 0.0f, 1.0f, 255, 255, 255, a, ss[i], tt[i] };
        v[i] = q;
    }
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1); p_glEnableVertexAttribArray(2);
    p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(TVtx), &v->x);
    p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(TVtx), &v->r);
    p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(TVtx), &v->s);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    p_glDisableVertexAttribArray(0); p_glDisableVertexAttribArray(1); p_glDisableVertexAttribArray(2);
}

void touch_overlay_init(GLuint prog, GLint u_cfg, GLint u_br)
{
    s_prog = prog; s_ucfg = u_cfg; s_ubr = u_br;
}

/* Opacity: see-through at rest so the course stays visible, nearly solid while held. */
#define A_REST 150
#define A_HELD 230
#define A_DIM 70

void touch_overlay_draw(const SasrTouchState *st, int W, int H, float up, float down)
{
    if (st->mode == SASR_TP_OFF || st->W != W || st->H != H || st->unit <= 0) return;
    int u = st->unit;
    p_glUseProgram(s_prog);
    p_glActiveTexture(GL_TEXTURE0);
    p_glUniform4f(s_ucfg, 1.0f, 0.0f, 0.0f, 0.0f);
    p_glUniform4f(s_ubr, up, down, 0.0f, 0.0f);
    p_glDisable(GL_DEPTH_TEST);
    p_glEnable(GL_BLEND);
    p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    for (int b = 0; b < SASR_TPB_COUNT; b++) {
        const int *r = st->rect[b];
        if (r[2] <= 0 || !ensure(b, r[2] / u, r[3] / u)) continue;
        int held = (st->held >> b) & 1u;
        float x0 = (float)r[0], y0 = (float)r[1], x1 = x0 + (float)(s_img[b].w * u), y1 = y0 + (float)(s_img[b].h * u);
        if (b == SASR_TPB_STEER) {
            p_glBindTexture(GL_TEXTURE_2D, s_img[b].tex[0]);
            quad(x0, y0, x1, y1, W, H, 0.0f, 0.0f, 1.0f, 1.0f, held ? A_HELD : A_REST);
            if (held) {
                /* light the part under the thumb: an arrow (full lock) or the slider */
                float z = 30.0f / 96.0f, s0, s1;
                if (st->steer_x <= -(1.0f - 2.0f * z)) { s0 = 0.0f; s1 = z; }
                else if (st->steer_x >= 1.0f - 2.0f * z) { s0 = 1.0f - z; s1 = 1.0f; }
                else { s0 = z; s1 = 1.0f - z; }
                p_glBindTexture(GL_TEXTURE_2D, s_img[b].tex[1]);
                quad(x0 + (x1 - x0) * s0, y0, x0 + (x1 - x0) * s1, y1, W, H, s0, 0.0f, s1, 1.0f, A_HELD);
            }
            /* knob: where the thumb is (centred at rest) */
            int kw = 8, kh = s_img[b].h - 8;
            if (ensure(KNOB, kw, kh)) {
                float travel = (x1 - x0) * 0.5f - (float)((kw / 2 + 3) * u);
                float kx = (x0 + x1) * 0.5f + st->steer_x * travel - (float)(kw * u) * 0.5f;
                kx = (float)((int)(kx / (float)u) * u);   /* on the control-pixel grid */
                p_glBindTexture(GL_TEXTURE_2D, s_img[KNOB].tex[held]);
                quad(kx, y0 + (float)(4 * u), kx + (float)(kw * u), y0 + (float)((4 + kh) * u), W, H, 0.0f, 0.0f, 1.0f, 1.0f,
                     held ? A_HELD : A_REST);
            }
            continue;
        }
        int dim = (b == SASR_TPB_ITEM || b == SASR_TPB_ITEM_BACK) && !st->has_item && !held;
        p_glBindTexture(GL_TEXTURE_2D, s_img[b].tex[held]);
        quad(x0, y0, x1, y1, W, H, 0.0f, 0.0f, 1.0f, 1.0f, held ? A_HELD : dim ? A_DIM : A_REST);
    }
    p_glDisable(GL_BLEND);
}
