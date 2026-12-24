/* 3D geometry engine: command stream -> SasrGxFrame polygon list (see sasr/gx.h).
 * Semantics follow GBATEK "DS 3D" chapters. Matrix maths is in the hardware's 20.12 fixed point so
 * values the game reads back (clip matrix, tests, counts) match; lighting uses floats (colour only).
 *
 * Swap timing: on hardware, commands after SWAP_BUFFERS stall until VBlank. Here the stream is
 * never stalled, so SWAP_BUFFERS closes the frame being built into a pending slot at once and later
 * commands go into the next frame. At VBlank the pending frame becomes the render frame. */
#include <math.h>
#include <string.h>
#include <stddef.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include "sasr/runtime.h"
#include "sasr/gx.h"
#include "sasr/gx_interp.h"

/* Parameter word counts per command (0x10-0x72); 0 = no parameters. */
static const u8 k_params[128] = {
    [0x10] = 1, [0x11] = 0, [0x12] = 1, [0x13] = 1, [0x14] = 1, [0x15] = 0, [0x16] = 16, [0x17] = 12,
    [0x18] = 16, [0x19] = 12, [0x1A] = 9, [0x1B] = 3, [0x1C] = 3,
    [0x20] = 1, [0x21] = 1, [0x22] = 1, [0x23] = 2, [0x24] = 1, [0x25] = 1, [0x26] = 1, [0x27] = 1,
    [0x28] = 1, [0x29] = 1, [0x2A] = 1, [0x2B] = 1,
    [0x30] = 1, [0x31] = 1, [0x32] = 1, [0x33] = 1, [0x34] = 32,
    [0x40] = 1, [0x41] = 0, [0x50] = 1, [0x60] = 1, [0x70] = 3, [0x71] = 2, [0x72] = 1,
};
static const u8 k_valid[128] = {
    [0x10] = 1, [0x11] = 1, [0x12] = 1, [0x13] = 1, [0x14] = 1, [0x15] = 1, [0x16] = 1, [0x17] = 1,
    [0x18] = 1, [0x19] = 1, [0x1A] = 1, [0x1B] = 1, [0x1C] = 1,
    [0x20] = 1, [0x21] = 1, [0x22] = 1, [0x23] = 1, [0x24] = 1, [0x25] = 1, [0x26] = 1, [0x27] = 1,
    [0x28] = 1, [0x29] = 1, [0x2A] = 1, [0x2B] = 1,
    [0x30] = 1, [0x31] = 1, [0x32] = 1, [0x33] = 1, [0x34] = 1,
    [0x40] = 1, [0x41] = 1, [0x50] = 1, [0x60] = 1, [0x70] = 1, [0x71] = 1, [0x72] = 1,
};

typedef s32 Mtx[16];                /* row-major, 20.12; vectors are rows: v' = v * M */

/* ------------------------------------------------------------------ state */
static SasrGxFrame s_frames[3];
static SasrGxFrame *s_build = &s_frames[0], *s_pending = NULL, *s_render = &s_frames[2];
SasrGxSwapHook g_sasr_gx_on_swap;
static u32 s_frame_no;
static u64 s_cmd_count, s_swap_count;
/* Debug counters for the frame being built: polygons submitted / rejected per reason. */
u32 g_sasr_gx_peak[2];   /* largest list since reset: polygons, vertex RAM */
u32 g_sasr_gx_stat[5];   /* 0 submitted, 1 far-plane drop, 2 clipped away, 3 culled, 4 dropped: polygon / vertex RAM full */

/* FIFO unpacking */
static u32 s_pending_cmds;
static int s_ncmds;
static int s_nparam;
static u32 s_param[32];

/* matrices */
static int s_mtx_mode;
s32 g_sasr_gx_wide = 4096;
static s32 s_proj_x = 4096, s_proj_stack_x = 4096;   /* widening of the current / stacked projection */
static s32 s_frame_x = 4096;                          /* widening seen by this frame's polygons */

/* Recording for the frame interpolation (sasr/gx_interp.h). The tag is a plain variable, so its
 * changes are recorded with the primitives that see them. */
int g_sasr_gx_rec;
static u8 s_rec_tag;
static u8 s_rep;                    /* SasrGxPoly.rep of the polygons being sent */
#define REC(ev, data, bytes) do { if (g_sasr_gx_rec) sasr_gxr_event(ev, data, bytes); } while (0)

/* A perspective projection (w taken from z: m[15] == 0) loaded while engine A shows 3D directly
 * gets its x column divided by the wide factor. Returns the factor applied. */
static s32 widen_projection(Mtx m)
{
    u32 dispcnt = IO32(0);
    int src = g_sasr_gx_src_x > 4096 && !memcmp(m, g_sasr_gx_src_mtx, sizeof(Mtx));   /* already wide (hle/camera.c) */
    if (g_sasr_gx_wide == 4096 || m[15] != 0 || !(dispcnt & 8u) || ((dispcnt >> 16) & 3u) != 1u) {
        /* A source-widened matrix shown where the view is not wide (e.g. reused after the race):
         * back to the game's own aspect. */
        if (src) for (int r = 0; r < 4; r++) m[r * 4] = (s32)(((s64)m[r * 4] * g_sasr_gx_src_x) >> 12);
        return 4096;
    }
    if (src) return g_sasr_gx_src_x;
    for (int r = 0; r < 4; r++) m[r * 4] = (s32)(((s64)m[r * 4] << 12) / g_sasr_gx_wide);
    return g_sasr_gx_wide;
}
static Mtx s_proj, s_pos, s_vec, s_tex, s_clip;
u8 g_sasr_gx_tag;
static Mtx s_proj_stack, s_tex_stack, s_pos_stack[32], s_vec_stack[32];
static int s_proj_sp, s_pos_sp, s_tex_sp;
static int s_clip_dirty;

/* vertex state */
static s32 s_vx, s_vy, s_vz;        /* last vertex (object space, 4.12) */
static u8 s_cr, s_cg, s_cb;         /* current vertex colour */
static s32 s_raw_s, s_raw_t, s_cur_s, s_cur_t;
static u32 s_attr, s_attr_latched, s_teximage, s_pltt;
static u8 s_viewport[4] = { 0, 0, 255, 191 };
static int s_prim_type = -1, s_prim_n, s_strip_odd;
static SasrGxVertex s_prim[4];
static u32 s_vtx_count;             /* vertex RAM usage, counted like the hardware (stored polygons only) */
int g_sasr_gx_budget = 1;
static u32 s_poly_limit = SASR_GX_HW_POLYS, s_vert_limit = SASR_GX_HW_VERTS;   /* for this list */
static int s_list_full;     /* this list has dropped a polygon (RAM full) */
/* Strip vertex sharing: the hardware stores a strip polygon's shared vertices once, as long as the
 * previous polygon of the strip was stored unclipped. s_strip_new = vertices a strip polygon adds
 * when it can share (0 = not a continuing strip polygon); s_strip_prev_ok = the previous one was. */
static int s_strip_new, s_strip_prev_ok;

/* lighting */
static float s_light_vec[4][3], s_half_vec[4][3];
static u32 s_light_col[4];
static u32 s_dif, s_amb, s_spe, s_emi;
static int s_shine_table_on;
static u8 s_shine[128];

/* results */
static s32 s_pos_result[4];
static s16 s_vec_result[3];
static int s_box_result;

/* ------------------------------------------------------------------ matrix helpers */
static void mtx_identity(Mtx m) { memset(m, 0, sizeof(Mtx)); m[0] = m[5] = m[10] = m[15] = 0x1000; }

static inline void xform4(const Mtx m, s32 x, s32 y, s32 z, s32 w, s32 out[4])
{
#if defined(__ARM_NEON)
    int32x4_t a = vld1q_s32(m), b = vld1q_s32(m + 4), c = vld1q_s32(m + 8), d = vld1q_s32(m + 12);
    int64x2_t lo = vmull_n_s32(vget_low_s32(a), x), hi = vmull_n_s32(vget_high_s32(a), x);
    lo = vmlal_n_s32(lo, vget_low_s32(b), y); hi = vmlal_n_s32(hi, vget_high_s32(b), y);
    lo = vmlal_n_s32(lo, vget_low_s32(c), z); hi = vmlal_n_s32(hi, vget_high_s32(c), z);
    lo = vmlal_n_s32(lo, vget_low_s32(d), w); hi = vmlal_n_s32(hi, vget_high_s32(d), w);
    vst1q_s32(out, vcombine_s32(vshrn_n_s64(lo, 12), vshrn_n_s64(hi, 12)));
#else
    for (int j = 0; j < 4; j++)
        out[j] = (s32)(((s64)x * m[j] + (s64)y * m[4 + j] + (s64)z * m[8 + j] + (s64)w * m[12 + j]) >> 12);
#endif
}

