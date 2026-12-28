/* The two DS 2D engines (A = main, B = sub), display capture and master brightness.
 * Scanline renderer, driven from the video timing (sched.c) at the start of each visible line.
 * Register layout and semantics follow GBATEK. Mosaic is not implemented yet. */
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/video.h"
#include "sasr/frame_tick.h"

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
    /* Screen-effect OBJs (ANCHOR_SCREEN groups, e.g. the rainbow blind): drawn into their own line
     * buffer, so HUD OBJs in front of them neither take their pixels nor leave holes in them. */
    int has_screen;             /* this frame has a screen-effect group */
    u32 sobj[256];
    u8 sobjprio[256], sobjflag[256];
    u32 frame[SASR_SCREEN_W * SASR_SCREEN_H];
    /* GPU split output (engine A only), RGBA8, see sasr/video.h. */
    u32 front[SASR_ANCHORS][SASR_SCREEN_W * SASR_SCREEN_H];
    u32 scr[SASR_SCREEN_W * SASR_SCREEN_H];   /* screen-effect layer (used bit 5) */
    u32 fx[SASR_SCREEN_W * SASR_SCREEN_H], back[SASR_SCREEN_W * SASR_SCREEN_H];
    u32 used;                   /* split layers with visible pixels this frame */
    s16 anc_y0[SASR_ANCHORS], anc_y1[SASR_ANCHORS];   /* rows holding anchored OBJ pixels (y1 excl.) */
    int split_lines;            /* lines of the current frame rendered in split mode */
    int prev_split;             /* the previous frame was split */
    u32 bright_reg;             /* MASTER_BRIGHT at the last split line */
    u32 bright_line;            /* MASTER_BRIGHT at the last visible line, split or not */
    int vsrc, valpha;           /* GPU layer of the current frame (SasrSplitFrame) */
    /* Split rows that hold a plain "GPU layer over the backdrop" fill (front/fx/back constant):
     * run_ok[y] = the row's front, fx and back still hold run_back[y] / run_fx[y] from an earlier
     * frame, so an identical fill can skip those stores. Any other writer of a row clears it. */
    u8 run_ok[SASR_SCREEN_H];
    u32 run_back[SASR_SCREEN_H], run_fx[SASR_SCREEN_H];
    /* OBJs by line (bit i = OBJ i reaches the line), for the OAM in oam_seen: obj_lines(). */
    u8 oam_seen[1024];
    int lines_ok;
    u32 on_line[256][4];
    int line_objs;              /* some OBJ reaches the current line (obj[] is not all empty) */
    int bg0_live;               /* bg[0] still holds a line of live 3D (OPAQUE | V3D) */
} Engine;

#define VL_SCREEN 6             /* GPU layer = the whole screen (VRAM display of a GPU-owned bank) */

int g_sasr_video_gpu3d;
SasrEngineLayout g_sasr_video_layout[2];
int g_sasr_video_oam_log;
int g_sasr_video_anchor_watch;
long g_sasr_video_anchor_frame;
int g_sasr_video_keep_frames;
int g_sasr_video_ref;

static Engine s_eng[2];
static int s_capture_active;
static u32 s_capture_cnt;
static int s_capture_gpu = -1;     /* bank this frame's 3D is captured into on the GPU */
static int s_gpu_cap_event = -1;   /* the same, reported to the platform after the frame */

/* ------------------------------------------------------------------ GPU-owned banks (see video.h) */
extern u32 g_sasr_vram_page_gen[SASR_VRAM_PAGES];
u32 sasr_vcount(void);
static u32 s_gpu_banks;            /* bit b: bank b (A-D) holds a GPU capture */
static u32 s_gpu_woff[4];          /* capture write offset inside the bank */
static u32 s_gpu_gen[4][8];        /* the bank's 16 KB page write generations when it was claimed */

static void gpu_bank_claim(int b, u32 woff)
{
    s_gpu_banks |= 1u << b;
    s_gpu_woff[b] = woff;
    memcpy(s_gpu_gen[b], &g_sasr_vram_page_gen[b * 8], sizeof s_gpu_gen[b]);
}

/* Is bank b GPU-owned with its image at byte offset `off`? Any other write to the bank ends it. */
static int gpu_bank_ok(int b, u32 off)
{
    if (b < 0 || b > 3 || !((s_gpu_banks >> b) & 1u)) return 0;
    if (memcmp(s_gpu_gen[b], &g_sasr_vram_page_gen[b * 8], sizeof s_gpu_gen[b])) {
        s_gpu_banks &= ~(1u << b);
        return 0;
    }
    return off == s_gpu_woff[b];
}

/* OF_SWEEP: a semi-transparent rotation/scaling OBJ, a passing effect (the boost speed streaks that
 * sweep across the screen), no HUD element: it does not count in the rows of its anchored layer
 * (anc_y0/anc_y1), which decide whether that layer must move clear of a display cutout. */
enum { OF_SEMI = 1, OF_BITMAP = 2, OF_SWEEP = 4 };
#define ANCHOR_SCREEN 3         /* obj_anchor value of screen-effect OBJs (not a front layer) */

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

static inline void fill32(u32 *restrict d, u32 v, int n) { for (int i = 0; i < n; i++) d[i] = v; }

