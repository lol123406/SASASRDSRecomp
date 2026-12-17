/* The two DS 2D engines (A = main, B = sub), display capture and master brightness.
 * Scanline renderer, driven from the video timing (sched.c) at the start of each visible line.
 * Register layout and semantics follow GBATEK. Mosaic is not implemented yet. */
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/video.h"

#define OPAQUE 0x80000000u
#define C18_MASK 0x3FFFFu
#define V3D 0x40000000u          /* virtual 3D layer pixel (GPU split mode) */

SasrLine3D g_sasr_line3d;

typedef struct {
    int e;                      /* 0 = A, 1 = B */
    u32 io;                     /* register block offset in g_io */
    u32 bg_vram, obj_vram;      /* CPU addresses of the engine's BG / OBJ VRAM */
    const u16 *bgpal, *objpal;
    const u8 *oam;
    s32 ref[2][2];              /* internal affine reference points [bg2/3][x/y] */
    u32 ref_raw[2][2];          /* last register values seen, to catch mid-frame writes */
    u32 bg[4][256];             /* per-line layer colours (C18 | OPAQUE) */
    u32 obj[256];
    u8 objprio[256], objflag[256], objwin[256];
    u32 line_c18[256];          /* composited line before master brightness (capture source) */
    u8 line_bd[256];            /* composited pixel shows the backdrop (layout clear_backdrop) */
    u8 objanc[256];             /* anchor of the OBJ that owns obj[x] */
    u8 obj_anchor[128];         /* per OBJ, grouped once per frame (layout anchor_objs) */
    u32 frame[SASR_SCREEN_W * SASR_SCREEN_H];
    /* GPU split output (engine A only), RGBA8, see sasr/video.h. */
    u32 front[SASR_ANCHORS][SASR_SCREEN_W * SASR_SCREEN_H];
    u32 fx[SASR_SCREEN_W * SASR_SCREEN_H], back[SASR_SCREEN_W * SASR_SCREEN_H];
    u32 used;                   /* split layers with visible pixels this frame */
    int split_lines;            /* lines of the current frame rendered in split mode */
    u32 bright_reg;             /* MASTER_BRIGHT at the last split line */
} Engine;

int g_sasr_video_gpu3d;
SasrEngineLayout g_sasr_video_layout[2];

static Engine s_eng[2];
static int s_capture_active;
static u32 s_capture_cnt;

enum { OF_SEMI = 1, OF_BITMAP = 2 };

/* ------------------------------------------------------------------ helpers */
static inline u32 c15_to_c18(u32 c)
{
    u32 r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
    r = (r << 1) | (r >> 4); g = (g << 1) | (g >> 4); b = (b << 1) | (b >> 4);
    return r | (g << 6) | (b << 12);
}

static inline u32 c18_to_rgba(u32 c)
{
    u32 r = c & 63u, g = (c >> 6) & 63u, b = (c >> 12) & 63u;
    r = (r << 2) | (r >> 4); g = (g << 2) | (g >> 4); b = (b << 2) | (b >> 4);
    return r | (g << 8) | (b << 16) | 0xFF000000u;
}

static inline u32 c18_to_c15(u32 c)
{
    return ((c >> 1) & 31u) | (((c >> 7) & 31u) << 5) | (((c >> 13) & 31u) << 10);
}

static inline u32 vram8(u32 a)
{
    const u8 *p = sasr_vram_ptr(a);
    return p ? *p : 0;
}

static inline u32 vram16(u32 a)
{
    const u8 *p = sasr_vram_ptr(a & ~1u);
    return p ? (u32)(p[0] | (p[1] << 8)) : 0;
}

static inline u32 rd16le(const u8 *p) { return (u32)(p[0] | (p[1] << 8)); }

static inline u32 blend_alpha(u32 a, u32 b, u32 eva, u32 evb)
{
    u32 out = 0;
    for (int sh = 0; sh < 18; sh += 6) {
        u32 v = (((a >> sh) & 63u) * eva + ((b >> sh) & 63u) * evb) >> 4;
        out |= (v > 63u ? 63u : v) << sh;
    }
    return out;
}

static inline u32 brighten(u32 c, u32 evy)
{
    u32 out = 0;
    for (int sh = 0; sh < 18; sh += 6) {
        u32 v = (c >> sh) & 63u;
        out |= (v + (((63u - v) * evy) >> 4)) << sh;
    }
    return out;
}