static void mtx_mul(Mtx m, const Mtx n)    /* m = n * m */
{
    Mtx r;
#if defined(__ARM_NEON)
    for (int i = 0; i < 4; i++) xform4(m, n[i * 4], n[i * 4 + 1], n[i * 4 + 2], n[i * 4 + 3], r + i * 4);
#else
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            s64 acc = 0;
            for (int k = 0; k < 4; k++) acc += (s64)n[i * 4 + k] * m[k * 4 + j];
            r[i * 4 + j] = (s32)(acc >> 12);
        }
#endif
    memcpy(m, r, sizeof(Mtx));
}

static void update_clip(void)
{
    if (!s_clip_dirty) return;
    memcpy(s_clip, s_proj, sizeof(Mtx));
    mtx_mul(s_clip, s_pos);            /* clip = pos * proj */
    s_clip_dirty = 0;
}

/* Which matrices a load/multiply affects in the current mode. */
static void apply_mtx(void (*op)(Mtx, const Mtx), const Mtx n, int vec_too)
{
    switch (s_mtx_mode) {
    case 0: op(s_proj, n); s_clip_dirty = 1; break;
    case 1: op(s_pos, n); s_clip_dirty = 1; break;
    case 2: op(s_pos, n); if (vec_too) op(s_vec, n); s_clip_dirty = 1; break;
    default: op(s_tex, n); break;
    }
}
static void op_load(Mtx m, const Mtx n) { memcpy(m, n, sizeof(Mtx)); }

/* ------------------------------------------------------------------ texture coordinates */
static void texcoord_from_source(s32 sx, s32 sy, s32 sz, int shift)
{
    s_cur_s = s_raw_s + (s32)(((s64)sx * s_tex[0] + (s64)sy * s_tex[4] + (s64)sz * s_tex[8]) >> shift);
    s_cur_t = s_raw_t + (s32)(((s64)sx * s_tex[1] + (s64)sy * s_tex[5] + (s64)sz * s_tex[9]) >> shift);
}

/* ------------------------------------------------------------------ lighting */
static inline float sx10(u32 v) { return (float)((s32)(v << 22) >> 22) / 512.0f; }   /* 1.0.9 */

static void xform_vec3(const float in[3], float out[3])
{
    for (int j = 0; j < 3; j++)
        out[j] = (in[0] * s_vec[j] + in[1] * s_vec[4 + j] + in[2] * s_vec[8 + j]) / 4096.0f;
}

static void do_lighting(const float n[3])
{
    float col[3];
    for (int c = 0; c < 3; c++) col[c] = (float)((s_emi >> (5 * c)) & 31u);
    for (int i = 0; i < 4; i++) {
        if (!(s_attr_latched & (1u << i))) continue;
        const float *L = s_light_vec[i], *H = s_half_vec[i];
        float diff = -(L[0] * n[0] + L[1] * n[1] + L[2] * n[2]);
        if (diff < 0) diff = 0;
        float shine = -(H[0] * n[0] + H[1] * n[1] + H[2] * n[2]);
        if (shine < 0) shine = 0;
        shine *= shine;
        if (shine > 1) shine = 1;
        if (s_shine_table_on) shine = s_shine[(int)(shine * 127.0f)] / 256.0f;
        for (int c = 0; c < 3; c++) {
            float lc = (float)((s_light_col[i] >> (5 * c)) & 31u) / 31.0f;
            col[c] += (float)((s_spe >> (5 * c)) & 31u) * lc * shine + (float)((s_dif >> (5 * c)) & 31u) * lc * diff +
                      (float)((s_amb >> (5 * c)) & 31u) * lc;
        }
    }
    s_cr = (u8)(col[0] > 31 ? 31 : col[0]);
    s_cg = (u8)(col[1] > 31 ? 31 : col[1]);
    s_cb = (u8)(col[2] > 31 ? 31 : col[2]);
}

/* ------------------------------------------------------------------ polygon output */
static int lerp_vtx(const SasrGxVertex *a, const SasrGxVertex *b, s64 da, s64 db, SasrGxVertex *o)
{
    /* Point where the plane distance crosses zero: t = da / (da - db). */
    double t = (double)da / (double)(da - db);
#define L(f) o->f = (s32)((double)a->f + ((double)b->f - (double)a->f) * t)
    L(x); L(y); L(z); L(w); L(s); L(t);
#undef L
#define LC(f) o->f = (u8)((double)a->f + ((double)b->f - (double)a->f) * t + 0.5)
    LC(r); LC(g); LC(b);
#undef LC
    return 1;
}

static s64 plane_dist(const SasrGxVertex *v, int plane)
{
    switch (plane) {
    case 0: return (s64)v->w - v->x;   /* x <= w */
    case 1: return (s64)v->w + v->x;   /* x >= -w */
    case 2: return (s64)v->w - v->y;
    case 3: return (s64)v->w + v->y;
    case 4: return (s64)v->w + v->z;   /* near: z >= -w */
    default: return (s64)v->w - v->z;  /* far: z <= w */
    }
}

/* Planes (bit = plane_dist index) the vertex lies strictly outside of. */
static inline u32 outcode(const SasrGxVertex *v)
{
#if defined(__ARM_NEON)
    /* The same in 32 bits: v > w, and v + w < 0 (saturating, which keeps the sign). */
    static const u32 k_hi[4] = { 1, 4, 32, 0 }, k_lo[4] = { 2, 8, 16, 0 };
    int32x4_t p = vld1q_s32(&v->x), w = vdupq_n_s32(v->w);
    uint32x4_t hi = vandq_u32(vcgtq_s32(p, w), vld1q_u32(k_hi));
    uint32x4_t lo = vandq_u32(vcltq_s32(vqaddq_s32(p, w), vdupq_n_s32(0)), vld1q_u32(k_lo));
    uint32x4_t o = vorrq_u32(hi, lo);
    uint32x2_t h = vpadd_u32(vget_low_u32(o), vget_high_u32(o));
    return vget_lane_u32(vpadd_u32(h, h), 0);
#else
    s64 w = v->w, x = v->x, y = v->y, z = v->z;
    return (u32)(w - x < 0) | (u32)(w + x < 0) << 1 | (u32)(w - y < 0) << 2 | (u32)(w + y < 0) << 3 |
           (u32)(w + z < 0) << 4 | (u32)(w - z < 0) << 5;
#endif
}

/* Is a quad's shading more than one linear function over a plane (see SasrGxPoly.quad)? With
 * P3 = a P0 + b P1 + c P2 in (x, y, w), flat means a + b + c = 1 and linear means the same weights
 * give corner 3's colour and texture coordinates. The weights do not depend on the camera. */
static int quad_uneven(const SasrGxVertex *q)
{
    float p[4][3];
    for (int i = 0; i < 4; i++) { p[i][0] = (float)q[i].x; p[i][1] = (float)q[i].y; p[i][2] = (float)q[i].w; }
#define DET(a, b, c) (p[a][0] * (p[b][1] * p[c][2] - p[b][2] * p[c][1]) - p[a][1] * (p[b][0] * p[c][2] - p[b][2] * p[c][0]) + \
                      p[a][2] * (p[b][0] * p[c][1] - p[b][1] * p[c][0]))
    float d = DET(0, 1, 2);
    if (d == 0.0f) return 0;
    float a = DET(3, 1, 2) / d, b = DET(0, 3, 2) / d, c = DET(0, 1, 3) / d;
#undef DET
#define OFF(k) fabsf(a * (float)q[0].k + b * (float)q[1].k + c * (float)q[2].k - (float)q[3].k)
    return fabsf(a + b + c - 1.0f) > 0.004f || OFF(r) > 0.75f || OFF(g) > 0.75f || OFF(b) > 0.75f || OFF(s) > 8.0f || OFF(t) > 8.0f;
#undef OFF
}

