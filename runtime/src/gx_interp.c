/* Frame interpolation: the 3D list half way between two logic steps (see sasr/gx_interp.h and
 * docs/FRAME_INTERPOLATION.md).
 *
 * What a race list looks like (measured on 4 courses): every model starts with MTX_LOAD_4x3 of the
 * camera matrix V (bit for bit the NNS global one), then MTX_MULT_4x3 with its world transform,
 * MTX_SCALE, and the same again per joint, kept with MTX_STORE / RESTORE. So the list half way is
 * the same commands with
 *   V            -> V half way (eye and rotation separately: element-wise, a turning camera would
 *                   cut the corner by |world position| * angle^2 / 8, tens of units),
 *   world, joint -> half way between the same instance's matrices in the two lists,
 * and everything else (vertices, textures, lights, culling, clipping) follows from running it.
 * Matrices loaded that are not V are taken to world space first, so they follow the camera as well.
 *
 * Segments: the commands of one instance (key = its address), or, for what the game draws outside
 * its instances (snow, flares, trails), from one load of V to the next, matched by texture, vertex
 * count and the nearest position. Those lists are built by the CPU every frame, so their vertices
 * are interpolated too. A segment without a partner (just appeared, other LOD, teleported) is drawn
 * where it is now, seen by the camera half way. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/gx_interp.h"

#define NNS_GLB_CAM 0x027E00F0u     /* MtxFx43, view = (world / 8) * V */
#define MAX_WORDS (4u << 20)        /* a list longer than this is not interpolated */
#define MAX_SEG 2048
#define MAX_OPS 32768
#define MAX_PROJ 8
#define MAX_LERP_VTX 4096
#define CUT_EYE   25.0              /* camera cut: eye moved more than this (world / 8) in one step ... */
#define CUT_COS   0.87              /* ... or turned more than about 30 degrees */
#define JUMP      12.5              /* an object that moved more than this (100 world units) was put there */
#define ROT_COS   -0.35             /* rotations beyond ~110 degrees a step have no known direction */
#define TEX_STEP  (128 << 12)       /* texture matrix: larger steps (8 texels) are picture flips, not motion */
#define VTX_JUMP  1024              /* CPU-built vertices: larger steps are wrap-arounds */

int g_sasr_interp;
s64 g_sasr_interp_dump = -1;
int g_sasr_interp_log;
int g_sasr_interp_test;

typedef struct { u32 at; u8 cmd, mode; } Op;                 /* a matrix load / multiply; at = its parameters */
typedef struct {
    u32 key, occ;
    u32 at;                         /* first word */
    u32 op0, nop;
    u32 tex, nvtx;
    s32 pos[3]; u8 has_pos;         /* translation of its first world transform */
    u8 used;
} Seg;
typedef struct {
    u32 *w; u32 n, cap;
    Op op[MAX_OPS]; u32 nop;
    Seg seg[MAX_SEG]; u32 nseg;
    s32 proj[MAX_PROJ][16]; u32 nproj;
    s32 cam[12]; int ncam;          /* ncam > 1: the camera changed inside the list */
    u32 anim_ticks; int has_anim;
    u32 frame_no;
    int ok;
} Stream;

static Stream s_st[3];                /* the third for g_sasr_interp_test only */
static Stream *s_cur = &s_st[0], *s_prev = &s_st[1];
static int s_mode, s_side_mode;       /* matrix mode; that around a side sequence (sasr_gx_side_begin) */
static SasrGxFrame s_mid[SASR_INTERP_MAX];
static int s_mid_have[SASR_INTERP_MAX], s_nplan;      /* [i] 0: picture i is the older list itself */
static u32 s_mid_from, s_mid_to;
static int s_mid_ok;
static double s_t;                  /* the list being built: 0 = the older list, 1 = the new one */

/* Two pictures per step, the older list and the one half way (host, dumps). */
static int plan_half(float *t, int max) { (void)max; t[0] = 0.0f; t[1] = 0.5f; return 2; }
int (*g_sasr_interp_plan)(float *t, int max) = plan_half;

/* ------------------------------------------------------------------ recording */
static u32 *put(u32 head, u32 n)
{
    Stream *S = s_cur;
    if (!S->ok) return NULL;
    if (S->n + n + 1 > S->cap) {
        u32 cap = S->cap ? S->cap * 2 : 1u << 16;
        while (cap < S->n + n + 1) cap *= 2;
        u32 *w = cap <= MAX_WORDS ? realloc(S->w, cap * sizeof *w) : NULL;
        if (!w) { S->ok = 0; return NULL; }
        S->w = w; S->cap = cap;
    }
    u32 *p = S->w + S->n;
    p[0] = head | n << 8;
    S->n += n + 1;
    return p + 1;
}

