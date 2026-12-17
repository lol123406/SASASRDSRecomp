/* Native UI panels (see ui_panels.h, ui_layout.h "Native panels").
 *
 * stats: a small canvas in DS pixels (the top screen's scale, nearest filtering, so it sits with
 *   the game's pixel art), rebuilt only when the racer or the size changes: label, framed bar
 *   (yellow fill over blue, as in docs/crudebuycarscreen.png) and value per stat, values from the
 *   game's tuning file. Labels use a built-in 5x7 outlined pixel font in the style of the game's
 *   label font (English; the game's own font and localized strings live in compressed UI packages
 *   not decoded yet).
 * map: the course's minimap BG (the race's bottom-screen map, decoded from the ROM by its .pkg
 *   descriptor) on a tilted plane that turns, like an arcade course select: perspective-correct
 *   (4D clip positions), with a blue extruded edge and a soft shadow; it pops in on a change. */
#include "ui_panels.h"
#include "ui_layout.h"
#include "sasr/assets.h"
#include "sasr/runtime.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct { float x, y, z, w; u8 r, g, b, a; float s, t; } PVtx;

static GLuint s_prog;
static GLint s_ucfg, s_ubr;

/* ------------------------------------------------------------------ pixel font */
typedef struct { char c; const char *rows[7]; } Glyph;
static const Glyph k_font[] = {
    { 'A', { ".###.", "#...#", "#...#", "#####", "#...#", "#...#", "#...#" } },
    { 'B', { "####.", "#...#", "#...#", "####.", "#...#", "#...#", "####." } },
    { 'C', { ".###.", "#...#", "#....", "#....", "#....", "#...#", ".###." } },
    { 'D', { "####.", "#...#", "#...#", "#...#", "#...#", "#...#", "####." } },
    { 'E', { "#####", "#....", "#....", "####.", "#....", "#....", "#####" } },
    { 'F', { "#####", "#....", "#....", "####.", "#....", "#....", "#...." } },
    { 'G', { ".###.", "#...#", "#....", "#.###", "#...#", "#...#", ".####" } },
    { 'H', { "#...#", "#...#", "#...#", "#####", "#...#", "#...#", "#...#" } },
    { 'I', { ".###.", "..#..", "..#..", "..#..", "..#..", "..#..", ".###." } },
    { 'J', { "..###", "...#.", "...#.", "...#.", "...#.", "#..#.", ".##.." } },
    { 'K', { "#...#", "#..#.", "#.#..", "##...", "#.#..", "#..#.", "#...#" } },
    { 'L', { "#....", "#....", "#....", "#....", "#....", "#....", "#####" } },
    { 'M', { "#...#", "##.##", "#.#.#", "#.#.#", "#...#", "#...#", "#...#" } },
    { 'N', { "#...#", "##..#", "#.#.#", "#..##", "#...#", "#...#", "#...#" } },
    { 'O', { ".###.", "#...#", "#...#", "#...#", "#...#", "#...#", ".###." } },
    { 'P', { "####.", "#...#", "#...#", "####.", "#....", "#....", "#...." } },
    { 'Q', { ".###.", "#...#", "#...#", "#...#", "#.#.#", "#..#.", ".##.#" } },
    { 'R', { "####.", "#...#", "#...#", "####.", "#.#..", "#..#.", "#...#" } },
    { 'S', { ".####", "#....", "#....", ".###.", "....#", "....#", "####." } },
    { 'T', { "#####", "..#..", "..#..", "..#..", "..#..", "..#..", "..#.." } },
    { 'U', { "#...#", "#...#", "#...#", "#...#", "#...#", "#...#", ".###." } },
    { 'V', { "#...#", "#...#", "#...#", "#...#", "#...#", ".#.#.", "..#.." } },
    { 'W', { "#...#", "#...#", "#...#", "#.#.#", "#.#.#", "##.##", "#...#" } },
    { 'X', { "#...#", "#...#", ".#.#.", "..#..", ".#.#.", "#...#", "#...#" } },
    { 'Y', { "#...#", "#...#", ".#.#.", "..#..", "..#..", "..#..", "..#.." } },
    { 'Z', { "#####", "....#", "...#.", "..#..", ".#...", "#....", "#####" } },
    { '0', { ".###.", "#...#", "#..##", "#.#.#", "##..#", "#...#", ".###." } },
    { '1', { "..#..", ".##..", "..#..", "..#..", "..#..", "..#..", ".###." } },
    { '2', { ".###.", "#...#", "....#", "...#.", "..#..", ".#...", "#####" } },
    { '3', { "####.", "....#", "....#", ".###.", "....#", "....#", "####." } },
    { '4', { "...#.", "..##.", ".#.#.", "#..#.", "#####", "...#.", "...#." } },
    { '5', { "#####", "#....", "####.", "....#", "....#", "#...#", ".###." } },
    { '6', { ".###.", "#....", "#....", "####.", "#...#", "#...#", ".###." } },
    { '7', { "#####", "....#", "...#.", "..#..", ".#...", ".#...", ".#..." } },
    { '8', { ".###.", "#...#", "#...#", ".###.", "#...#", "#...#", ".###." } },
    { '9', { ".###.", "#...#", "#...#", ".####", "....#", "....#", ".###." } },
};