/* ------------------------------------------------------------------ whole meshes (SasrGxMeshObj) */
static int s_mesh;                  /* inside begin / end */
static u8 s_mesh_mat;               /* DIF_AMB commands since the start */
static float s_nrm[3];              /* last NORMAL, view space */
static SasrGxMeshVertex s_mesh_v[8];   /* the last vertices sent; SasrGxVertex.pad = slot (a strip needs 4) */
static u32 s_mesh_slot;
static const SasrGxMeshRegion *s_mesh_reg;
static int s_mesh_nreg;
static const float *s_mesh_up;
static int s_mesh_live;             /* the vertices being sent may belong to a polygon that is kept */
static int s_mesh_nrm;              /* normals are wanted (racers: reflections) */
static u32 s_mesh_cards;            /* sasr_gx_mesh_begin's cards */
static u32 s_mesh_part;             /* bit n: the last matrix restored since the start was n */
static u32 s_mesh_push;             /* the object's first polygon since the last MTX_PUSH */
static u8 s_mesh_tag;               /* GXP_CASTER for the polygon being sent */

/* Texture with see-through texels on an opaque polygon. */
static int mesh_holes(u32 attr)
{
    u32 fmt = (s_teximage >> 26) & 7u;
    return ((attr >> 16) & 31u) == 31u && (fmt == 5 || (fmt >= 2 && fmt <= 4 && (s_teximage & (1u << 29))));
}
/* At every BEGIN_VTXS: most of a course is solid and outside every region, its vertices cost nothing extra. */
static void mesh_live(void)
{
    s_mesh_live = s_build->mobj[s_build->nmobj].kind != SASR_MESH_TRACK || s_mesh_nreg || (s_mesh_up && mesh_holes(s_attr));
}

void sasr_gx_mesh_casts(const float up[3]) { REC(GXR_MESH_CASTS, up, 3 * sizeof *up); s_mesh_up = up; }

void sasr_gx_mesh_filter(const SasrGxMeshRegion *reg, int n)
{
    REC(GXR_MESH_FILTER, reg, (u32)n * sizeof *reg);
    s_mesh_reg = reg; s_mesh_nreg = n;
}

static int mesh_region(const SasrGxVertex *in, int n)
{
    float p[4][3], m[3] = { 0, 0, 0 };
    for (int i = 0; i < n; i++)
        for (int k = 0; k < 3; k++) { p[i][k] = (float)s_mesh_v[in[i].pad & 7u].v[k] / 4096.0f; m[k] += p[i][k] / (float)n; }
    for (int j = 0; j < s_mesh_nreg; j++) {
        const SasrGxMeshRegion *R = &s_mesh_reg[j];
        float d[3] = { m[0] - R->c[0], m[1] - R->c[1], m[2] - R->c[2] };
        if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > R->r * R->r) continue;
        int above = 0;
        for (int i = 0; i < n; i++) if (p[i][0] * R->plane[0] + p[i][1] * R->plane[1] + p[i][2] * R->plane[2] > R->plane[3]) above = 1;
        if (above) return R->id;
    }
    return 0;
}

void sasr_gx_mesh_begin(u32 kind, u32 cards)
{
    SasrGxFrame *F = s_build;
    u32 rec[2] = { kind, cards };
    REC(GXR_MESH_BEGIN, rec, sizeof rec);
    s_mesh = F->nmobj < SASR_GX_MESH_OBJS;
    s_mesh_cards = cards; s_mesh_part = 0;
    s_mesh_push = F->nmpoly;
    u32 id = kind >> 12;
    kind &= 0xFFFu;
    if (!s_mesh) return;
    F->mobj[F->nmobj].id = id;
    F->mobj[F->nmobj].first = F->nmpoly; F->mobj[F->nmobj].count = 0; F->mobj[F->nmobj].kind = kind; F->mobj[F->nmobj].rep = s_rep;
    s_mesh_mat = 0;
    s_mesh_nreg = 0;
    s_mesh_up = NULL;
    s_mesh_live = 0;
    s_mesh_nrm = kind == SASR_MESH_RACER;
    s_nrm[0] = s_nrm[1] = s_nrm[2] = 0.0f;
}

void sasr_gx_mesh_end(const u8 *cls, int ncls)
{
    SasrGxFrame *F = s_build;
    REC(GXR_MESH_END, cls, cls ? (u32)ncls : 0u);
    if (!s_mesh) return;
    s_mesh = s_mesh_live = 0; s_mesh_tag = 0;
    SasrGxMeshObj *O = &F->mobj[F->nmobj];
    if (F->nmpoly <= O->first) return;
    O->count = F->nmpoly - O->first;
    F->nmobj++;
    if (O->kind == SASR_MESH_TRACK || O->kind >= SASR_MESH_PROP) return;
    for (u32 i = O->first; i < F->nmpoly; i++) {
        int m = F->mpoly[i].cls;            /* until here: the batch number, from 1 */
        F->mpoly[i].cls = cls && m > 0 && m <= ncls ? cls[m - 1] : 0;
    }
}

void sasr_gx_mesh_places(const SasrGxMeshPlace *p, u32 n)
{
    if (n > SASR_GX_MESH_PLACES) n = SASR_GX_MESH_PLACES;
    REC(GXR_MESH_PLACES, p, n * (u32)sizeof *p);
    memcpy(s_build->mplace, p, n * sizeof *p);
    s_build->nmplace = n;
}

static u8 mesh_vertex(const s32 clip[4], s32 tex_s, s32 tex_t)
{
    u32 k = s_mesh_slot++ & 7u;
    SasrGxMeshVertex *V = &s_mesh_v[k];
    s32 p[4];
    xform4(s_pos, s_vx, s_vy, s_vz, 0x1000, p);
    V->x = clip[0]; V->y = clip[1]; V->w = clip[3];
    float l = s_mesh_nrm ? sqrtf(s_nrm[0] * s_nrm[0] + s_nrm[1] * s_nrm[1] + s_nrm[2] * s_nrm[2]) : 0.0f;
    l = l > 0.0f ? 127.0f / l : 0.0f;
    for (int i = 0; i < 3; i++) { V->v[i] = p[i]; V->n[i] = (s8)(s_nrm[i] * l); }
    V->n[3] = 0;
    V->s = tex_s; V->t = tex_t;
    V->o[0] = (s16)s_vx; V->o[1] = (s16)s_vy; V->o[2] = (s16)s_vz; V->o[3] = 0;
    return (u8)k;
}

/* Leans less than about 65 degrees from the vertical. */
static int mesh_upright(const SasrGxVertex *in)
{
    float a[3], b[3];
    const s32 *p = s_mesh_v[in[0].pad & 7u].v, *q = s_mesh_v[in[1].pad & 7u].v, *r = s_mesh_v[in[2].pad & 7u].v;
    for (int k = 0; k < 3; k++) { a[k] = (float)(q[k] - p[k]); b[k] = (float)(r[k] - p[k]); }
    float n[3] = { a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0] };
    const float *w = s_mesh_up;
    float d = n[0] * w[0] + n[1] * w[1] + n[2] * w[2];
    return d * d < 0.82f * (n[0] * n[0] + n[1] * n[1] + n[2] * n[2]) * (w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
}

static void mesh_polygon(const SasrGxVertex *in, int n)
{
    SasrGxFrame *F = s_build;
    if (s_proj[15] != 0 || F->nmpoly >= SASR_GX_MESH_POLYS) return;     /* 4 vertices per polygon always fit */
    int reg = 0;
    u32 fmt = (s_teximage >> 26) & 7u, alpha = (s_attr_latched >> 16) & 31u;
    if (F->mobj[F->nmobj].kind == SASR_MESH_TRACK && !(reg = mesh_region(in, n))) {
        if (!s_mesh_up || !mesh_holes(s_attr_latched) || !mesh_upright(in)) return;
        reg = SASR_MESH_CUTOUT;
        s_mesh_tag = GXP_CASTER;
    } else if (s_mesh_up && F->mobj[F->nmobj].kind >= SASR_MESH_PROP && mesh_upright(in)) s_mesh_tag = GXP_CASTER;
    SasrGxMeshPoly *P = &F->mpoly[F->nmpoly++];
    P->first = F->nmvtx; P->count = (u8)n; P->cls = reg ? (u8)reg : s_mesh_mat;
    P->sides = (u8)((s_attr_latched >> 6) & 3u);
    P->trans = alpha < 31 ? 2 : fmt == 1 || fmt == 6;
    P->card = (s_mesh_cards & s_mesh_part) != 0;
    memcpy(P->pivot, s_pos + 12, sizeof P->pivot);
    P->tex = s_teximage; P->pltt = s_pltt;
    for (int i = 0; i < n; i++) F->mvtx[F->nmvtx++] = s_mesh_v[in[i].pad & 7u];
}