static inline u32 darken(u32 c, u32 evy)
{
    u32 out = 0;
    for (int sh = 0; sh < 18; sh += 6) {
        u32 v = (c >> sh) & 63u;
        out |= (v - ((v * evy) >> 4)) << sh;
    }
    return out;
}

/* ------------------------------------------------------------------ backgrounds */
enum { BG_NONE, BG_TEXT, BG_AFFINE, BG_EXT, BG_LARGE };
static const u8 k_bg_types[8][4] = {
    { BG_TEXT, BG_TEXT, BG_TEXT, BG_TEXT },     { BG_TEXT, BG_TEXT, BG_TEXT, BG_AFFINE },
    { BG_TEXT, BG_TEXT, BG_AFFINE, BG_AFFINE }, { BG_TEXT, BG_TEXT, BG_TEXT, BG_EXT },
    { BG_TEXT, BG_TEXT, BG_AFFINE, BG_EXT },    { BG_TEXT, BG_TEXT, BG_EXT, BG_EXT },
    { BG_TEXT, BG_NONE, BG_LARGE, BG_NONE },    { BG_NONE, BG_NONE, BG_NONE, BG_NONE },
};

static u32 ext_color(Engine *E, int slot, u32 palno, u32 idx)
{
    const u8 *p = sasr_vram_bgext_ptr(E->e, slot);
    return p ? rd16le(p + (palno * 256u + idx) * 2u) : 0;
}

static void render_text(Engine *E, int n, int y, u32 *out)
{
    u32 dispcnt = IO32(E->io), cnt = IO16(E->io + 8 + 2 * n);
    u32 charbase = ((cnt >> 2) & 15u) * 0x4000u, scrbase = ((cnt >> 8) & 31u) * 0x800u;
    if (E->e == 0) { charbase += ((dispcnt >> 24) & 7u) * 0x10000u; scrbase += ((dispcnt >> 27) & 7u) * 0x10000u; }
    u32 w = (cnt & 0x4000u) ? 512u : 256u, h = (cnt & 0x8000u) ? 512u : 256u;
    u32 hofs = IO16(E->io + 0x10 + 4 * n) & 511u, vofs = IO16(E->io + 0x12 + 4 * n) & 511u;
    u32 yy = ((u32)y + vofs) & (h - 1u);
    int c256 = (cnt & 0x80u) != 0;
    int ext = c256 && (dispcnt & (1u << 30));
    int slot = (n < 2 && (cnt & 0x2000u)) ? n + 2 : n;
    u32 rowbase = E->bg_vram + scrbase + (yy >> 8) * (w >> 8) * 0x800u + ((yy & 255u) >> 3) * 64u;
    for (int x = 0; x < 256;) {
        u32 xx = ((u32)x + hofs) & (w - 1u);
        u32 me = vram16(rowbase + (xx >> 8) * 0x800u + ((xx & 255u) >> 3) * 2u);
        u32 tile = me & 1023u, py = (me & 0x800u) ? 7u - (yy & 7u) : (yy & 7u);
        /* Draw the rest of this tile row. */
        for (u32 px0 = xx & 7u; px0 < 8u && x < 256; px0++, x++) {
            u32 px = (me & 0x400u) ? 7u - px0 : px0;
            u32 idx, col;
            if (c256) {
                idx = vram8(E->bg_vram + charbase + tile * 64u + py * 8u + px);
                if (!idx) { out[x] = 0; continue; }
                col = ext ? ext_color(E, slot, me >> 12, idx) : E->bgpal[idx];
            } else {
                u32 b = vram8(E->bg_vram + charbase + tile * 32u + py * 4u + (px >> 1));
                idx = (px & 1u) ? b >> 4 : b & 15u;
                if (!idx) { out[x] = 0; continue; }
                col = E->bgpal[(me >> 12) * 16u + idx];
            }
            out[x] = c15_to_c18(col) | OPAQUE;
        }
    }
}