static void seg_begin(u32 key)
{
    Stream *S = s_cur;
    if (S->nseg >= MAX_SEG) { S->ok = 0; return; }
    Seg *G = &S->seg[S->nseg++];
    memset(G, 0, sizeof *G);
    G->key = key; G->at = S->n; G->op0 = S->nop;
}

void sasr_gxr_list_begin(void)
{
    Stream *S = s_cur;
    S->n = S->nop = S->nseg = S->nproj = 0;
    S->ncam = S->has_anim = 0;
    S->ok = 1;
    s_mode = 0;
    seg_begin(0);
}

void sasr_gxr_command(u32 cmd, const u32 *p, u32 np)
{
    Stream *S = s_cur;
    if (!S->ok) return;
    Seg *G = &S->seg[S->nseg - 1];
    if (cmd >= 0x23 && cmd <= 0x28) G->nvtx++;
    else if (cmd >= 0x16 && cmd <= 0x1C) {
        if (s_mode == 2 && cmd == 0x17 && !G->key && G->nvtx && S->ncam && !memcmp(p, S->cam, sizeof S->cam)) {
            seg_begin(0);
            if (!S->ok) return;
            G = &S->seg[S->nseg - 1];
        }
        if (S->nop >= MAX_OPS) { S->ok = 0; return; }
        if (s_mode != 0) { S->op[S->nop++] = (Op){ S->n + 1, (u8)cmd, (u8)s_mode }; G->nop++; }
        if (s_mode == 2 && cmd == 0x19 && !G->has_pos) { memcpy(G->pos, p + 9, sizeof G->pos); G->has_pos = 1; }
    } else if (cmd == 0x2A) { if (!G->tex) G->tex = p[0]; }
    else if (cmd == 0x10) s_mode = (int)(p[0] & 3u);
    else if (cmd >= 0x70) return;                           /* tests: results for the game only */
    u32 *d = put(cmd, np);
    if (d) memcpy(d, p, np * 4u);
}

void sasr_gxr_projection(const s32 m[16], s32 xscale)
{
    Stream *S = s_cur;
    u32 *d = put(GXR_PROJ, 17);
    if (!d) return;
    memcpy(d, m, 64); d[16] = (u32)xscale;
    for (u32 i = 0; i < S->nproj; i++) if (!memcmp(S->proj[i], m, 64)) return;
    if (S->nproj < MAX_PROJ) memcpy(S->proj[S->nproj++], m, 64);
}

void sasr_gxr_event(u32 ev, const void *data, u32 bytes)
{
    u32 *d = put(ev, 1 + (bytes + 3) / 4);
    if (!d) return;
    d[0] = bytes;
    if (bytes) memcpy(d + 1, data, bytes);
    if (ev == GXR_SIDE_BEGIN) s_side_mode = s_mode;
    else if (ev == GXR_SIDE_END) s_mode = s_side_mode;
    if (ev == GXR_NATIVE) {
        const SasrGxNative *n = data;
        if (n->kind == SASR_GXN_TRACK) { s_cur->anim_ticks = n->anim_ticks; s_cur->has_anim = 1; }
    }
}

void sasr_interp_key(u32 key) { if (g_sasr_gx_rec && s_cur->ok) seg_begin(key); }

void sasr_interp_camera(void)
{
    if (!g_sasr_gx_rec) return;
    s32 m[12];
    for (u32 i = 0; i < 12; i++) m[i] = (s32)rd32a(NNS_GLB_CAM + 4u * i);
    if (s_cur->ncam && !memcmp(m, s_cur->cam, sizeof m)) return;
    s_cur->ncam++;
    memcpy(s_cur->cam, m, sizeof m);
}

/* ------------------------------------------------------------------ matrices */
/* Affine maps, rows as in the DS's 4x3 (row vectors), in units (fx / 4096). */
typedef struct { double r[3][3], t[3]; } Aff;