static void emit_polygon(const SasrGxVertex *in, int n)
{
    SasrGxFrame *F = s_build;
    s_mesh_tag = 0;
    if (s_mesh_live) mesh_polygon(in, n);
    g_sasr_gx_stat[0]++;
    int share_new = s_strip_new, prev_ok = s_strip_prev_ok;
    s_strip_prev_ok = 0;
    if (F->npoly >= s_poly_limit) { g_sasr_gx_stat[4]++; s_list_full = 1; return; }   /* polygon RAM full */
    u32 attr = s_attr_latched;
    /* Far plane: polygons crossing it are dropped unless attr bit 12 asks for clipping. */
    int far_clip = (attr >> 12) & 1u;
    if (!far_clip)
        for (int i = 0; i < n; i++) if (in[i].z > in[i].w) { g_sasr_gx_stat[1]++; return; }
    /* Outcodes: most submitted polygons lie wholly outside one plane (the race clips ~70% away) and
     * are rejected here; only the planes some vertex is outside of are clipped against. */
    u32 oand = 0x3Fu, oor = 0;
    for (int i = 0; i < n; i++) { u32 o = outcode(&in[i]); oand &= o; oor |= o; }
    if (!far_clip) { oand &= 0x1Fu; oor &= 0x1Fu; }
    if (oand) { g_sasr_gx_stat[2]++; return; }
    SasrGxVertex buf[2][SASR_GX_MAX_CLIPPED_VERTS + 2];
    int cnt = n;
    const SasrGxVertex *v = in;
    int clipped = 0;
    if (oor) {
        memcpy(buf[0], in, sizeof(SasrGxVertex) * (size_t)n);
        int cur = 0;
        for (int plane = 0; plane < 6 && cnt >= 3; plane++) {
            if (!((oor >> plane) & 1u)) continue;
            int all_in = 1;
            for (int i = 0; i < cnt; i++) if (plane_dist(&buf[cur][i], plane) < 0) { all_in = 0; break; }
            if (all_in) continue;
            int on = 0;
            s64 da = plane_dist(&buf[cur][0], plane);
            for (int i = 0; i < cnt; i++) {
                const SasrGxVertex *a = &buf[cur][i], *b = &buf[cur][i + 1 < cnt ? i + 1 : 0];
                s64 db = plane_dist(b, plane);
                if (da >= 0 && on < SASR_GX_MAX_CLIPPED_VERTS) buf[cur ^ 1][on++] = *a;
                if (((da >= 0) != (db >= 0)) && on < SASR_GX_MAX_CLIPPED_VERTS) lerp_vtx(a, b, da, db, &buf[cur ^ 1][on++]);
                da = db;
            }
            cur ^= 1;
            cnt = on;
            clipped = 1;
        }
        if (cnt < 3) { g_sasr_gx_stat[2]++; return; }
        v = buf[cur];
    }

    /* Facing from the projected outline (signed area, y up). */
    double area = 0;
    float sx[SASR_GX_MAX_CLIPPED_VERTS], sy[SASR_GX_MAX_CLIPPED_VERTS];
    for (int i = 0; i < cnt; i++) {
        double w = v[i].w > 0 ? (double)v[i].w : 1.0;
        sx[i] = (float)(v[i].x / w);
        sy[i] = (float)(v[i].y / w);
    }
    for (int i = 0; i < cnt; i++) {
        int j = i + 1 < cnt ? i + 1 : 0;
        area += (double)sx[i] * sy[j] - (double)sx[j] * sy[i];
    }
    int front = area >= 0;
    if ((front && !(attr & 0x80u)) || (!front && !(attr & 0x40u))) { g_sasr_gx_stat[3]++; return; }

    /* Vertex RAM: a polygon that does not fit is dropped, like on the hardware. Only stored
     * polygons count (culled / clipped-away ones never reach vertex RAM). */
    u32 need = (share_new && !clipped && prev_ok) ? (u32)share_new : (u32)cnt;
    if (s_vtx_count + need > s_vert_limit) { g_sasr_gx_stat[4]++; s_list_full = 1; return; }
    if (F->nvtx + (u32)cnt > SASR_GX_VTX_POOL) return;
    s_vtx_count += need;
    s_strip_prev_ok = !clipped;
    SasrGxPoly *P = &F->poly[F->npoly++];
    if (s_proj_x != 4096) s_frame_x = s_proj_x;
    P->first = F->nvtx;
    P->count = (u8)cnt;
    memcpy(&F->vtx[F->nvtx], v, sizeof(SasrGxVertex) * (size_t)cnt);
    F->nvtx += (u32)cnt;
    P->attr = attr;
    P->proj = 0xFFu;
    if (g_sasr_gx_tag & GXP_DROP_SHADOW) {
        /* Tagged: keep the projection it was drawn with (renderers may need view space). */
        u32 k = F->nproj;
        if (k > 0 && !memcmp(F->proj[k - 1], s_proj, sizeof(Mtx))) P->proj = (u8)(k - 1);
        else if (k < SASR_GX_MAX_PROJ) { memcpy(F->proj[k], s_proj, sizeof(Mtx)); F->nproj = k + 1; P->proj = (u8)k; }
    }
    P->tex = s_teximage;
    P->pltt = s_pltt;
    P->quad = 0;
    P->rep = s_proj[15] == 0 ? s_rep : 0;
    if (n == 4 && s_proj[15] == 0 && F->nquad < SASR_GX_MAX_QUADS && quad_uneven(in)) {
        memcpy(F->quad[F->nquad], in, sizeof F->quad[0]);
        P->quad = (u16)++F->nquad;
    }
    memcpy(P->vp, s_viewport, 4);
    u32 alpha = (attr >> 16) & 31u, fmt = (s_teximage >> 26) & 7u;
    P->flags = (u8)((front ? GXP_FRONT : 0) |
                    (((alpha > 0 && alpha < 31) || fmt == 1 || fmt == 6) ? GXP_TRANSLUCENT : 0) |
                    (s_proj[15] != 0 ? GXP_SCREEN : g_sasr_gx_tag | s_mesh_tag));
    /* Screen-space y extent (top = smallest screen y) for the hardware's sort order. */
    float vh = (float)(s_viewport[3] - s_viewport[1] + 1);
    float ymin = 1e9f, ymax = -1e9f;
    for (int i = 0; i < cnt; i++) {
        float y = 191.0f - ((sy[i] + 1.0f) * vh * 0.5f + s_viewport[1]);
        if (y < ymin) ymin = y;
        if (y > ymax) ymax = y;
    }
    P->ytop = (u16)(ymin < 0 ? 0 : ymin > 191 ? 191 : ymin);
    P->ybot = (u16)(ymax < 0 ? 0 : ymax > 191 ? 191 : ymax);
}

static float *s_cap;
static int s_cap_n, s_cap_max, s_cap_total, s_cap_cut;

void sasr_gx_capture_begin(float *xyz, int cap) { s_cap = xyz; s_cap_n = 0; s_cap_max = cap; s_cap_total = 0; s_cap_cut = 0; }
int sasr_gx_capture_end(int *total, int *cutout)
{
    s_cap = NULL;
    if (total) *total = s_cap_total;
    if (cutout) *cutout = s_cap_cut;
    return s_cap_n;
}

static void capture_vertex(void)
{
    s32 v[4];
    xform4(s_pos, s_vx, s_vy, s_vz, 0x1000, v);
    s_cap_total++;
    u32 fmt = (s_teximage >> 26) & 7u, alpha = (s_attr_latched >> 16) & 31u;
    if (fmt == 1 || fmt == 6 || (fmt >= 2 && fmt <= 4 && (s_teximage & (1u << 29))) || (alpha > 0 && alpha < 31)) s_cap_cut++;
    if (s_cap_n >= s_cap_max) return;
    float *o = s_cap + 3 * s_cap_n++;
    o[0] = (float)v[0] / 4096.0f; o[1] = (float)v[1] / 4096.0f; o[2] = (float)v[2] / 4096.0f;
}