static void render_affine(Engine *E, int n, int type, u32 *out)
{
    u32 dispcnt = IO32(E->io), cnt = IO16(E->io + 8 + 2 * n);
    u32 r = E->io + 0x20 + (u32)(n - 2) * 0x10u;
    s32 pa = (s16)IO16(r), pc = (s16)IO16(r + 4);
    s32 rx = E->ref[n - 2][0], ry = E->ref[n - 2][1];
    int wrap = (cnt & 0x2000u) != 0;
    u32 charbase = ((cnt >> 2) & 15u) * 0x4000u, scrbase = ((cnt >> 8) & 31u) * 0x800u;
    if (E->e == 0) { charbase += ((dispcnt >> 24) & 7u) * 0x10000u; scrbase += ((dispcnt >> 27) & 7u) * 0x10000u; }
    u32 w, h;
    int mode;                               /* 0 = 8-bit map, 1 = 16-bit map, 2 = 256-col bitmap, 3 = direct */
    if (type == BG_AFFINE) { w = h = 128u << (cnt >> 14); mode = 0; }
    else if (type == BG_LARGE) { w = (cnt & 0x4000u) ? 1024u : 512u; h = (cnt & 0x4000u) ? 512u : 1024u; mode = 2; }
    else if (!(cnt & 0x80u)) { w = h = 128u << (cnt >> 14); mode = 1; }
    else {
        static const u16 bw[4] = { 128, 256, 512, 512 }, bh[4] = { 128, 256, 256, 512 };
        w = bw[cnt >> 14]; h = bh[cnt >> 14]; mode = (cnt & 4u) ? 3 : 2;
    }
    u32 bmpbase = (type == BG_LARGE) ? 0 : ((cnt >> 8) & 31u) * 0x4000u;
    int ext = (dispcnt & (1u << 30)) != 0;
    for (int x = 0; x < 256; x++, rx += pa, ry += pc) {
        s32 tx = rx >> 8, ty = ry >> 8;
        if (wrap) { tx &= (s32)w - 1; ty &= (s32)h - 1; }
        else if (tx < 0 || ty < 0 || tx >= (s32)w || ty >= (s32)h) { out[x] = 0; continue; }
        u32 col;
        switch (mode) {
        case 0: {
            u32 tile = vram8(E->bg_vram + scrbase + ((u32)ty >> 3) * (w >> 3) + ((u32)tx >> 3));
            u32 idx = vram8(E->bg_vram + charbase + tile * 64u + ((u32)ty & 7u) * 8u + ((u32)tx & 7u));
            if (!idx) { out[x] = 0; continue; }
            col = E->bgpal[idx];
            break;
        }
        case 1: {
            u32 me = vram16(E->bg_vram + scrbase + (((u32)ty >> 3) * (w >> 3) + ((u32)tx >> 3)) * 2u);
            u32 px = (u32)tx & 7u, py = (u32)ty & 7u;
            if (me & 0x400u) px = 7u - px;
            if (me & 0x800u) py = 7u - py;
            u32 idx = vram8(E->bg_vram + charbase + (me & 1023u) * 64u + py * 8u + px);
            if (!idx) { out[x] = 0; continue; }
            col = ext ? ext_color(E, n, me >> 12, idx) : E->bgpal[idx];
            break;
        }
        case 2: {
            u32 idx = vram8(E->bg_vram + bmpbase + (u32)ty * w + (u32)tx);
            if (!idx) { out[x] = 0; continue; }
            col = E->bgpal[idx];
            break;
        }
        default:
            col = vram16(E->bg_vram + bmpbase + ((u32)ty * w + (u32)tx) * 2u);
            if (!(col & 0x8000u)) { out[x] = 0; continue; }
            break;
        }
        out[x] = c15_to_c18(col) | OPAQUE;
    }
}

static void latch_affine(Engine *E, int y)
{
    for (int i = 0; i < 2; i++)
        for (int k = 0; k < 2; k++) {
            u32 raw = IO32(E->io + 0x28 + (u32)i * 0x10u + (u32)k * 4u);
            if (y == 0 || raw != E->ref_raw[i][k]) {
                E->ref_raw[i][k] = raw;
                E->ref[i][k] = (s32)(raw << 4) >> 4;      /* 20.8 signed, 28 bits */
            }
        }
}

static void step_affine(Engine *E)
{
    for (int i = 0; i < 2; i++) {
        u32 r = E->io + 0x20 + (u32)i * 0x10u;
        E->ref[i][0] += (s16)IO16(r + 2);   /* PB */
        E->ref[i][1] += (s16)IO16(r + 6);   /* PD */
    }
}

/* ------------------------------------------------------------------ objects */
static const u8 k_obj_w[3][4] = { { 8, 16, 32, 64 }, { 16, 32, 32, 64 }, { 8, 8, 16, 32 } };
static const u8 k_obj_h[3][4] = { { 8, 16, 32, 64 }, { 8, 8, 16, 32 }, { 16, 32, 32, 64 } };