static const Glyph *glyph(char c)
{
    for (size_t i = 0; i < sizeof k_font / sizeof k_font[0]; i++) if (k_font[i].c == c) return &k_font[i];
    return NULL;
}

/* ------------------------------------------------------------------ canvas */
#define CANVAS_MAX 512
static u32 s_canvas[CANVAS_MAX * CANVAS_MAX];
static int s_cw, s_ch;

static u32 rgba(u32 r, u32 g, u32 b, u32 a) { return r | g << 8 | b << 16 | a << 24; }   /* bytes R,G,B,A */

static void put(int x, int y, u32 c)
{
    if (x >= 0 && y >= 0 && x < s_cw && y < s_ch) s_canvas[y * s_cw + x] = c;
}

static void fill(int x0, int y0, int x1, int y1, u32 c)
{
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) put(x, y, c);
}

static int text_width(const char *s) { int n = (int)strlen(s); return n ? n * 6 - 1 : 0; }

/* Text with a 1-pixel outline; (x, y) = top-left of the glyph cells. */
static void text(int x, int y, const char *s, u32 fg, u32 outline)
{
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; s[i]; i++) {
            const Glyph *g = glyph(s[i]);
            if (!g) continue;
            for (int r = 0; r < 7; r++)
                for (int c = 0; c < 5; c++) {
                    if (g->rows[r][c] != '#') continue;
                    int px = x + i * 6 + c, py = y + r;
                    if (pass == 0) {
                        for (int dy = -1; dy <= 1; dy++)
                            for (int dx = -1; dx <= 1; dx++) put(px + dx, py + dy, outline);
                    } else put(px, py, fg);
                }
        }
}

/* ------------------------------------------------------------------ stats panel */
static const struct { const char *label, *record; } k_stats[] = {
    { "SPEED", "Speed" }, { "ACCELERATION", "Acceleration" }, { "HANDLING", "Handling" }, { "DASH", "Dash" }, { "WEIGHT", "Weight" },
};
#define NSTATS 5
#define STAT_MAX 10

static GLuint s_stats_tex;
static int s_stats_tw, s_stats_th;
static char s_stats_key[96];
static int s_stats_ok;