static void add_vertex(void)
{
    if (s_prim_type < 0) return;
    if (s_cap) capture_vertex();
    update_clip();
    SasrGxVertex V;
    s32 c[4];
    xform4(s_clip, s_vx, s_vy, s_vz, 0x1000, c);
    V.x = c[0]; V.y = c[1]; V.z = c[2]; V.w = c[3];
    if (((s_teximage >> 30) & 3u) == 3u) texcoord_from_source(s_vx, s_vy, s_vz, 24);
    V.s = s_cur_s; V.t = s_cur_t;
    V.r = s_cr; V.g = s_cg; V.b = s_cb; V.pad = s_mesh_live ? mesh_vertex(c, V.s, V.t) : 0;
    s_prim[s_prim_n++] = V;
    switch (s_prim_type) {
    case 0:
        if (s_prim_n == 3) { emit_polygon(s_prim, 3); s_prim_n = 0; }
        break;
    case 1:
        if (s_prim_n == 4) { emit_polygon(s_prim, 4); s_prim_n = 0; }
        break;
    case 2:
        if (s_prim_n == 3) {
            if (s_strip_odd) { SasrGxVertex t[3] = { s_prim[1], s_prim[0], s_prim[2] }; emit_polygon(t, 3); }
            else emit_polygon(s_prim, 3);
            s_strip_odd ^= 1;
            s_strip_new = 1;
            s_prim[0] = s_prim[1]; s_prim[1] = s_prim[2]; s_prim_n = 2;
        }
        break;
    case 3:
        if (s_prim_n == 4) {
            SasrGxVertex t[4] = { s_prim[0], s_prim[1], s_prim[3], s_prim[2] };
            emit_polygon(t, 4);
            s_strip_new = 2;
            s_prim[0] = s_prim[2]; s_prim[1] = s_prim[3]; s_prim_n = 2;
        }
        break;
    }
}

/* ------------------------------------------------------------------ state copies (interpolation) */
/* Everything the commands change, apart from the lists themselves and the debug counters. */
#define GX_STATE(X) \
    X(s_mtx_mode) X(s_proj_x) X(s_proj_stack_x) X(s_frame_x) X(s_proj) X(s_pos) X(s_vec) X(s_tex) X(s_proj_stack) X(s_tex_stack) \
    X(s_pos_stack) X(s_vec_stack) X(s_proj_sp) X(s_pos_sp) X(s_tex_sp) X(s_vx) X(s_vy) X(s_vz) X(s_cr) X(s_cg) X(s_cb) \
    X(s_raw_s) X(s_raw_t) X(s_cur_s) X(s_cur_t) X(s_attr) X(s_attr_latched) X(s_teximage) X(s_pltt) X(s_viewport) \
    X(s_prim_type) X(s_prim_n) X(s_strip_odd) X(s_prim) X(s_vtx_count) X(s_list_full) X(s_strip_new) X(s_strip_prev_ok) \
    X(s_light_vec) X(s_half_vec) X(s_light_col) X(s_dif) X(s_amb) X(s_spe) X(s_emi) X(s_shine_table_on) X(s_shine) \
    X(s_pos_result) X(s_vec_result) X(s_box_result) X(s_mesh) X(s_mesh_mat) X(s_nrm) X(s_mesh_v) X(s_mesh_slot) \
    X(s_mesh_reg) X(s_mesh_nreg) X(s_mesh_up) X(s_mesh_live) X(s_mesh_nrm) X(s_mesh_tag) X(s_mesh_cards) X(s_mesh_part) X(s_mesh_push) X(g_sasr_gx_tag) X(s_cap) X(s_build)
typedef struct {
#define X(v) __typeof__(v) v##_;
    GX_STATE(X)
#undef X
} GxState;
static GxState s_state0, s_state1;     /* at the start of the list being recorded; at its end */
static void state_save(GxState *S)
{
#define X(v) memcpy(&S->v##_, &v, sizeof v);
    GX_STATE(X)
#undef X
}
static void state_load(const GxState *S)
{
#define X(v) memcpy(&v, &S->v##_, sizeof v);
    GX_STATE(X)
#undef X
    s_clip_dirty = 1;
}

/* ------------------------------------------------------------------ command execution */
static void begin_list(SasrGxFrame *F);

static void close_frame(u32 param)
{
    s_build->swap_param = param;
    s_build->frame_no = s_frame_no++;
    if (s_build->npoly > g_sasr_gx_peak[0]) g_sasr_gx_peak[0] = s_build->npoly;
    if (s_vtx_count > g_sasr_gx_peak[1]) g_sasr_gx_peak[1] = s_vtx_count;
    s_build->xscale = s_frame_x;
    s_frame_x = 4096;
    if (g_sasr_gx_rec) sasr_gxr_list_end(s_build);
    if (s_pending) sasr_log_once(0x5A9u, "GX: second SWAP_BUFFERS before VBlank (frame dropped)");
    else {
        s_pending = s_build;
        /* Next build buffer: the one that is neither pending nor being displayed. */
        for (int i = 0; i < 3; i++)
            if (&s_frames[i] != s_pending && &s_frames[i] != s_render) { s_build = &s_frames[i]; break; }
    }
    begin_list(s_build);
    s_vtx_count = 0;
    /* The budget applies per list (a change never splits one). */
    int b = g_sasr_gx_budget < 1 ? 1 : g_sasr_gx_budget > SASR_GX_MAX_BUDGET ? SASR_GX_MAX_BUDGET : g_sasr_gx_budget;
    s_poly_limit = SASR_GX_HW_POLYS * (u32)b;
    s_vert_limit = SASR_GX_HW_VERTS * (u32)b;
    s_list_full = 0;
    s_rec_tag = 0;
    g_sasr_gx_rec = g_sasr_interp;
    if (g_sasr_gx_rec) { state_save(&s_state0); sasr_gxr_list_begin(); }
}

static void begin_list(SasrGxFrame *F)
{
    F->npoly = 0;
    F->nvtx = 0;
    F->nquad = 0;
    F->nproj = 0;
    F->nnative = F->npose = 0;
    F->nmobj = F->nmpoly = F->nmvtx = F->nmplace = 0;
    s_mesh = s_mesh_live = 0;
    s_rep = 0;
}

void sasr_gx_budget_raise(void)
{
    int b = g_sasr_gx_budget > SASR_GX_MAX_BUDGET ? SASR_GX_MAX_BUDGET : g_sasr_gx_budget;
    if (s_list_full || b < 1 || SASR_GX_HW_POLYS * (u32)b <= s_poly_limit) return;
    s_poly_limit = SASR_GX_HW_POLYS * (u32)b;
    s_vert_limit = SASR_GX_HW_VERTS * (u32)b;
}

#if defined(__GNUC__) || defined(__clang__)
#define GX_NOINLINE __attribute__((noinline))
#else
#define GX_NOINLINE
#endif