static void render_objs(Engine *E, int y)
{
    u32 dispcnt = IO32(E->io);
    memset(E->obj, 0, sizeof E->obj);
    memset(E->objwin, 0, sizeof E->objwin);
    if (!(dispcnt & 0x1000u) && !(dispcnt & 0x8000u)) return;
    const u8 *objext = (dispcnt & (1u << 31)) ? sasr_vram_objext_ptr(E->e) : NULL;
    u32 boundary = (dispcnt & 0x10u) ? 32u << ((dispcnt >> 20) & 3u) : 32u;
    for (int i = 0; i < 128; i++) {
        const u8 *o = E->oam + i * 8;
        u32 a0 = rd16le(o), a1 = rd16le(o + 2), a2 = rd16le(o + 4);
        int rs = (a0 & 0x100u) != 0;
        if (!rs && (a0 & 0x200u)) continue;
        u32 shape = (a0 >> 14) & 3u, sz = (a1 >> 14) & 3u;
        if (shape == 3) continue;
        s32 w = k_obj_w[shape][sz], h = k_obj_h[shape][sz];
        s32 bw = w, bh = h;
        if (rs && (a0 & 0x200u)) { bw *= 2; bh *= 2; }
        s32 dy = (y - (s32)(a0 & 0xFFu)) & 0xFF;
        if (dy >= bh) continue;
        s32 x0 = (s32)(a1 & 511u);
        if (x0 >= 256) x0 -= 512;
        u32 mode = (a0 >> 10) & 3u, tile = a2 & 1023u, prio = (a2 >> 10) & 3u;
        int c256 = (a0 & 0x2000u) != 0;
        s32 pa = 256, pb = 0, pc = 0, pd = 256;
        if (rs) {
            const u8 *p = E->oam + ((a1 >> 9) & 31u) * 32u + 6u;
            pa = (s16)rd16le(p); pb = (s16)rd16le(p + 8); pc = (s16)rd16le(p + 16); pd = (s16)rd16le(p + 24);
        }
        u32 alpha = (a2 >> 12) & 15u;
        if (mode == 3 && alpha == 0) continue;
        for (s32 sx = 0; sx < bw; sx++) {
            s32 x = x0 + sx;
            if (x < 0 || x >= 256) continue;
            s32 tx, ty;
            if (rs) {
                s32 rx = sx - bw / 2, ry = dy - bh / 2;
                tx = ((pa * rx + pb * ry) >> 8) + w / 2;
                ty = ((pc * rx + pd * ry) >> 8) + h / 2;
                if (tx < 0 || ty < 0 || tx >= w || ty >= h) continue;
            } else {
                tx = (a1 & 0x1000u) ? w - 1 - sx : sx;
                ty = (a1 & 0x2000u) ? h - 1 - dy : dy;
            }
            u32 col;
            if (mode == 3) {
                u32 addr;
                if (dispcnt & 0x40u) addr = tile * (128u << ((dispcnt >> 22) & 1u)) + ((u32)ty * (u32)w + (u32)tx) * 2u;
                else if (dispcnt & 0x20u) addr = (((tile & 0x1Fu) * 8u) + ((tile >> 5) * 8u + (u32)ty) * 256u + (u32)tx) * 2u;
                else addr = (((tile & 0x0Fu) * 8u) + ((tile >> 4) * 8u + (u32)ty) * 128u + (u32)tx) * 2u;
                col = vram16(E->obj_vram + addr);
                if (!(col & 0x8000u)) continue;
            } else {
                u32 addr, idx;
                u32 tbase = (dispcnt & 0x10u) ? tile * boundary : tile * 32u;
                u32 rowstride = (dispcnt & 0x10u) ? (u32)(w >> 3) * (c256 ? 64u : 32u) : 1024u;
                if (c256) {
                    addr = tbase + ((u32)ty >> 3) * rowstride + ((u32)tx >> 3) * 64u + ((u32)ty & 7u) * 8u + ((u32)tx & 7u);
                    idx = vram8(E->obj_vram + addr);
                    if (!idx) continue;
                    col = objext ? rd16le(objext + ((a2 >> 12) * 256u + idx) * 2u) : E->objpal[idx];
                } else {
                    addr = tbase + ((u32)ty >> 3) * rowstride + ((u32)tx >> 3) * 32u + ((u32)ty & 7u) * 4u + (((u32)tx & 7u) >> 1);
                    u32 b = vram8(E->obj_vram + addr);
                    idx = (tx & 1) ? b >> 4 : b & 15u;
                    if (!idx) continue;
                    col = E->objpal[(a2 >> 12) * 16u + idx];
                }
            }
            if (mode == 2) { E->objwin[x] = 1; continue; }
            if ((E->obj[x] & OPAQUE) && E->objprio[x] <= prio) continue;
            E->obj[x] = c15_to_c18(col) | OPAQUE | (mode == 3 ? (alpha << 18) : 0);
            E->objprio[x] = (u8)prio;
            E->objanc[x] = E->obj_anchor[i];
            E->objflag[x] = (u8)(mode == 1 ? OF_SEMI : mode == 3 ? OF_BITMAP : 0);
        }
    }
}

