/* Software reference rasterizer for the 3D polygon list (sasr/gx.h), at the DS's 256x192.
 *
 * Purpose: ground truth for the GPU renderer, headless frame dumps, and the 3D source for display
 * captures the GPU cannot take (blended / partial captures). It is a scanline rasterizer like the hardware:
 * convex polygons, perspective-correct attributes, z or w buffering, the hardware's colour
 * combiners and translucency rules, fog (sasr/fog.h). Not yet: edge marking, anti-aliasing, shadow
 * polygons, rear-plane bitmap. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/gx.h"
#include "sasr/video.h"
#include "sasr/fog.h"

#define W 256
#define H 192

static u32 s_color[W * H];      /* C18 | alpha << 18 */
static float s_depth[W * H];
static u8 s_polyid[W * H];      /* bit 6: pixel is translucent; bits 0-5 polygon id */
static u8 s_fogf[W * H];        /* pixel fog flag */
static u16 s_order[SASR_GX_MAX_POLYS];
u32 g_sasr_r3d_pixels, g_sasr_r3d_depthfail;
int g_sasr_r3d_probe = 128 + 96 * W, g_sasr_r3d_probe_poly = -1;   /* debug: last polygon to write the probe pixel */
u32 g_sasr_r3d_probe_info[8];
static int s_cur_poly;
/* Rendering registers latched when the list was swapped in (the draw itself is lazy). */
static u16 s_reg_disp3d, s_reg_aref, s_reg_cdepth, s_reg_toon[32], s_reg_fogoff;
static u32 s_reg_clear, s_reg_fogcol;
static u8 s_reg_fogtab[32];   /* debug: pixels written / depth-rejected in the last frame */

/* ------------------------------------------------------------------ rasterization */
typedef struct { float x, y, iw, z, s, t, r, g, b; } RVtx;   /* attributes pre-divided by w */

static inline u32 c5to6(u32 c) { return c ? c * 2u + 1u : 0u; }
static inline u32 c15_to_c18_3d(u32 c) { return c5to6(c & 31u) | (c5to6((c >> 5) & 31u) << 6) | (c5to6((c >> 10) & 31u) << 12); }