static void aff_from(const s32 *m, int cols, Aff *a)
{
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) a->r[i][j] = m[i * cols + j] / 4096.0;
    for (int j = 0; j < 3; j++) a->t[j] = m[3 * cols + j] / 4096.0;
}
static void aff_mul(const Aff *a, const Aff *b, Aff *o)      /* first a, then b */
{
    Aff q;
    for (int j = 0; j < 3; j++) {
        for (int i = 0; i < 3; i++) q.r[i][j] = a->r[i][0] * b->r[0][j] + a->r[i][1] * b->r[1][j] + a->r[i][2] * b->r[2][j];
        q.t[j] = a->t[0] * b->r[0][j] + a->t[1] * b->r[1][j] + a->t[2] * b->r[2][j] + b->t[j];
    }
    *o = q;
}
static int aff_inv(const Aff *a, Aff *o)
{
    const double (*m)[3] = a->r;
    double c0 = m[1][1] * m[2][2] - m[1][2] * m[2][1], c1 = m[1][2] * m[2][0] - m[1][0] * m[2][2],
           c2 = m[1][0] * m[2][1] - m[1][1] * m[2][0], det = m[0][0] * c0 + m[0][1] * c1 + m[0][2] * c2;
    if (fabs(det) < 1e-9) return 0;
    Aff q;
    q.r[0][0] = c0 / det; q.r[1][0] = c1 / det; q.r[2][0] = c2 / det;
    q.r[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) / det;
    q.r[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / det;
    q.r[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) / det;
    q.r[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / det;
    q.r[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) / det;
    q.r[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / det;
    for (int j = 0; j < 3; j++) q.t[j] = -(a->t[0] * q.r[0][j] + a->t[1] * q.r[1][j] + a->t[2] * q.r[2][j]);
    *o = q;
    return 1;
}
static double lerp(double a, double b) { return a + (b - a) * s_t; }
static s32 lerp_fx(s32 a, s32 b) { return s_t == 0.5 ? (s32)(((s64)a + b) / 2) : (s32)(a + llrint((double)((s64)b - a) * s_t)); }
/* At s_t between two rotations, row by row: directions and lengths (scale) separately, so a fast
 * spin does not shrink the object. Returns 0 (o = b) when they are too far apart. */
static int rot_half(const double a[3][3], const double b[3][3], double o[3][3])
{
    double q[3][3];
    for (int i = 0; i < 3; i++) {
        double la = sqrt(a[i][0] * a[i][0] + a[i][1] * a[i][1] + a[i][2] * a[i][2]);
        double lb = sqrt(b[i][0] * b[i][0] + b[i][1] * b[i][1] + b[i][2] * b[i][2]);
        if (la < 1e-6 || lb < 1e-6) { for (int j = 0; j < 3; j++) q[i][j] = lerp(a[i][j], b[i][j]); continue; }
        double dot = (a[i][0] * b[i][0] + a[i][1] * b[i][1] + a[i][2] * b[i][2]) / (la * lb);
        if (dot < ROT_COS) { memcpy(o, b, sizeof q); return 0; }
        double l = 0;
        for (int j = 0; j < 3; j++) { q[i][j] = lerp(a[i][j] / la, b[i][j] / lb); l += q[i][j] * q[i][j]; }
        l = lerp(la, lb) / sqrt(l);
        for (int j = 0; j < 3; j++) q[i][j] *= l;
    }
    memcpy(o, q, sizeof q);
    return 1;
}
static s32 fx(double v) { return (s32)lrint(v * 4096.0); }
static void aff_to(const Aff *a, u32 *m, int cols)
{
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) m[i * cols + j] = (u32)fx(a->r[i][j]);
    for (int j = 0; j < 3; j++) m[3 * cols + j] = (u32)fx(a->t[j]);
}

/* The camera half way. Returns 0 at a camera cut. */
static int camera_half(const s32 *a, const s32 *b, u32 mid[12], Aff *Va_inv, Aff *Vb_inv, Aff *Vm)
{
    Aff A, B;
    aff_from(a, 3, &A); aff_from(b, 3, &B);
    if (!aff_inv(&A, Va_inv) || !aff_inv(&B, Vb_inv)) return 0;
    if (!memcmp(a, b, 48)) { memcpy(mid, b, 48); *Vm = B; return 1; }
    double d = 0, eye[3];
    for (int j = 0; j < 3; j++) {
        double e = Vb_inv->t[j] - Va_inv->t[j];             /* the inverse's translation = the eye */
        d += e * e;
        eye[j] = lerp(Va_inv->t[j], Vb_inv->t[j]);
    }
    if (d > CUT_EYE * CUT_EYE) return 0;
    for (int j = 0; j < 3; j++) {                           /* columns = the camera's axes in the world */
        double c = A.r[0][j] * B.r[0][j] + A.r[1][j] * B.r[1][j] + A.r[2][j] * B.r[2][j];
        if (c < CUT_COS) return 0;
    }
    rot_half((const double (*)[3])A.r, (const double (*)[3])B.r, Vm->r);
    /* Translation from the rounded rotation, as the game's LookAt does: the eye stays in place. */
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) Vm->r[i][j] = fx(Vm->r[i][j]) / 4096.0;
    for (int j = 0; j < 3; j++) Vm->t[j] = -(eye[0] * Vm->r[0][j] + eye[1] * Vm->r[1][j] + eye[2] * Vm->r[2][j]);
    aff_to(Vm, mid, 3);
    return 1;
}

/* ------------------------------------------------------------------ matching segments */
#define HASH 4096u
static u16 s_hash[HASH];            /* prev segment + 1 */
static u32 hash_of(u32 key, u32 occ) { u32 h = (key ^ occ * 0x9E3779B1u) * 2654435761u; return h >> 20; }

/* Numbers a stream's draws of the same key, and enters them in the table. */
static void index_segments(Stream *S)
{
    memset(s_hash, 0, sizeof s_hash);
    for (u32 i = 0; i < S->nseg; i++) {
        Seg *G = &S->seg[i];
        G->used = 0; G->occ = 0;
        if (!G->key) continue;
        for (;;) {
            u32 h = hash_of(G->key, G->occ);
            int again = 0;
            while (s_hash[h]) {
                Seg *O = &S->seg[s_hash[h] - 1];
                if (O->key == G->key && O->occ == G->occ) { again = 1; break; }
                h = (h + 1) & (HASH - 1);
            }
            if (!again) { s_hash[h] = (u16)(i + 1); break; }
            G->occ++;
        }
    }
}

static double pos_dist2(const Seg *a, const Seg *b)
{
    double d = 0;
    for (int j = 0; j < 3; j++) { double e = (a->pos[j] - (double)b->pos[j]) / 4096.0; d += e * e; }
    return d;
}

static Seg *partner(Stream *P, const Seg *G)
{
    if (G->key) {
        u32 h = hash_of(G->key, G->occ);
        for (; s_hash[h]; h = (h + 1) & (HASH - 1)) {
            Seg *O = &P->seg[s_hash[h] - 1];
            if (O->key == G->key && O->occ == G->occ)
                return G->has_pos && O->has_pos && pos_dist2(G, O) > JUMP * JUMP ? NULL : O;
        }
        return NULL;
    }
    if (!G->nvtx || !G->has_pos) return NULL;
    Seg *best = NULL;
    double bd = JUMP * JUMP;
    for (u32 i = 0; i < P->nseg; i++) {
        Seg *O = &P->seg[i];
        if (O->key || O->used || !O->has_pos || O->tex != G->tex || O->nvtx != G->nvtx || O->nop != G->nop) continue;
        double d = pos_dist2(G, O);
        if (d <= bd) { bd = d; best = O; }
    }
    if (best) best->used = 1;
    return best;
}

/* ------------------------------------------------------------------ CPU-built vertices */
static s16 s_va[MAX_LERP_VTX][3], s_vb[MAX_LERP_VTX][3];

/* A segment's vertex positions, all formats (relative ones summed up). */
static u32 seg_vertices(const Stream *S, const Seg *G, s16 (*v)[3])
{
    u32 end = G + 1 < S->seg + S->nseg ? G[1].at : S->n, n = 0;
    s32 x = 0, y = 0, z = 0;
    for (u32 i = G->at; i < end && n < MAX_LERP_VTX;) {
        u32 cmd = S->w[i] & 255u, np = S->w[i] >> 8;
        const u32 *p = &S->w[i + 1];
        i += np + 1;
        switch (cmd) {
        case 0x23: x = (s16)p[0]; y = (s16)(p[0] >> 16); z = (s16)p[1]; break;
        case 0x24: x = ((s32)(p[0] << 22) >> 22) * 64; y = ((s32)(p[0] << 12) >> 22) * 64; z = ((s32)(p[0] << 2) >> 22) * 64; break;
        case 0x25: x = (s16)p[0]; y = (s16)(p[0] >> 16); break;
        case 0x26: x = (s16)p[0]; z = (s16)(p[0] >> 16); break;
        case 0x27: y = (s16)p[0]; z = (s16)(p[0] >> 16); break;
        case 0x28: x = (s16)(x + ((s32)(p[0] << 22) >> 22)); y = (s16)(y + ((s32)(p[0] << 12) >> 22)); z = (s16)(z + ((s32)(p[0] << 2) >> 22)); break;
        default: continue;
        }
        v[n][0] = (s16)x; v[n][1] = (s16)y; v[n][2] = (s16)z; n++;
    }
    return n;
}

/* s_vb = the positions half way. Snow wraps around in a box that moves with the camera: a vertex
 * that jumped moves like the others did. */
static u32 vertices_half(const Seg *P, const Seg *G)
{
    if (G->nvtx > MAX_LERP_VTX) return 0;
    u32 n = seg_vertices(s_cur, G, s_vb);
    if (seg_vertices(s_prev, P, s_va) != n) return 0;
    s64 sum[3] = { 0, 0, 0 }, good = 0;
    for (u32 i = 0; i < n; i++) {
        s32 d[3] = { s_vb[i][0] - s_va[i][0], s_vb[i][1] - s_va[i][1], s_vb[i][2] - s_va[i][2] };
        if (abs(d[0]) > VTX_JUMP || abs(d[1]) > VTX_JUMP || abs(d[2]) > VTX_JUMP) continue;
        for (int j = 0; j < 3; j++) sum[j] += d[j];
        good++;
    }
    if (!good) return 0;
    for (u32 i = 0; i < n; i++) {
        s32 d[3] = { s_vb[i][0] - s_va[i][0], s_vb[i][1] - s_va[i][1], s_vb[i][2] - s_va[i][2] };
        if (abs(d[0]) > VTX_JUMP || abs(d[1]) > VTX_JUMP || abs(d[2]) > VTX_JUMP)
            for (int j = 0; j < 3; j++) d[j] = (s32)(sum[j] / good);
        for (int j = 0; j < 3; j++) s_vb[i][j] = (s16)(s_vb[i][j] - (s_t == 0.5 ? d[j] / 2 : (s32)lrint(d[j] * (1.0 - s_t))));
    }
    return n;
}

/* ------------------------------------------------------------------ the list half way */
static u32 s_nmatch, s_nseg, s_nlist, s_ncut, s_nmid;
static double s_ms;

/* A joint or world transform half way between two lists. */
static void mult_half(u32 cmd, const u32 *a, const u32 *b, u32 *o)
{
    const s32 *sa = (const s32 *)a, *sb = (const s32 *)b;
    if (cmd == 0x1B || cmd == 0x1C) { for (int i = 0; i < 3; i++) o[i] = (u32)lerp_fx(sa[i], sb[i]); return; }
    int cols = cmd == 0x18 ? 4 : 3, has_t = cmd != 0x1A;
    Aff A, B, M;
    s32 ta[12], tb[12];
    if (!has_t) {
        memset(ta, 0, sizeof ta); memset(tb, 0, sizeof tb);
        memcpy(ta, sa, 36); memcpy(tb, sb, 36);
        sa = ta; sb = tb;
    }
    aff_from(sa, cols, &A); aff_from(sb, cols, &B);
    rot_half((const double (*)[3])A.r, (const double (*)[3])B.r, M.r);
    for (int j = 0; j < 3; j++) M.t[j] = lerp(A.t[j], B.t[j]);
    u32 q[16];
    memcpy(q, sb, (cols == 4 ? 16u : 12u) * 4u);
    aff_to(&M, q, cols);
    memcpy(o, q, (cmd == 0x18 ? 16u : has_t ? 12u : 9u) * 4u);
}

/* A texture matrix half way: scrolling yes, flipbook steps no. */
static void tex_half(const u32 *a, const u32 *b, u32 *o, u32 np)
{
    for (u32 i = 0; i < np; i++) if (llabs((s64)(s32)b[i] - (s32)a[i]) > TEX_STEP) { memcpy(o, b, np * 4u); return; }
    for (u32 i = 0; i < np; i++) o[i] = (u32)lerp_fx((s32)a[i], (s32)b[i]);
}

static Seg *s_part[MAX_SEG];         /* partner of each of s_cur's segments */
static void match_segments(void)
{
    static u16 prev_hash[HASH];
    index_segments(s_prev);
    memcpy(prev_hash, s_hash, sizeof s_hash);       /* s_cur's own numbering, without touching the table */
    index_segments(s_cur);
    memcpy(s_hash, prev_hash, sizeof s_hash);
    for (u32 i = 0; i < s_cur->nseg; i++) s_part[i] = partner(s_prev, &s_cur->seg[i]);
}

/* The places of the objects that cast, on the way from the list before. */
static void places_half(const SasrGxMeshPlace *b, u32 n)
{
    static SasrGxMeshPlace o[SASR_GX_MESH_PLACES];
    const SasrGxMeshPlace *a = NULL;
    u32 na = 0;
    for (u32 i = 0; i < s_prev->n; i += (s_prev->w[i] >> 8) + 1)
        if ((s_prev->w[i] & 255u) == GXR_MESH_PLACES) { na = s_prev->w[i + 1] / sizeof *a; a = (const void *)&s_prev->w[i + 2]; }
    memcpy(o, b, n * sizeof *o);
    for (u32 i = 0, k = 0; i < n; i++) {
        u32 q = 0;
        while (q < na && a[(k + q) % na].id != b[i].id) q++;        /* mostly the same order */
        if (q == na) continue;
        k = (k + q) % na;
        const SasrGxMeshPlace *A = &a[k++];
        double d = 0;
        for (int j = 0; j < 3; j++) d += (A->t[j] - b[i].t[j]) * (A->t[j] - b[i].t[j]);
        if (A->model != b[i].model || d > JUMP * JUMP) continue;
        for (int j = 0; j < 3; j++) o[i].t[j] = (float)lerp(A->t[j], b[i].t[j]);
        for (int j = 0; j < 9; j++) o[i].r[j] = (float)lerp(A->r[j], b[i].r[j]);
    }
    sasr_gx_mesh_places(o, n);
}

static int build_mid(SasrGxFrame *out)
{
    static SasrGxMeshRegion reg[64];
    static float up[3];
    static u8 cls[256];
    const Stream *S = s_cur;
    Aff Ai, Bi, Vm, D;
    u32 vmid[12];
    if (!camera_half(s_prev->cam, S->cam, vmid, &Ai, &Bi, &Vm)) { s_ncut++; return 0; }
    aff_mul(&Bi, &Vm, &D);                                  /* view now -> view half way */
    sasr_gx_replay_begin(out);
    s_mode = 0;
    u32 seg = 0, k = 0, mark = 0, nv = 0, iv = 0;
    const Seg *G = NULL, *P = NULL;
    int persp = 0;
    u32 o[16];
    for (u32 i = 0; i < S->n;) {
        while (seg < S->nseg && S->seg[seg].at <= i) {
            P = s_part[seg];
            G = &S->seg[seg++];
            k = 0; iv = 0;
            nv = P && !G->key ? vertices_half(P, G) : 0;
            if (G->nvtx) { s_nseg++; s_nmatch += P != NULL; }
            if (g_sasr_interp_log == 2 && G->key) SLOG_I("track %u %08X %.3f %.3f %.3f cam %d %d %d", s_cur->frame_no, G->key, G->pos[0] / 4096.0, G->pos[1] / 4096.0, G->pos[2] / 4096.0, S->cam[9], S->cam[10], S->cam[11]);
            if (g_sasr_interp_log == 1 && G->nvtx && (!P || P->nop != G->nop)) {     /* debug: every list, what does not fit */
                Seg *O = NULL;
                for (u32 q = 0; q < s_prev->nseg; q++) if (G->key && s_prev->seg[q].key == G->key && s_prev->seg[q].occ == G->occ) O = &s_prev->seg[q];
                SLOG_I("interp: list %u key %08X.%u ops %u vtx %u tex %08X pos %.2f %.2f %.2f: %s, before: ops %u pos %.2f %.2f %.2f", s_cur->frame_no,
                       G->key, G->occ, G->nop, G->nvtx, G->tex, G->pos[0] / 4096.0, G->pos[1] / 4096.0, G->pos[2] / 4096.0, P ? "other joints" : "no partner",
                       O ? O->nop : 0, O ? O->pos[0] / 4096.0 : 0.0, O ? O->pos[1] / 4096.0 : 0.0, O ? O->pos[2] / 4096.0 : 0.0);
            }
        }
        u32 cmd = S->w[i] & 255u, np = S->w[i] >> 8;
        const u32 *p = &S->w[i + 1];
        i += np + 1;
        if (cmd >= 0x23 && cmd <= 0x28 && nv) {
            if (iv < nv) {
                o[0] = (u32)(u16)s_vb[iv][0] | (u32)(u16)s_vb[iv][1] << 16; o[1] = (u16)s_vb[iv][2];
                iv++;
                sasr_gx_replay_command(0x23, o);
            }
            continue;
        }
        if (cmd < 0x16 || (cmd > 0x1C && cmd < 0x80)) { sasr_gx_replay_command(cmd, p); if (cmd == 0x10) s_mode = (int)(p[0] & 3u); continue; }
        if (cmd <= 0x1C) {
            if (s_mode == 0) { sasr_gx_replay_command(cmd, p); continue; }
            /* The same command of the partner: the whole sequence must agree, else only the first
             * multiplication (the object's place; the joints of another LOD differ). */
            const u32 *a = NULL;
            if (P && k < P->nop) {
                const Op *O = &s_prev->op[P->op0 + k];
                const Op *C = &S->op[G->op0 + k];
                if (O->cmd == cmd && O->mode == C->mode && (P->nop == G->nop || k < 3)) a = &s_prev->w[O->at];
                else if (P->nop == G->nop) P = NULL;
            }
            k++;
            if (s_mode == 3) {
                if (!a) { sasr_gx_replay_command(cmd, p); continue; }
                tex_half(a, p, o, np);
            } else if (cmd == 0x16 || cmd == 0x17) {
                if (!persp || !S->ncam) { sasr_gx_replay_command(cmd, p); continue; }
                int cols = cmd == 0x16 ? 4 : 3;
                memcpy(o, p, np * 4u);
                if (cmd == 0x17 && !memcmp(p, S->cam, 48)) memcpy(o, vmid, 48);
                else {
                    Aff M, W, Wa;
                    aff_from((const s32 *)p, cols, &M);
                    aff_mul(&M, &Bi, &W);
                    if (a) {
                        aff_from((const s32 *)a, cols, &M);
                        aff_mul(&M, &Ai, &Wa);
                        double d = 0;
                        for (int j = 0; j < 3; j++) d += (W.t[j] - Wa.t[j]) * (W.t[j] - Wa.t[j]);
                        if (d <= JUMP * JUMP) {
                            rot_half((const double (*)[3])Wa.r, (const double (*)[3])W.r, W.r);
                            for (int j = 0; j < 3; j++) W.t[j] = lerp(Wa.t[j], W.t[j]);
                        }
                    }
                    aff_mul(&W, &Vm, &M);
                    aff_to(&M, o, cols);
                }
            } else {
                if (!a || !persp) { sasr_gx_replay_command(cmd, p); continue; }
                if (!memcmp(a, p, np * 4u)) memcpy(o, p, np * 4u);      /* not moving: the same bits */
                else mult_half(cmd, a, p, o);
            }
            sasr_gx_replay_command(cmd, o);
            continue;
        }
        const void *d = p + 1;
        u32 bytes = cmd == GXR_PROJ ? 0 : p[0];
        switch (cmd) {
        case GXR_PROJ: {
            s32 m[16];
            memcpy(m, p, sizeof m);
            persp = m[15] == 0;
            /* Same depth range in the list before = the same camera: its field of view half way. */
            for (u32 q = 0; persp && q < s_prev->nproj; q++) {
                const s32 *a = s_prev->proj[q];
                if (a[15] || a[10] != m[10] || a[14] != m[14] || abs(a[5] - m[5]) > m[5] / 8) continue;
                m[0] = lerp_fx(a[0], m[0]); m[5] = lerp_fx(a[5], m[5]);
                break;
            }
            sasr_gx_replay_projection(m, (s32)p[16]);
            break;
        }
        case GXR_TAG: g_sasr_gx_tag = *(const u8 *)d; break;
        case GXR_MESH_BEGIN: sasr_gx_mesh_begin(((const u32 *)d)[0], ((const u32 *)d)[1]); break;
        case GXR_MESH_FILTER: {
            u32 n = bytes / sizeof reg[0];
            if (n > 64) n = 64;
            memcpy(reg, d, n * sizeof reg[0]);
            for (u32 q = 0; q < n; q++) {                   /* view space: spheres and planes */
                float c[3], pl[3];
                for (int j = 0; j < 3; j++) {
                    c[j] = (float)(reg[q].c[0] * D.r[0][j] + reg[q].c[1] * D.r[1][j] + reg[q].c[2] * D.r[2][j] + D.t[j]);
                    pl[j] = (float)(reg[q].plane[0] * D.r[0][j] + reg[q].plane[1] * D.r[1][j] + reg[q].plane[2] * D.r[2][j]);
                }
                memcpy(reg[q].c, c, sizeof c); memcpy(reg[q].plane, pl, sizeof pl);
                reg[q].plane[3] += (float)(pl[0] * D.t[0] + pl[1] * D.t[1] + pl[2] * D.t[2]);
            }
            sasr_gx_mesh_filter(reg, (int)n);
            break;
        }
        case GXR_MESH_CASTS: {
            const float *u = d;
            for (int j = 0; j < 3; j++) up[j] = (float)(u[0] * D.r[0][j] + u[1] * D.r[1][j] + u[2] * D.r[2][j]);
            sasr_gx_mesh_casts(up);
            break;
        }
        case GXR_MESH_END:
            if (bytes > sizeof cls) bytes = sizeof cls;
            memcpy(cls, d, bytes);
            sasr_gx_mesh_end(bytes ? cls : NULL, (int)bytes);
            break;
        case GXR_MESH_PLACES: places_half(d, bytes / (u32)sizeof(SasrGxMeshPlace)); break;
        case GXR_NATIVE: {
            SasrGxNative n;
            memcpy(&n, d, sizeof n);
            float m[16];
            memcpy(m, n.world_to_view, sizeof m);
            for (int r = 0; r < 4; r++)
                for (int j = 0; j < 3; j++)
                    n.world_to_view[r * 4 + j] = (float)(m[r * 4] * D.r[0][j] + m[r * 4 + 1] * D.r[1][j] + m[r * 4 + 2] * D.r[2][j] + (r == 3 ? D.t[j] : 0.0));
            if (n.kind == SASR_GXN_TRACK && s_prev->has_anim && n.anim_ticks == s_prev->anim_ticks + (g_sasr_interp_test ? 2u : 1u)) {
                n.anim_ticks = s_prev->anim_ticks + (g_sasr_interp_test ? 1u : 0u); n.anim_frac = g_sasr_interp_test ? 0.0f : (float)s_t;
            }
            sasr_gx_replay_native(&n);
            break;
        }
        case GXR_MARK: mark = sasr_gx_poly_count(); break;
        case GXR_RETAG: sasr_gx_retag(mark, *(const u8 *)d); break;
        case GXR_REP_BEGIN: sasr_gx_replace_begin(); break;
        case GXR_REP_END: sasr_gx_replace_end(); break;
        case GXR_SIDE_BEGIN: s_side_mode = s_mode; sasr_gx_side_begin(); break;
        case GXR_SIDE_END: sasr_gx_side_end(); s_mode = s_side_mode; break;
        default: break;
        }
    }
    return 1;
}

static void dump_stream(const Stream *S)
{
    SLOG_I("interp: list %u, %u words, %u matrices, camera eye changes %d", S->frame_no, S->n, S->nop, S->ncam);
    for (u32 i = 0; i < S->nseg; i++) {
        const Seg *G = &S->seg[i];
        if (G->nvtx) SLOG_I("  seg %3u key %08X.%u ops %3u vtx %4u tex %08X pos %.2f %.2f %.2f", i, G->key, G->occ, G->nop, G->nvtx, G->tex,
                            G->pos[0] / 4096.0, G->pos[1] / 4096.0, G->pos[2] / 4096.0);
    }
}

double sasr_host_ms(void);

void sasr_gxr_list_end(const SasrGxFrame *done)
{
    s_cur->frame_no = done->frame_no;
    s_mid_ok = 0;
    if (!s_cur->ncam) s_cur->ok = 0;                        /* no scene in it */
    if (s_cur->ok && s_prev->ok && s_cur->ncam == 1 && s_prev->ncam == 1 && s_prev->frame_no + (g_sasr_interp_test ? 2u : 1u) == s_cur->frame_no) {
        double t0 = g_sasr_interp_log > 0 ? sasr_host_ms() : 0.0;
        s_nlist++;
        float t[SASR_INTERP_MAX];
        s_nplan = g_sasr_interp_plan(t, SASR_INTERP_MAX);
        if (s_nplan > 0) match_segments();
        for (int i = 0; i < s_nplan; i++) {
            s_mid_have[i] = t[i] > 0.0f;
            s_t = t[i];
            if (s_mid_have[i] && !build_mid(&s_mid[i])) { s_nplan = 0; break; }     /* camera cut */
            if (s_mid_have[i]) sasr_gx_replay_end(done);
        }
        if (s_nplan > 0) {
            s_mid_from = done->frame_no - 1u; s_mid_to = done->frame_no;
            s_mid_ok = 1;
            s_nmid++;
        }
        if (g_sasr_interp_log > 0) s_ms += sasr_host_ms() - t0;
        if (g_sasr_interp_log > 0 && s_nlist >= (u32)g_sasr_interp_log) {
            SLOG_I("interp: %u lists, %u half way, %u camera cuts, %.1f of %.1f draws matched, %.2f ms per list, %u KB",
                   s_nlist, s_nmid, s_ncut, (double)s_nmatch / s_nlist, (double)s_nseg / s_nlist, s_ms / s_nlist, s_cur->n / 256u);
            s_nlist = s_nmid = s_ncut = s_nmatch = s_nseg = 0; s_ms = 0;
        }
    }
    if ((s64)done->frame_no == g_sasr_interp_dump) dump_stream(s_cur);
    if (g_sasr_interp_test) {
        static Stream *between = &s_st[2];
        Stream *t = s_prev; s_prev = between; between = s_cur; s_cur = t;
    } else { Stream *t = s_cur; s_cur = s_prev; s_prev = t; }
}

int sasr_gx_mid_count(u32 from, u32 to) { return s_mid_ok && s_mid_from == from && s_mid_to == to ? s_nplan : 0; }
const SasrGxFrame *sasr_gx_mid_frame(int i) { return s_mid_have[i] ? &s_mid[i] : NULL; }