/* OBJ groups for widescreen anchoring: OBJs whose boxes touch (within a few pixels) form one HUD
 * element; the element is anchored by where its centre lies (left/right third of the screen),
 * unless it is wide (dialogs, banners), which stays centred. Once per frame, from line 0's OAM. */
static void group_objs(Engine *E)
{
    enum { GAP = 3 };
    s16 bx0[128], by0[128], bx1[128], by1[128];
    u8 vis[128], parent[128];
    for (int i = 0; i < 128; i++) {
        const u8 *o = E->oam + i * 8;
        u32 a0 = rd16le(o), a1 = rd16le(o + 2), a2 = rd16le(o + 4);
        int rs = (a0 & 0x100u) != 0;
        u32 shape = (a0 >> 14) & 3u, sz = (a1 >> 14) & 3u;
        parent[i] = (u8)i;
        E->obj_anchor[i] = SASR_ANCHOR_CENTER;
        vis[i] = !(!rs && (a0 & 0x200u)) && shape != 3 && ((a0 >> 10) & 3u) != 2u;
        if (!vis[i]) continue;
        s32 w = k_obj_w[shape][sz], h = k_obj_h[shape][sz];
        if (rs && (a0 & 0x200u)) { w *= 2; h *= 2; }
        s32 x = (s32)(a1 & 511u), y = (s32)(a0 & 255u);
        if (x >= 256) x -= 512;
        if (y >= 192) y -= 256;
        if (x + w <= 0 || x >= 256 || y + h <= 0 || y >= 192) { vis[i] = 0; continue; }
        bx0[i] = (s16)x; by0[i] = (s16)y; bx1[i] = (s16)(x + w); by1[i] = (s16)(y + h);
        (void)a2;
    }
    for (int i = 0; i < 128; i++) {
        if (!vis[i]) continue;
        for (int j = i + 1; j < 128; j++) {
            if (!vis[j] || bx0[j] > bx1[i] + GAP || bx0[i] > bx1[j] + GAP || by0[j] > by1[i] + GAP || by0[i] > by1[j] + GAP) continue;
            int a = i, b = j;
            while (parent[a] != a) a = parent[a];
            while (parent[b] != b) b = parent[b];
            if (a != b) parent[a > b ? a : b] = (u8)(a < b ? a : b);
        }
    }
    s16 gx0[128], gx1[128];
    for (int i = 0; i < 128; i++) { gx0[i] = 256; gx1[i] = -256; }
    for (int i = 0; i < 128; i++) {
        if (!vis[i]) continue;
        int r = i;
        while (parent[r] != r) r = parent[r];
        parent[i] = (u8)r;
        if (bx0[i] < gx0[r]) gx0[r] = bx0[i];
        if (bx1[i] > gx1[r]) gx1[r] = bx1[i];
    }
    for (int i = 0; i < 128; i++) {
        if (!vis[i]) continue;
        int r = parent[i], w = gx1[r] - gx0[r], cx = (gx0[r] + gx1[r]) / 2;
        E->obj_anchor[i] = (u8)(w > 128 ? SASR_ANCHOR_CENTER : cx < 256 / 3 ? SASR_ANCHOR_LEFT
                                : cx > 512 / 3 ? SASR_ANCHOR_RIGHT : SASR_ANCHOR_CENTER);
    }
}

/* ------------------------------------------------------------------ composition */
static inline int in_window(u32 hreg, u32 vreg, int x, int y)
{
    u32 x1 = hreg >> 8, x2 = hreg & 0xFFu, y1 = vreg >> 8, y2 = vreg & 0xFFu;
    int inx = x1 <= x2 ? ((u32)x >= x1 && (u32)x < x2) : ((u32)x >= x1 || (u32)x < x2);
    int iny = y1 <= y2 ? ((u32)y >= y1 && (u32)y < y2) : ((u32)y >= y1 || (u32)y < y2);
    return inx && iny;
}

static inline u32 c18_to_rgb8(u32 c)
{
    u32 r = c & 63u, g = (c >> 6) & 63u, b = (c >> 12) & 63u;
    return ((r << 2) | (r >> 4)) | (((g << 2) | (g >> 4)) << 8) | (((b << 2) | (b >> 4)) << 16);
}

