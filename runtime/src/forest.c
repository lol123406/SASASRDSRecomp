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

/* ------------------------------------------------------------------ parse */
typedef struct {
    Rd r;
    SasrForestModel *M;
    Arr tex, vtx, idx, prim, lod, names, obj;
    s16 cur_obj;             /* object of the branch being flattened */
    u32 *tex_off;            /* resource offset of each texture (forest-relative, this forest only) */
    int tex_base;            /* first texture of this forest */
    int tree;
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

static void add_prim(Ctx *c, u32 po, const Aff *W, s16 lod, u8 entry, const char *branch)
{
    Rd *r = &c->r;
    u32 mat = r32(r, po + 0x88), nidx = r32(r, po + 0x8C), io = r32(r, po + 0x90), so = r32(r, po + 0x98);
    if (r->bad || !so || nidx < 3) return;
    u32 stride = r16(r, so + 8), count = r32(r, so + 0xC), data = r32(r, so + 0x10), fl = r32(r, so + 0x2C);
    if (fl & 0x200) { c->M->nskipped++; return; }          /* skinned: not yet */
    if (stride < 12 || !count || count > 65536) { r->bad = 1; return; }
    const u8 *vd = gptr(r, data, (count - 1) * stride + 12);
    const u8 *id = gptr(r, io, nidx * 2);
    if (r->bad) return;
    u32 coff = 12 + ((fl & 2) ? 12 : 0), uvoff = coff + ((fl & 8) ? 4 : 0);
    if (((fl & 8) && coff + 4 > stride) || ((fl & 0x10) && uvoff + 8 > stride)) { r->bad = 1; return; }
    u32 vfirst = c->vtx.n;
    SasrFoVtx *v = arr_add(&c->vtx, count);
    u16 *ix = arr_add(&c->idx, nidx);
    SasrFoPrim *P = arr_add(&c->prim, 1);
    if (!v || !ix || !P) { r->bad = 1; return; }
    float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
    for (u32 i = 0; i < count; i++) {
        const u8 *s = vd + i * stride;
        float p[3];
        memcpy(p, s, 12);
        float w[3];
        for (int k = 0; k < 3; k++) {
            w[k] = W->m[k][0] * p[0] + W->m[k][1] * p[1] + W->m[k][2] * p[2] + W->m[k][3];
            if (w[k] < lo[k]) lo[k] = w[k];
            if (w[k] > hi[k]) hi[k] = w[k];
        }
        v[i].x = w[0]; v[i].y = w[1]; v[i].z = w[2];
        if (fl & 8) { v[i].r = s[coff]; v[i].g = s[coff + 1]; v[i].b = s[coff + 2]; v[i].a = s[coff + 3]; }
        else v[i].r = v[i].g = v[i].b = v[i].a = 255;
        if (fl & 0x10) { memcpy(&v[i].u, s + uvoff, 4); memcpy(&v[i].v, s + uvoff + 4, 4); }
        else v[i].u = v[i].v = 0.0f;
    }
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
        P->rgba[0] = (u8)(col >> 24); P->rgba[1] = (u8)(col >> 16); P->rgba[2] = (u8)(col >> 8); P->rgba[3] = (u8)col;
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
    P->tree = (u8)c->tree;
    P->branch = branch;
    P->object = c->cur_obj;
}

static void add_mesh(Ctx *c, u32 mo, const Aff *W, s16 lod, u8 entry, const char *branch)
{
    Rd *r = &c->r;
    u32 n = r32(r, mo + 0x10), l = r32(r, mo + 0x14);
    if (n > 4096) { r->bad = 1; return; }
    for (u32 i = 0; i < n && !r->bad; i++) add_prim(c, r32(r, l + 4 * i), W, lod, entry, branch);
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
    u32 *nprim = calloc(nb ? nb : 1, sizeof(u32));     /* primitives flattened per branch subtree */
    s16 *obj = malloc(sizeof(s16) * (nb ? nb : 1));    /* object per branch */
    if (!nprim || !obj) { free(nprim); free(obj); free(W); free(cl); free(pick); free(lod_of); r->bad = 1; return; }
    for (u32 i = 0; i < nb && !r->bad; i++) {
        u32 bo = r32(r, bl + 4 * i);
        u16 parent = r16(r, bo), flags = r16(r, bo + 6);
        u32 before = c->prim.n;
        float t[3] = { rf(r, T + 16 * i), rf(r, T + 16 * i + 4), rf(r, T + 16 * i + 8) };
        float q[4] = { rf(r, R + 16 * i), rf(r, R + 16 * i + 4), rf(r, R + 16 * i + 8), rf(r, R + 16 * i + 12) };
        float s[3] = { rf(r, S + 16 * i), rf(r, S + 16 * i + 4), rf(r, S + 16 * i + 8) };
        Aff L = trs(t, q, s);
        s16 lod = -1, entry = 0, hidden = 0;
        if (parent != 0xFFFF && parent < i) {
            W[i] = aff_mul(&W[parent], &L);
            lod = cl[3 * parent]; entry = cl[3 * parent + 1]; hidden = cl[3 * parent + 2];
        } else W[i] = L;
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
                for (int k = 0; k < 3; k++) { O->lo[k] = 1e30f; O->hi[k] = -1e30f; }
                obj[i] = (s16)(c->obj.n - 1);
            }
        }
        c->cur_obj = obj[i];
        if (hidden) continue;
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
    free(nprim); free(obj);
    free(W); free(cl); free(pick); free(lod_of);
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
    for (u32 i = 0; i < ntr && !r->bad; i++) { c->tree = (int)i; parse_tree(c, r32(r, trl + 4 * i)); }
}