static inline u32 c18_to_c15(u32 c)
{
    return ((c >> 1) & 31u) | (((c >> 7) & 31u) << 5) | (((c >> 13) & 31u) << 10);
}

static inline u32 vram8(u32 a)
{
    const u8 *p = sasr_vram_ptr_fast(a);
    return p ? *p : 0;
}

static inline u32 vram16(u32 a)
{
    const u8 *p = sasr_vram_ptr_fast(a & ~1u);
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
    const u8 *extpal = ext ? sasr_vram_bgext_ptr(E->e, slot) : NULL;
    u32 rowbase = E->bg_vram + scrbase + (yy >> 8) * (w >> 8) * 0x800u + ((yy & 255u) >> 3) * 64u;
    for (int x = 0; x < 256;) {
        u32 xx = ((u32)x + hofs) & (w - 1u);
        u32 me = vram16(rowbase + (xx >> 8) * 0x800u + ((xx & 255u) >> 3) * 2u);
        u32 tile = me & 1023u, py = (me & 0x800u) ? 7u - (yy & 7u) : (yy & 7u);
        u32 flip = (me & 0x400u) ? 7u : 0u;
        /* One tile row is 4 or 8 aligned bytes, so it never crosses a 16 KB page: one lookup. */
        const u8 *row = sasr_vram_ptr_fast(E->bg_vram + charbase + (c256 ? tile * 64u + py * 8u : tile * 32u + py * 4u));
        u32 px0 = xx & 7u;
        if (!row) { for (; px0 < 8u && x < 256; px0++, x++) out[x] = 0; continue; }
        if (c256) {
            const u8 *ep = extpal ? extpal + (me >> 12) * 512u : NULL;
            for (; px0 < 8u && x < 256; px0++, x++) {
                u32 idx = row[px0 ^ flip];
                if (!idx) { out[x] = 0; continue; }
                u32 col = ext ? (ep ? rd16le(ep + idx * 2u) : 0u) : E->bgpal[idx];
                out[x] = c15_to_c18(col) | OPAQUE;
            }
        } else {
            const u16 *pal = E->bgpal + (me >> 12) * 16u;
            for (; px0 < 8u && x < 256; px0++, x++) {
                u32 px = px0 ^ flip;
                u32 idx = (row[px >> 1] >> ((px & 1u) * 4u)) & 15u;
                out[x] = idx ? (c15_to_c18(pal[idx]) | OPAQUE) : 0u;
            }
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

/* The OBJs that reach line y, in OAM order (instead of asking all 128 again on every line). OAM is compared
 * every line, so a write in the middle of a frame counts from the next line on, as before. */
static const u32 *obj_lines(Engine *E, int y)
{
    if (!E->lines_ok || memcmp(E->oam_seen, E->oam, sizeof E->oam_seen)) {
        memcpy(E->oam_seen, E->oam, sizeof E->oam_seen);
        memset(E->on_line, 0, sizeof E->on_line);
        for (u32 i = 0; i < 128; i++) {
            const u8 *o = E->oam_seen + i * 8;
            u32 a0 = rd16le(o), a1 = rd16le(o + 2), shape = (a0 >> 14) & 3u;
            if ((a0 & 0x300u) == 0x200u || shape == 3) continue;
            u32 h = (u32)k_obj_h[shape][(a1 >> 14) & 3u] << ((a0 & 0x300u) == 0x300u);
            for (u32 k = 0; k < h; k++) E->on_line[(a0 + k) & 255u][i >> 5] |= 1u << (i & 31u);
        }
        E->lines_ok = 1;
    }
    return E->on_line[y & 255];
}

/* allow_v: bitmap OBJ pixels that show a GPU-owned bank 1:1 (the pixel at screen x,y reads the
 * capture's x,y, as when a grid of 64x64 bitmap OBJs displays a dual-screen 3D capture) become GPU
 * layer pixels. Returns that bank, or -1. */
static int render_objs(Engine *E, int y, int allow_v)
{
    u32 dispcnt = IO32(E->io);
    int vbank = -1;
    E->line_objs = 0;
    memset(E->obj, 0, sizeof E->obj);
    memset(E->objwin, 0, sizeof E->objwin);
    if (E->has_screen) memset(E->sobj, 0, sizeof E->sobj);
    if (!(dispcnt & 0x1000u) && !(dispcnt & 0x8000u)) return -1;
    const u32 *on = obj_lines(E, y);
    if (!(on[0] | on[1] | on[2] | on[3])) return -1;
    E->line_objs = 1;
    u32 live = 0;
    if (allow_v)
        for (int b = 0; b < 4; b++) if (gpu_bank_ok(b, s_gpu_woff[b])) live |= 1u << b;
    const u8 *objext = (dispcnt & (1u << 31)) ? sasr_vram_objext_ptr(E->e) : NULL;
    u32 boundary = (dispcnt & 0x10u) ? 32u << ((dispcnt >> 20) & 3u) : 32u;
    for (int word = 0; word < 4; word++) for (u32 left = on[word]; left; left &= left - 1u) {
        int i = word * 32 + __builtin_ctz(left);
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
        if (!rs && mode < 2 && E->obj_anchor[i] != ANCHOR_SCREEN) {
            /* Plain tiled OBJ (nearly all): the rules of the general loop below, one lookup per 8-pixel tile row. */
            u32 ty = (u32)((a1 & 0x2000u) ? h - 1 - dy : dy), unit = c256 ? 64u : 32u;
            u32 base = E->obj_vram + ((dispcnt & 0x10u) ? tile * boundary : tile * 32u)
                     + (ty >> 3) * ((dispcnt & 0x10u) ? (u32)(w >> 3) * unit : 1024u) + (ty & 7u) * (unit >> 3);
            const u8 *ep = objext ? objext + (a2 >> 12) * 512u : NULL;
            const u16 *pal = c256 ? E->objpal : E->objpal + (a2 >> 12) * 16u;
            u8 anc = E->obj_anchor[i], flag = (u8)(mode == 1 ? OF_SEMI : 0);
            u32 flip = (a1 & 0x1000u) ? 7u : 0u;
            for (s32 t = 0; t < w; t += 8) {
                s32 x = x0 + t;
                if (x <= -8 || x >= 256) continue;
                const u8 *row = sasr_vram_ptr_fast(base + (u32)((flip ? w - 8 - t : t) >> 3) * unit);
                if (!row) continue;
                for (u32 k = x < 0 ? (u32)-x : 0u; k < 8u && x + (s32)k < 256; k++) {
                    u32 px = k ^ flip, idx = c256 ? row[px] : (row[px >> 1] >> ((px & 1u) * 4u)) & 15u;
                    if (!idx) continue;
                    s32 X = x + (s32)k;
                    if ((E->obj[X] & OPAQUE) && E->objprio[X] <= prio) continue;
                    E->obj[X] = c15_to_c18(c256 && ep ? rd16le(ep + idx * 2u) : pal[idx]) | OPAQUE;
                    E->objprio[X] = (u8)prio;
                    E->objanc[X] = anc;
                    E->objflag[X] = flag;
                }
            }
            continue;
        }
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
                if (live) {
                    const u8 *vp = sasr_vram_ptr(E->obj_vram + addr);
                    u32 off = vp ? (u32)(vp - g_vram) : ~0u, b = off >> 17;
                    if (b < 4 && ((live >> b) & 1u) && (off & 0x1FFFFu) == ((s_gpu_woff[b] + ((u32)y * 256u + (u32)x) * 2u) & 0x1FFFFu)) {
                        if ((E->obj[x] & OPAQUE) && E->objprio[x] <= prio) continue;
                        E->obj[x] = OPAQUE | V3D;
                        E->objprio[x] = (u8)prio;
                        E->objanc[x] = E->obj_anchor[i];
                        E->objflag[x] = 0;
                        vbank = (int)b;
                        continue;
                    }
                }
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
            if (E->obj_anchor[i] == ANCHOR_SCREEN) {
                if ((E->sobj[x] & OPAQUE) && E->sobjprio[x] <= prio) continue;
                E->sobj[x] = c15_to_c18(col) | OPAQUE;
                E->sobjprio[x] = (u8)prio;
                E->sobjflag[x] = (u8)(mode == 1 ? OF_SEMI : 0);
                continue;
            }
            if ((E->obj[x] & OPAQUE) && E->objprio[x] <= prio) continue;
            E->obj[x] = c15_to_c18(col) | OPAQUE | (mode == 3 ? (alpha << 18) : 0);
            E->objprio[x] = (u8)prio;
            E->objanc[x] = E->obj_anchor[i];
            E->objflag[x] = (u8)(mode == 1 ? (rs ? OF_SEMI | OF_SWEEP : OF_SEMI) : mode == 3 ? OF_BITMAP : 0);
        }
    }
    return vbank;
}

/* OBJ groups for widescreen anchoring: OBJs whose boxes touch (within a few pixels) form one HUD
 * element; the element is anchored by where its centre lies (left/right third of the screen),
 * unless it is wide (dialogs, banners), which stays centred. Once per frame, from line 0's OAM.
 * Rotation/scaling OBJs only group with each other, never with plain OBJs: the boost speed
 * streaks are double-size affine OBJs sweeping across the screen, and one touching POS/LAP or the
 * item slot made that element wider than 128 px or moved its centre, so it jumped to another
 * anchor for a frame (the race HUD "flickering side to side" while boosting). */
static void group_objs(Engine *E)
{
    enum { GAP = 3 };
    s16 bx0[128], by0[128], bx1[128], by1[128];
    u8 vis[128], parent[128], aff[128];
    for (int i = 0; i < 128; i++) {
        const u8 *o = E->oam + i * 8;
        u32 a0 = rd16le(o), a1 = rd16le(o + 2), a2 = rd16le(o + 4);
        int rs = (a0 & 0x100u) != 0;
        u32 shape = (a0 >> 14) & 3u, sz = (a1 >> 14) & 3u;
        parent[i] = (u8)i;
        aff[i] = (u8)rs;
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
            if (!vis[j] || aff[j] != aff[i] || bx0[j] > bx1[i] + GAP || bx0[i] > bx1[j] + GAP || by0[j] > by1[i] + GAP || by0[i] > by1[j] + GAP) continue;
            int a = i, b = j;
            while (parent[a] != a) a = parent[a];
            while (parent[b] != b) b = parent[b];
            if (a != b) parent[a > b ? a : b] = (u8)(a < b ? a : b);
        }
    }
    s16 gx0[128], gx1[128], gy0[128], gy1[128];
    u8 gsemi[128];
    for (int i = 0; i < 128; i++) { gx0[i] = gy0[i] = 256; gx1[i] = gy1[i] = -256; gsemi[i] = 1; }
    for (int i = 0; i < 128; i++) {
        if (!vis[i]) continue;
        int r = i;
        while (parent[r] != r) r = parent[r];
        parent[i] = (u8)r;
        if (bx0[i] < gx0[r]) gx0[r] = bx0[i];
        if (bx1[i] > gx1[r]) gx1[r] = bx1[i];
        if (by0[i] < gy0[r]) gy0[r] = by0[i];
        if (by1[i] > gy1[r]) gy1[r] = by1[i];
        if (((rd16le(E->oam + i * 8) >> 10) & 3u) != 1u) gsemi[r] = 0;
    }
    /* Screen effects: a group of semi-transparent OBJs covering most of the screen (the rainbow blind:
     * 8 double-size affine 64x64 OBJs, x -19..365, y 41..297). They are no HUD element: the
     * platform stretches them over the whole output (ANCHOR_SCREEN, the scr layer). */
    E->has_screen = 0;
    for (int i = 0; i < 128; i++) {
        if (!vis[i]) continue;
        int r = parent[i], w = gx1[r] - gx0[r], cx = (gx0[r] + gx1[r]) / 2;
        int cw = (gx1[r] > 256 ? 256 : gx1[r]) - (gx0[r] < 0 ? 0 : gx0[r]);
        int ch = (gy1[r] > 192 ? 192 : gy1[r]) - (gy0[r] < 0 ? 0 : gy0[r]);
        if (gsemi[r] && cw >= 224 && ch >= 128) {
            E->obj_anchor[i] = ANCHOR_SCREEN;
            E->has_screen = 1;
        } else
        E->obj_anchor[i] = (u8)(w > 128 ? SASR_ANCHOR_CENTER : cx < 256 / 3 ? SASR_ANCHOR_LEFT
                                : cx > 512 / 3 ? SASR_ANCHOR_RIGHT : SASR_ANCHOR_CENTER);
        if (g_sasr_video_oam_log) {
            const u8 *o = E->oam + i * 8;
            SLOG_I("oam e%d #%3d attr %04X %04X %04X  box %4d,%4d-%4d,%4d  group %3d (x %d..%d) anchor %d", E->e, i,
                   rd16le(o), rd16le(o + 2), rd16le(o + 4), bx0[i], by0[i], bx1[i], by1[i], r, gx0[r], gx1[r], E->obj_anchor[i]);
        }
    }
    if (g_sasr_video_anchor_watch && E->e == 0) {
        static u8 prev_anc[128], prev_ok[128];
        static u16 prev_key[128];
        for (int i = 0; i < 128; i++) {
            u32 a0 = rd16le(E->oam + i * 8), a2 = rd16le(E->oam + i * 8 + 4);
            u16 key = (u16)((a2 & 0x3FFu) | ((a2 >> 12) << 10));
            int ok = vis[i] && !aff[i] && ((a0 >> 10) & 3u) == 0u;
            if (ok && prev_ok[i] && prev_key[i] == key && prev_anc[i] != E->obj_anchor[i]) {
                int r = parent[i];
                SLOG_I("anchorwatch f%ld #%3d tile %03X pal %u box %d,%d-%d,%d anchor %u -> %u group %d (x %d..%d)",
                       g_sasr_video_anchor_frame, i, (unsigned)(a2 & 0x3FFu), (unsigned)(a2 >> 12), bx0[i], by0[i],
                       bx1[i], by1[i], prev_anc[i], E->obj_anchor[i], r, gx0[r], gx1[r]);
            }
            prev_ok[i] = (u8)ok; prev_key[i] = key; prev_anc[i] = E->obj_anchor[i];
        }
    }
    if (g_sasr_video_oam_log) g_sasr_video_oam_log = 0;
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

/* Screen-effect layer row (split lines only): the effect OBJs over the GPU layer, alpha = their
 * blend weight (semi-transparent OBJs blend with the 3D when BG0 is a 2nd target, as on the DS).
 * OBJs behind BG0 by priority stay hidden. Windows are not applied (the race uses none). */
static void screen_line(Engine *E, int y, u32 dispcnt, int bg0prio, u32 t2, u32 eva)
{
    u32 *s = E->scr + y * 256;
    int obj_on = (dispcnt & 0x1000u) != 0, bg0_on = (dispcnt & 0x100u) != 0, any = 0;
    u32 a_semi = (t2 & 1u) ? eva : 16u;
    for (int x = 0; x < 256; x++) {
        u32 c = E->sobj[x];
        if (!obj_on || !(c & OPAQUE) || (bg0_on && E->sobjprio[x] > bg0prio)) { s[x] = 0; continue; }
        u32 a = (E->sobjflag[x] & OF_SEMI) ? a_semi : 16u;
        s[x] = c18_to_rgb8(c) | ((a * 255u / 16u) << 24);
        any = 1;
    }
    if (any) E->used |= 32u;
}

/* vl: the line's GPU layer (BG number, 4 = OBJ) in split mode, -1 for a complete composite. GPU
 * layer pixels carry V3D. */
static void compose_line(Engine *E, int y, int vl)
{
    int split = vl >= 0;
    u32 dispcnt = IO32(E->io);
    u32 io = E->io;
    int bgprio[4];
    u32 enabled = (dispcnt >> 8) & 0x1Fu & ~g_sasr_video_layout[E->e].hide;
    u32 cut = g_sasr_video_layout[E->e].cut & 0x1Fu;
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
    if (split) { E->split_lines++; E->bright_reg = IO16(io + 0x6C); E->used |= 16u; }
    if (split && E->has_screen) screen_line(E, y, dispcnt, bgprio[0], t2, eva);
    int was_run = E->run_ok[y];
    E->run_ok[y] = 0;
    /* Window masks for the whole line (precedence: WIN0 > WIN1 > OBJ window > outside). */
    u8 winmask[256];
    if (wins) {
        u32 winin = IO16(io + 0x48), winout = IO16(io + 0x4A);
        for (int x = 0; x < 256; x++) winmask[x] = (u8)(((wins & 4) && E->objwin[x]) ? (winout >> 8) & 0x3Fu : winout & 0x3Fu);
        for (int w = 1; w >= 0; w--) {
            if (!((wins >> w) & 1u)) continue;
            u32 h = IO16(io + 0x40 + 2 * w), v = IO16(io + 0x44 + 2 * w);
            u8 m = (u8)((winin >> (8 * w)) & 0x3Fu);
            if (!in_window(0x00FFu, v, 0, y)) continue;      /* line outside the window's rows */
            for (int x = 0; x < 256; x++) if (in_window(h, 0x00FFu, x, 0)) winmask[x] = m;
        }
    }
    /* Enabled BGs in drawing order (priority, then BG number); OBJs go in front of BGs of equal
     * priority. Per pixel only these few candidates are visited. */
    int order[4], nord = 0;
    for (int p = 0; p < 4; p++)
        for (int n = 0; n < 4; n++) if (bgprio[n] == p && (enabled & (1u << n))) order[nord++] = n;
    int obj_on = (enabled & 0x10u) != 0;
    /* Split line whose only BG is the GPU layer on BG0 (the race: 3D + HUD OBJs), no windows: every
     * pixel without an OBJ is "GPU layer over the backdrop", the same for the whole line. Those runs
     * are filled with the general path's results; only OBJ pixels take the per-pixel path below. */
    if (!split && !wins && !g_sasr_video_ref) {
        /* Complete composite without windows (the race minimap, most 2D screens): the same rules
         * as the general loop below, with the candidate search in scalars and stopping as soon as
         * the layers that can matter are found (the second one only takes part in blends, and
         * only when it is a 2nd target). BLDY 0 brighten/darken leaves colours unchanged. */
        const u32 *bgp[4];
        int oprio[4];
        for (int i = 0; i < nord; i++) { bgp[i] = E->bg[order[i]]; oprio[i] = bgprio[order[i]]; }
        int want = t2 ? 2 : 1;
        u32 eff = (effect >= 2 && !bldy) ? 0u : effect;
        for (int x = 0; x < 256; x++) {
            int op = (obj_on && (E->obj[x] & OPAQUE)) ? E->objprio[x] : 4;
            int top = 5, second = 5, found = 0, i = 0;
            u32 ctop = backdrop, csec = backdrop;
            while (found < want) {
                int cand;
                u32 cc;
                if (op < 4 && (i >= nord || op <= oprio[i])) { cand = 4; cc = E->obj[x]; op = 4; }
                else if (i < nord) {
                    cc = bgp[i][x];
                    cand = order[i++];
                    if (!(cc & OPAQUE)) continue;
                } else break;
                if (found++ == 0) { top = cand; ctop = cc; }
                else { second = cand; csec = cc; }
            }
            int sec_t2 = (t2 >> second) & 1u;
            E->line_bd[x] = top == 5 || ((cut >> top) & 1u);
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
            } else if (eff && ((t1 >> top) & 1u)) {
                if (eff == 1) { if (sec_t2) out = blend_alpha(ctop, csec, eva, evb); }
                else if (eff == 2) out = brighten(out, bldy);
                else out = darken(out, bldy);
            }
            E->line_c18[x] = out;
        }
        return;
    }
    int gpu_only = split && vl == 0 && !wins && (enabled & 0xFu) == 1u && !g_sasr_video_ref;
    u32 run_back = 0, run_fx = 0, run_bd = 0;
    if (gpu_only) {
        int fx = (t1 & 1u) != 0;
        run_back = c18_to_rgb8(backdrop) | ((t2 >> 5) & 1u ? 0xFF000000u : 0u);
        if (fx && effect == 2 && bldy) run_fx = 0x00FFFFFFu | (bldy * 255u / 16u) << 24;
        else if (fx && effect == 3 && bldy) run_fx = (bldy * 255u / 16u) << 24;
        run_bd = cut & 1u;
    }
    if (gpu_only) {
        int any_obj = 0;
        if (obj_on && E->line_objs) for (int x = 0; x < 256 && !any_obj; x++) any_obj = (E->obj[x] & OPAQUE) != 0;
        if (!any_obj) {
            /* The whole row is the plain fill (the race outside the HUD rows). */
            if (!(was_run && E->run_back[y] == run_back && E->run_fx[y] == run_fx)) {
                memset(fc, 0, 256 * 4); memset(fl, 0, 256 * 4); memset(fr, 0, 256 * 4);
                fill32(back, run_back, 256);
                fill32(fxl, run_fx, 256);
            }
            E->run_ok[y] = 1;
            E->run_back[y] = run_back;
            E->run_fx[y] = run_fx;
            fill32(E->line_c18, backdrop, 256);
            memset(E->line_bd, (int)run_bd, 256);
            if (run_fx) E->used |= 8u;
            return;
        }
    }
    for (int x = 0; x < 256; x++) {
        if (gpu_only && !(obj_on && (E->obj[x] & OPAQUE))) {
            int x1 = x + 1;
            while (x1 < 256 && !(obj_on && (E->obj[x1] & OPAQUE))) x1++;
            int n = x1 - x;
            memset(fc + x, 0, (size_t)n * 4); memset(fl + x, 0, (size_t)n * 4); memset(fr + x, 0, (size_t)n * 4);
            fill32(back + x, run_back, n);
            fill32(fxl + x, run_fx, n);
            fill32(E->line_c18 + x, backdrop, n);
            memset(E->line_bd + x, (int)run_bd, (size_t)n);
            if (run_fx) E->used |= 8u;
            x = x1 - 1;
            continue;
        }
        u32 mask = wins ? winmask[x] : 0x3Fu;
        /* The top three layers, front to back (5 = backdrop). */
        int id[3] = { 5, 5, 5 };
        u32 col[3] = { backdrop, backdrop, backdrop };
        int found = 0;
        int op = (obj_on && (mask & 0x10u) && (E->obj[x] & OPAQUE)) ? E->objprio[x] : 4;
        for (int i = 0; found < 3 && (i < nord || op < 4);) {
            if (op < 4 && (i >= nord || op <= bgprio[order[i]])) {
                id[found] = 4; col[found] = E->obj[x]; found++;
                op = 4;
                continue;
            }
            int n = order[i++];
            if ((mask & (1u << n)) && (E->bg[n][x] & OPAQUE)) { id[found] = n; col[found] = E->bg[n][x]; found++; }
        }
        int top = id[0], second = id[1];
        u32 ctop = col[0], csec = col[1];
        int sec_t2 = (t2 >> second) & 1u;
        int fx = (mask & 0x20u) && ((t1 >> top) & 1u);
        E->line_bd[x] = top == 5 || ((cut >> top) & 1u);
        if (split) {
            fc[x] = fl[x] = fr[x] = 0;
            if (ctop & V3D) {
                /* GPU layer on top: the GPU draws it; fades of that layer go to the fx layer as a mix. */
                back[x] = c18_to_rgb8(csec) | (sec_t2 ? 0xFF000000u : 0u);
                if (fx && effect == 2 && bldy) fxl[x] = 0x00FFFFFFu | (bldy * 255u / 16u) << 24;
                else if (fx && effect == 3 && bldy) fxl[x] = (bldy * 255u / 16u) << 24;
                else fxl[x] = 0;
                if (fxl[x]) E->used |= 8u;
                E->line_c18[x] = csec & C18_MASK;
                continue;
            }
            fxl[x] = 0;
            if (csec & V3D) {
                /* 2D over the GPU layer: blends become a partial-alpha front layer. */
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
                /* Boost streaks reaching a cutout's rows moved the whole layer with POS / LAP
                 * (or the item slot) in and out every few frames while boosting (Galaxy A25). */
                if (!(top == 4 && (E->objflag[x] & OF_SWEEP))) {
                    if (y < E->anc_y0[an]) E->anc_y0[an] = (s16)y;
                    if (y >= E->anc_y1[an]) E->anc_y1[an] = (s16)(y + 1);
                }
                back[x] = c18_to_rgb8(col[2]) | ((t2 >> id[2]) & 1u ? 0xFF000000u : 0u);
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
    if (mode == 1 && (bmode == 0 || bmode == 3 || f == 0)) {
        /* Normal display, no master brightness change (the common case). */
        if (clear_bd)
            for (int x = 0; x < 256; x++) dst[x] = c18_to_rgba(E->line_c18[x]) & (E->line_bd[x] ? 0x00FFFFFFu : 0xFFFFFFFFu);
        else
            for (int x = 0; x < 256; x++) dst[x] = c18_to_rgba(E->line_c18[x]);
        return;
    }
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
        E->vsrc = SASR_VSRC_3D;
    }
    s_capture_active = 0;
    s_capture_gpu = s_gpu_cap_event = -1;
    s_gpu_banks = 0;
}

/* A direct-colour bitmap BG that shows a GPU-owned bank 1:1 (identity affine, 256 wide, the bank's
 * capture at its base): returns the bank, else -1. */
static int gpu_bitmap_bank(Engine *E, int n, int y)
{
    u32 cnt = IO16(E->io + 8 + 2 * n);
    if ((cnt & 0x84u) != 0x84u || (cnt >> 14) != 1u) return -1;
    u32 r = E->io + 0x20 + (u32)(n - 2) * 0x10u;
    if (IO16(r) != 0x100u || IO16(r + 2) != 0 || IO16(r + 4) != 0 || IO16(r + 6) != 0x100u) return -1;
    if (E->ref[n - 2][0] != 0 || E->ref[n - 2][1] != y * 256) return -1;
    const u8 *p = sasr_vram_ptr(E->bg_vram + ((cnt >> 8) & 31u) * 0x4000u);
    if (!p) return -1;
    u32 off = (u32)(p - g_vram);
    int b = (int)(off >> 17);
    return (b <= 3 && gpu_bank_ok(b, off & 0x1FFFFu)) ? b : -1;
}

static void set_gpu_layer(Engine *E, int vsrc, int valpha)
{
    if (E->split_lines > 0 && E->vsrc != vsrc)
        sasr_log_once(0x6B10u + (u32)E->e, "video: GPU layer source changes mid-frame (engine %d: %d -> %d at line %u)", E->e, E->vsrc,
                      vsrc, sasr_vcount());
    E->vsrc = vsrc;
    E->valpha = valpha;
}

void sasr_video_line(int y)
{
    if (g_sasr_frame_skip && !(IO32(0x64) >> 31)) return;       /* 30 fps: nobody sees this frame */
    if (y == 0) {
        s_capture_cnt = IO32(0x64);
        s_capture_active = (s_capture_cnt >> 31) & 1u;
        s_capture_gpu = -1;
        s_gpu_cap_event = -1;
        /* A full-size capture of 3D alone is taken on the GPU: the bank's content becomes this frame's
         * hi-res 3D target. Anything else is captured in VRAM at DS resolution. */
        if (s_capture_active && g_sasr_video_gpu3d && (s_capture_cnt & (1u << 24)) && ((s_capture_cnt >> 29) & 3u) == 0u &&
            ((s_capture_cnt >> 20) & 3u) == 3u) {
            s_capture_gpu = (int)((s_capture_cnt >> 16) & 3u);
            gpu_bank_claim(s_capture_gpu, ((s_capture_cnt >> 18) & 3u) * 0x8000u);
        } else if (s_capture_active && ((s_capture_cnt >> 29) & 3u) != 0u && gpu_bank_ok((int)((IO32(0) >> 18) & 3u), ((s_capture_cnt >> 26) & 3u) * 0x8000u)) {
            sasr_log_once(0x6B12u, "video: capture reads a GPU-owned bank (content not in VRAM)");
        }
    }
    u32 dispA = IO32(0);
    u32 modeA = (dispA & 0x80u) ? 0u : (dispA >> 16) & 3u;
    int cap_cpu = s_capture_active && s_capture_gpu < 0;
    int cap_src = (int)((s_capture_cnt >> 29) & 3u);
    int cap_uses_a = cap_cpu && cap_src != 1;                       /* capture source A is read */
    int cap_3d = cap_uses_a && (s_capture_cnt & (1u << 24));         /* ... and it is the 3D layer */
    int a_live = g_sasr_video_gpu3d && (dispA & 8u) && modeA == 1u;  /* engine A 3D drawn by the GPU */
    /* The software 3D image is only needed where it is shown or captured at DS resolution. */
    int need3d = g_sasr_line3d && (cap_3d || ((dispA & 8u) && !a_live && (modeA == 1u || cap_uses_a)));
    const u32 *line3d = need3d ? g_sasr_line3d(y) : NULL;
    for (int e = 0; e < 2; e++) {
        Engine *E = &s_eng[e];
        u32 dispcnt = IO32(E->io);
        int bgmode = dispcnt & 7u;
        u32 dmode = (dispcnt & 0x80u) ? 0u : (dispcnt >> 16) & 3u;
        if (e == 1 && dmode > 1u) dmode = 1u;
        if (y == 0) {
            E->prev_split = E->split_lines > 0;
            E->split_lines = 0;
            E->used = 0;
            for (int a = 0; a < SASR_ANCHORS; a++) { E->anc_y0[a] = SASR_SCREEN_H; E->anc_y1[a] = 0; }
            E->vsrc = SASR_VSRC_3D;
            E->valpha = SASR_VALPHA_3D;
            if (g_sasr_video_layout[e].anchor_objs) group_objs(E);
            else { memset(E->obj_anchor, SASR_ANCHOR_CENTER, sizeof E->obj_anchor); E->has_screen = 0; }
        }
        E->bright_line = IO16(E->io + 0x6C);
        latch_affine(E, y);
        {
            const SasrEngineLayout *L = &g_sasr_video_layout[e];
            if (L->rows > 0 && y >= L->rows && (dispcnt & L->rows_when) == L->rows_when && dmode == 1u) {
                step_affine(E);
                continue;
            }
        }
        /* Engine A in VRAM display mode showing a GPU-owned bank: the whole screen is the GPU layer. */
        if (g_sasr_video_gpu3d && e == 0 && dmode == 2u && !cap_uses_a && gpu_bank_ok((int)((dispcnt >> 18) & 3u), 0)) {
            set_gpu_layer(E, (int)((dispcnt >> 18) & 3u), SASR_VALPHA_OPAQUE);
            for (int a = 0; a < SASR_ANCHORS; a++) memset(E->front[a] + y * 256, 0, 256 * 4);
            memset(E->fx + y * 256, 0, 256 * 4);
            E->run_ok[y] = 0;
            E->split_lines++;
            E->bright_reg = IO16(E->io + 0x6C);
            step_affine(E);
            continue;
        }
        int vl = -1;
        for (int n = 0; n < 4; n++) {
            int type = k_bg_types[bgmode][n], was_live = n == 0 && E->bg0_live;
            if (n == 0) E->bg0_live = 0;
            /* Disabled, or left out by the layout (hidden layers never reach composition). */
            if (!(dispcnt & (0x100u << n)) || type == BG_NONE || ((g_sasr_video_layout[e].hide >> n) & 1u)) { memset(E->bg[n], 0, sizeof E->bg[n]); continue; }
            if (n == 0 && e == 0 && (dispcnt & 8u)) {
                if (a_live) {
                    vl = 0;
                    set_gpu_layer(E, SASR_VSRC_3D, SASR_VALPHA_3D);
                    if (!was_live) for (int x = 0; x < 256; x++) E->bg[0][x] = OPAQUE | V3D;
                    E->bg0_live = 1;
                    continue;
                }
                for (int x = 0; x < 256; x++) {
                    u32 p = line3d ? line3d[x] : 0;
                    E->bg[0][x] = ((p >> 18) & 31u) ? (p | OPAQUE) : 0;
                }
                continue;
            }
            if (type == BG_EXT && vl < 0 && g_sasr_video_gpu3d && !(e == 0 && cap_uses_a)) {
                int b = gpu_bitmap_bank(E, n, y);
                if (b >= 0) {
                    vl = n;
                    set_gpu_layer(E, b, SASR_VALPHA_BINARY);
                    for (int x = 0; x < 256; x++) E->bg[n][x] = OPAQUE | V3D;
                    continue;
                }
            }
            if (type == BG_TEXT) render_text(E, n, y, E->bg[n]);
            else if (n >= 2) render_affine(E, n, type, E->bg[n]);
        }
        int ob = render_objs(E, y, g_sasr_video_gpu3d && !(e == 0 && cap_uses_a));
        if (ob >= 0) {
            if (vl >= 0 && E->vsrc != ob) sasr_log_once(0x6B14u, "video: two GPU layer sources on one line (engine %d)", e);
            else { vl = vl >= 0 ? vl : 4; set_gpu_layer(E, ob, SASR_VALPHA_BINARY); }
        }
        compose_line(E, y, vl);
        if (vl < 0 && g_sasr_video_gpu3d && (E->split_lines > 0 || E->prev_split)) {
            /* A complete line inside a split frame: it goes to the front layer, opaque. */
            u32 *fc = E->front[SASR_ANCHOR_CENTER] + y * 256, *fl = E->front[SASR_ANCHOR_LEFT] + y * 256;
            u32 *fr = E->front[SASR_ANCHOR_RIGHT] + y * 256;
            for (int x = 0; x < 256; x++) { fc[x] = c18_to_rgb8(E->line_c18[x]) | 0xFF000000u; fl[x] = fr[x] = 0; }
            memset(E->fx + y * 256, 0, 256 * 4);
            E->run_ok[y] = 0;
            E->used |= 1u;
        }
        step_affine(E);
        /* The full composite of a split line is only needed when the platform reads it. */
        if (vl < 0 || !g_sasr_video_layout[e].no_split_composite || g_sasr_video_keep_frames) finish_line(E, y);
    }
    if (cap_cpu) capture_line(y, line3d);
}

void sasr_video_frame_done(void)
{
    if (s_capture_active) {
        IO32(0x64) &= ~(1u << 31);
        s_capture_active = 0;
    }
    s_gpu_cap_event = s_capture_gpu;
    s_capture_gpu = -1;
}

const u32 *sasr_video_frame(int engine) { return s_eng[engine & 1].frame; }

int sasr_video_split(int engine, SasrSplitFrame *out)
{
    Engine *E = &s_eng[engine & 1];
    for (int a = 0; a < SASR_ANCHORS; a++) out->front[a] = E->front[a];
    out->fx = E->fx;
    out->scr = E->scr;
    out->back = E->back;
    out->used = E->used;
    for (int a = 0; a < SASR_ANCHORS; a++) { out->anc_y0[a] = E->anc_y0[a]; out->anc_y1[a] = E->anc_y1[a]; }
    out->bright = E->bright_reg;
    out->vsrc = E->vsrc;
    out->valpha = E->valpha;
    return out->split = E->split_lines > 0;
}

int sasr_video_gpu_capture(void) { return s_gpu_cap_event; }
u32 sasr_video_bright(int engine) { return s_eng[engine & 1].bright_line; }
int sasr_video_top_engine(void) { return (IO16(0x304) & 0x8000u) ? 0 : 1; }