static void compose_line(Engine *E, int y, int split)
{
    u32 dispcnt = IO32(E->io);
    u32 io = E->io;
    int bgprio[4];
    u32 enabled = (dispcnt >> 8) & 0x1Fu & ~g_sasr_video_layout[E->e].hide;
    for (int n = 0; n < 4; n++) bgprio[n] = IO16(io + 8 + 2 * n) & 3;
    int is3d = E->e == 0 && (dispcnt & 8u);
    u32 bldcnt = IO16(io + 0x50), bldalpha = IO16(io + 0x52), bldy = IO16(io + 0x54) & 31u;
    u32 effect = (bldcnt >> 6) & 3u, t1 = bldcnt & 0x3Fu, t2 = (bldcnt >> 8) & 0x3Fu;
    u32 eva = bldalpha & 31u, evb = (bldalpha >> 8) & 31u;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    if (bldy > 16) bldy = 16;
    u32 wins = (dispcnt >> 13) & 7u;
    u32 backdrop = c15_to_c18(E->bgpal[0]);
    u32 *fc = E->front[SASR_ANCHOR_CENTER] + y * 256, *fl = E->front[SASR_ANCHOR_LEFT] + y * 256;
    u32 *fr = E->front[SASR_ANCHOR_RIGHT] + y * 256, *fxl = E->fx + y * 256, *back = E->back + y * 256;
    int anchored = g_sasr_video_layout[E->e].anchor_objs;
    if (split) { E->split_lines++; E->bright_reg = IO16(io + 0x6C); }
    for (int x = 0; x < 256; x++) {
        u32 mask = 0x3F;
        if (wins) {
            mask = IO16(io + 0x4A) & 0x3Fu;
            if ((wins & 4) && E->objwin[x]) mask = (IO16(io + 0x4A) >> 8) & 0x3Fu;
            if ((wins & 2) && in_window(IO16(io + 0x42), IO16(io + 0x46), x, y)) mask = (IO16(io + 0x48) >> 8) & 0x3Fu;
            if ((wins & 1) && in_window(IO16(io + 0x40), IO16(io + 0x44), x, y)) mask = IO16(io + 0x48) & 0x3Fu;
        }
        /* The top three layers, front to back (5 = backdrop). */
        int id[3] = { 5, 5, 5 };
        u32 col[3] = { backdrop, backdrop, backdrop };
        int found = 0;
        for (int p = 0; p < 4 && found < 3; p++) {
            if ((enabled & 0x10u) && (mask & 0x10u) && (E->obj[x] & OPAQUE) && E->objprio[x] == p) {
                id[found] = 4; col[found] = E->obj[x]; found++;
            }
            for (int n = 0; n < 4 && found < 3; n++) {
                if (bgprio[n] != p || !(enabled & (1u << n)) || !(mask & (1u << n)) || !(E->bg[n][x] & OPAQUE)) continue;
                id[found] = n; col[found] = E->bg[n][x]; found++;
            }
        }
        int top = id[0], second = id[1];
        u32 ctop = col[0], csec = col[1];
        int sec_t2 = (t2 >> second) & 1u;
        int fx = (mask & 0x20u) && ((t1 >> top) & 1u);
        E->line_bd[x] = top == 5;
        if (split) {
            fc[x] = fl[x] = fr[x] = 0;
            if (top == 0) {
                /* 3D on top: the GPU draws it; fades of the 3D layer go to the fx layer as a mix. */
                back[x] = c18_to_rgb8(csec) | 0xFF000000u;
                if (fx && effect == 2) fxl[x] = 0x00FFFFFFu | (bldy * 255u / 16u) << 24;
                else if (fx && effect == 3) fxl[x] = (bldy * 255u / 16u) << 24;
                else fxl[x] = 0;
                if (fxl[x]) E->used |= 8u;
                E->line_c18[x] = csec & C18_MASK;
                continue;
            }
            fxl[x] = 0;
            if (second == 0) {
                /* 2D over 3D: blends become a partial-alpha front layer. */
                u32 a = 16;
                if (top == 4 && (E->objflag[x] & OF_BITMAP) && sec_t2) a = ((ctop >> 18) & 15u) + 1u;
                else if (top == 4 && (E->objflag[x] & OF_SEMI) && sec_t2) a = eva;
                else if (fx && effect == 1 && sec_t2) a = eva;
                u32 c = ctop & C18_MASK;
                if (a == 16 && fx && effect == 2) c = brighten(c, bldy);
                else if (a == 16 && fx && effect == 3) c = darken(c, bldy);
                int an = (anchored && top == 4) ? E->objanc[x] : SASR_ANCHOR_CENTER;
                E->front[an][y * 256 + x] = c18_to_rgb8(c) | ((a * 255u / 16u) << 24);
                E->used |= 1u << an;
                back[x] = c18_to_rgb8(col[2]) | 0xFF000000u;
                E->line_c18[x] = c;
                continue;
            }
        }
        u32 out = ctop & C18_MASK;
        if (top == 4 && (E->objflag[x] & (OF_SEMI | OF_BITMAP)) && sec_t2) {
            if (E->objflag[x] & OF_BITMAP) {
                u32 a = ((ctop >> 18) & 15u) + 1u;
                out = blend_alpha(ctop, csec, a, 16u - a);
            } else {
                out = blend_alpha(ctop, csec, eva, evb);
            }
        } else if (top == 0 && is3d && ((ctop >> 18) & 31u) < 31u && sec_t2) {
            u32 a = (ctop >> 18) & 31u;
            u32 o = 0;
            for (int sh = 0; sh < 18; sh += 6)
                o |= ((((ctop >> sh) & 63u) * (a + 1u) + ((csec >> sh) & 63u) * (31u - a)) >> 5) << sh;
            out = o;
        } else if (fx) {
            if (effect == 1 && sec_t2) out = blend_alpha(ctop, csec, eva, evb);
            else if (effect == 2) out = brighten(out, bldy);
            else if (effect == 3) out = darken(out, bldy);
        }
        E->line_c18[x] = out;
        if (split) { fc[x] = c18_to_rgb8(out) | 0xFF000000u; back[x] = fc[x]; E->used |= 1u; }
    }
}