static GX_NOINLINE void exec_slow(u32 cmd, const u32 *p)
{
    switch (cmd) {
    case 0x10: s_mtx_mode = p[0] & 3u; break;
    case 0x11:  /* MTX_PUSH */
        if (s_mtx_mode == 0) { memcpy(s_proj_stack, s_proj, sizeof(Mtx)); s_proj_stack_x = s_proj_x; if (s_proj_sp++ >= 1) IO32(0x600) |= 0x8000u; }
        else if (s_mtx_mode == 3) { memcpy(s_tex_stack, s_tex, sizeof(Mtx)); s_tex_sp = 1; }
        else {
            if (s_pos_sp >= 31) IO32(0x600) |= 0x8000u;
            memcpy(s_pos_stack[s_pos_sp & 31], s_pos, sizeof(Mtx));
            memcpy(s_vec_stack[s_pos_sp & 31], s_vec, sizeof(Mtx));
            s_pos_sp = (s_pos_sp + 1) & 63;
            s_mesh_push = s_build->nmpoly;
        }
        break;
    case 0x12: {  /* MTX_POP */
        if (s_mesh && (p[0] & SASR_GX_POP_CARD)) for (u32 i = s_mesh_push; i < s_build->nmpoly; i++) s_build->mpoly[i].card = 1;
        if (s_mtx_mode == 0) { if (s_proj_sp > 0) s_proj_sp--; memcpy(s_proj, s_proj_stack, sizeof(Mtx)); s_proj_x = s_proj_stack_x; s_clip_dirty = 1; }
        else if (s_mtx_mode == 3) { memcpy(s_tex, s_tex_stack, sizeof(Mtx)); }
        else {
            int n = (s32)(p[0] << 26) >> 26;
            s_pos_sp = (s_pos_sp - n) & 63;
            if (s_pos_sp >= 31) IO32(0x600) |= 0x8000u;
            memcpy(s_pos, s_pos_stack[s_pos_sp & 31], sizeof(Mtx));
            memcpy(s_vec, s_vec_stack[s_pos_sp & 31], sizeof(Mtx));
            s_clip_dirty = 1;
        }
        break;
    }
    case 0x13: {  /* MTX_STORE */
        if (s_mtx_mode == 0) { memcpy(s_proj_stack, s_proj, sizeof(Mtx)); s_proj_stack_x = s_proj_x; }
        else if (s_mtx_mode == 3) memcpy(s_tex_stack, s_tex, sizeof(Mtx));
        else {
            u32 i = p[0] & 31u;
            if (i == 31) IO32(0x600) |= 0x8000u;
            memcpy(s_pos_stack[i], s_pos, sizeof(Mtx));
            memcpy(s_vec_stack[i], s_vec, sizeof(Mtx));
        }
        break;
    }
    case 0x14: {  /* MTX_RESTORE */
        if (s_mtx_mode == 0) { memcpy(s_proj, s_proj_stack, sizeof(Mtx)); s_proj_x = s_proj_stack_x; s_clip_dirty = 1; }
        else if (s_mtx_mode == 3) memcpy(s_tex, s_tex_stack, sizeof(Mtx));
        else {
            u32 i = p[0] & 31u;
            if (i == 31) IO32(0x600) |= 0x8000u;
            s_mesh_part = 1u << i;
            memcpy(s_pos, s_pos_stack[i], sizeof(Mtx));
            memcpy(s_vec, s_vec_stack[i], sizeof(Mtx));
            s_clip_dirty = 1;
        }
        break;
    }
    case 0x15: { Mtx m; mtx_identity(m); if (s_mtx_mode == 0) s_proj_x = 4096; apply_mtx(op_load, m, 1); break; }
    case 0x16: {
        Mtx m;
        for (int i = 0; i < 16; i++) m[i] = (s32)p[i];
        if (s_mtx_mode == 0) {
            s_proj_x = widen_projection(m);
            if (g_sasr_gx_rec) sasr_gxr_projection(m, s_proj_x);
        }
        apply_mtx(op_load, m, 1);
        break;
    }
    case 0x17: {
        Mtx m;
        for (int r = 0; r < 4; r++) { for (int c = 0; c < 3; c++) m[r * 4 + c] = (s32)p[r * 3 + c]; m[r * 4 + 3] = r == 3 ? 0x1000 : 0; }
        if (s_mtx_mode == 0) s_proj_x = 4096;
        apply_mtx(op_load, m, 1);
        break;
    }
    case 0x18: { Mtx m; for (int i = 0; i < 16; i++) m[i] = (s32)p[i]; apply_mtx(mtx_mul, m, 1); break; }
    case 0x19: {
        Mtx m;
        for (int r = 0; r < 4; r++) { for (int c = 0; c < 3; c++) m[r * 4 + c] = (s32)p[r * 3 + c]; m[r * 4 + 3] = r == 3 ? 0x1000 : 0; }
        apply_mtx(mtx_mul, m, 1);
        break;
    }
    case 0x1A: {
        Mtx m;
        mtx_identity(m);
        for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) m[r * 4 + c] = (s32)p[r * 3 + c];
        apply_mtx(mtx_mul, m, 1);
        break;
    }
    case 0x1B: {  /* MTX_SCALE: not applied to the vector matrix */
        Mtx m; mtx_identity(m);
        m[0] = (s32)p[0]; m[5] = (s32)p[1]; m[10] = (s32)p[2];
        apply_mtx(mtx_mul, m, 0);
        break;
    }
    case 0x1C: {
        Mtx m; mtx_identity(m);
        m[12] = (s32)p[0]; m[13] = (s32)p[1]; m[14] = (s32)p[2];
        apply_mtx(mtx_mul, m, 1);
        break;
    }
    case 0x20:
        s_cr = (u8)(p[0] & 31u); s_cg = (u8)((p[0] >> 5) & 31u); s_cb = (u8)((p[0] >> 10) & 31u);
        break;
    case 0x21: {  /* NORMAL */
        float n[3] = { sx10(p[0]), sx10(p[0] >> 10), sx10(p[0] >> 20) };
        if (((s_teximage >> 30) & 3u) == 2u) {
            s32 nx = (s32)(p[0] << 22) >> 22, ny = (s32)(p[0] << 12) >> 22, nz = (s32)(p[0] << 2) >> 22;
            texcoord_from_source(nx, ny, nz, 21);
        }
        if (s_attr_latched & 15u) { float tn[3]; xform_vec3(n, tn); do_lighting(tn); }
        if (s_mesh && s_mesh_nrm) xform_vec3(n, s_nrm);
        break;
    }
    case 0x22: {  /* TEXCOORD */
        s_raw_s = (s16)(p[0] & 0xFFFFu); s_raw_t = (s16)(p[0] >> 16);
        if (((s_teximage >> 30) & 3u) == 1u) {
            s_cur_s = (s32)(((s64)s_raw_s * s_tex[0] + (s64)s_raw_t * s_tex[4] + s_tex[8] + s_tex[12]) >> 12);
            s_cur_t = (s32)(((s64)s_raw_s * s_tex[1] + (s64)s_raw_t * s_tex[5] + s_tex[9] + s_tex[13]) >> 12);
        } else {
            s_cur_s = s_raw_s; s_cur_t = s_raw_t;
        }
        break;
    }
    case 0x23: s_vx = (s16)(p[0] & 0xFFFFu); s_vy = (s16)(p[0] >> 16); s_vz = (s16)(p[1] & 0xFFFFu); add_vertex(); break;
    case 0x24:
        s_vx = ((s32)(p[0] << 22) >> 22) << 6; s_vy = ((s32)(p[0] << 12) >> 22) << 6; s_vz = ((s32)(p[0] << 2) >> 22) << 6;
        add_vertex();
        break;
    case 0x25: s_vx = (s16)(p[0] & 0xFFFFu); s_vy = (s16)(p[0] >> 16); add_vertex(); break;
    case 0x26: s_vx = (s16)(p[0] & 0xFFFFu); s_vz = (s16)(p[0] >> 16); add_vertex(); break;
    case 0x27: s_vy = (s16)(p[0] & 0xFFFFu); s_vz = (s16)(p[0] >> 16); add_vertex(); break;
    case 0x28:
        s_vx = (s16)(s_vx + ((s32)(p[0] << 22) >> 22));
        s_vy = (s16)(s_vy + ((s32)(p[0] << 12) >> 22));
        s_vz = (s16)(s_vz + ((s32)(p[0] << 2) >> 22));
        add_vertex();
        break;
    case 0x29: s_attr = p[0]; break;
    case 0x2A: s_teximage = p[0]; break;
    case 0x2B: s_pltt = p[0] & 0xFFFE1FFFu; break;   /* bits 17+: extended texture page (texture.c), 0 on DS data */
    case 0x30:
        if (s_mesh && s_mesh_mat < 255) s_mesh_mat++;
        s_dif = p[0] & 0x7FFFu; s_amb = (p[0] >> 16) & 0x7FFFu;
        if (p[0] & 0x8000u) { s_cr = (u8)(s_dif & 31u); s_cg = (u8)((s_dif >> 5) & 31u); s_cb = (u8)((s_dif >> 10) & 31u); }
        break;
    case 0x31: s_spe = p[0] & 0x7FFFu; s_shine_table_on = (p[0] >> 15) & 1u; s_emi = (p[0] >> 16) & 0x7FFFu; break;
    case 0x32: {
        int i = (int)(p[0] >> 30);
        float v[3] = { sx10(p[0]), sx10(p[0] >> 10), sx10(p[0] >> 20) };
        xform_vec3(v, s_light_vec[i]);
        for (int k = 0; k < 3; k++) s_half_vec[i][k] = (s_light_vec[i][k] + (k == 2 ? -1.0f : 0.0f)) * 0.5f;
        break;
    }
    case 0x33: s_light_col[p[0] >> 30] = p[0] & 0x7FFFu; break;
    case 0x34: for (int i = 0; i < 32; i++) for (int b = 0; b < 4; b++) s_shine[i * 4 + b] = (u8)(p[i] >> (8 * b)); break;
    case 0x40:
        s_prim_type = (int)(p[0] & 3u); s_prim_n = 0; s_strip_odd = 0; s_strip_new = 0; s_strip_prev_ok = 0;
        s_attr_latched = s_attr;
        if (s_mesh) mesh_live();
        break;
    case 0x41: break;   /* END_VTXS: no effect on hardware */
    case 0x50: close_frame(p[0] & 3u); break;
    case 0x60:
        s_viewport[0] = (u8)p[0]; s_viewport[1] = (u8)(p[0] >> 8); s_viewport[2] = (u8)(p[0] >> 16); s_viewport[3] = (u8)(p[0] >> 24);
        break;
    case 0x70: {  /* BOX_TEST: is any part of the box inside the view volume? */
        update_clip();
        s32 x = (s16)(p[0] & 0xFFFFu), y = (s16)(p[0] >> 16), z = (s16)(p[1] & 0xFFFFu);
        s32 w = (s16)(p[1] >> 16), h = (s16)(p[2] & 0xFFFFu), d = (s16)(p[2] >> 16);
        s32 c[8][4];
        for (int i = 0; i < 8; i++)
            xform4(s_clip, x + ((i & 1) ? w : 0), y + ((i & 2) ? h : 0), z + ((i & 4) ? d : 0), 0x1000, c[i]);
        int inside = 1;
        for (int k = 0; k < 3 && inside; k++) {
            int all_lo = 1, all_hi = 1;
            for (int i = 0; i < 8; i++) { if (c[i][k] >= -c[i][3]) all_lo = 0; if (c[i][k] <= c[i][3]) all_hi = 0; }
            if (all_lo || all_hi) inside = 0;
        }
        s_box_result = inside;
        break;
    }
    case 0x71:
        update_clip();
        s_vx = (s16)(p[0] & 0xFFFFu); s_vy = (s16)(p[0] >> 16); s_vz = (s16)(p[1] & 0xFFFFu);
        xform4(s_clip, s_vx, s_vy, s_vz, 0x1000, s_pos_result);
        break;
    case 0x72: {
        s32 v[3] = { ((s32)(p[0] << 22) >> 22) << 3, ((s32)(p[0] << 12) >> 22) << 3, ((s32)(p[0] << 2) >> 22) << 3 };
        for (int j = 0; j < 3; j++) {
            s32 r = (s32)(((s64)v[0] * s_vec[j] + (s64)v[1] * s_vec[4 + j] + (s64)v[2] * s_vec[8 + j]) >> 12);
            s_vec_result[j] = (s16)((r << 4) >> 4);     /* 4.12, sign-extended from 12 bits of fraction + 3 int */
        }
        break;
    }
    default: break;
    }
}