static void draw_poly(const SasrGxFrame *F, const SasrGxPoly *P, u32 disp3d, int wbuf)
{
    u32 attr = P->attr;
    u32 mode = (attr >> 4) & 3u, polyalpha = (attr >> 16) & 31u, polyid = (attr >> 24) & 63u;
    if (mode == 3) { sasr_log_once(0x3D53u, "raster3d: shadow polygons not implemented"); return; }
    int wire = polyalpha == 0;
    if (wire) polyalpha = 31;
    int textured = (disp3d & 1u) && ((P->tex >> 26) & 7u) != 0;
    int alpha_test = (disp3d & 4u) != 0, blending = (disp3d & 8u) != 0;
    u32 alpha_ref = s_reg_aref & 31u;
    int depth_equal = (attr >> 14) & 1u, trans_depth_write = (attr >> 11) & 1u;
    int highlight = (disp3d >> 1) & 1u;
    u8 fogbit = (u8)((attr >> 15) & 1u);

    RVtx v[SASR_GX_MAX_CLIPPED_VERTS];
    int n = P->count;
    float vw = (float)(P->vp[2] - P->vp[0] + 1), vh = (float)(P->vp[3] - P->vp[1] + 1);
    for (int i = 0; i < n; i++) {
        const SasrGxVertex *g = &F->vtx[P->first + (u32)i];
        float w = g->w > 0 ? (float)g->w : 1.0f;
        float iw = 1.0f / w;
        v[i].x = (float)P->vp[0] + ((float)g->x * iw + 1.0f) * vw * 0.5f;
        v[i].y = 192.0f - (float)P->vp[1] - ((float)g->y * iw + 1.0f) * vh * 0.5f;
        v[i].iw = iw;
        v[i].z = wbuf ? (float)g->w : ((float)g->z * iw * 16384.0f + 16383.0f) * 512.0f;
        v[i].s = (float)g->s * iw; v[i].t = (float)g->t * iw;
        v[i].r = (float)c5to6(g->r) * iw; v[i].g = (float)c5to6(g->g) * iw; v[i].b = (float)c5to6(g->b) * iw;
    }
    float ymin = 1e9f, ymax = -1e9f;
    for (int i = 0; i < n; i++) { if (v[i].y < ymin) ymin = v[i].y; if (v[i].y > ymax) ymax = v[i].y; }
    int y0 = (int)ceilf(ymin - 0.5f), y1 = (int)ceilf(ymax - 0.5f);
    if (y0 < 0) y0 = 0;
    if (y1 > H) y1 = H;
    for (int py = y0; py < y1; py++) {
        float yc = (float)py + 0.5f;
        RVtx L = { 1e9f, 0, 0, 0, 0, 0, 0, 0, 0 }, R = { -1e9f, 0, 0, 0, 0, 0, 0, 0, 0 };
        int hits = 0;
        for (int i = 0; i < n; i++) {
            const RVtx *a = &v[i], *b = &v[(i + 1) % n];
            if ((yc < a->y) == (yc < b->y)) continue;
            float f = (yc - a->y) / (b->y - a->y);
            RVtx e;
#define LE(k) e.k = a->k + (b->k - a->k) * f
            LE(x); LE(iw); LE(z); LE(s); LE(t); LE(r); LE(g); LE(b);
#undef LE
            if (e.x < L.x) L = e;
            if (e.x > R.x) R = e;
            hits++;
        }
        if (hits < 2) continue;
        int x0 = (int)ceilf(L.x - 0.5f), x1 = (int)ceilf(R.x - 0.5f);
        if (x1 <= x0 && wire) x1 = x0 + 1;
        float span = R.x - L.x;
        if (span < 1e-6f) span = 1e-6f;
        int xs = x0 < 0 ? 0 : x0, xe = x1 > W ? W : x1;
        for (int px = xs; px < xe; px++) {
            if (wire && px != x0 && px != x1 - 1 && py != y0 && py != y1 - 1) continue;
            float f = ((float)px + 0.5f - L.x) / span;
            if (f < 0) f = 0;
            if (f > 1) f = 1;
            float iw = L.iw + (R.iw - L.iw) * f;
            float z = L.z + (R.z - L.z) * f;
            float w = 1.0f / iw;
            float depth = wbuf ? w : z;
            int idx = py * W + px;
            float dd = s_depth[idx];
            if (depth_equal ? fabsf(depth - dd) > 512.0f : !(depth < dd)) { g_sasr_r3d_depthfail++; continue; }
            u32 vr = (u32)((L.r + (R.r - L.r) * f) * w + 0.5f), vg = (u32)((L.g + (R.g - L.g) * f) * w + 0.5f),
                vb = (u32)((L.b + (R.b - L.b) * f) * w + 0.5f);
            if (vr > 63) vr = 63;
            if (vg > 63) vg = 63;
            if (vb > 63) vb = 63;
            u32 cr = vr, cg = vg, cb = vb, ca = polyalpha;
            if (mode == 2) {   /* toon / highlight: the table is indexed by the red channel */
                u32 tc = s_reg_toon[(vr >> 1) & 31u];
                u32 tr = c5to6(tc & 31u), tg = c5to6((tc >> 5) & 31u), tb = c5to6((tc >> 10) & 31u);
                if (!highlight) { vr = cr = tr; vg = cg = tg; vb = cb = tb; }
                else { cr = tr; cg = tg; cb = tb; }   /* added after the texture combine */
            }
            if (textured) {
                float s = (L.s + (R.s - L.s) * f) * w, t = (L.t + (R.t - L.t) * f) * w;
                u32 ta;
                u32 tc = sasr_tex_texel(P->tex, P->pltt, (int)floorf(s / 16.0f), (int)floorf(t / 16.0f), &ta);
                u32 tr = c5to6(tc & 31u), tg = c5to6((tc >> 5) & 31u), tb = c5to6((tc >> 10) & 31u);
                if (mode == 1) {   /* decal */
                    if (ta == 0) { cr = vr; cg = vg; cb = vb; }
                    else if (ta == 31) { cr = tr; cg = tg; cb = tb; }
                    else {
                        cr = (tr * ta + vr * (31u - ta)) >> 5; cg = (tg * ta + vg * (31u - ta)) >> 5;
                        cb = (tb * ta + vb * (31u - ta)) >> 5;
                    }
                    ca = polyalpha;
                } else {           /* modulate (and toon / highlight base) */
                    u32 hr = cr, hg = cg, hb = cb;
                    cr = ((tr + 1u) * (vr + 1u) - 1u) >> 6;
                    cg = ((tg + 1u) * (vg + 1u) - 1u) >> 6;
                    cb = ((tb + 1u) * (vb + 1u) - 1u) >> 6;
                    if (mode == 2 && highlight) {
                        cr += hr; cg += hg; cb += hb;
                        if (cr > 63) cr = 63;
                        if (cg > 63) cg = 63;
                        if (cb > 63) cb = 63;
                    }
                    ca = ((ta + 1u) * (polyalpha + 1u) - 1u) >> 5;
                }
            } else if (mode == 2 && highlight) {
                cr = vr + cr > 63 ? 63 : vr + cr; cg = vg + cg > 63 ? 63 : vg + cg; cb = vb + cb > 63 ? 63 : vb + cb;
            }
            if (ca == 0) continue;
            if (alpha_test && ca <= alpha_ref) continue;
            u32 col = cr | (cg << 6) | (cb << 12);
            g_sasr_r3d_pixels++;
            if (idx == g_sasr_r3d_probe) {
                g_sasr_r3d_probe_poly = s_cur_poly;
                u32 *pi = g_sasr_r3d_probe_info;
                pi[0] = vr | (vg << 8) | (vb << 16); pi[1] = cr | (cg << 8) | (cb << 16); pi[2] = ca;
                pi[3] = (u32)(s32)((L.s + (R.s - L.s) * f) * w); pi[4] = (u32)(s32)((L.t + (R.t - L.t) * f) * w);
            }
            if (ca >= 31) {
                s_color[idx] = col | (31u << 18);
                s_depth[idx] = depth;
                s_polyid[idx] = (u8)polyid;
                s_fogf[idx] = fogbit;
            } else {
                u8 dst_id = s_polyid[idx];
                if ((dst_id & 0x40u) && (dst_id & 63u) == polyid) continue;
                u32 d = s_color[idx], da = (d >> 18) & 31u;
                if (blending && da) {
                    u32 o = 0;
                    for (int sh = 0; sh < 18; sh += 6)
                        o |= ((((col >> sh) & 63u) * (ca + 1u) + ((d >> sh) & 63u) * (31u - ca)) >> 5) << sh;
                    col = o;
                    if (da > ca) ca = da;
                }
                s_color[idx] = col | (ca << 18);
                if (trans_depth_write) s_depth[idx] = depth;
                s_polyid[idx] = (u8)(0x40u | polyid);
                s_fogf[idx] &= fogbit;
            }
        }
    }
}