static void finish_line(Engine *E, int y)
{
    u32 dispcnt = IO32(E->io);
    u32 *dst = E->frame + y * 256;
    u32 mode = (dispcnt >> 16) & 3u;
    if (E->e == 1 && mode > 1) mode = 1;
    if (dispcnt & 0x80u) mode = 0;
    u32 bright = IO16(E->io + 0x6C), bmode = bright >> 14, f = bright & 31u;
    if (f > 16) f = 16;
    int clear_bd = g_sasr_video_layout[E->e].clear_backdrop && mode == 1;
    for (int x = 0; x < 256; x++) {
        u32 c;
        switch (mode) {
        case 0: c = C18_MASK; break;
        case 2: c = c15_to_c18(rd16le(g_vram + ((dispcnt >> 18) & 3u) * 0x20000u + ((u32)y * 256u + (u32)x) * 2u)); break;
        case 3: c = 0; break;                       /* main-memory display FIFO: unused by this game */
        default: c = E->line_c18[x]; break;
        }
        if (bmode == 1) c = brighten(c, f);
        else if (bmode == 2) c = darken(c, f);
        dst[x] = c18_to_rgba(c);
        if (clear_bd && E->line_bd[x]) dst[x] &= 0x00FFFFFFu;
    }
}

/* ------------------------------------------------------------------ display capture */
static void capture_line(int y, const u32 *line3d)
{
    static const u8 k_cap_h[4] = { 128, 64, 128, 192 };
    u32 cnt = s_capture_cnt;
    u32 size = (cnt >> 20) & 3u;
    if ((u32)y >= k_cap_h[size]) return;
    u32 w = size == 0 ? 128u : 256u;
    u32 eva = cnt & 31u, evb = (cnt >> 8) & 31u;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    u32 src = (cnt >> 29) & 3u;
    u8 *wbank = g_vram + ((cnt >> 16) & 3u) * 0x20000u;
    u32 woff = ((cnt >> 18) & 3u) * 0x8000u + (u32)y * w * 2u;
    const u8 *rbank = g_vram + ((IO32(0) >> 18) & 3u) * 0x20000u;
    u32 roff = ((cnt >> 26) & 3u) * 0x8000u + (u32)y * w * 2u;
    if (cnt & (1u << 25)) sasr_log_once(0xCA9u, "display capture from main-memory FIFO not supported");
    for (u32 x = 0; x < w; x++) {
        u32 a, aa;
        if (cnt & (1u << 24)) {
            u32 p = line3d ? line3d[x] : 0;
            a = c18_to_c15(p); aa = ((p >> 18) & 31u) != 0;
        } else {
            a = c18_to_c15(s_eng[0].line_c18[x]); aa = 1;
        }
        u32 b = rd16le(rbank + ((roff + x * 2u) & 0x1FFFFu)), ba = b >> 15;
        u32 out;
        if (src == 0) out = a | (aa << 15);
        else if (src == 1) out = b;
        else {
            out = 0;
            for (int sh = 0; sh < 15; sh += 5) {
                u32 v = (((a >> sh) & 31u) * (aa ? eva : 0) + ((b >> sh) & 31u) * (ba ? evb : 0)) >> 4;
                out |= (v > 31u ? 31u : v) << sh;
            }
            out |= (u32)((aa && eva) || (ba && evb)) << 15;
        }
        u8 *d = wbank + ((woff + x * 2u) & 0x1FFFFu);
        if (x == 0 || ((woff + x * 2u) & 0x3FFFu) == 0) sasr_vram_touch((u32)(d - g_vram));
        d[0] = (u8)out; d[1] = (u8)(out >> 8);
    }
}

