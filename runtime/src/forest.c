/* Sumo Forest model loader (sasr/forest.h; format docs/APK_FOREST_FORMAT.md, reference parser
 * scripts/apkgfx/forest.py). Every offset read from the file is bounds-checked: a damaged or
 * unexpected file fails the load (the DS model is used) instead of crashing. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "sasr/runtime.h"
#include "sasr/forest.h"
#include "sasr/inflate.h"
#include "sasr/apk.h"

typedef struct {
    const u8 *d; u32 n;     /* whole sif */
    u32 b;                  /* forest base */
    const u8 *g; u32 gn;    /* sig from this forest's sig_off */
    int bad;
} Rd;

static u32 r32(Rd *r, u32 o)
{
    u32 a = r->b + o;
    if (a < r->b || a + 4 > r->n) { r->bad = 1; return 0; }
    return (u32)r->d[a] | (u32)r->d[a + 1] << 8 | (u32)r->d[a + 2] << 16 | (u32)r->d[a + 3] << 24;
}
static u16 r16(Rd *r, u32 o)
{
    u32 a = r->b + o;
    if (a < r->b || a + 2 > r->n) { r->bad = 1; return 0; }
    return (u16)(r->d[a] | r->d[a + 1] << 8);
}
static float rf(Rd *r, u32 o) { u32 v = r32(r, o); float f; memcpy(&f, &v, 4); return f; }
static const u8 *gptr(Rd *r, u32 o, u32 n)
{
    if (o > r->gn || n > r->gn - o) { r->bad = 1; return NULL; }
    return r->g + o;
}
static const char *rstr(Rd *r, u32 o)
{
    if (!o) return "";
    u32 a = r->b + o;
    if (a < r->b || a >= r->n) return "";
    for (u32 i = a; i < r->n && i < a + 64; i++) if (!r->d[i]) return (const char *)r->d + a;
    return "";
}

/* 'COMP' + u32 size + zlib -> inflated buffer (the input is freed when replaced). */
static u8 *unwrap(u8 *d, u32 *n)
{
    if (*n < 10 || memcmp(d, "COMP", 4)) return d;
    u32 size = d[4] | d[5] << 8 | d[6] << 16 | (u32)d[7] << 24;
    u8 *o = size && size < 0x10000000u ? malloc(size) : NULL;
    size_t got = o ? sasr_zlib_inflate(d + 8, *n - 8, o, size) : (size_t)-1;
    free(d);
    if (got != size) { free(o); return NULL; }
    *n = size;
    return o;
}

/* ------------------------------------------------------------------ growable arrays */
typedef struct { void *p; u32 n, cap; size_t esz; } Arr;
static void *arr_add(Arr *a, u32 count)
{
    if (a->n + count > a->cap) {
        u32 c = a->cap ? a->cap : 256;
        while (c < a->n + count) c *= 2;
        void *p = realloc(a->p, c * a->esz);
        if (!p) return NULL;
        a->p = p; a->cap = c;
    }
    void *r = (u8 *)a->p + a->n * a->esz;
    a->n += count;
    return r;
}

/* ------------------------------------------------------------------ math (3x4 affine, column vectors) */
typedef struct { float m[3][4]; } Aff;
static Aff trs(const float t[3], const float q[4], const float s[3])
{
    float x = q[0], y = q[1], z = q[2], w = q[3];
    float r[3][3] = {
        { 1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w) },
        { 2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w) },
        { 2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y) },
    };
    Aff a;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) a.m[i][j] = r[i][j] * s[j];
        a.m[i][3] = t[i];
    }
    return a;
}
static Aff aff_mul(const Aff *a, const Aff *b)
{
    Aff o;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 4; j++) {
            float v = a->m[i][0] * b->m[0][j] + a->m[i][1] * b->m[1][j] + a->m[i][2] * b->m[2][j];
            o.m[i][j] = j == 3 ? v + a->m[i][3] : v;
        }
    }
    return o;
}