/* Fog: a pass over the finished frame, by each pixel's depth and fog flag (sasr/fog.h). */
static void apply_fog(u32 disp3d)
{
    u8 lut[SASR_FOG_LUT];
    sasr_fog_lut(s_reg_fogtab, lut);
    u32 shift = (disp3d >> 8) & 15u, alpha_only = (disp3d >> 6) & 1u;
    u32 fc = c15_to_c18_3d(s_reg_fogcol), fa = (s_reg_fogcol >> 16) & 31u;
    for (int i = 0; i < W * H; i++) {
        if (!s_fogf[i]) continue;
        u32 dn = sasr_fog_density(lut, sasr_fog_pos(s_depth[i], s_reg_fogoff, shift));
        if (!dn) continue;
        u32 c = s_color[i], a = (c >> 18) & 31u, o = c & 0x3FFFFu;
        if (!alpha_only) {
            o = 0;
            for (int sh = 0; sh < 18; sh += 6)
                o |= ((((fc >> sh) & 63u) * dn + ((c >> sh) & 63u) * (128u - dn)) >> 7) << sh;
        }
        a = (fa * dn + a * (128u - dn)) >> 7;
        s_color[i] = o | (a << 18);
    }
}

static const SasrGxFrame *s_sort_frame;
static int cmp_translucent(const void *a, const void *b)
{
    const SasrGxPoly *pa = &s_sort_frame->poly[*(const u16 *)a], *pb = &s_sort_frame->poly[*(const u16 *)b];
    if (pa->ybot != pb->ybot) return pa->ybot < pb->ybot ? -1 : 1;
    if (pa->ytop != pb->ytop) return pa->ytop < pb->ytop ? -1 : 1;
    return *(const u16 *)a < *(const u16 *)b ? -1 : 1;
}