static void build_stats(const char *key, int cw, int ch)
{
    s32 v[NSTATS];
    s_stats_ok = key[0] != 0;
    for (int i = 0; i < NSTATS && s_stats_ok; i++)
        if (!sasr_ssrt_int("/Params/RacerParams.dat", "Vehicles", k_stats[i].record, key, &v[i])) {
            SLOG_W("ui_panels: no %s for '%s'", k_stats[i].record, key);
            s_stats_ok = 0;
        }
    if (!s_stats_ok) return;
    s_cw = cw; s_ch = ch;
    memset(s_canvas, 0, sizeof(u32) * (size_t)(cw * ch));
    const u32 bg = rgba(6, 22, 92, 215), edge = rgba(28, 64, 176, 235), white = rgba(255, 255, 255, 255);
    const u32 dark = rgba(0, 8, 48, 255), blue = rgba(18, 52, 208, 255);
    const u32 yel[5] = { rgba(255, 244, 150, 255), rgba(255, 226, 64, 255), rgba(255, 206, 0, 255), rgba(246, 182, 0, 255), rgba(226, 150, 0, 255) };
    /* Panel: rounded corners (1 px cut), 1 px edge. */
    fill(1, 0, cw - 1, ch, edge); fill(0, 1, cw, ch - 1, edge);
    fill(2, 1, cw - 2, ch - 1, bg); fill(1, 2, cw - 1, ch - 2, bg);
    int label_w = text_width("ACCELERATION");
    int vx1 = cw - 3, vw = text_width("10");
    int bx0 = 4 + label_w + 6, bx1 = vx1 - vw - 5;
    if (bx1 - bx0 < 20) bx0 = bx1 - 20;
    float rh = (float)(ch - 2) / NSTATS;
    for (int i = 0; i < NSTATS; i++) {
        int cy = 1 + (int)(rh * (float)i + rh * 0.5f);         /* row centre */
        text(4, cy - 3, k_stats[i].label, white, dark);
        /* Bar: white frame, blue track, yellow fill (v / STAT_MAX of the track). */
        int by0 = cy - 3, by1 = cy + 4;
        fill(bx0 - 1, by0 - 1, bx1 + 1, by1 + 1, dark);
        fill(bx0, by0, bx1, by1, white);
        fill(bx0 + 1, by0 + 1, bx1 - 1, by1 - 1, blue);
        int val = v[i] < 0 ? 0 : v[i] > STAT_MAX ? STAT_MAX : v[i];
        int fx1 = bx0 + 1 + (bx1 - bx0 - 2) * val / STAT_MAX;
        for (int y = by0 + 1; y < by1 - 1; y++) fill(bx0 + 1, y, fx1, y + 1, yel[(y - by0 - 1) % 5]);
        char num[8];
        int n = v[i], k = 0;
        char tmp[8];
        do { tmp[k++] = (char)('0' + (n < 0 ? 0 : n) % 10); n /= 10; } while (n > 0 && k < 6);
        for (int j = 0; j < k; j++) num[j] = tmp[k - 1 - j];
        num[k] = 0;
        text(vx1 - text_width(num), cy - 3, num, white, dark);
    }
    if (!s_stats_tex || s_stats_tw != cw || s_stats_th != ch) {
        if (!s_stats_tex) p_glGenTextures(1, &s_stats_tex);
        p_glBindTexture(GL_TEXTURE_2D, s_stats_tex);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, cw, ch, 0, GL_RGBA, GL_UNSIGNED_BYTE, s_canvas);
        s_stats_tw = cw; s_stats_th = ch;
    } else {
        p_glBindTexture(GL_TEXTURE_2D, s_stats_tex);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch, GL_RGBA, GL_UNSIGNED_BYTE, s_canvas);
    }
}

/* ------------------------------------------------------------------ map panel */
#define MAP_MAX 256
static u8 s_map_px[MAP_MAX * MAP_MAX * 4];
static GLuint s_map_tex;
static char s_map_key[96];
static int s_map_ok;
static float s_map_u0, s_map_v0, s_map_u1, s_map_v1, s_map_hw, s_map_hh;   /* used area, half size (DS px) */
static u32 s_map_gen;
static double s_map_t_change;