static u32 le32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }

SasrForestModel *sasr_forest_parse(u8 *sif, u32 sif_size, u8 *sig, u32 sig_size, const char *name)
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
    c.tex.esz = sizeof(SasrFoTex); c.vtx.esz = sizeof(SasrFoVtx); c.idx.esz = 2; c.prim.esz = sizeof(SasrFoPrim); c.lod.esz = sizeof(SasrFoLod); c.names.esz = 4; c.obj.esz = sizeof(SasrFoObject);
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
    M->idx = c.idx.p; M->nidx = c.idx.n;
    M->prim = c.prim.p; M->nprim = (int)c.prim.n;
    M->lod = c.lod.p; M->nlod = (int)c.lod.n;
    M->names = c.names.p; M->nnames = (int)c.names.n;
    M->obj = c.obj.p; M->nobj = (int)c.obj.n;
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
    SLOG_I("forest %s: %d textures, %u vertices, %u triangles, %d primitives, %d LOD switches%s",
           name, M->ntex, M->nvtx, M->nidx / 3, M->nprim, M->nlod, M->nskipped ? " (skinned primitives skipped)" : "");
    return M;
}

static u8 *read_pack(const char *name, u32 *size)
{
    u64 off;
    if (!sasr_apk_pack_find(name, &off, size)) return NULL;
    u8 *d = malloc(*size ? *size : 1);
    if (d && sasr_apk_read(off, d, *size) != *size) { free(d); d = NULL; }
    return d;
}

SasrForestModel *sasr_forest_load_apk(const char *base)
{
    char a[128], b[128];
    snprintf(a, sizeof a, "%s.sif", base);
    snprintf(b, sizeof b, "%s.sig", base);
    u32 na = 0, nb = 0;
    u8 *sif = read_pack(a, &na), *sig = read_pack(b, &nb);
    if (!sif || !sig) { free(sif); free(sig); SLOG_W("forest %s: not in the APK", base); return NULL; }
    return sasr_forest_parse(sif, na, sig, nb, base);
}

void sasr_forest_ref(SasrForestModel *m)
{
    if (m) __atomic_add_fetch(&m->refs, 1, __ATOMIC_ACQ_REL);
}

void sasr_forest_release(SasrForestModel *m)
{
    if (!m || __atomic_sub_fetch(&m->refs, 1, __ATOMIC_ACQ_REL) != 0) return;
    free(m->tex); free(m->vtx); free(m->idx); free(m->prim); free(m->lod); free(m->names); free(m->obj);
    free(m->sif); free(m->sig);
    free(m);
}
