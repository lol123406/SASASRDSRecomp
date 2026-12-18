/* Native race minimap (see race_minimap.h).
 *
 * Images: the course map (/BG/<course>/MAP_BGMap_<i>.pkg, 256x256) and each racer's icon
 * (/Sprites/MapIcons/<name>.pkg, cell 0) are decoded from the ROM once, upscaled 4x with Scale2x
 * twice (keeps the pixel art's hard edges and rounds its diagonals, so the track line stays clean
 * when magnified) and drawn mipmapped with linear filtering. Positions come straight from the game's
 * world coordinates (sub-pixel), so icons glide instead of stepping in whole DS pixels. */
#include "race_minimap.h"
#include "sasr/assets.h"
#include "sasr/romfs.h"
#include "sasr/runtime.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct { float x, y, z, w; u8 r, g, b, a; float s, t; } MVtx;

static GLuint s_prog;
static GLint s_ucfg, s_ubr;

/* ------------------------------------------------------------------ images */
#define UP 4                        /* upscale factor (Scale2x twice) */
#define MAP_N 256
#define ICON_N 64                       /* icon canvas (the superstar marker is 48x48) */

static void scale2x(const u32 *src, int w, int h, u32 *dst)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            u32 p = src[y * w + x];
            u32 a = y > 0 ? src[(y - 1) * w + x] : p, d = y < h - 1 ? src[(y + 1) * w + x] : p;
            u32 c = x > 0 ? src[y * w + x - 1] : p, b = x < w - 1 ? src[y * w + x + 1] : p;
            u32 *o = dst + (size_t)(2 * y) * (size_t)(2 * w) + (size_t)(2 * x);
            int k = a != d && c != b;
            o[0] = k && c == a ? a : p;
            o[1] = k && a == b ? b : p;
            o[2 * w] = k && c == d ? c : p;
            o[2 * w + 1] = k && d == b ? d : p;
        }
}

/* RGBA n x n -> 4n x 4n texture with mipmaps. */
static GLuint upload_up(const u32 *px, int n, GLuint tex)
{
    static u32 s_a[(MAP_N * 2) * (MAP_N * 2)], s_b[(MAP_N * UP) * (MAP_N * UP)];
    scale2x(px, n, n, s_a);
    scale2x(s_a, 2 * n, 2 * n, s_b);
    /* Transparent pixels take their visible neighbours' colour, so filtering does not darken edges. */
    int N = n * UP;
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            u32 *p = &s_b[y * N + x];
            if (*p >> 24) continue;
            static const int dx[4] = { 1, -1, 0, 0 }, dy[4] = { 0, 0, 1, -1 };
            for (int i = 0; i < 4; i++) {
                int X = x + dx[i], Y = y + dy[i];
                if (X >= 0 && X < N && Y >= 0 && Y < N && (s_b[Y * N + X] >> 24)) { *p = s_b[Y * N + X] & 0x00FFFFFFu; break; }
            }
        }
    if (!tex) p_glGenTextures(1, &tex);
    p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, N, N, 0, GL_RGBA, GL_UNSIGNED_BYTE, s_b);
    p_glGenerateMipmap(GL_TEXTURE_2D);
    return tex;
}

static struct {
    char pkg[64];
    int ok;
    GLuint tex;
    int x0, y0, x1, y1;             /* used area (map pixels) */
} s_map;

static void load_map(const char *pkg)
{
    static u32 px[MAP_N * MAP_N];
    int w = 0, h = 0;
    snprintf(s_map.pkg, sizeof s_map.pkg, "%s", pkg);
    memset(px, 0, sizeof px);
    s_map.ok = sasr_asset_bg_pkg(pkg, (u8 *)px, MAP_N, MAP_N, &w, &h);
    if (!s_map.ok) return;
    s_map.x0 = MAP_N; s_map.y0 = MAP_N; s_map.x1 = s_map.y1 = 0;
    for (int y = 0; y < MAP_N; y++)
        for (int x = 0; x < MAP_N; x++)
            if (px[y * MAP_N + x] >> 24) {
                if (x < s_map.x0) s_map.x0 = x;
                if (y < s_map.y0) s_map.y0 = y;
                if (x + 1 > s_map.x1) s_map.x1 = x + 1;
                if (y + 1 > s_map.y1) s_map.y1 = y + 1;
            }
    if (s_map.x1 <= s_map.x0) { s_map.ok = 0; return; }
    s_map.tex = upload_up(px, MAP_N, s_map.tex);
    SLOG_I("minimap: map %s %dx%d, course area %d,%d-%d,%d", pkg, w, h, s_map.x0, s_map.y0, s_map.x1, s_map.y1);
}

#define N_ICONS 32
static struct {
    char name[32];
    int ok;
    GLuint tex;
    int w, h, ox, oy;
} s_icon[N_ICONS];
static int s_nicon;

static int icon_index(const char *name)
{
    for (int i = 0; i < s_nicon; i++) if (!strcmp(s_icon[i].name, name)) return s_icon[i].ok ? i : -1;
    if (s_nicon == N_ICONS) return -1;
    int i = s_nicon++;
    static u32 px[ICON_N * ICON_N];
    char pkg[64];
    snprintf(s_icon[i].name, sizeof s_icon[i].name, "%s", name);
    snprintf(pkg, sizeof pkg, "/Sprites/MapIcons/%s.pkg", name);
    s_icon[i].ok = sasr_romfs_file(pkg, NULL) &&
                   sasr_asset_cell_pkg(pkg, 0, (u8 *)px, ICON_N, ICON_N, &s_icon[i].w, &s_icon[i].h, &s_icon[i].ox, &s_icon[i].oy);
    if (!s_icon[i].ok) {   /* as the game: an unknown name falls back to Sonic's icon */
        SLOG_W("minimap: no icon %s", pkg);
        snprintf(pkg, sizeof pkg, "/Sprites/MapIcons/Sonic.pkg");
        s_icon[i].ok = sasr_asset_cell_pkg(pkg, 0, (u8 *)px, ICON_N, ICON_N, &s_icon[i].w, &s_icon[i].h, &s_icon[i].ox, &s_icon[i].oy);
    }
    if (!s_icon[i].ok) return -1;
    s_icon[i].tex = upload_up(px, ICON_N, 0);
    return i;
}