void sasr_raster3d_draw(const SasrGxFrame *F)
{
    u32 disp3d = s_reg_disp3d;
    int wbuf = (F->swap_param >> 1) & 1u;
    /* Rear plane. */
    u32 cc = s_reg_clear, cd = s_reg_cdepth & 0x7FFFu;
    if (disp3d & 0x4000u) sasr_log_once(0x3D54u, "raster3d: rear-plane bitmap not implemented");
    u32 clear = c15_to_c18_3d(cc) | (((cc >> 16) & 31u) << 18);
    float cdepth = wbuf ? (float)(cd * 0x200u) : (float)(cd * 0x200u + (cd == 0x7FFFu ? 0x1FFu : 0u));
    u8 cid = (u8)((cc >> 24) & 63u);
    u8 cfog = (u8)((cc >> 15) & 1u);
    for (int i = 0; i < W * H; i++) { s_color[i] = clear; s_depth[i] = cdepth; s_polyid[i] = cid; s_fogf[i] = cfog; }
    g_sasr_r3d_pixels = g_sasr_r3d_depthfail = 0;
    g_sasr_r3d_probe_poly = -1;

    int nt = 0;
    for (u32 i = 0; i < F->npoly; i++) {
        if (F->poly[i].flags & GXP_TRANSLUCENT) s_order[nt++] = (u16)i;
        else { s_cur_poly = (int)i; draw_poly(F, &F->poly[i], disp3d, wbuf); }
    }
    if (!(F->swap_param & 1u)) { s_sort_frame = F; qsort(s_order, (size_t)nt, sizeof s_order[0], cmp_translucent); }
    for (int i = 0; i < nt; i++) { s_cur_poly = s_order[i]; draw_poly(F, &F->poly[s_order[i]], disp3d, wbuf); }
    if (disp3d & 0x80u) apply_fog(disp3d);
}

/* Lazy: a swapped-in list is rasterized when the first line of it is requested. ds2d only asks
 * where the 3D must exist at DS resolution (software composition, VRAM capture), so with the GPU
 * renderer the software pass usually never runs. The list stays valid until the next swap. */
static const SasrGxFrame *s_pending;

const u32 *sasr_raster3d_line(int y)
{
    if (s_pending) { const SasrGxFrame *f = s_pending; s_pending = NULL; sasr_raster3d_draw(f); }
    return s_color + (y & 255) * W;
}

static void latch_regs(void)
{
    s_reg_disp3d = IO16(0x060);
    s_reg_aref = IO16(0x340);
    s_reg_clear = IO32(0x350);
    s_reg_cdepth = IO16(0x354);
    for (int i = 0; i < 32; i++) s_reg_toon[i] = IO16(0x380 + i * 2);
    s_reg_fogcol = IO32(0x358);
    s_reg_fogoff = IO16(0x35C);
    for (int i = 0; i < 32; i++) s_reg_fogtab[i] = g_io[0x360 + i];
}

static void on_swap(const SasrGxFrame *f) { latch_regs(); s_pending = f; }

void sasr_raster3d_init(void)
{
    memset(s_color, 0, sizeof s_color);
    s_pending = NULL;
    g_sasr_gx_on_swap = on_swap;
    g_sasr_line3d = sasr_raster3d_line;
}