static void build_map(const char *pkg)
{
    int w = 0, h = 0;
    memset(s_map_px, 0, sizeof s_map_px);
    s_map_ok = pkg[0] && sasr_asset_bg_pkg(pkg, s_map_px, MAP_MAX, MAP_MAX, &w, &h);
    if (!s_map_ok) return;
    int x0 = MAP_MAX, y0 = MAP_MAX, x1 = -1, y1 = -1;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (s_map_px[(y * MAP_MAX + x) * 4 + 3]) {
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
    if (x1 < x0) { s_map_ok = 0; return; }
    x0 -= 1; y0 -= 1; x1 += 2; y1 += 2;                  /* a clear border for filtering */
    s_map_u0 = (float)x0 / MAP_MAX; s_map_u1 = (float)x1 / MAP_MAX;
    s_map_v0 = (float)y0 / MAP_MAX; s_map_v1 = (float)y1 / MAP_MAX;
    s_map_hw = (float)(x1 - x0) * 0.5f; s_map_hh = (float)(y1 - y0) * 0.5f;
    if (!s_map_tex) {
        p_glGenTextures(1, &s_map_tex);
        p_glBindTexture(GL_TEXTURE_2D, s_map_tex);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, MAP_MAX, MAP_MAX, 0, GL_RGBA, GL_UNSIGNED_BYTE, s_map_px);
    } else {
        p_glBindTexture(GL_TEXTURE_2D, s_map_tex);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, MAP_MAX, MAP_MAX, GL_RGBA, GL_UNSIGNED_BYTE, s_map_px);
    }
}

/* ------------------------------------------------------------------ drawing */
static void draw_verts(const PVtx *v, int n)
{
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1); p_glEnableVertexAttribArray(2);
    p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(PVtx), &v->x);
    p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(PVtx), &v->r);
    p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(PVtx), &v->s);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, n);
    p_glDisableVertexAttribArray(0); p_glDisableVertexAttribArray(1); p_glDisableVertexAttribArray(2);
}

static PVtx vtx(float x, float y, float w, u32 c, float s, float t)
{
    PVtx v = { x, y, 0.0f, w, (u8)c, (u8)(c >> 8), (u8)(c >> 16), (u8)(c >> 24), s, t };
    return v;
}

/* Output-pixel rectangle (top-left origin) as a flat textured quad. */
static void flat_quad(float x0, float y0, float x1, float y1, int W, int H, u32 c)
{
    float l = x0 / (float)W * 2.0f - 1.0f, r = x1 / (float)W * 2.0f - 1.0f;
    float t = 1.0f - y0 / (float)H * 2.0f, b = 1.0f - y1 / (float)H * 2.0f;
    PVtx v[4] = { vtx(l, t, 1.0f, c, 0.0f, 0.0f), vtx(l, b, 1.0f, c, 0.0f, 1.0f), vtx(r, t, 1.0f, c, 1.0f, 0.0f), vtx(r, b, 1.0f, c, 1.0f, 1.0f) };
    draw_verts(v, 4);
}

static void draw_stats(const UiPanelInfo *P, int W, int H)
{
    float s = P->scale > 0.5f ? P->scale : 1.0f;
    int cw = (int)((P->x1 - P->x0) / s + 0.5f), ch = (int)((P->y1 - P->y0) / s + 0.5f);
    if (cw < 48 || ch < 24) return;
    if (cw > CANVAS_MAX) cw = CANVAS_MAX;
    if (ch > CANVAS_MAX) ch = CANVAS_MAX;
    if (strcmp(s_stats_key, P->value) || cw != s_stats_tw || ch != s_stats_th) {
        snprintf(s_stats_key, sizeof s_stats_key, "%s", P->value);
        build_stats(P->value, cw, ch);
    }
    if (!s_stats_ok) return;
    p_glBindTexture(GL_TEXTURE_2D, s_stats_tex);
    /* Whole DS pixels, centred in the rectangle. */
    float x0 = P->x0 + ((P->x1 - P->x0) - (float)cw * s) * 0.5f, y0 = P->y0;
    flat_quad(x0, y0, x0 + (float)cw * s, y0 + (float)ch * s, W, H, 0xFFFFFFFFu);
}