/* ------------------------------------------------------------------ drawing */
static void draw_verts(const MVtx *v, int n)
{
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1); p_glEnableVertexAttribArray(2);
    p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(MVtx), &v->x);
    p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(MVtx), &v->r);
    p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(MVtx), &v->s);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, n);
    p_glDisableVertexAttribArray(0); p_glDisableVertexAttribArray(1); p_glDisableVertexAttribArray(2);
}

/* Quad from output-pixel corners (TL, BL, TR, BR order of the strip) with texture rectangle. */
static void quad(const float *px, const float *py, int W, int H, float s0, float t0, float s1, float t1)
{
    MVtx v[4];
    static const int si[4] = { 0, 0, 1, 1 }, ti[4] = { 0, 1, 0, 1 };
    for (int i = 0; i < 4; i++) {
        MVtx q = { px[i] / (float)W * 2.0f - 1.0f, 1.0f - py[i] / (float)H * 2.0f, 0.0f, 1.0f, 255, 255, 255, 255,
                   si[i] ? s1 : s0, ti[i] ? t1 : t0 };
        v[i] = q;
    }
    draw_verts(v, 4);
}

void race_minimap_init(GLuint prog, GLint u_cfg, GLint u_br)
{
    s_prog = prog; s_ucfg = u_cfg; s_ubr = u_br;
}

void race_minimap_draw(const SasrMinimap *m, const int box[4], int W, int H, int follow, int top_rows,
                       float icon_scale, float up, float down)
{
    if (strcmp(s_map.pkg, m->map_pkg)) load_map(m->map_pkg);
    if (!s_map.ok || box[2] <= 0 || box[3] <= 0) return;
    /* View: output pixel = (map pixel - (mu, mv)) * k + box origin. */
    float k, mu, mv;
    const float margin = 12.0f;     /* half a DS icon: room for icons at the course's edge */
    if (follow) {
        k = (float)box[2] / 256.0f;
        mu = m->view_u - 128.0f;
        mv = m->view_v - (120.0f - (float)top_rows);
    } else {
        float bw = (float)(s_map.x1 - s_map.x0) + 2.0f * margin, bh = (float)(s_map.y1 - s_map.y0) + 2.0f * margin;
        k = fminf((float)box[2] / bw, (float)box[3] / bh);
        mu = (float)(s_map.x0 + s_map.x1) * 0.5f - (float)box[2] * 0.5f / k;
        mv = (float)(s_map.y0 + s_map.y1) * 0.5f - (float)box[3] * 0.5f / k;
    }
    float bx = (float)box[0], by = (float)box[1];
    p_glUseProgram(s_prog);
    p_glActiveTexture(GL_TEXTURE0);
    p_glUniform4f(s_ucfg, 1.0f, 0.0f, 0.0f, 0.0f);
    p_glUniform4f(s_ubr, up, down, 0.0f, 0.0f);
    p_glDisable(GL_DEPTH_TEST);
    p_glEnable(GL_BLEND);
    p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    if (follow) {
        p_glEnable(GL_SCISSOR_TEST);
        p_glScissor(box[0], H - box[1] - box[3], box[2], box[3]);
    }
    {
        float x0 = bx + (0.0f - mu) * k, y0 = by + (0.0f - mv) * k, x1 = bx + ((float)MAP_N - mu) * k, y1 = by + ((float)MAP_N - mv) * k;
        float px[4] = { x0, x0, x1, x1 }, py[4] = { y0, y1, y0, y1 };
        p_glBindTexture(GL_TEXTURE_2D, s_map.tex);
        quad(px, py, W, H, 0.0f, 0.0f, 1.0f, 1.0f);
    }
    for (int i = 0; i < m->n; i++) {
        const SasrMinimapIcon *ic = &m->icon[i];
        int j = icon_index(ic->name);
        if (j < 0) continue;
        float s = k * icon_scale;
        float cx = bx + (ic->u - mu) * k, cy = by + (ic->v - mv) * k;
        float l = (float)s_icon[j].ox * s, t = (float)s_icon[j].oy * s;
        float r = l + (float)s_icon[j].w * s, b = t + (float)s_icon[j].h * s;
        float lx[4] = { l, l, r, r }, ly[4] = { t, b, t, b }, px[4], py[4];
        float a = ic->spin * 6.2831853f, ca = cosf(a), sa = sinf(a);
        for (int q = 0; q < 4; q++) { px[q] = cx + lx[q] * ca - ly[q] * sa; py[q] = cy + lx[q] * sa + ly[q] * ca; }
        p_glBindTexture(GL_TEXTURE_2D, s_icon[j].tex);
        quad(px, py, W, H, 0.0f, 0.0f, (float)s_icon[j].w / (float)ICON_N, (float)s_icon[j].h / (float)ICON_N);
    }
    if (follow) p_glDisable(GL_SCISSOR_TEST);
    p_glDisable(GL_BLEND);
}