static Aff aff_inv(const Aff *a)
{
    const float (*m)[4] = a->m;
    double c00 = m[1][1] * m[2][2] - m[1][2] * m[2][1], c01 = m[1][2] * m[2][0] - m[1][0] * m[2][2], c02 = m[1][0] * m[2][1] - m[1][1] * m[2][0];
    double det = m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02;
    Aff o;
    memset(&o, 0, sizeof o);
    if (fabs(det) < 1e-20) { o.m[0][0] = o.m[1][1] = o.m[2][2] = 1.0f; return o; }
    double id = 1.0 / det;
    double r[3][3] = {
        { c00 * id, (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * id, (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * id },
        { c01 * id, (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * id, (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * id },
        { c02 * id, (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * id, (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * id },
    };
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) o.m[i][j] = (float)r[i][j];
        o.m[i][3] = (float)-(r[i][0] * m[0][3] + r[i][1] * m[1][3] + r[i][2] * m[2][3]);
    }
    return o;
}

/* ------------------------------------------------------------------ parse */
typedef struct {
    Rd r;
    SasrForestModel *M;
    Arr tex, vtx, idx, prim, lod, names, obj, node, anim, uvx;
    int uvx0;                /* this tree's texture transforms: uvx [uvx0, uvx0 + nuvx) */
    u32 nuvx;
    s16 cur_obj;             /* object of the branch being flattened */
    s16 cur_node;            /* moving node of the branch being flattened, -1 = static */
    s16 cur_face;            /* its Ctx.face index, -1 = it does not turn to the camera */
    Arr face;
    u32 *tex_off;            /* resource offset of each texture (forest-relative, this forest only) */
    int tex_base;            /* first texture of this forest */
    int tree;
    int only_tree;           /* racers: the tree to keep, with its skeleton; -1 = all, static */
    Arr skin;
    u16 cur_branch;
    u32 cur_mesh;            /* mesh of the primitive being flattened (bone table) */
} Ctx;

static int find_tex(Ctx *c, u32 res)
{
    for (int i = c->tex_base; i < (int)c->tex.n; i++) if (c->tex_off[i] == res) return i;
    return -1;
}

u32 sasr_sthash(const char *s)
{
    u32 h = 0;
    for (; *s; s++) {
        h += (u32)(s32)(signed char)*s;
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}

static void unit_s8(const float v[3], s8 o[4])
{
    float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    for (int k = 0; k < 3; k++) o[k] = (s8)lrintf(l > 0.0f ? v[k] * 127.0f / l : k == 1 ? 127.0f : 0.0f);
    o[3] = 0;
}

/* Bones and normals of a racer's primitive. Skinned streams (flag 0x200) keep positions, normals,
 * 4 weights and 4 bone indices per vertex in the sif, in the tree's default pose (checked on all 13
 * racers: the inverse bind matrices are the inverse default pose); the bones' branches are in the
 * mesh (+0x18 count, +0x1C u32 table). Others hang on their branch. Fills p (count x 3) if skinned. */
static int add_skin(Ctx *c, u32 so, u32 count, u32 fl, const Aff *W, float *p, const u8 *vd, u32 stride)
{
    Rd *r = &c->r;
    SasrFoSkin *S = arr_add(&c->skin, count);
    if (!S) { r->bad = 1; return 0; }
    if (!(fl & 0x200)) {
        for (u32 i = 0; i < count; i++) {
            float n[3] = { 0, 0, 0 }, w[3];
            if (fl & 2) memcpy(n, vd + i * stride + 12, 12);
            for (int k = 0; k < 3; k++) w[k] = W->m[k][0] * n[0] + W->m[k][1] * n[1] + W->m[k][2] * n[2];
            unit_s8(w, S[i].n);
            memset(S[i].b, 0, 4); memset(S[i].w, 0, 4);
            S[i].b[0] = (u8)c->cur_branch; S[i].w[0] = 255;
        }
        return 1;
    }
    u32 po = r32(r, so + 0x14), wo = r32(r, so + 0x18), bo = r32(r, so + 0x1C), ps = (fl & 2) ? 0x20u : 0x10u;
    u32 nb = r32(r, c->cur_mesh + 0x18), bt = r32(r, c->cur_mesh + 0x1C);
    r32(r, po + (count - 1) * ps + ps - 4); r32(r, wo + (count - 1) * 16 + 12); r32(r, bo + (count - 1) * 4);
    if (r->bad || !po || !wo || !bo || !bt) { r->bad = 1; return 0; }
    for (u32 i = 0; i < count; i++) {
        float n[3] = { 0, 0, 0 }, w[4], sum = 0.0f;
        for (u32 k = 0; k < 3; k++) { p[3 * i + k] = rf(r, po + i * ps + 4 * k); if (fl & 2) n[k] = rf(r, po + i * ps + 16 + 4 * k); }
        unit_s8(n, S[i].n);
        for (u32 k = 0; k < 4; k++) { w[k] = rf(r, wo + 16 * i + 4 * k); if (!(w[k] > 0.0f)) w[k] = 0.0f; sum += w[k]; }
        int left = 255, top = 0;
        for (int k = 0; k < 4; k++) {
            u32 b = r->d[r->b + bo + 4 * i + (u32)k];
            S[i].b[k] = 0;
            if (w[k] > 0.0f) {
                u32 br = b < nb ? r32(r, bt + 4 * b) : ~0u;
                if (br > 255u) { r->bad = 1; return 0; }
                S[i].b[k] = (u8)br;
            }
            S[i].w[k] = sum > 0.0f ? (u8)lrintf(w[k] / sum * 255.0f) : k ? 0 : 255;
            left -= S[i].w[k];
            if (S[i].w[k] > S[i].w[top]) top = k;
        }
        S[i].w[top] = (u8)(S[i].w[top] + left);
    }
    return 1;
}

static void add_prim(Ctx *c, u32 po, u32 mi, const Aff *W, s16 lod, u8 entry, const char *branch)
{
    Rd *r = &c->r;
    u32 mat = r32(r, po + 0x88), nidx = r32(r, po + 0x8C), io = r32(r, po + 0x90), so = r32(r, po + 0x98);
    if (r->bad || !so || nidx < 3) return;
    u32 stride = r16(r, so + 8), count = r32(r, so + 0xC), data = r32(r, so + 0x10), fl = r32(r, so + 0x2C);
    int skinned = (fl & 0x200) != 0, rig = c->only_tree >= 0;
    if (skinned && !rig) { c->M->nskipped++; return; }
    u32 head = skinned ? 0 : 12 + ((fl & 2) ? 12 : 0);      /* position and normal; skinned streams keep them in the sif */
    if (!stride || stride < head || !count || count > 65536) { r->bad = 1; return; }
    const u8 *vd = gptr(r, data, count * stride);
    const u8 *id = gptr(r, io, nidx * 2);
    if (r->bad) return;
    u32 coff = head, uvoff = coff + ((fl & 8) ? 4 : 0);
    if (((fl & 8) && coff + 4 > stride) || ((fl & 0x10) && uvoff + 8 > stride)) { r->bad = 1; return; }
    u32 vfirst = c->vtx.n;
    SasrFoVtx *v = arr_add(&c->vtx, count);
    u16 *ix = arr_add(&c->idx, nidx);
    SasrFoPrim *P = arr_add(&c->prim, 1);
    if (!v || !ix || !P) { r->bad = 1; return; }
    float *sp = skinned ? malloc(count * 12u) : NULL;
    if ((skinned && !sp) || (rig && !add_skin(c, so, count, fl, W, sp, vd, stride))) { free(sp); r->bad = 1; return; }
    float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
    for (u32 i = 0; i < count; i++) {
        const u8 *s = vd + i * stride;
        float p[3];
        if (sp) memcpy(p, sp + 3 * i, 12); else memcpy(p, s, 12);
        float w[3];
        for (int k = 0; k < 3; k++) {
            w[k] = sp ? p[k] : W->m[k][0] * p[0] + W->m[k][1] * p[1] + W->m[k][2] * p[2] + W->m[k][3];
            if (w[k] < lo[k]) lo[k] = w[k];
            if (w[k] > hi[k]) hi[k] = w[k];
        }
        v[i].x = w[0]; v[i].y = w[1]; v[i].z = w[2];
        if (fl & 8) { v[i].r = s[coff]; v[i].g = s[coff + 1]; v[i].b = s[coff + 2]; v[i].a = s[coff + 3]; }
        else v[i].r = v[i].g = v[i].b = v[i].a = 255;
        if (fl & 0x10) { memcpy(&v[i].u, s + uvoff, 4); memcpy(&v[i].v, s + uvoff + 4, 4); }
        else v[i].u = v[i].v = 0.0f;
    }
    free(sp);
    for (u32 i = 0; i < nidx; i++) {
        u16 k = (u16)(id[2 * i] | id[2 * i + 1] << 8);
        if (k >= count) { r->bad = 1; return; }
        ix[i] = k;
    }
    memset(P, 0, sizeof *P);
    P->vfirst = vfirst; P->nvtx = count;
    P->ifirst = c->idx.n - nidx; P->nidx = nidx - nidx % 3;
    P->tex = -1;
    P->mode = SASR_FO_OPAQUE;
    P->rgba[0] = P->rgba[1] = P->rgba[2] = P->rgba[3] = 255;
    if (mat) {
        u32 mfl = r32(r, mat + 4), mode = r32(r, mat + 0x10), cull = r32(r, mat + 0x18), col = r32(r, mat + 0x1C);
        u32 nt = r32(r, mat + 0x20), tl = r32(r, mat + 0x24);
        P->unlit = (mfl & 0x10) != 0;
        P->mode = mode <= SASR_FO_ADDITIVE ? (u8)mode : SASR_FO_OPAQUE;
        P->aref = P->mode == SASR_FO_ALPHATEST ? 0.5f : P->mode >= SASR_FO_BLEND ? rf(r, mat + 0x14) : 0.0f;
        P->two_sided = cull == 2;
        /* Tracks are drawn by STMatCentricRender: lighting off, vertex colours in place of the material's
         * (GL_COLOR_MATERIAL). Icicle Valley has black materials under baked colours. */
        if (rig || !(fl & 8)) { P->rgba[0] = (u8)(col >> 24); P->rgba[1] = (u8)(col >> 16); P->rgba[2] = (u8)(col >> 8); P->rgba[3] = (u8)col; }
        if (nt) {
            u32 st = r32(r, tl);
            u32 a = r->b + st;
            /* SuRenderTexture flags: bits 0-1 S wrap, 2-3 T wrap (SuRenderMaterial::Compare reads both). */
            P->wrap = a < r->n ? (u8)(r->d[a] & 15u) : 5u;
            P->tex = (s16)find_tex(c, r32(r, st + 4));
        }
    }
    if (P->mode == SASR_FO_OPAQUE && (fl & 0x100)) P->mode = SASR_FO_BLEND;
    float rad = 0.0f;
    for (int k = 0; k < 3; k++) {
        P->centre[k] = 0.5f * (lo[k] + hi[k]);
        float e = 0.5f * (hi[k] - lo[k]);
        rad += e * e;
        if (lo[k] < c->M->bmin[k]) c->M->bmin[k] = lo[k];
        if (hi[k] > c->M->bmax[k]) c->M->bmax[k] = hi[k];
    }
    P->radius = sqrtf(rad);
    P->lod = lod; P->lod_entry = entry;
    P->tree = (u8)c->tree; P->br = c->cur_branch; P->mi = (u16)mi;
    P->branch = branch;
    P->object = c->cur_obj;
    P->node = c->cur_face >= 0 ? (s16)(-2 - c->cur_face) : c->cur_node;     /* -2 - face: until nnode is known */
    /* PrimitiveProperties byte 0: texture transform (SuRenderMaterial::Set loads its matrix). */
    u32 ti = r32(r, po + 0x60) & 0xFFu;
    P->uvx = -1;
    if (ti < c->nuvx) {
        const SasrFoUvx *U = (const SasrFoUvx *)c->uvx.p + c->uvx0 + (int)ti;
        if (U->chan || U->def[0] != 0.0f || U->def[1] != 0.0f || U->def[2] != 0.0f || U->def[3] != 1.0f || U->def[4] != 1.0f)
            P->uvx = (s16)(c->uvx0 + (int)ti);
    }
}

static void add_mesh(Ctx *c, u32 mo, const Aff *W, s16 lod, u8 entry, const char *branch)
{
    Rd *r = &c->r;
    u32 n = r32(r, mo + 0x10), l = r32(r, mo + 0x14);
    if (n > 4096) { r->bad = 1; return; }
    c->cur_mesh = mo;
    for (u32 i = 0; i < n && !r->bad; i++) add_prim(c, r32(r, l + 4 * i), i, W, lod, entry, branch);
}

/* Scene containers of Sumo's exporter: g_section#, g_track_root_#, g_distant*, g_gimmicks*,
 * lodGroup#, lod#, group#. Any other name is an object. */
static int container_name(const char *n)
{
    if (!n[0] || !strncmp(n, "g_", 2) || !strncmp(n, "lodGroup", 8)) return 1;
    const char *d = !strncmp(n, "lod", 3) ? n + 3 : !strncmp(n, "group", 5) ? n + 5 : NULL;
    if (!d || !*d) return d != NULL;
    for (; *d; d++) if (*d < '0' || *d > '9') return 0;
    return 1;
}

/* ------------------------------------------------------------------ animation
 * SuCubicAnimation16 (type 1) and SuCubicAnimation16Reduced2 (type 4), the only two the tracks use
 * (reference decoder scripts/apkgfx/anim.py, format docs/APK_FOREST_FORMAT.md "Animation"). */
#define ANIM_DEFAULT 0xF7050A5Bu

/* Checks one channel stream (u16 loop, u16 n, u16 keys[n]) and its coefficients; returns the
 * stream size in bytes (0 = bad) and the coefficient size in *csz. */
static u32 chan_check(Rd *r, u32 so, u32 co, u8 type, int comp, u32 *csz)
{
    u32 n = r16(r, so + 2);
    if (r->bad || !n || n > 4096) return 0;
    r16(r, so + 4 + 2 * (n - 1));               /* keys readable (not always ascending: find_seg) */
    *csz = comp ? (type == 1 ? n * (u32)comp * 16u : (3u * n + 1u) * (u32)comp * 4u) : 0;
    if (*csz) r32(r, co + *csz - 4);            /* last coefficient readable */
    return r->bad ? 0 : 4 + 2 * n;
}

/* The tree's default animation. Bones: one node per branch if it moves any, channel offsets
 * resolved and bounds-checked; texture transforms: their animated channels (the tree's uvx must
 * exist). HandleGetPose of both types reads every bone's streams and coefficients in order, then
 * every texture transform's; the Cubic16 random-access table must agree. Returns the first node
 * index, -1 = no moving branch. */
static u32 nibble(Rd *r, u32 flag0, u32 i) { return (r32(r, flag0 + (i >> 3) * 4) >> ((i & 7) * 4)) & 15; }
static int parse_anim(Ctx *c, u32 to, u32 nb, const Aff *W, u32 T, u32 R, u32 S)
{
    Rd *r = &c->r;
    u32 na = r32(r, to + 0x4C), al = r32(r, to + 0x50), tp = r32(r, to + 0x54);
    u32 ao = 0;
    for (u32 k = 0; k < na && k < 64 && !r->bad; k++)
        if (r32(r, al + 12 * k + 8) == ANIM_DEFAULT) { ao = r32(r, al + 12 * k); break; }
    if (r->bad || !ao) { r->bad = 0; return -1; }
    Rd a = *r;                                  /* errors in the animation only drop the animation */
    u32 type = r32(&a, ao), nframes = r32(&a, ao + 4), anb = r32(&a, ao + 8), ntex = r32(&a, ao + 0xC), coef = r32(&a, ao + 0x14);
    if (a.bad || (type != 1 && type != 4) || anb != nb || !nframes || ntex > 1024 || tp > 65536) return -1;
    u32 flag0 = ao + 0x18 + (type == 1 ? nb * 8 : 0);
    u32 stream0 = flag0 + ((tp + (ntex + nb) * 4 + 31) / 32) * 4;
    int moving = 0, texanim = 0;
    for (u32 b = 0; b < nb; b++) if (nibble(&a, flag0, b) & 7) moving = 1;
    if (ntex == c->nuvx)
        for (u32 j = 0; j < ntex; j++) if (nibble(&a, flag0, nb + j) & 7) texanim = 1;
    if (a.bad || (!moving && !texanim)) return -1;
    int first = (int)c->node.n;
    SasrFoNode *N = arr_add(&c->node, nb);
    SasrFoAnim *A = arr_add(&c->anim, 1);
    if (!N || !A || c->node.n > 0x7FFF) { r->bad = 1; return -1; }
    N = (SasrFoNode *)c->node.p + first;
    A->type = (u8)type; A->nframes = nframes; A->node0 = first; A->nnode = moving ? (int)nb : 0;
    u32 bl = r32(&a, to + 0xC), s = stream0, co = coef;
    for (u32 b = 0; b < nb && !a.bad; b++) {
        SasrFoNode *n = &N[b];
        memset(n, 0, sizeof *n);
        u32 bo = r32(&a, bl + 4 * b);
        u16 parent = r16(&a, bo);
        n->parent = parent != 0xFFFF && parent < b ? (s16)(first + parent) : -1;
        n->anim = (u16)(c->anim.n - 1);
        for (int k = 0; k < 3; k++) { n->t[k] = rf(&a, T + 16 * b + 4 * k); n->s[k] = rf(&a, S + 16 * b + 4 * k); }
        for (int k = 0; k < 4; k++) n->q[k] = rf(&a, R + 16 * b + 4 * k);
        memcpy(n->w, W[b].m, sizeof n->w);
        Aff inv = aff_inv(&W[b]);
        memcpy(n->inv, inv.m, sizeof n->inv);
        u32 fl = nibble(&a, flag0, b);
        n->chan = (u8)(fl & 7);
        n->dyn = n->chan || (n->parent >= 0 && N[n->parent - first].dyn);
        if (type == 1 && (fl & 7) && (stream0 + r32(&a, ao + 0x18 + 8 * b) != s || coef + 16 * r32(&a, ao + 0x18 + 8 * b + 4) != co)) {
            a.bad = 1;
            break;
        }
        for (int k = 0; k < 4 && !a.bad; k++) {
            if (!(fl & (1u << k))) continue;
            u32 csz, ssz = chan_check(&a, s, co, (u8)type, k == 3 ? 0 : k == 1 ? 4 : 3, &csz);
            if (!ssz) { a.bad = 1; break; }
            if (k < 3) { n->str[k] = a.b + s; n->coef[k] = a.b + co; }
            s += ssz; co += csz;
        }
    }
    /* Texture transforms: T = u v offset (2 floats), R = angle (1), S = u v scale (2). */
    for (u32 j = 0; texanim && j < ntex && !a.bad; j++) {
        SasrFoUvx *U = (SasrFoUvx *)c->uvx.p + c->uvx0 + (int)j;
        u32 fl = nibble(&a, flag0, nb + j);
        for (int k = 0; k < 3 && !a.bad; k++) {
            if (!(fl & (1u << k))) continue;
            u32 csz, ssz = chan_check(&a, s, co, (u8)type, k == 1 ? 1 : 2, &csz);
            if (!ssz) { a.bad = 1; break; }
            U->str[k] = a.b + s; U->coef[k] = a.b + co;
            U->chan |= (u8)(1u << k);
            U->anim = (u16)(c->anim.n - 1);
            s += ssz; co += csz;
        }
    }
    if (a.bad) {                                /* drop the animation, keep the model */
        c->node.n = (u32)first; c->anim.n--;
        for (u32 j = 0; j < c->nuvx; j++) ((SasrFoUvx *)c->uvx.p)[c->uvx0 + (int)j].chan = 0;
        SLOG_W("forest %s: tree animation unreadable, drawn static", c->M->name);
        return -1;
    }
    if (!moving) { c->node.n = (u32)first; return -1; }
    return first;
}

/* The branches of a racer's tree: names, parents, default pose (sasr_forest_bind). */
static void keep_skeleton(Ctx *c, u32 bl, u32 nb, const Aff *W)
{
    Rd *r = &c->r;
    SasrForestModel *M = c->M;
    if (nb > 256 || M->br_hash) { r->bad = 1; return; }
    M->br_hash = calloc(nb ? nb : 1u, sizeof *M->br_hash);
    M->br_parent = malloc((nb ? nb : 1u) * sizeof *M->br_parent);
    M->br_world = malloc((nb ? nb : 1u) * 12u * sizeof *M->br_world);
    if (!M->br_hash || !M->br_parent || !M->br_world) { r->bad = 1; return; }
    M->nbranch = (int)nb;
    for (u32 i = 0; i < nb; i++) {
        u32 bo = r32(r, bl + 4 * i);
        u16 p = r16(r, bo);
        M->br_hash[i] = sasr_sthash(rstr(r, r32(r, bo + 0xC)));
        M->br_parent[i] = p < i ? (s16)p : -1;          /* parents come before their children */
        memcpy(M->br_world + 12 * i, W[i].m, sizeof W[i].m);
    }
}

static int node_of(const SasrForestModel *m, const u32 *hash, int n, int branch)
{
    for (int k = 0; k < n; k++) if (hash[k] == m->br_hash[branch]) return k;
    return -1;
}

/* The DS node a branch without its own follows: the nearest one above it. With none above, the
 * nearest below: the DS rigs drop the pelvis and waist, and their root stays on the ground while the
 * hips and the chest move. */
static int node_near(const SasrForestModel *m, const u32 *hash, int n, int branch)
{
    for (int b = branch, g = m->nbranch; b >= 0 && g-- > 0; b = m->br_parent[b]) {
        int k = node_of(m, hash, n, b);
        if (k >= 0) return k;
    }
    int best = -1, depth = m->nbranch;
    for (int i = 0; i < m->nbranch; i++) {
        int k = node_of(m, hash, n, i), d = 0, b = i;
        if (k < 0) continue;
        while (b >= 0 && b != branch && d < depth) { b = m->br_parent[b]; d++; }
        if (b == branch && d < depth) { best = k; depth = d; }
    }
    return best >= 0 ? best : 0;                    /* node 0 = the DS root */
}

int sasr_forest_bind(SasrForestModel *m, const u32 *hash, int n, float unit)
{
    if (!m->skin || m->nbone || n < 1 || n > 31) return 0;
    u8 *map = malloc((size_t)(m->nbranch ? m->nbranch : 1));
    m->bone = calloc((size_t)n, 12u * sizeof *m->bone);
    if (!map || !m->bone) { free(map); free(m->bone); m->bone = NULL; return 0; }
    int found = 0;
    for (int k = 0; k < n; k++) for (int j = 0; j < 3; j++) m->bone[12 * k + 5 * j] = unit;     /* no such branch: the origin */
    for (int i = 0; i < m->nbranch; i++) {
        int node = node_of(m, hash, n, i);
        if (node >= 0) {
            Aff W, I;
            memcpy(W.m, m->br_world + 12 * i, sizeof W.m);
            I = aff_inv(&W);
            for (int j = 0; j < 12; j++) m->bone[12 * node + j] = (&I.m[0][0])[j] * unit;
            found++;
        } else node = node_near(m, hash, n, i);
        map[i] = (u8)node;
    }
    for (u32 i = 0; i < m->nvtx; i++) {
        SasrFoSkin *S = &m->skin[i];
        for (int k = 0; k < 4; k++) S->b[k] = S->w[k] && S->b[k] < m->nbranch ? map[S->b[k]] : 0;
        for (int k = 1; k < 4; k++)                     /* bones that now move together */
            for (int j = 0; j < k && S->w[k]; j++)
                if (S->w[j] && S->b[j] == S->b[k]) { S->w[j] = (u8)(S->w[j] + S->w[k]); S->w[k] = 0; S->b[k] = 0; }
    }
    free(map);
    m->nbone = n;
    return found;
}

/* A mesh branch that turns to the camera. Its card should lie across local Z; Sunshine Tour's PINATA lies
 * across X, which the APK's own rule would show edge-on: that one is turned a quarter, to look as on the DS. */
static s16 add_face(Ctx *c, u32 mo, const Aff *W)
{
    Rd *r = &c->r;
    u32 so = r32(r, r32(r, r32(r, mo + 0x14)) + 0x98), n = r32(r, so + 0xC), stride = r16(r, so + 8);
    if (r->bad || !n || n > 65536 || stride < 12) return -1;
    const u8 *v = gptr(r, r32(r, so + 0x10), n * stride);
    SasrFoFace *f = r->bad || c->face.n > 1000 ? NULL : arr_add(&c->face, 1);
    if (!f) return -1;
    float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
    for (u32 i = 0; i < n; i++) for (int k = 0; k < 3; k++) {
        float p;
        memcpy(&p, v + i * stride + 4 * k, 4);
        lo[k] = fminf(lo[k], p); hi[k] = fmaxf(hi[k], p);
    }
    f->side = hi[0] - lo[0] < 0.25f * (hi[2] - lo[2]);
    for (int k = 0; k < 3; k++) {
        f->pos[k] = W->m[k][3];
        f->scale[k] = sqrtf(W->m[0][k] * W->m[0][k] + W->m[1][k] * W->m[1][k] + W->m[2][k] * W->m[2][k]);
    }
    Aff inv = aff_inv(W);
    memcpy(f->inv, inv.m, sizeof f->inv);
    return (s16)(c->face.n - 1);
}

static void parse_tree(Ctx *c, u32 to)
{
    Rd *r = &c->r;
    u32 nb = r32(r, to + 8), bl = r32(r, to + 0xC);
    u32 T = r32(r, to + 0x10), R = r32(r, to + 0x14), S = r32(r, to + 0x18);
    if (r->bad || nb > 4096) { r->bad = 1; return; }
    Aff *W = malloc(sizeof(Aff) * (nb ? nb : 1));
    s16 *cl = malloc(sizeof(s16) * (nb ? nb : 1) * 3);     /* per branch: lod, entry, hidden */
    s16 *pick = malloc(sizeof(s16) * (nb ? nb : 1) * 2);   /* subtree root -> (lod, entry) */
    if (!W || !cl || !pick) { free(W); free(cl); free(pick); r->bad = 1; return; }
    for (u32 i = 0; i < nb; i++) { pick[2 * i] = -1; pick[2 * i + 1] = 0; }
    /* LOD switches first (their entries may pick subtrees anywhere in the tree). */
    s16 *lod_of = malloc(sizeof(s16) * (nb ? nb : 1));
    if (!lod_of) { free(W); free(cl); free(pick); r->bad = 1; return; }
    for (u32 i = 0; i < nb; i++) {
        u32 bo = r32(r, bl + 4 * i);
        lod_of[i] = -1;
        if (!(r16(r, bo + 6) & 0x10)) continue;
        u32 n = r32(r, bo + 0x14), el = r32(r, bo + 0x18);
        SasrFoLod *L = arr_add(&c->lod, 1);
        if (!L) { r->bad = 1; break; }
        memset(L, 0, sizeof *L);
        L->centre[0] = 1e30f;                 /* filled from its primitives below */
        L->n = (u8)(n > SASR_FO_MAX_LOD ? SASR_FO_MAX_LOD : n);
        lod_of[i] = (s16)(c->lod.n - 1);
        for (u32 k = 0; k < L->n; k++) {
            L->dist[k] = rf(r, el + 12 * k);
            u16 child = r16(r, el + 12 * k + 8);
            if (child < nb) { pick[2 * child] = lod_of[i]; pick[2 * child + 1] = (s16)k; }
        }
    }
    /* Default world transforms first: the animation needs them before the primitives are added. */
    for (u32 i = 0; i < nb && !r->bad; i++) {
        u32 bo = r32(r, bl + 4 * i);
        u16 parent = r16(r, bo);
        float t[3] = { rf(r, T + 16 * i), rf(r, T + 16 * i + 4), rf(r, T + 16 * i + 8) };
        float q[4] = { rf(r, R + 16 * i), rf(r, R + 16 * i + 4), rf(r, R + 16 * i + 8), rf(r, R + 16 * i + 12) };
        float s[3] = { rf(r, S + 16 * i), rf(r, S + 16 * i + 4), rf(r, S + 16 * i + 8) };
        Aff L = trs(t, q, s);
        W[i] = parent != 0xFFFF && parent < i ? aff_mul(&W[parent], &L) : L;
    }
    /* Texture transforms (defaults; parse_anim adds their animated channels). */
    u32 nt = r32(r, to + 0x1C), tt = r32(r, to + 0x48);
    c->uvx0 = (int)c->uvx.n; c->nuvx = 0;
    if (!r->bad && nt && nt <= 256 && c->uvx.n + nt <= 0x7FFF) {
        SasrFoUvx *U = arr_add(&c->uvx, nt);
        if (!U) { r->bad = 1; }
        else {
            U = (SasrFoUvx *)c->uvx.p + c->uvx0;
            memset(U, 0, sizeof *U * nt);
            for (u32 j = 0; j < nt; j++) for (int k = 0; k < 5; k++) U[j].def[k] = rf(r, tt + 20 * j + 4 * k);
            c->nuvx = nt;
        }
    }
    int node0 = r->bad ? -1 : parse_anim(c, to, nb, W, T, R, S);
    u32 *nprim = calloc(nb ? nb : 1, sizeof(u32));     /* primitives flattened per branch subtree */
    s16 *obj = malloc(sizeof(s16) * (nb ? nb : 1));    /* object per branch */
    if (!nprim || !obj) { free(nprim); free(obj); free(W); free(cl); free(pick); free(lod_of); r->bad = 1; return; }
    for (u32 i = 0; i < nb && !r->bad; i++) {
        u32 bo = r32(r, bl + 4 * i);
        u16 parent = r16(r, bo), flags = r16(r, bo + 6);
        u32 before = c->prim.n;
        s16 lod = -1, entry = 0, hidden = 0;
        if (parent != 0xFFFF && parent < i) { lod = cl[3 * parent]; entry = cl[3 * parent + 1]; hidden = cl[3 * parent + 2]; }
        if (flags & 0x20) {                   /* LOD subtree root: only where a switch picks it */
            if (pick[2 * i] >= 0) { lod = pick[2 * i]; entry = pick[2 * i + 1]; }
            else hidden = 1;
        }
        cl[3 * i] = lod; cl[3 * i + 1] = entry; cl[3 * i + 2] = hidden;
        const char *name = rstr(r, r32(r, bo + 0xC));
        obj[i] = parent != 0xFFFF && parent < i ? obj[parent] : -1;
        if (!container_name(name) && c->obj.n < 0x7FFF) {
            SasrFoObject *O = arr_add(&c->obj, 1);
            if (O) {
                memset(O, 0, sizeof *O);
                for (int k = 0; k < 3; k++) { O->lo[k] = 1e30f; O->hi[k] = -1e30f; }
                obj[i] = (s16)(c->obj.n - 1);
            }
        }
        c->cur_obj = obj[i];
        c->cur_branch = (u16)i;
        c->cur_node = node0 >= 0 && ((SasrFoNode *)c->node.p)[node0 + (int)i].dyn ? (s16)(node0 + (int)i) : -1;
        if (hidden) continue;
        c->cur_face = c->only_tree < 0 && (flags & 11) == 9 && c->cur_node < 0 ? add_face(c, r32(r, bo + 0x14), &W[i]) : -1;
        if (flags & 8) add_mesh(c, r32(r, bo + 0x14), &W[i], lod, (u8)entry, name);
        else if ((flags & 0x10) && lod_of[i] >= 0) {
            u32 n = c->lod.n ? ((SasrFoLod *)c->lod.p)[lod_of[i]].n : 0, el = r32(r, bo + 0x18);
            for (u32 k = 0; k < n && !r->bad; k++) {
                u32 mo = r32(r, el + 12 * k + 4);
                if (mo) add_mesh(c, mo, &W[i], lod_of[i], (u8)k, name);
            }
        }
        nprim[i] = c->prim.n - before;
    }
    /* Names of the branches with geometry under them (parents come before their children). */
    for (u32 i = nb; i-- > 0 && !r->bad;) {
        u32 bo = r32(r, bl + 4 * i);
        u16 parent = r16(r, bo);
        if (parent != 0xFFFF && parent < i) nprim[parent] += nprim[i];
        const char *name = nprim[i] ? rstr(r, r32(r, bo + 0xC)) : NULL;
        if (!name || !name[0]) continue;
        u32 *h = arr_add(&c->names, 1);
        if (h) *h = sasr_sthash(name);
    }
    if (c->only_tree >= 0 && !r->bad) keep_skeleton(c, bl, nb, W);
    free(nprim); free(obj);
    free(W); free(cl); free(pick); free(lod_of);
}

static SasrForestModel *parse(u8 *sif, u32 sif_size, u8 *sig, u32 sig_size, const char *name, int only_tree);
SasrForestModel *sasr_forest_parse(u8 *sif, u32 sif_size, u8 *sig, u32 sig_size, const char *name)
{
    return parse(sif, sif_size, sig, sig_size, name, -1);
}

static void parse_forest(Ctx *c)
{
    Rd *r = &c->r;
    c->tex_base = (int)c->tex.n;
    u32 nt = r32(r, 8), tl = r32(r, 0xC);
    if (nt > 1024) { r->bad = 1; return; }
    for (u32 i = 0; i < nt && !r->bad; i++) {
        u32 res = r32(r, tl + 4 * i);
        u32 dds = r32(r, res + 0x10);
        const u8 *h = gptr(r, dds, 128);
        if (r->bad) break;
        if (memcmp(h, "DDS ", 4)) { r->bad = 1; break; }
        u32 hw[32];
        memcpy(hw, h, 128);
        u32 hsz = hw[1], ht = hw[3], wd = hw[4], mips = hw[7] ? hw[7] : 1, bpp = hw[22];
        if ((bpp != 32 && bpp != 24) || !wd || !ht || wd > 4096 || ht > 4096 || mips > 13) { r->bad = 1; break; }
        u32 total = 0;
        for (u32 k = 0, w = wd, hh = ht; k < mips; k++) { total += w * hh * (bpp / 8); w = w > 1 ? w / 2 : 1; hh = hh > 1 ? hh / 2 : 1; }
        const u8 *data = gptr(r, dds + 4 + hsz, total);
        if (r->bad) break;
        SasrFoTex *T = arr_add(&c->tex, 1);
        u32 *off = realloc(c->tex_off, sizeof(u32) * c->tex.cap);
        if (!T || !off) { r->bad = 1; break; }
        c->tex_off = off;
        c->tex_off[c->tex.n - 1] = res;
        memset(T, 0, sizeof *T);
        snprintf(T->name, sizeof T->name, "%s", rstr(r, r32(r, res)));
        T->w = (u16)wd; T->h = (u16)ht; T->bpp = (u8)bpp; T->nmip = (u8)(mips - 1); T->data = data;
    }
    u32 ntr = r32(r, 0), trl = r32(r, 4);
    if (ntr > 256) { r->bad = 1; return; }
    for (u32 i = 0; i < ntr && !r->bad; i++) {
        c->tree = (int)i;
        if (c->only_tree < 0 || c->only_tree == c->tree) parse_tree(c, r32(r, trl + 4 * i));
    }
}

static void sweep_objects(SasrForestModel *M);
static void parse_pvs(Ctx *c, u32 base, u32 size);
static u32 le32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }

static SasrForestModel *parse(u8 *sif, u32 sif_size, u8 *sig, u32 sig_size, const char *name, int only_tree)
{
    static u32 s_gen;
    sif = sif ? unwrap(sif, &sif_size) : NULL;
    sig = sig ? unwrap(sig, &sig_size) : NULL;
    SasrForestModel *M = sif && sig ? calloc(1, sizeof *M) : NULL;
    if (!M) { free(sif); free(sig); SLOG_W("forest %s: unreadable", name); return NULL; }
    M->refs = 1; M->gen = ++s_gen;
    snprintf(M->name, sizeof M->name, "%s", name);
    M->sif = sif; M->sig = sig;
    for (int k = 0; k < 3; k++) { M->bmin[k] = 1e30f; M->bmax[k] = -1e30f; }
    Ctx c;
    memset(&c, 0, sizeof c);
    c.M = M;
    c.only_tree = only_tree;
    c.skin.esz = sizeof(SasrFoSkin);
    c.tex.esz = sizeof(SasrFoTex); c.vtx.esz = sizeof(SasrFoVtx); c.idx.esz = 2; c.prim.esz = sizeof(SasrFoPrim); c.lod.esz = sizeof(SasrFoLod); c.names.esz = 4; c.obj.esz = sizeof(SasrFoObject);
    c.face.esz = sizeof(SasrFoFace); c.cur_face = -1;
    c.node.esz = sizeof(SasrFoNode); c.anim.esz = sizeof(SasrFoAnim); c.uvx.esz = sizeof(SasrFoUvx);
    /* Siff chunks: FORE payload = {count; {hash, names*, forest*, sig_off}[count]} (payload-relative). */
    int ok = 0;
    for (u32 o = 0; o + 16 <= sif_size;) {
        u32 size = le32(sif + o + 4), magic = le32(sif + o + 12);
        if (magic != 0x44332211u || size < 16 || size > sif_size - o) break;
        if (!memcmp(sif + o, "FORE", 4)) {
            u32 pay = o + 16, n = size >= 20 ? le32(sif + pay) : 0;
            ok = n > 0 && n < 64 && 4 + 16 * n <= size - 16;
            for (u32 i = 0; ok && i < n; i++) {
                u32 fptr = le32(sif + pay + 4 + 16 * i + 8), soff = le32(sif + pay + 4 + 16 * i + 12);
                if (soff > sig_size || pay + fptr >= sif_size) { ok = 0; break; }
                c.r = (Rd){ sif, sif_size, pay + fptr, sig + soff, sig_size - soff, 0 };
                parse_forest(&c);
                if (c.r.bad) ok = 0;
            }
            break;
        }
        o += size;
    }
    free(c.tex_off);
    M->tex = c.tex.p; M->ntex = (int)c.tex.n;
    M->vtx = c.vtx.p; M->nvtx = c.vtx.n;
    M->skin = c.skin.p;
    M->idx = c.idx.p; M->nidx = c.idx.n;
    M->prim = c.prim.p; M->nprim = (int)c.prim.n;
    M->lod = c.lod.p; M->nlod = (int)c.lod.n;
    M->names = c.names.p; M->nnames = (int)c.names.n;
    M->obj = c.obj.p; M->nobj = (int)c.obj.n;
    M->node = c.node.p; M->nnode = (int)c.node.n;
    M->face = c.face.p; M->nface = (int)c.face.n;
    M->anim = c.anim.p; M->nanim = (int)c.anim.n;
    M->uvx = c.uvx.p; M->nuvx = (int)c.uvx.n;
    if (ok && only_tree < 0) {
        for (u32 o = 0; o + 16 <= sif_size;) {
            u32 size = le32(sif + o + 4);
            if (le32(sif + o + 12) != 0x44332211u || size < 16 || size > sif_size - o) break;
            if (!memcmp(sif + o, "PVD4", 4)) { parse_pvs(&c, o + 16, size - 16); break; }
            o += size;
        }
    }
    if (!ok || !M->nprim) {
        SLOG_W("forest %s: not a usable Forest file", name);
        M->refs = 1;
        sasr_forest_release(M);
        return NULL;
    }
    /* Object bounds (nearest-detail primitives). */
    for (int i = 0; i < M->nprim; i++) {
        const SasrFoPrim *P = &M->prim[i];
        if (P->object < 0 || (P->lod >= 0 && P->lod_entry != 0)) continue;
        SasrFoObject *O = &M->obj[P->object];
        for (u32 v = 0; v < P->nvtx; v++) {
            const float *p = &M->vtx[P->vfirst + v].x;
            for (int k = 0; k < 3; k++) { if (p[k] < O->lo[k]) O->lo[k] = p[k]; if (p[k] > O->hi[k]) O->hi[k] = p[k]; }
        }
    }
    sweep_objects(M);
    for (int i = 0; i < M->nprim; i++) if (M->prim[i].node < -1) M->prim[i].node = (s16)(M->nnode - 2 - M->prim[i].node);
    /* LOD switch centres: the middle of everything they switch. */
    for (int l = 0; l < M->nlod; l++) {
        float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
        for (int i = 0; i < M->nprim; i++) {
            const SasrFoPrim *P = &M->prim[i];
            if (P->lod != l) continue;
            for (int k = 0; k < 3; k++) {
                if (P->centre[k] - P->radius < lo[k]) lo[k] = P->centre[k] - P->radius;
                if (P->centre[k] + P->radius > hi[k]) hi[k] = P->centre[k] + P->radius;
            }
        }
        for (int k = 0; k < 3; k++) M->lod[l].centre[k] = lo[k] <= hi[k] ? 0.5f * (lo[k] + hi[k]) : 0.0f;
    }
    int moving = 0, uvp = 0, uva = 0;
    for (int i = 0; i < M->nprim; i++) {
        const SasrFoPrim *P = &M->prim[i];
        moving += P->node >= 0;
        if (P->uvx >= 0) { uvp++; if (M->uvx[P->uvx].chan) { uva++; M->uvx_anim = 1; } }
    }
    SLOG_I("forest %s: %d textures, %u vertices, %u triangles, %d primitives (%d animated, %d texture-transformed, %d of them animated; %d tree animations), %d LOD switches%s",
           name, M->ntex, M->nvtx, M->nidx / 3, M->nprim, moving, uvp, uva, M->nanim, M->nlod, M->nskipped ? " (skinned primitives skipped)" : "");
    return M;
}

/* ------------------------------------------------------------------ visibility (PVD4) */
/* Header: u32 nstatic, nskip, nanim, ninst; lists, trees, nvol, volumes (offsets from the chunk data).
 * An instance is a tree (trees[]: hash of its first branch): the first nstatic are the course, drawn
 * by primitive lists, then nskip (sky dome, drawn apart), then nanim, drawn whole by ranges; the rest
 * is always drawn. Volume v has the list offsets lists[4 (v + 1)] (primitives) and [.. + 2] (ranges).
 * docs/APK_FOREST_FORMAT.md "Visibility", reference scripts/apkgfx/pvs.py. */
typedef struct { int inst, tree, br; u32 n; } PvMesh;

/* Hides a mesh (br -1: a whole tree), or with `show` turns on the primitives marked there. */
static void pv_set(const SasrForestModel *M, u8 *set, const PvMesh *m, const u8 *show)
{
    for (int i = 0; i < M->nprim; i++) {
        const SasrFoPrim *P = &M->prim[i];
        if (P->tree != m->tree || (m->br >= 0 && P->br != m->br)) continue;
        if (!show) set[i >> 3] &= (u8)~(1u << (i & 7));
        else if (P->mi < m->n && show[P->mi]) set[i >> 3] |= (u8)(1u << (i & 7));
    }
}

static void parse_pvs(Ctx *c, u32 base, u32 size)
{
    SasrForestModel *M = c->M;
    Rd *f = &c->r, R = { f->d, base + size, base, f->g, f->gn, 0 }, *r = &R;
    u32 ns = r32(r, 0), nk = r32(r, 4), na = r32(r, 8), ni = r32(r, 12), lists = r32(r, 16), map = r32(r, 20), nv = r32(r, 24), vols = r32(r, 28);
    u32 ntr = r32(f, 0), trl = r32(f, 4), nmesh = 0, bytes = ((u32)M->nprim + 7u) / 8u;
    if (r->bad || !nv || nv > 4096 || ni > 256 || ns > ni || nk > ni || na > ni || ns + nk + na > ni) return;
    PvMesh *mesh = calloc(4096, sizeof *mesh);
    int *tree = calloc(ni ? ni : 1, sizeof *tree);
    u8 *keep = malloc(4096);
    M->vol = calloc(nv, sizeof *M->vol);
    M->vis = malloc((size_t)nv * bytes);
    if (!mesh || !tree || !keep || !M->vol || !M->vis) r->bad = 1;
    for (u32 i = 0; i < ni && !r->bad && !f->bad; i++) {
        u32 h = r32(r, map + 4 * i);
        tree[i] = -1;
        for (u32 t = 0; t < ntr && tree[i] < 0; t++) {
            u32 to = r32(f, trl + 4 * t);
            if (r32(f, to + 8) && r32(f, r32(f, r32(f, to + 0xC)) + 8) == h) tree[i] = (int)t;
        }
        if (tree[i] < 0) { r->bad = 1; break; }
        if (i >= ns) continue;
        u32 to = r32(f, trl + 4 * (u32)tree[i]), nb = r32(f, to + 8), bl = r32(f, to + 0xC);
        for (u32 b = 0; b < nb && !f->bad; b++) {
            u32 bo = r32(f, bl + 4 * b);
            if (!(r16(f, bo + 6) & 8)) continue;
            u32 n = r32(f, r32(f, bo + 0x14) + 0x10);
            if (nmesh == 4096 || n > 4096) { r->bad = 1; break; }
            mesh[nmesh++] = (PvMesh){ (int)i, tree[i], (int)b, n };
        }
    }
    for (u32 v = 0; v < nv && !r->bad && !f->bad; v++) {
        SasrFoVol *V = &M->vol[v];
        u32 o = vols + 0x50 * v;
        for (int a = 0; a < 3; a++) {
            for (int k = 0; k < 3; k++) V->m[a][k] = rf(r, o + 16 * (u32)k + 4 * (u32)a);
            V->c[a] = rf(r, o + 0x30 + 4 * (u32)a);
            V->ext[a] = rf(r, o + 0x40 + 4 * (u32)a);
        }
        u8 *set = M->vis + v * bytes;
        memset(set, 0xFF, bytes);
        /* Course: s16 instance step (-0x8000 ends), then for each mesh branch s16 primitive steps. The
         * lists are in drawing order: steps go both ways. */
        for (u32 m = 0; m < nmesh; m++) pv_set(M, set, &mesh[m], NULL);
        o = r32(r, lists + 16 * (v + 1));
        for (int inst = 0; !r->bad;) {
            s16 d = (s16)r16(r, o);
            o += 2;
            if (d == -0x8000) break;
            inst += d;
            if (inst < 0 || inst >= (int)ns) { r->bad = 1; break; }
            for (u32 m = 0; m < nmesh && !r->bad; m++) {
                if (mesh[m].inst != inst) continue;
                memset(keep, 0, mesh[m].n);
                for (int k = 0; !r->bad;) {
                    s16 e = (s16)r16(r, o);
                    o += 2;
                    if (e == -0x8000) break;
                    k += e;
                    if (k < 0 || k >= (int)mesh[m].n) { r->bad = 1; break; }
                    keep[k] = 1;
                }
                pv_set(M, set, &mesh[m], keep);
            }
        }
        /* Animated trees: u16 pairs (hidden, drawn), 0xFFFF ends. */
        o = r32(r, lists + 16 * (v + 1) + 8);
        for (u32 at = 0, on = 0; at < na && !r->bad; on ^= 1) {
            u32 n = r16(r, o);
            o += 2;
            if (n == 0xFFFF) { n = na - at; on = 0; }
            for (; n && at < na; n--, at++) if (!on) pv_set(M, set, &(PvMesh){ 0, tree[ns + nk + at], -1, 0 }, NULL);
        }
    }
    free(mesh); free(tree); free(keep);
    if (r->bad || f->bad) {
        SLOG_W("forest %s: visibility data not understood, drawing everything", M->name);
        free(M->vol); free(M->vis);
        M->vol = NULL; M->vis = NULL;
        return;
    }
    M->nvol = (int)nv;
    u32 shown = 0;
    for (u32 v = 0; v < nv; v++) for (int i = 0; i < M->nprim; i++) shown += M->vis[v * bytes + ((u32)i >> 3)] >> (i & 7) & 1u;
    SLOG_I("forest %s: %u visibility volumes, %u of %d primitives shown on average", M->name, nv, shown / nv, M->nprim);
}

int sasr_forest_volume(const SasrForestModel *m, const float p[3], int hint)
{
    if (hint < 0 || hint >= m->nvol) hint = 0;
    for (int k = 0; k < m->nvol; k++) {
        int v = (hint + ((k & 1) ? m->nvol - (k + 1) / 2 : k / 2)) % m->nvol, in = 1;
        const SasrFoVol *V = &m->vol[v];
        for (int a = 0; a < 3 && in; a++)
            in = fabsf(V->m[a][0] * (p[0] - V->c[0]) + V->m[a][1] * (p[1] - V->c[1]) + V->m[a][2] * (p[2] - V->c[2])) <= V->ext[a];
        if (in) return v;
    }
    return -1;
}

static u8 *read_pack(const char *name, u32 *size)
{
    u64 off;
    if (!sasr_apk_pack_find(name, &off, size)) return NULL;
    u8 *d = malloc(*size ? *size : 1);
    if (d && sasr_apk_read(off, d, *size) != *size) { free(d); d = NULL; }
    return d;
}

static SasrForestModel *load_apk(const char *base, int only_tree)
{
    char a[128], b[128];
    snprintf(a, sizeof a, "%s.sif", base);
    snprintf(b, sizeof b, "%s.sig", base);
    u32 na = 0, nb = 0;
    u8 *sif = read_pack(a, &na), *sig = read_pack(b, &nb);
    if (!sif || !sig) { free(sif); free(sig); SLOG_W("forest %s: not in the APK", base); return NULL; }
    return parse(sif, na, sig, nb, base, only_tree);
}
SasrForestModel *sasr_forest_load_apk(const char *base) { return load_apk(base, -1); }
SasrForestModel *sasr_forest_load_racer(const char *base, int tree) { return load_apk(base, tree); }

/* ------------------------------------------------------------------ pose */
static float lef(const u8 *p) { float f; memcpy(&f, p, 4); return f; }    /* file and targets are LE */
static u32 le16(const u8 *p) { return (u32)(p[0] | p[1] << 8); }

/* CommonFindFrameIndex<u16>: the segment of frame f (keys = segment end frames). Up to 4 keys a
 * scan from the start; more: a guess f * n / last key, then a scan forward or back from it. With
 * ascending keys that is the first key > f (else the last); some texture channels repeat their
 * keys (Turbine Loop: 1000 1006 1000 1006 ...), where only this exact search picks the game's
 * segment. The guess is clamped (the game would read past the keys when the loop is longer). */
static u32 find_seg(const u8 *keys, u32 n, s32 f)
{
#define KEY(i) ((s32)le16(keys + 2 * (i)))
    s32 g = 0;
    if (n > 4) {
        s32 last = KEY(n - 1);
        g = last > 0 ? f * (s32)n / last : 0;
        if (g < 0) g = 0;
        if (g > (s32)n - 1) g = (s32)n - 1;
        if (f < KEY(g)) {                       /* back */
            if (g == 0) return 0;
            for (s32 i = g; i > 0; i--) if (f >= KEY(i - 1)) return (u32)i;
            return 0;
        }
    }
    for (u32 i = (u32)g; i < n; i++) if (f < KEY(i)) return i;
    return n - 1;
#undef KEY
}

/* Channel value at time (frames into the animation): find_seg, then the segment's cubic
 * (SuCubicAnimation16::GetBoneTranslation/Rotation, SuCubicAnimation16Reduced2::GetBone...,
 * their HandleGetPose texture transform paths). */
static void chan_eval(const u8 *sif, u8 type, u32 so, u32 co, int comp, u32 fi, float frac, float *out)
{
    const u8 *st = sif + so;
    u32 loop = le16(st), n = le16(st + 2), f = loop ? fi % loop : 0;
    u32 i = find_seg(st + 4, n, (s32)f);
    s32 prev = i ? (s32)le16(st + 4 + 2 * (i - 1)) : 0, span = (s32)le16(st + 4 + 2 * i) - prev;
    float u = span ? ((float)((s32)f - prev) + frac) / (float)span : 0.0f, u2 = u * u, u3 = u2 * u;
    if (type == 1) {
        const u8 *k = sif + co + i * (u32)comp * 16u;
        for (int j = 0; j < comp; j++, k += 16)
            out[j] = lef(k) * u3 + lef(k + 4) * u2 + lef(k + 8) * u + lef(k + 12);
    } else {
        const u8 *k = sif + co + i * 3u * (u32)comp * 4u;
        for (int j = 0; j < comp; j++) {
            float d = lef(k + 4 * j), cc = lef(k + 4 * (comp + j)), b = lef(k + 4 * (2 * comp + j)), nx = lef(k + 4 * (3 * comp + j));
            out[j] = d + cc * u + b * u2 + (nx - d - cc - b) * u3;
        }
    }
    if (comp == 4) {                            /* SuQuaternion::Normalise */
        float l = sqrtf(out[0] * out[0] + out[1] * out[1] + out[2] * out[2] + out[3] * out[3]);
        if (l > 0.0f) for (int j = 0; j < 4; j++) out[j] /= l;
        else { out[0] = out[1] = out[2] = 0.0f; out[3] = 1.0f; }
    }
}

/* Nodes [first, end): world per node = animated local pose under the parent's world (static
 * nodes keep the default world, so their moving children still hang from it). */
static void pose_nodes(const SasrForestModel *m, int first, int end, u32 ticks, float frac, Aff *world, float *delta)
{
    for (int i = first; i < end; i++) {
        const SasrFoNode *n = &m->node[i];
        if (!n->dyn) { memcpy(world[i].m, n->w, sizeof n->w); continue; }
        const SasrFoAnim *A = &m->anim[n->anim];
        u32 fi = ticks % A->nframes;            /* SuInstanceAnimator::Update wraps at numFrames */
        float t[3], q[4], s[3];
        memcpy(t, n->t, sizeof t); memcpy(q, n->q, sizeof q); memcpy(s, n->s, sizeof s);
        if (n->chan & 1) chan_eval(m->sif, A->type, n->str[0], n->coef[0], 3, fi, frac, t);
        if (n->chan & 2) chan_eval(m->sif, A->type, n->str[1], n->coef[1], 4, fi, frac, q);
        if (n->chan & 4) chan_eval(m->sif, A->type, n->str[2], n->coef[2], 3, fi, frac, s);
        Aff L = trs(t, q, s);
        world[i] = n->parent >= 0 ? aff_mul(&world[n->parent], &L) : L;
        Aff inv, d;
        memcpy(inv.m, n->inv, sizeof inv.m);
        d = aff_mul(&world[i], &inv);
        memcpy(delta + 12 * i, d.m, sizeof d.m);
    }
}

/* SuRenderTree::CalculateTextureTransforms (column-major GL texture matrix m, rows u and v kept):
 * m0 = su c, m4 = sv s, m12 = 0.5 + c (u - 0.5) - s (v - 0.5) - sv s,
 * m1 = -su s, m5 = sv c, m13 = 0.5 - s (u - 0.5) - c (v - 0.5) - sv c   (c, s = cos, sin angle). */
void sasr_forest_uv(const SasrForestModel *m, u32 ticks, float frac, float *mtx)
{
    for (int i = 0; i < m->nuvx; i++) {
        const SasrFoUvx *U = &m->uvx[i];
        float x[5];
        memcpy(x, U->def, sizeof x);
        if (U->chan) {
            const SasrFoAnim *A = &m->anim[U->anim];
            u32 fi = ticks % A->nframes;
            if (U->chan & 1) chan_eval(m->sif, A->type, U->str[0], U->coef[0], 2, fi, frac, x);
            if (U->chan & 2) chan_eval(m->sif, A->type, U->str[1], U->coef[1], 1, fi, frac, x + 2);
            if (U->chan & 4) chan_eval(m->sif, A->type, U->str[2], U->coef[2], 2, fi, frac, x + 3);
        }
        float c = cosf(x[2]), s = sinf(x[2]), *o = mtx + 6 * i;
        o[0] = x[3] * c; o[1] = x[4] * s; o[2] = 0.5f + c * (x[0] - 0.5f) - s * (x[1] - 0.5f) - x[4] * s;
        o[3] = -x[3] * s; o[4] = x[4] * c; o[5] = 0.5f - s * (x[0] - 0.5f) - c * (x[1] - 0.5f) - x[4] * c;
    }
}

void sasr_forest_pose(const SasrForestModel *m, u32 ticks, float frac, float *delta)
{
    Aff *world = m->nnode ? malloc(sizeof(Aff) * (size_t)m->nnode) : NULL;
    if (!world) return;
    pose_nodes(m, 0, m->nnode, ticks, frac, world, delta);
    free(world);
}

void sasr_forest_face(const SasrForestModel *m, const float V[16], float *delta)
{
    float ax[3][3];                             /* the camera's right, up, back in world space */
    for (int a = 0; a < 3; a++) {
        float l = sqrtf(V[a] * V[a] + V[4 + a] * V[4 + a] + V[8 + a] * V[8 + a]);
        for (int k = 0; k < 3; k++) ax[a][k] = l > 0.0f ? V[4 * k + a] / l : a == k ? 1.0f : 0.0f;
    }
    for (int i = 0; i < m->nface; i++) {
        const SasrFoFace *f = &m->face[i];
        Aff W, inv, d;
        for (int k = 0; k < 3; k++) {
            W.m[k][0] = (f->side ? -ax[2][k] : ax[0][k]) * f->scale[0];
            W.m[k][1] = ax[1][k] * f->scale[1];
            W.m[k][2] = (f->side ? ax[0][k] : ax[2][k]) * f->scale[2];
            W.m[k][3] = f->pos[k];
        }
        memcpy(inv.m, f->inv, sizeof inv.m);
        d = aff_mul(&W, &inv);
        memcpy(delta + 12 * i, d.m, sizeof d.m);
    }
}

/* Swept bounds of the moving objects: their primitives' boxes through the pose every 4 frames of
 * their tree's animation (the prop test in hle/hq_track.c compares DS props with them). */
static void sweep_objects(SasrForestModel *M)
{
    for (int i = 0; i < M->nobj; i++) {
        SasrFoObject *O = &M->obj[i];
        memcpy(O->slo, O->lo, sizeof O->lo); memcpy(O->shi, O->hi, sizeof O->hi);
    }
    if (!M->nnode) return;
    Aff *world = malloc(sizeof(Aff) * (size_t)M->nnode);
    float *delta = malloc(sizeof(float) * 12u * (size_t)M->nnode), (*box)[6] = malloc(sizeof(float) * 6u * (size_t)M->nprim);
    if (!world || !delta || !box) { free(world); free(delta); free(box); return; }
    for (int i = 0; i < M->nprim; i++) {
        const SasrFoPrim *P = &M->prim[i];
        if (P->node < 0 || P->object < 0 || (P->lod >= 0 && P->lod_entry != 0)) continue;
        for (int k = 0; k < 3; k++) { box[i][k] = 1e30f; box[i][3 + k] = -1e30f; }
        for (u32 v = 0; v < P->nvtx; v++) {
            const float *p = &M->vtx[P->vfirst + v].x;
            for (int k = 0; k < 3; k++) { if (p[k] < box[i][k]) box[i][k] = p[k]; if (p[k] > box[i][3 + k]) box[i][3 + k] = p[k]; }
        }
    }
    for (int a = 0; a < M->nanim; a++) {
        const SasrFoAnim *A = &M->anim[a];
        if (!A->nnode) continue;                /* texture transforms only */
        for (u32 t = 0; t < A->nframes; t += 4) {
            pose_nodes(M, A->node0, A->node0 + A->nnode, t, 0.0f, world, delta);
            for (int i = 0; i < M->nprim; i++) {
                const SasrFoPrim *P = &M->prim[i];
                if (P->node < A->node0 || P->node >= A->node0 + A->nnode || P->object < 0 || (P->lod >= 0 && P->lod_entry != 0)) continue;
                SasrFoObject *O = &M->obj[P->object];
                const float *d = delta + 12 * P->node;
                for (int c = 0; c < 8; c++) {
                    float p[3] = { box[i][(c & 1) ? 3 : 0], box[i][(c & 2) ? 4 : 1], box[i][(c & 4) ? 5 : 2] };
                    for (int k = 0; k < 3; k++) {
                        float w = d[4 * k] * p[0] + d[4 * k + 1] * p[1] + d[4 * k + 2] * p[2] + d[4 * k + 3];
                        if (w < O->slo[k]) O->slo[k] = w;
                        if (w > O->shi[k]) O->shi[k] = w;
                    }
                }
            }
        }
    }
    free(world); free(delta); free(box);
    /* Moving = the sweep grew the box (a tree's animated root often only holds the default pose). */
    for (int i = 0; i < M->nobj; i++) {
        SasrFoObject *O = &M->obj[i];
        if (O->lo[0] > O->hi[0]) continue;
        for (int k = 0; k < 3; k++) {
            float tol = fmaxf(1.0f, 0.01f * (O->hi[k] - O->lo[k]));
            if (O->lo[k] - O->slo[k] > tol || O->shi[k] - O->hi[k] > tol) O->moving = 1;
        }
    }
}

void sasr_forest_ref(SasrForestModel *m)
{
    if (m) __atomic_add_fetch(&m->refs, 1, __ATOMIC_ACQ_REL);
}

void sasr_forest_release(SasrForestModel *m)
{
    if (!m || __atomic_sub_fetch(&m->refs, 1, __ATOMIC_ACQ_REL) != 0) return;
    free(m->tex); free(m->vtx); free(m->idx); free(m->prim); free(m->lod); free(m->names); free(m->obj);
    free(m->node); free(m->face); free(m->anim); free(m->uvx); free(m->vol); free(m->vis);
    free(m->skin); free(m->br_hash); free(m->br_parent); free(m->br_world); free(m->bone);
    free(m->sif); free(m->sig);
    free(m);
}