static void draw_map(const UiPanelInfo *P, int W, int H, double t_ms)
{
    if (strcmp(s_map_key, P->value)) {
        snprintf(s_map_key, sizeof s_map_key, "%s", P->value);
        build_map(P->value);
    }
    if (P->gen != s_map_gen) { s_map_gen = P->gen; s_map_t_change = t_ms; }
    if (!s_map_ok) return;
    const float kPeriod = 9000.0f, kTilt = 0.55f;           /* one turn in 9 s; plane at ~32 degrees from the view */
    float a = (float)fmod(t_ms, (double)kPeriod) / kPeriod * 6.2831853f;
    float se = sinf(kTilt), ce = cosf(kTilt), ca = cosf(a), sa = sinf(a);
    float r = sqrtf(s_map_hw * s_map_hw + s_map_hh * s_map_hh);
    float D = 3.2f * r, wmin = (D - r * ce) / D;
    float rw = (P->x1 - P->x0) * 0.5f, rh = (P->y1 - P->y0) * 0.5f;
    float k = fminf(rw / r, rh / (r * se * 1.1f)) * wmin;     /* output pixels per map pixel (room for the edge) */
    /* Pop in on a new course. */
    float pt = (float)((t_ms - s_map_t_change) / 220.0);
    if (pt < 1.0f) { float e = pt < 0.0f ? 0.0f : pt; e = 1.0f - (1.0f - e) * (1.0f - e); k *= 0.7f + 0.3f * e; }
    float cx = (P->x0 + P->x1) * 0.5f, cy = (P->y0 + P->y1) * 0.5f - rh * 0.06f;
    float cnx = cx / (float)W * 2.0f - 1.0f, cny = 1.0f - cy / (float)H * 2.0f;
    static const float cu[4] = { -1.0f, -1.0f, 1.0f, 1.0f }, cv[4] = { -1.0f, 1.0f, -1.0f, 1.0f };
    float px[4], py[4], pw[4];
    for (int i = 0; i < 4; i++) {
        float u = cu[i] * s_map_hw, v = cv[i] * s_map_hh;      /* v grows towards the viewer */
        float x = u * ca - v * sa, z = u * sa + v * ca;
        pw[i] = (D - z * ce) / D;
        px[i] = k * x; py[i] = k * z * se;                     /* output pixels from the centre, before the divide */
    }
    p_glBindTexture(GL_TEXTURE_2D, s_map_tex);
    /* Layers: shadow below, the blue edge (stacked copies give it thickness), then the map. */
    float edge = fmaxf(1.0f, P->scale * 0.75f);
    int nedge = 4;
    for (int layer = -2; layer <= nedge; layer++) {
        u32 c;
        float dy;
        if (layer == -2) { c = rgba(0, 10, 40, 90); dy = rh * 0.16f; }
        else if (layer == -1) { c = rgba(0, 10, 40, 60); dy = rh * 0.19f; }
        else if (layer < nedge) { c = rgba(40, 92, 230, 255); dy = edge * (float)(nedge - layer); }
        else { c = 0xFFFFFFFFu; dy = 0.0f; }
        PVtx v[4];
        for (int i = 0; i < 4; i++) {
            float s = cu[i] < 0.0f ? s_map_u0 : s_map_u1, t = cv[i] < 0.0f ? s_map_v0 : s_map_v1;
            v[i] = vtx(cnx * pw[i] + 2.0f * px[i] / (float)W, cny * pw[i] - 2.0f * (py[i] + dy * pw[i]) / (float)H, pw[i], c, s, t);
        }
        draw_verts(v, 4);
    }
}

void ui_panels_init(GLuint prog, GLint u_cfg, GLint u_br)
{
    s_prog = prog; s_ucfg = u_cfg; s_ubr = u_br;
}

void ui_panels_draw(int W, int H, double t_ms, float up, float down)
{
    UiPanelInfo P[8];
    int n = ui_layout_panels(P, 8);
    if (!n) return;
    p_glUseProgram(s_prog);
    p_glActiveTexture(GL_TEXTURE0);
    p_glUniform4f(s_ucfg, 1.0f, 0.0f, 0.0f, 0.0f);
    p_glUniform4f(s_ubr, up, down, 0.0f, 0.0f);
    p_glDisable(GL_DEPTH_TEST);
    p_glEnable(GL_BLEND);
    p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    for (int i = 0; i < n; i++) {
        if (P[i].kind == UI_PANEL_STATS) draw_stats(&P[i], W, H);
        else if (P[i].kind == UI_PANEL_MAP) draw_map(&P[i], W, H, t_ms);
    }
    p_glDisable(GL_BLEND);
}