/* ------------------------------------------------------------------ entry points */
void sasr_video_reset(void)
{
    memset(s_eng, 0, sizeof s_eng);
    for (int e = 0; e < 2; e++) {
        Engine *E = &s_eng[e];
        E->e = e;
        E->io = e ? 0x1000u : 0u;
        E->bg_vram = e ? 0x06200000u : 0x06000000u;
        E->obj_vram = e ? 0x06600000u : 0x06400000u;
        E->bgpal = (const u16 *)(g_palette + (e ? 0x400 : 0));
        E->objpal = (const u16 *)(g_palette + (e ? 0x600 : 0x200));
        E->oam = g_oam + (e ? 0x400 : 0);
    }
    s_capture_active = 0;
}

void sasr_video_line(int y)
{
    const u32 *line3d = NULL;
    if (g_sasr_line3d && ((IO32(0) & 8u) || (s_capture_cnt & (1u << 24)))) line3d = g_sasr_line3d(y);
    if (y == 0) {
        s_capture_cnt = IO32(0x64);
        s_capture_active = (s_capture_cnt >> 31) & 1u;
        if (g_sasr_line3d && s_capture_active && (s_capture_cnt & (1u << 24)) && !line3d) line3d = g_sasr_line3d(y);
    }
    for (int e = 0; e < 2; e++) {
        Engine *E = &s_eng[e];
        u32 dispcnt = IO32(E->io);
        int bgmode = dispcnt & 7u;
        int split = e == 0 && g_sasr_video_gpu3d && (dispcnt & 8u) && ((dispcnt >> 16) & 3u) == 1u && !(dispcnt & 0x80u);
        if (y == 0) {
            E->split_lines = 0;
            E->used = 0;
            if (g_sasr_video_layout[e].anchor_objs) group_objs(E);
            else memset(E->obj_anchor, SASR_ANCHOR_CENTER, sizeof E->obj_anchor);
        }
        latch_affine(E, y);
        for (int n = 0; n < 4; n++) {
            int type = k_bg_types[bgmode][n];
            if (!(dispcnt & (0x100u << n)) || type == BG_NONE) { memset(E->bg[n], 0, sizeof E->bg[n]); continue; }
            if (n == 0 && e == 0 && (dispcnt & 8u)) {
                if (split) { for (int x = 0; x < 256; x++) E->bg[0][x] = OPAQUE | V3D; continue; }
                for (int x = 0; x < 256; x++) {
                    u32 p = line3d ? line3d[x] : 0;
                    E->bg[0][x] = ((p >> 18) & 31u) ? (p | OPAQUE) : 0;
                }
                continue;
            }
            if (type == BG_TEXT) render_text(E, n, y, E->bg[n]);
            else if (n >= 2) render_affine(E, n, type, E->bg[n]);
        }
        render_objs(E, y);
        compose_line(E, y, split);
        step_affine(E);
        finish_line(E, y);
    }
    if (s_capture_active) capture_line(y, line3d);
}

void sasr_video_frame_done(void)
{
    if (s_capture_active) {
        IO32(0x64) &= ~(1u << 31);
        s_capture_active = 0;
    }
}

const u32 *sasr_video_frame(int engine) { return s_eng[engine & 1].frame; }

int sasr_video_split(SasrSplitFrame *out)
{
    Engine *E = &s_eng[0];
    for (int a = 0; a < SASR_ANCHORS; a++) out->front[a] = E->front[a];
    out->fx = E->fx;
    out->back = E->back;
    out->used = E->used;
    out->bright = E->bright_reg;
    return out->split = E->split_lines > 0;
}
int sasr_video_top_engine(void) { return (IO16(0x304) & 0x8000u) ? 0 : 1; }