/* The per-vertex commands (most of the stream) without exec_slow's large frame; same semantics. */
static GX_NOINLINE void record(u32 cmd, const u32 *p)
{
    if (cmd == 0x16 && s_mtx_mode == 0) return;     /* recorded as used (exec_slow) */
    if (cmd == 0x50) return;
    if (cmd == 0x40 && g_sasr_gx_tag != s_rec_tag) { s_rec_tag = g_sasr_gx_tag; sasr_gxr_event(GXR_TAG, &s_rec_tag, 1); }
    sasr_gxr_command(cmd, p, k_params[cmd]);
}

static inline void exec(u32 cmd, const u32 *p)
{
    s_cmd_count++;
    if (SASR_UNLIKELY(g_sasr_gx_rec)) record(cmd, p);
    switch (cmd) {
    case 0x20: s_cr = (u8)(p[0] & 31u); s_cg = (u8)((p[0] >> 5) & 31u); s_cb = (u8)((p[0] >> 10) & 31u); return;
    case 0x22:
        if (((s_teximage >> 30) & 3u) == 1u) break;
        s_raw_s = (s16)(p[0] & 0xFFFFu); s_raw_t = (s16)(p[0] >> 16);
        s_cur_s = s_raw_s; s_cur_t = s_raw_t;
        return;
    case 0x23: s_vx = (s16)(p[0] & 0xFFFFu); s_vy = (s16)(p[0] >> 16); s_vz = (s16)(p[1] & 0xFFFFu); add_vertex(); return;
    case 0x24:
        s_vx = ((s32)(p[0] << 22) >> 22) << 6; s_vy = ((s32)(p[0] << 12) >> 22) << 6; s_vz = ((s32)(p[0] << 2) >> 22) << 6;
        add_vertex();
        return;
    case 0x25: s_vx = (s16)(p[0] & 0xFFFFu); s_vy = (s16)(p[0] >> 16); add_vertex(); return;
    case 0x26: s_vx = (s16)(p[0] & 0xFFFFu); s_vz = (s16)(p[0] >> 16); add_vertex(); return;
    case 0x27: s_vy = (s16)(p[0] & 0xFFFFu); s_vz = (s16)(p[0] >> 16); add_vertex(); return;
    case 0x28:
        s_vx = (s16)(s_vx + ((s32)(p[0] << 22) >> 22));
        s_vy = (s16)(s_vy + ((s32)(p[0] << 12) >> 22));
        s_vz = (s16)(s_vz + ((s32)(p[0] << 2) >> 22));
        add_vertex();
        return;
    default: break;
    }
    exec_slow(cmd, p);
}

/* ------------------------------------------------------------------ FIFO / ports */
/* Packed FIFO: a word holding up to 4 command bytes, then each command's parameters in order. */
static u32 s_fifo_cmd;
static int s_fifo_need;
/* Direct ports: each store is one parameter of the command at that address. */
static u32 s_port_cmd, s_port_param[32];
static int s_port_n;

static int check_cmd(u32 cmd)
{
    if (cmd < 128 && k_valid[cmd]) return 1;
    sasr_log_once(0x6C00u + (cmd & 0xFFu), "GX: unknown command %02X", cmd);
    return 0;
}

static void drain_packed(void)
{
    while (s_ncmds > 0 && s_fifo_need == 0) {
        u32 cmd = s_pending_cmds & 0xFFu;
        s_pending_cmds >>= 8;
        s_ncmds--;
        if (cmd == 0 || !check_cmd(cmd)) continue;
        if (k_params[cmd] == 0) { exec(cmd, s_param); continue; }
        s_fifo_cmd = cmd; s_fifo_need = k_params[cmd]; s_nparam = 0;
    }
}

static inline void fifo_word(u32 word)
{
    if (s_fifo_need > 0) {
        s_param[s_nparam++] = word;
        if (--s_fifo_need == 0) { exec(s_fifo_cmd, s_param); drain_packed(); }
        return;
    }
    s_pending_cmds = word;
    s_ncmds = 4;
    drain_packed();
}

void sasr_gx_fifo_write(u32 word) { fifo_word(word); }

/* A GX FIFO DMA block straight from memory (4-byte aligned, little-endian words). The packed
 * stream is parsed in place: a command whose parameters lie inside the block gets them by pointer;
 * one whose parameters continue past the block's end leaves the parser state for the next write,
 * exactly as word-by-word writes would. */
void sasr_gx_fifo_write_block(const u8 *src, u32 count)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    const u32 *w = (const u32 *)(const void *)src;
    u32 i = 0;
    while (i < count) {
        if (s_fifo_need > 0) { fifo_word(w[i++]); continue; }
        u32 cw = w[i++];
        for (int k = 0; k < 4; k++, cw >>= 8) {
            u32 cmd = cw & 0xFFu;
            if (cmd == 0 || !check_cmd(cmd)) continue;
            u32 np = k_params[cmd];
            if (np == 0) { exec(cmd, s_param); continue; }
            if (np <= count - i) { exec(cmd, &w[i]); i += np; continue; }
            s_pending_cmds = cw >> 8; s_ncmds = 3 - k;
            s_fifo_cmd = cmd; s_fifo_need = (int)np; s_nparam = 0;
            break;
        }
    }
#else
    for (u32 i = 0; i < count; i++, src += 4) fifo_word((u32)src[0] | (u32)src[1] << 8 | (u32)src[2] << 16 | (u32)src[3] << 24);
#endif
}

void sasr_gx_port_write(u32 addr, u32 val)
{
    u32 cmd = (addr - 0x04000400u) >> 2;
    if (!check_cmd(cmd)) return;
    if (k_params[cmd] == 0) { exec(cmd, s_port_param); s_port_n = 0; return; }
    if (cmd != s_port_cmd) { s_port_cmd = cmd; s_port_n = 0; }
    s_port_param[s_port_n++] = val;
    if (s_port_n == k_params[cmd]) { exec(cmd, s_port_param); s_port_n = 0; }
}

void sasr_gx_reset(void)
{
    /* Headers only: the polygon / vertex arrays (several MB at the largest budget) are written before
     * they are read, and clearing them would commit every page. */
    for (int i = 0; i < 3; i++) memset(&s_frames[i], 0, offsetof(SasrGxFrame, poly));
    s_build = &s_frames[0]; s_pending = NULL; s_render = &s_frames[2];
    s_pending_cmds = 0; s_ncmds = 0; s_nparam = 0; s_fifo_need = 0; s_port_n = 0; s_port_cmd = 0;
    s_mtx_mode = 0;
    mtx_identity(s_proj); mtx_identity(s_pos); mtx_identity(s_vec); mtx_identity(s_tex);
    s_clip_dirty = 1;
    s_proj_sp = s_pos_sp = s_tex_sp = 0;
    s_prim_type = -1;
    s_vtx_count = 0;
}

u32 sasr_gx_read(u32 addr, int size)
{
    u32 off = addr & 0xFFFu, w = off & ~3u;
    u32 v = 0;
    if (w == 0x600) {
        v = (IO32(0x600) & 0xC0008000u) | (1u << 26) | (1u << 25) | ((u32)s_box_result << 1) |
            ((u32)(s_pos_sp & 31) << 8) | ((u32)(s_proj_sp & 1) << 13);
    } else if (w == 0x604) {
        /* The game sees the hardware's counters: capped at the DS RAM sizes with a larger budget. */
        u32 np = s_build->npoly < SASR_GX_HW_POLYS ? s_build->npoly : SASR_GX_HW_POLYS;
        u32 nv = s_vtx_count < SASR_GX_HW_VERTS ? s_vtx_count : SASR_GX_HW_VERTS;
        v = (np & 0xFFFu) | ((nv & 0x1FFFu) << 16);
    } else if (w >= 0x620 && w < 0x630) {
        v = (u32)s_pos_result[(w - 0x620) >> 2];
    } else if (w >= 0x630 && w < 0x636) {
        u32 i = (w - 0x630) >> 1;    /* 16-bit results, packed two per word */
        v = (u16)s_vec_result[i] | (i + 1 < 3 ? (u32)(u16)s_vec_result[i + 1] << 16 : 0);
        if (off & 2) v >>= 16;
        off &= ~2u;
    } else if (w >= 0x640 && w < 0x680) {
        update_clip();
        v = (u32)s_clip[(w - 0x640) >> 2];
    } else if (w >= 0x680 && w < 0x6A4) {
        u32 i = (w - 0x680) >> 2;
        v = (u32)s_vec[(i / 3) * 4 + i % 3];
    } else {
        sasr_log_once(addr & ~3u, "GX read %08X (returns 0)", addr);
    }
    v >>= (off & 3u) * 8u;
    return size == 4 ? v : size == 2 ? (v & 0xFFFFu) : (v & 0xFFu);
}

void sasr_gx_swap(void)
{
    if (!s_pending) return;
    s_render = s_pending;
    s_pending = NULL;
    s_swap_count++;
    if (g_sasr_gx_on_swap) g_sasr_gx_on_swap(s_render);
}

const SasrGxFrame *sasr_gx_render_frame(void) { return s_render; }
u64 sasr_gx_stat_commands(void) { return s_cmd_count; }
u64 sasr_gx_stat_swaps(void) { return s_swap_count; }

u32 sasr_gx_poly_count(void) { REC(GXR_MARK, NULL, 0); return s_build->npoly; }
const SasrGxPoly *sasr_gx_build_poly(u32 i) { return i < s_build->npoly ? &s_build->poly[i] : NULL; }

void sasr_gx_retag(u32 first, u8 tag)
{
    SasrGxFrame *F = s_build;
    REC(GXR_RETAG, &tag, 1);        /* from the last sasr_gx_poly_count() */
    for (u32 i = first; i < F->npoly; i++)
        if (!(F->poly[i].flags & GXP_SCREEN)) F->poly[i].flags |= tag;
}

int sasr_gx_add_native(SasrGxNative *n)
{
    SasrGxFrame *F = s_build;
    if (F->nnative >= SASR_GX_MAX_NATIVE) return 0;
    if (n->kind == SASR_GXN_RACER) {
        if (F->npose >= SASR_GX_MAX_POSE || n->nbone > SASR_GX_POSE_BONES) return 0;
        SasrGxPose *Q = &F->pose[n->pose = F->npose++];
        for (u32 b = 0; b < n->nbone; b++)
            for (int r = 0; r < 3; r++) for (int k = 0; k < 4; k++) Q->bone[b][4 * r + k] = (float)s_pos_stack[b][4 * k + r] / 4096.0f;
        for (int i = 0; i < 4; i++) {
            int on = (s_attr_latched >> i) & 1u;
            for (int k = 0; k < 3; k++) {
                Q->lvec[i][k] = s_light_vec[i][k];
                Q->lcol[i][k] = on ? (float)((s_light_col[i] >> (5 * k)) & 31u) / 31.0f : 0.0f;
            }
        }
    }
    n->at_poly = F->npoly;
    memcpy(n->vp, s_viewport, 4);
    for (int i = 0; i < 16; i++) n->proj[i] = (float)s_proj[i] / 4096.0f;
    F->native[F->nnative++] = *n;
    REC(GXR_NATIVE, n, sizeof *n);
    return 1;
}

int sasr_gx_replace_begin(void)
{
    if (s_build->nnative >= SASR_GX_MAX_NATIVE || s_build->npose >= SASR_GX_MAX_POSE) return 0;
    s_rep = (u8)(s_build->nnative + 1u);
    REC(GXR_REP_BEGIN, NULL, 0);
    return 1;
}
void sasr_gx_replace_end(void) { s_rep = 0; REC(GXR_REP_END, NULL, 0); }

u32 sasr_gx_param_count(u32 cmd) { return cmd < 128u ? k_params[cmd] : 0u; }

static GxState s_state_side;
void sasr_gx_side_begin(void) { REC(GXR_SIDE_BEGIN, NULL, 0); state_save(&s_state_side); }
void sasr_gx_side_command(u32 cmd, const u32 *p) { exec(cmd, p); s_cmd_count--; }
void sasr_gx_side_end(void) { state_load(&s_state_side); REC(GXR_SIDE_END, NULL, 0); }

/* ------------------------------------------------------------------ replay (gx_interp.c) */
static u32 s_replay_stat[5], s_replay_gxstat;
static u64 s_replay_cmds;

void sasr_gx_replay_begin(SasrGxFrame *out)
{
    state_save(&s_state1);
    memcpy(s_replay_stat, g_sasr_gx_stat, sizeof s_replay_stat);
    s_replay_gxstat = IO32(0x600);
    s_replay_cmds = s_cmd_count;
    g_sasr_gx_rec = 0;
    state_load(&s_state0);
    s_cap = NULL;
    s_vtx_count = 0; s_list_full = 0; s_frame_x = 4096; g_sasr_gx_tag = 0;
    s_build = out;
    begin_list(out);
}

void sasr_gx_replay_command(u32 cmd, const u32 *p) { exec(cmd, p); }

void sasr_gx_replay_projection(const s32 m[16], s32 xscale)
{
    memcpy(s_proj, m, sizeof(Mtx));
    s_proj_x = xscale;
    s_clip_dirty = 1;
}

void sasr_gx_replay_native(const SasrGxNative *n) { SasrGxNative c = *n; sasr_gx_add_native(&c); }

void sasr_gx_replay_end(const SasrGxFrame *like)
{
    s_build->swap_param = like->swap_param;
    s_build->frame_no = like->frame_no;
    s_build->xscale = s_frame_x;
    state_load(&s_state1);
    memcpy(g_sasr_gx_stat, s_replay_stat, sizeof s_replay_stat);
    IO32(0x600) = s_replay_gxstat;
    s_cmd_count = s_replay_cmds;
    g_sasr_gx_rec = 1;
}

