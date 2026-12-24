/* HQ track drawing (hq_draw.h).
 *
 * Vertices are world positions (SasrFoVtx, 24 bytes) in one static buffer, indices in another;
 * each primitive is one glDrawElements with its attribute pointers at its first vertex (GLES2 has
 * no base vertex). clip = world * world_to_view * proj (row vectors, the matrices of the native
 * draw), then the DS viewport mapping the 3D batches use. Depth therefore matches the DS polygons
 * drawn with the same projection.
 *
 * Material state follows SuRenderMaterial::Set (docs/APK_FOREST_FORMAT.md): opaque, alpha test
 * >= 0.5, blend, multiply, additive; blended modes do not write depth; two-sided = no culling.
 * Animated branches (SasrFoPrim.node): the static buffer keeps the default pose; their primitives
 * get u_mvp = delta(node) x the scene matrix, delta posed once per animation tick
 * (sasr_forest_pose), and are culled/sorted at their moved centre.
 * Texture transforms (SasrFoPrim.uvx: UV scrolling, atlas flipbooks, fixed offsets) are the GL
 * texture matrix of SuRenderMaterial::Set: u_uvs/u_uvt (two rows of the 2x3 UV matrix,
 * sasr_forest_uv, evaluated once per animation tick), identity for the other primitives.
 * Colour = vertex colour x material colour x texture. Scene lighting (HqdLight) adds the same
 * formula as the DS polygons (the shader text comes from gl_renderer.c); the files have no normals,
 * so upload() works out smooth ones into a second static buffer. Opaque pixels
 * write alpha 1 (the 3D target's alpha is the layer's coverage for the 2D compositing); blended
 * ones leave the target's alpha alone. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "hq_draw.h"
#include "gl_renderer.h"
#include "shiny_draw.h"

static const char *k_vs =
    "invariant gl_Position;\n"
    "attribute vec3 a_pos; attribute vec4 a_col; attribute vec2 a_uv;\n"
    "#ifdef LSAMP\n"
    "attribute vec3 a_nrm; uniform HP mat4 u_wv;\n"
    "#endif\n"
    "uniform HP mat4 u_mvp; uniform HP vec4 u_vp; uniform HP vec4 u_wb; uniform lowp vec4 u_mat;\n"
    "uniform HP vec3 u_uvs; uniform HP vec3 u_uvt;\n"
    "varying lowp vec4 v_col; varying HP vec2 v_uv;\n"
    "#ifdef LIT\n"
    "attribute vec3 a_nrm; uniform HP mat4 u_wv; varying HP vec3 v_vp; varying mediump vec3 v_n;\n"
    "#endif\n"
    "#ifdef SHD\n"
    "uniform HP vec4 u_sh[3]; varying HP vec3 v_sh;\n"
    "#endif\n"
    "void main() {\n"
    "  HP vec4 c = u_mvp * vec4(a_pos, 1.0);\n"
    "  HP float z = u_wb.x > 0.0 ? c.w - 2.0 * u_wb.x : c.z;\n"
    "  gl_Position = vec4(c.x * u_vp.x + c.w * u_vp.y, c.y * u_vp.z + c.w * u_vp.w, z, c.w);\n"
    "  HP vec3 t = vec3(a_uv, 1.0);\n"
    "  v_col = a_col * u_mat; v_uv = vec2(dot(u_uvs, t), dot(u_uvt, t));\n"
    "#ifdef LIT\n"
    "  v_vp = (u_wv * vec4(a_pos, 1.0)).xyz;\n"
    "  HP vec3 n = normalize((u_wv * vec4(a_nrm, 0.0)).xyz);\n"
    "  v_n = dot(n, v_vp) > 0.0 ? -n : n;\n"        /* turned to the camera, as the DS polygons' */
    "#endif\n"
    "#ifdef SHD\n"
    "  HP vec4 q = vec4(gl_Position.xyw, 1.0); v_sh = vec3(dot(u_sh[0], q), dot(u_sh[1], q), dot(u_sh[2], q));\n"
    "#endif\n"
    "#ifdef LSAMP\n"
    "  HP vec3 p = (u_wv * vec4(a_pos, 1.0)).xyz, n = normalize((u_wv * vec4(a_nrm, 0.0)).xyz);\n"
    "  vlight(p, dot(n, p) > 0.0 ? -n : n);\n"
    "#endif\n"
    "}\n";
/* u_cfg: x alpha-test threshold, y 1 = write alpha 1 (opaque modes). */
static const char *k_fs_head =
    "varying lowp vec4 v_col; varying HP vec2 v_uv;\n"
    "uniform sampler2D u_tex; uniform vec4 u_cfg;\n"
    "void main() {\n"
    "  vec4 c = texture2D(u_tex, v_uv) * v_col;\n"
    "  if (c.a < u_cfg.x) discard;\n";
static const char *k_fs_tail =
    "  if (u_cfg.y > 0.5) c.a = 1.0;\n"
    "  gl_FragColor = c;\n"
    "}\n";

/* Programs: plain, then the scene lighting variants, built on first use (HQD_LIT_*). */
typedef struct { GLuint p; int state; GLint mvp, vp, wb, mat, cfg, uvs, uvt, wv, lpos, lcol, amb, keep, sh, shc; } HqProg;
static HqProg s_pr[HQD_LIT_COUNT];
static HqdLinkFn s_link;
static const char *s_lit_vs, *s_lit_decl, *s_lit_body;
static GLuint s_white, s_nbo;
static SasrForestModel *s_model;
static GLuint s_vbo, s_ibo, *s_tex;
static u8 *s_tex_wrap;       /* per texture: what is set in GL (TEX_SET), 0 = unset, 0xFF = fixed (NPOT) */
static int s_ntex;
static int s_abs;            /* indices rebased to the whole buffer (model < 65536 vertices) */

/* For HQD_SHADOW: the primitives' triangles sorted into cells of the world, as the same index ranges in a buffer of
 * their own, so that a shadow draws the ground around it again and not the whole hillside. */
#define CELL 256.0f
typedef struct { float c[3], h[3], n[3]; u32 first, count; } Cluster;        /* box: middle, half size; its plane's normal, 0 = not flat; indices */
static Cluster *s_cl;
static u32 *s_cl_of;            /* per primitive: its first cluster; [nprim] = the end */
static GLuint s_cibo;
static void clusters_free(void) { free(s_cl); free(s_cl_of); s_cl = NULL; s_cl_of = NULL; }

static u16 *s_order;         /* primitive draw list */
static float *s_key;
static float *s_delta;       /* 12 per node: pose of s_pose_ticks; then 12 per face, this view's */
static float *s_node_mvp;    /* 16 per node, valid where s_node_stamp == s_stamp */
static u32 *s_node_stamp, s_stamp, s_pose_ticks;
static float s_pose_frac, s_uv_frac;
static int s_posed;
static float *s_uv;          /* 6 per texture transform: at s_uv_ticks */
static u32 s_uv_ticks;
static int s_uv_set;

static int prog_build(int var)
{
    static const char *const attribs[4] = { "a_pos", "a_col", "a_uv", "a_nrm" };
    static char vs[4096], fs[8192];
    HqProg *P = &s_pr[var];
    char def[64] = "";
    GLint ok = 0;
    int lit = var && var < HQD_SHADOW;
    if (var >= HQD_SHADOW) snprintf(def, sizeof def, "#define SHD\n");
    else if (var == HQD_LIT_SAMPLE) snprintf(def, sizeof def, "#define LSAMP\n#define NL %d\n", HQD_LIGHTS);
    else if (var) snprintf(def, sizeof def, "#define LIT %d\n%s", HQD_LIGHTS, var == HQD_LIT_BUFFER ? "#define LBUF\n" : "");
    snprintf(vs, sizeof vs, "%s%s%s", def, lit ? s_lit_vs : "", k_vs);
    if (var < HQD_SHADOW) snprintf(fs, sizeof fs, "%s%s%s%s%s", def, var ? s_lit_decl : "", k_fs_head, var ? s_lit_body : "", k_fs_tail);
    P->p = var >= HQD_SHADOW ? shiny_link_receive(vs, attribs, 3, var == HQD_SHADOW_FAR) : s_link(vs, fs, attribs, lit ? 4 : 3);
    if (P->p) p_glGetProgramiv(P->p, GL_LINK_STATUS, &ok);
    P->state = ok ? 1 : -1;
    if (!ok) { SLOG_W("hq draw: program %d failed", var); return 0; }
#define U(f, name) P->f = p_glGetUniformLocation(P->p, name)
    U(mvp, "u_mvp"); U(vp, "u_vp"); U(wb, "u_wb"); U(mat, "u_mat"); U(cfg, "u_cfg"); U(uvs, "u_uvs"); U(uvt, "u_uvt");
    U(wv, "u_wv"); U(lpos, "u_lpos"); U(lcol, "u_lcol"); U(amb, "u_amb"); U(keep, "u_keep"); U(sh, "u_sh"); U(shc, "u_shc");
#undef U
    p_glUseProgram(P->p);
    p_glUniform1i(p_glGetUniformLocation(P->p, "u_tex"), 0);
    p_glUniform4f(p_glGetUniformLocation(P->p, "u_mask"), 1.0f, 0.0f, 0.0f, 0.0f);
    p_glUseProgram(0);
    return 1;
}

int hqd_init(HqdLinkFn link, const char *lit_vs, const char *lit_decl, const char *lit_body)
{
    /* (Re)init, also after a context loss: earlier GL names are gone with the old context. */
    s_vbo = s_ibo = s_nbo = s_cibo = 0; s_ntex = 0;
    hqd_reset();
    memset(s_pr, 0, sizeof s_pr);
    s_link = link; s_lit_vs = lit_vs; s_lit_decl = lit_decl; s_lit_body = lit_body;
    prog_build(HQD_LIT_NONE);
    static const u32 white = 0xFFFFFFFFu;
    p_glGenTextures(1, &s_white);
    p_glBindTexture(GL_TEXTURE_2D, s_white);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return s_pr[HQD_LIT_NONE].state > 0;
}

static void drop_gl(void)
{
    if (s_vbo) p_glDeleteBuffers(1, &s_vbo);
    if (s_ibo) p_glDeleteBuffers(1, &s_ibo);
    if (s_cibo) p_glDeleteBuffers(1, &s_cibo);
    s_cibo = 0;
    clusters_free();
    if (s_nbo) p_glDeleteBuffers(1, &s_nbo);
    if (s_ntex) p_glDeleteTextures(s_ntex, s_tex);
    s_vbo = s_ibo = s_nbo = 0;
    free(s_tex); free(s_tex_wrap); free(s_order); free(s_key);
    free(s_delta); free(s_node_mvp); free(s_node_stamp); free(s_uv);
    s_uv = NULL; s_uv_set = 0;
    s_tex = NULL; s_tex_wrap = NULL; s_order = NULL; s_key = NULL;
    s_delta = NULL; s_node_mvp = NULL; s_node_stamp = NULL; s_posed = 0;
    s_ntex = 0;
}

void hqd_reset(void)
{
    drop_gl();
    sasr_forest_release(s_model);
    s_model = NULL;
}

static int is_pow2(int v) { return v > 0 && !(v & (v - 1)); }

/* Smooth world-space normals (area-weighted; vertices the file keeps apart stay apart, so its hard
 * edges stay hard), made when lighting first needs them. */
typedef struct { u32 key, tri; } CellTri;
static int cmp_cell(const void *a, const void *b)
{
    const CellTri *x = a, *y = b;
    return x->key != y->key ? (x->key < y->key ? -1 : 1) : x->tri < y->tri ? -1 : x->tri > y->tri;
}
/* The sum of a cluster's triangles' normals -> the normal of its plane, if they agree within some 15 degrees. */
static void flatten(Cluster *C, float area)
{
    if (!C) return;
    float len = sqrtf(C->n[0] * C->n[0] + C->n[1] * C->n[1] + C->n[2] * C->n[2]), k = len > 0.0f && len > 0.97f * area ? 1.0f / len : 0.0f;
    for (int i = 0; i < 3; i++) C->n[i] *= k;
}
static int clusters(const SasrForestModel *m)
{
    if (s_cibo) return 1;
    clusters_free();
    u32 ntri = m->nidx / 3u, n = 0;
    float area = 0.0f;
    CellTri *T = malloc((ntri + 1u) * sizeof *T);
    u16 *ix = malloc(m->nidx * 2u + 2u);
    s_cl = malloc((ntri + 1u) * sizeof *s_cl);
    s_cl_of = malloc(((size_t)m->nprim + 1u) * sizeof *s_cl_of);
    if (!T || !ix || !s_cl || !s_cl_of) { free(T); free(ix); clusters_free(); return 0; }
    for (int i = 0; i < m->nprim; i++) {
        const SasrFoPrim *P = &m->prim[i];
        const SasrFoVtx *V = m->vtx + P->vfirst;
        const u16 *I = m->idx + P->ifirst;
        u32 nt = P->nidx / 3u, last = 0;
        s_cl_of[i] = n;
        for (u32 t = 0; t < nt; t++) {
            const SasrFoVtx *a = &V[I[3 * t]], *b = &V[I[3 * t + 1]], *c = &V[I[3 * t + 2]];
            u32 x = (u32)(s32)floorf((a->x + b->x + c->x) / (3.0f * CELL)), y = (u32)(s32)floorf((a->y + b->y + c->y) / (3.0f * CELL)),
                z = (u32)(s32)floorf((a->z + b->z + c->z) / (3.0f * CELL));
            T[t].key = (x & 0x7FFu) << 21 | (z & 0x7FFu) << 10 | (y & 0x3FFu); T[t].tri = t;
        }
        qsort(T, nt, sizeof *T, cmp_cell);
        for (u32 t = 0; t < nt; t++) {
            Cluster *C = &s_cl[n ? n - 1 : 0];
            if (!t || T[t].key != last) {
                C = &s_cl[n++]; last = T[t].key;
                C->first = P->ifirst + 3 * t; C->count = 0;
                flatten(n > 1 ? C - 1 : NULL, area);
                area = C->n[0] = C->n[1] = C->n[2] = 0.0f;
                for (int k = 0; k < 3; k++) { C->c[k] = 1e30f; C->h[k] = -1e30f; }      /* low, high for now */
            }
            C->count += 3;
            const float *a = &V[I[3 * T[t].tri]].x, *b = &V[I[3 * T[t].tri + 1]].x, *c = &V[I[3 * T[t].tri + 2]].x;
            float nx = (b[1] - a[1]) * (c[2] - a[2]) - (b[2] - a[2]) * (c[1] - a[1]), ny = (b[2] - a[2]) * (c[0] - a[0]) - (b[0] - a[0]) * (c[2] - a[2]),
                  nz = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
            C->n[0] += nx; C->n[1] += ny; C->n[2] += nz; area += sqrtf(nx * nx + ny * ny + nz * nz);
            for (u32 k = 0; k < 3; k++) {
                u16 v = I[3 * T[t].tri + k];
                const float *p = &V[v].x;
                for (int q = 0; q < 3; q++) { C->c[q] = fminf(C->c[q], p[q]); C->h[q] = fmaxf(C->h[q], p[q]); }
                ix[P->ifirst + 3 * t + k] = (u16)(v + (s_abs ? P->vfirst : 0u));
            }
        }
    }
    s_cl_of[m->nprim] = n;
    flatten(n ? &s_cl[n - 1] : NULL, area);
    for (u32 i = 0; i < n; i++) for (int q = 0; q < 3; q++) {
        float lo = s_cl[i].c[q], hi = s_cl[i].h[q];
        s_cl[i].c[q] = 0.5f * (lo + hi); s_cl[i].h[q] = 0.5f * (hi - lo);
    }
    Cluster *fit = realloc(s_cl, (n + 1u) * sizeof *s_cl);
    if (fit) s_cl = fit;
    p_glGenBuffers(1, &s_cibo);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_cibo);
    p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(m->nidx * 2u), ix, GL_STATIC_DRAW);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    free(T); free(ix);
    SLOG_I("hq draw: %u shadow clusters", n);
    return 1;
}

/* What draw_reached needs to know of the picture. */
typedef struct {
    float reach[3][4], cam[3], fwd[2] /* where it looks, x and z */, limit, up[4], w[4] /* world -> height in the picture, its w */;
    int far, size[2];
} Reach;

/* The row of the picture where the plane of a cluster is `depth` away, in 16 steps. */
static int plane_row(const Reach *R, const Cluster *C, float depth)
{
    float x = R->cam[0] + R->fwd[0] * depth, z = R->cam[2] + R->fwd[1] * depth;
    float y = C->c[1] - (C->n[0] * (x - C->c[0]) + C->n[2] * (z - C->c[2])) / C->n[1];
    float w = R->w[0] * x + R->w[1] * y + R->w[2] * z + R->w[3];
    if (w <= 0.0f) return 0;
    float at = ((R->up[0] * x + R->up[1] * y + R->up[2] * z + R->up[3]) / w * 0.5f + 0.5f) * 16.0f;
    return R->size[1] * (at <= 0.0f ? 0 : at >= 16.0f ? 16 : (int)at) / 16;
}

static void draw_range(const Reach *R, u32 first, u32 end, int row)
{
    if (!end) return;
    int whole = row == (R->far ? 0 : R->size[1]);
    if (!whole) {
        p_glEnable(GL_SCISSOR_TEST);
        p_glScissor(0, R->far ? row : 0, R->size[0], R->far ? R->size[1] - row : row);
    }
    p_glDrawElements(GL_TRIANGLES, (GLsizei)(end - first), GL_UNSIGNED_SHORT, (const void *)(size_t)(first * 2u));
    if (!whole) p_glDisable(GL_SCISSOR_TEST);
}

/* Draws the clusters of a primitive that stands still a shadow can reach; close ones together. */
static void draw_reached(int prim, const Reach *R)
{
    u32 first = 0, end = 0;
    int row = 0;
    for (u32 i = s_cl_of[prim]; i < s_cl_of[prim + 1]; i++) {
        const Cluster *C = &s_cl[i];
        float lo[3], hi[3];
        for (int r = 0; r < 3; r++) {
            const float *G = R->reach[r];
            float m = G[0] * C->c[0] + G[1] * C->c[1] + G[2] * C->c[2] + G[3];
            float h = fabsf(G[0]) * C->h[0] + fabsf(G[1]) * C->h[1] + fabsf(G[2]) * C->h[2];
            lo[r] = m - h; hi[r] = m + h;
        }
        if (!shiny_reaches(lo, hi)) continue;
        /* As shiny_far, by the cluster's plane: a pixel's length on it = distance^2 / (the eye's distance from the plane x focal
         * length). The far program draws above the row where that is the limit, the near one below; walls and what is not flat go
         * to the far one, unless near altogether. */
        float dx = C->c[0] - R->cam[0], dy = C->c[1] - R->cam[1], dz = C->c[2] - R->cam[2];
        float near2 = R->limit * fabsf(C->n[0] * dx + C->n[1] * dy + C->n[2] * dz);
        dx = fabsf(dx); dy = fabsf(dy) + C->h[1]; dz = fabsf(dz);
        float nx = fmaxf(dx - C->h[0], 0.0f), nz = fmaxf(dz - C->h[2], 0.0f);
        dx += C->h[0]; dz += C->h[2];
        int at = nx * nx + nz * nz >= near2 ? 0 : dx * dx + dy * dy + dz * dz <= near2 ? R->size[1]
               : fabsf(C->n[1]) > 0.8f ? plane_row(R, C, sqrtf(near2)) : 0;
        if (at == (R->far ? R->size[1] : 0)) continue;
        if (end && at == row && C->first <= end + 48u) { end = C->first + C->count; continue; }
        draw_range(R, first, end, row);
        first = C->first; end = first + C->count; row = at;
    }
    draw_range(R, first, end, row);
}

static int normals(SasrForestModel *m)
{
    if (s_nbo) return 1;
    float *N = calloc(m->nvtx ? m->nvtx : 1u, 3u * sizeof *N);
    signed char *c = malloc(m->nvtx * 4u + 4u);
    if (!N || !c) { free(N); free(c); return 0; }
    for (int i = 0; i < m->nprim; i++) {
        const SasrFoPrim *P = &m->prim[i];
        for (u32 k = 0; k + 2 < P->nidx; k += 3) {
            u32 v[3];
            for (int j = 0; j < 3; j++) v[j] = m->idx[P->ifirst + k + (u32)j] + P->vfirst;
            const SasrFoVtx *a = &m->vtx[v[0]], *b = &m->vtx[v[1]], *d = &m->vtx[v[2]];
            float e[3] = { b->x - a->x, b->y - a->y, b->z - a->z }, f[3] = { d->x - a->x, d->y - a->y, d->z - a->z };
            float n[3] = { e[1] * f[2] - e[2] * f[1], e[2] * f[0] - e[0] * f[2], e[0] * f[1] - e[1] * f[0] };
            for (int j = 0; j < 3; j++) for (int q = 0; q < 3; q++) N[v[j] * 3u + (u32)q] += n[q];
        }
    }
    for (u32 i = 0; i < m->nvtx; i++) {
        const float *n = &N[i * 3u];
        float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        for (int q = 0; q < 3; q++) c[i * 4u + (u32)q] = (signed char)(l > 0.0f ? n[q] * 127.0f / l : q == 1 ? 127.0f : 0.0f);
        c[i * 4u + 3u] = 0;
    }
    p_glGenBuffers(1, &s_nbo);
    p_glBindBuffer(GL_ARRAY_BUFFER, s_nbo);
    p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(m->nvtx * 4u), c, GL_STATIC_DRAW);
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    free(N); free(c);
    return 1;
}

/* Per texture, what is set in GL: 0x10, the wrap bits, the filter in the top three; 0 = nothing yet. */
int g_hqd_aniso;
#define TEX_SET(wrap) ((u8)(0x10u | (wrap) | ((u32)g_hqd_aniso << 5)))

u32 hqd_textures(const SasrForestModel *m, GLuint *tex, u8 *wrap)
{
    if (m->ntex) p_glGenTextures(m->ntex, tex);
    p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    u32 texels = 0;
    for (int i = 0; i < m->ntex; i++) {
        const SasrFoTex *T = &m->tex[i];
        GLenum fmt = T->bpp == 32 ? GL_RGBA : GL_RGB;
        int bpp = T->bpp / 8, w = T->w, h = T->h;
        /* GLES2: mipmaps and repeat need power-of-two sizes; a chain must go down to 1x1. */
        int pot = is_pow2(w) && is_pow2(h);
        int full = pot && ((w > h ? w : h) >> T->nmip) == 1;
        p_glBindTexture(GL_TEXTURE_2D, tex[i]);
        const u8 *d = T->data;
        for (int l = 0; l <= (full ? T->nmip : 0); l++) {
            p_glTexImage2D(GL_TEXTURE_2D, l, (GLint)fmt, w, h, 0, fmt, GL_UNSIGNED_BYTE, d);
            texels += (u32)(w * h);
            d += (size_t)w * h * bpp;
            w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
        }
        if (pot && !full) p_glGenerateMipmap(GL_TEXTURE_2D);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, pot ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        if (!pot) {
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            wrap[i] = 0xFF;       /* fixed */
        }
    }
    p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    return texels;
}

void hqd_bind(const GLuint *tex, u8 *set, int i, u32 wrap)
{
    p_glBindTexture(GL_TEXTURE_2D, tex[i]);
    u8 want = TEX_SET(wrap);
    if (set[i] == 0xFF || set[i] == want) return;
    if ((set[i] ^ want) >> 5) p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, 1 << g_hqd_aniso);
    static const GLint mode[4] = { GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT, GL_REPEAT };
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, mode[wrap & 3u]);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, mode[(wrap >> 2) & 3u]);
    set[i] = want;
}

static void upload(SasrForestModel *m)
{
    p_glGenBuffers(1, &s_vbo);
    p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(m->nvtx * sizeof(SasrFoVtx)), m->vtx, GL_STATIC_DRAW);
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    /* Indices rebased to the whole vertex buffer when it fits u16 (every APK track does, <= 38715
     * vertices): the attribute pointers are then set once per pass, not per primitive (Tegra 4
     * revalidates on every pointer change; that was most of the HQ track's cost). */
    s_abs = m->nvtx <= 65536u;
    u16 *ix = s_abs ? malloc(m->nidx * 2u) : NULL;
    if (!ix) s_abs = 0;
    else for (int i = 0; i < m->nprim; i++) {
        const SasrFoPrim *P = &m->prim[i];
        for (u32 k = 0; k < P->nidx; k++) ix[P->ifirst + k] = (u16)(m->idx[P->ifirst + k] + P->vfirst);
    }
    p_glGenBuffers(1, &s_ibo);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibo);
    p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(m->nidx * 2u), ix ? ix : m->idx, GL_STATIC_DRAW);
    free(ix);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    s_ntex = m->ntex;
    s_tex = calloc((size_t)(s_ntex ? s_ntex : 1), sizeof(GLuint));
    s_tex_wrap = calloc((size_t)(s_ntex ? s_ntex : 1), 1);
    s_order = malloc(sizeof(u16) * (size_t)m->nprim);
    s_key = malloc(sizeof(float) * (size_t)m->nprim);
    int nmove = m->nnode + m->nface;
    if (nmove) {
        s_delta = calloc((size_t)nmove * 12u, sizeof(float));
        s_node_mvp = malloc(sizeof(float) * 16u * (size_t)nmove);
        s_node_stamp = calloc((size_t)nmove, sizeof(u32));
        if (!s_delta || !s_node_mvp || !s_node_stamp) {
            free(s_delta); free(s_node_mvp); free(s_node_stamp);
            s_delta = NULL; s_node_mvp = NULL; s_node_stamp = NULL;
        }
    }
    s_uv = m->nuvx ? malloc(sizeof(float) * 6u * (size_t)m->nuvx) : NULL;
    u32 texels = hqd_textures(m, s_tex, s_tex_wrap);
    SLOG_I("hq draw: uploaded %s: %u vertices, %u triangles, %d textures (%u texels)", m->name, m->nvtx, m->nidx / 3, s_ntex, texels);
}

void hqd_use(SasrForestModel *m)
{
    if (!m || m == s_model) return;
    hqd_reset();
    sasr_forest_ref(m);
    s_model = m;
    upload(m);
}

/* ------------------------------------------------------------------ per frame */
static void mat_mul(const float *a, const float *b, float *o)     /* row-major o = a * b */
{
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            o[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
}

/* o = a moved node's matrix (rows of delta^T: row vectors) times m. */
static void node_mul(int node, const float *m, float *o)
{
    const float *d = s_delta + 12 * node;
    float dt[16] = { d[0], d[4], d[8], 0.0f, d[1], d[5], d[9], 0.0f, d[2], d[6], d[10], 0.0f, d[3], d[7], d[11], 1.0f };
    mat_mul(dt, m, o);
}

/* Scene matrix of a moved node, kept for the pass. */
static const float *node_mvp(int node, const float *mvp)
{
    float *o = s_node_mvp + 16 * node;
    if (s_node_stamp[node] == s_stamp) return o;
    node_mul(node, mvp, o);
    s_node_stamp[node] = s_stamp;
    return o;
}

/* Camera position in world: view = p * W (rows 0-2 = linear part, row 3 = translation). */
static void camera_pos(const float *W, float out[3])
{
    double a = W[0], b = W[1], c = W[2], d = W[4], e = W[5], f = W[6], g = W[8], h = W[9], k = W[10];
    double det = a * (e * k - f * h) - b * (d * k - f * g) + c * (d * h - e * g);
    if (fabs(det) < 1e-12) { out[0] = out[1] = out[2] = 0; return; }
    /* p = -t * L^-1 */
    double inv[9] = { (e * k - f * h) / det, (c * h - b * k) / det, (b * f - c * e) / det,
                      (f * g - d * k) / det, (a * k - c * g) / det, (c * d - a * f) / det,
                      (d * h - e * g) / det, (b * g - a * h) / det, (a * e - b * d) / det };
    double t[3] = { -W[12], -W[13], -W[14] };
    for (int j = 0; j < 3; j++) out[j] = (float)(t[0] * inv[j] + t[1] * inv[3 + j] + t[2] * inv[6 + j]);
}

static int cmp_far_first(const void *x, const void *y)
{
    float a = s_key[*(const u16 *)x], b = s_key[*(const u16 *)y];
    return a > b ? -1 : a < b ? 1 : 0;
}
static int cmp_near_first(const void *x, const void *y) { return cmp_far_first(y, x); }

/* The program of a pass: its uniforms that stay the same. */
static const HqProg *use_prog(int var, const SasrGxNative *n, float wmin, const HqdLight *L)
{
    const HqProg *P = &s_pr[var];
    float vw = (float)(n->vp[2] - n->vp[0] + 1), vh = (float)(n->vp[3] - n->vp[1] + 1);
    p_glUseProgram(P->p);
    p_glUniform4f(P->wb, wmin, 0.0f, 0.0f, 0.0f);
    p_glUniform4f(P->vp, vw / 256.0f, (2.0f * n->vp[0] + vw) / 256.0f - 1.0f, vh / 192.0f, (2.0f * n->vp[1] + vh) / 192.0f - 1.0f);
    if (!var) return P;
    if (var >= HQD_SHADOW) { p_glUniform4fv(P->sh, 3, L->rows); p_glUniform4fv(P->shc, 1, L->rows + 12); return P; }
    p_glUniform4f(P->amb, L->f->ambient[0], L->f->ambient[1], L->f->ambient[2], L->f->steps);
    p_glUniform3f(P->keep, L->f->keep[0], L->f->keep[1], L->f->keep[2]);
    p_glUniform4fv(P->lpos, HQD_LIGHTS, &L->f->pos[0][0]);
    p_glUniform3fv(P->lcol, HQD_LIGHTS, &L->f->col[0][0]);
    return P;
}

int hqd_draw(const SasrGxNative *n, int translucent, float wmin, const HqdLight *L)
{
    SasrForestModel *m = s_model;
    if (!m || s_pr[HQD_LIT_NONE].state <= 0 || n->arg != m->gen) return 0;
    int var = L ? L->var : HQD_LIT_NONE, need_n = var != HQD_LIT_NONE && var < HQD_SHADOW;
    if (var && !s_pr[var].state) prog_build(var);
    if (var && (s_pr[var].state < 0 || (need_n && !normals(m)))) {
        if (var == HQD_LIT_BUFFER || var >= HQD_SHADOW) return 0;
        var = HQD_LIT_NONE; need_n = 0;
    }
    if (var >= HQD_SHADOW && !clusters(m)) return 0;
    float mvp[16];
    mat_mul(n->world_to_view, n->proj, mvp);
    /* Frustum planes (clip = p * M): columns of M. */
    float pl[6][4];
    for (int k = 0; k < 6; k++) {
        int axis = k >> 1;
        float s = (k & 1) ? -1.0f : 1.0f;
        for (int r = 0; r < 4; r++) pl[k][r] = mvp[r * 4 + 3] + s * mvp[r * 4 + axis];
        float l = sqrtf(pl[k][0] * pl[k][0] + pl[k][1] * pl[k][1] + pl[k][2] * pl[k][2]);
        if (l > 0) for (int r = 0; r < 4; r++) pl[k][r] /= l;
    }
    float cam[3];
    camera_pos(n->world_to_view, cam);
    int anim = s_delta != NULL;
    if (anim && m->nface) sasr_forest_face(m, n->world_to_view, s_delta + 12 * m->nnode);
    if (anim && m->nnode && (!s_posed || n->anim_ticks != s_pose_ticks || n->anim_frac != s_pose_frac)) {
        sasr_forest_pose(m, n->anim_ticks, n->anim_frac, s_delta);
        s_pose_ticks = n->anim_ticks; s_pose_frac = n->anim_frac; s_posed = 1;
    }
    if (s_uv && (!s_uv_set || (m->uvx_anim && (n->anim_ticks != s_uv_ticks || n->anim_frac != s_uv_frac)))) {
        sasr_forest_uv(m, n->anim_ticks, n->anim_frac, s_uv);
        s_uv_ticks = n->anim_ticks; s_uv_frac = n->anim_frac; s_uv_set = 1;
    }
    if (anim && !++s_stamp) { memset(s_node_stamp, 0, sizeof(u32) * (size_t)(m->nnode + m->nface)); s_stamp = 1; }
    Reach near_far = { 0 };
    float (*reach)[4] = near_far.reach, span[3] = { 0 };         /* world -> v_sh, and how much it changes over a world unit */
    if (var >= HQD_SHADOW) {
        float vw = (float)(n->vp[2] - n->vp[0] + 1), vh = (float)(n->vp[3] - n->vp[1] + 1);
        float vp[4] = { vw / 256.0f, (2.0f * n->vp[0] + vw) / 256.0f - 1.0f, vh / 192.0f, (2.0f * n->vp[1] + vh) / 192.0f - 1.0f };
        for (int r = 0; r < 3; r++) {
            const float *R = L->rows + 4 * r;
            for (int i = 0; i < 4; i++) {
                const float *M = mvp + 4 * i;
                reach[r][i] = R[0] * (M[0] * vp[0] + M[3] * vp[1]) + R[1] * (M[1] * vp[2] + M[3] * vp[3]) + R[2] * M[3];
            }
            reach[r][3] += R[3];
            span[r] = sqrtf(reach[r][0] * reach[r][0] + reach[r][1] * reach[r][1] + reach[r][2] * reach[r][2]);
        }
        const float *V = n->world_to_view;
        float len = sqrtf(V[2] * V[2] + V[10] * V[10]);
        near_far.fwd[0] = len > 0.0f ? -V[2] / len : 0.0f; near_far.fwd[1] = len > 0.0f ? -V[10] / len : 0.0f;
        for (int i = 0; i < 4; i++) { near_far.up[i] = mvp[4 * i + 1] * vp[2] + mvp[4 * i + 3] * vp[3]; near_far.w[i] = mvp[4 * i + 3]; }
        memcpy(near_far.cam, cam, sizeof cam);
        near_far.limit = L->rows[16] * n->proj[5];
        near_far.far = var == HQD_SHADOW_FAR;
        near_far.size[0] = L->size[0]; near_far.size[1] = L->size[1];
    }
    /* LOD picks: entry i while the camera is closer than dist[i]. */
    u8 pick[256];
    for (int l = 0; l < m->nlod && l < 256; l++) {
        const SasrFoLod *L = &m->lod[l];
        float dx = L->centre[0] - cam[0], dy = L->centre[1] - cam[1], dz = L->centre[2] - cam[2];
        float d = sqrtf(dx * dx + dy * dy + dz * dz);
        u8 e = 0;
        while (e + 1 < L->n && d >= L->dist[e]) e++;
        pick[l] = e;
    }
    /* What the camera's volume shows: the course has coarse copies of its parts for far away, which
     * must not be drawn over the detailed ones (exp 0x40000000: draw everything). */
    const u8 *vis = n->volume && n->volume <= (u32)m->nvol && !(g_sasr_glr_exp & 0x40000000)
                  ? m->vis + (size_t)(n->volume - 1u) * (((size_t)m->nprim + 7u) / 8u) : NULL;
    int cnt = 0;
    for (int i = 0; i < m->nprim; i++) {
        const SasrFoPrim *P = &m->prim[i];
        if (vis && !(vis[i >> 3] >> (i & 7) & 1)) continue;
        int blended = P->mode >= SASR_FO_BLEND;
        if (blended != translucent) continue;
        if ((g_sasr_glr_exp & 0x100000) && blended) continue;           /* debug: no blended parts */
        if ((g_sasr_glr_exp & 0x200000) && P->radius > 8000.0f) continue; /* debug: no sky / sea */
        if (P->lod >= 0 && (P->lod >= 256 || pick[P->lod] != P->lod_entry)) continue;
        float c[3] = { P->centre[0], P->centre[1], P->centre[2] }, rad = P->radius;
        if (P->node >= 0 && anim) {             /* moved: centre through delta, radius by its largest scale */
            const float *d = s_delta + 12 * P->node;
            float sc = 0.0f;
            for (int r = 0; r < 3; r++) {
                c[r] = d[4 * r] * P->centre[0] + d[4 * r + 1] * P->centre[1] + d[4 * r + 2] * P->centre[2] + d[4 * r + 3];
                float l = d[r] * d[r] + d[4 + r] * d[4 + r] + d[8 + r] * d[8 + r];
                if (l > sc) sc = l;
            }
            rad *= sqrtf(sc);
        }
        int out = 0;
        for (int k = 0; k < 6 && !out; k++)
            out = pl[k][0] * c[0] + pl[k][1] * c[1] + pl[k][2] * c[2] + pl[k][3] < -rad;
        if (out) continue;
        if (var >= HQD_SHADOW) {
            float lo[3], hi[3];
            for (int r = 0; r < 3; r++) {
                float m = reach[r][0] * c[0] + reach[r][1] * c[1] + reach[r][2] * c[2] + reach[r][3];
                lo[r] = m - span[r] * rad; hi[r] = m + span[r] * rad;
            }
            if (P->mode == SASR_FO_ALPHATEST || !shiny_reaches(lo, hi)) continue;      /* leaves, fences: they cast */
        }
        {
            /* Blended: back to front by centre. Opaque: front to back by the far side of the
             * bounding sphere, so early depth rejects hidden pixels and the sky dome comes last. */
            float dx = c[0] - cam[0], dy = c[1] - cam[1], dz = c[2] - cam[2];
            float d2 = dx * dx + dy * dy + dz * dz;
            s_key[i] = translucent ? d2 : sqrtf(d2) + rad;
        }
        s_order[cnt++] = (u16)i;
    }
    if (!cnt) return 0;
    if (!(g_sasr_glr_exp & 0x400000))   /* debug: file order */
        qsort(s_order, (size_t)cnt, sizeof s_order[0], translucent ? cmp_far_first : cmp_near_first);

    p_glActiveTexture(GL_TEXTURE0);
    p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, var >= HQD_SHADOW ? s_cibo : s_ibo);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1); p_glEnableVertexAttribArray(2);
    p_glFrontFace(GL_CCW);
    p_glCullFace(GL_BACK);
    p_glDepthFunc(var >= HQD_SHADOW ? GL_EQUAL : GL_LESS);
    int cull = -1, mode = -1, cur_node = -2, cur_uvx = -2, cur_var = -1;
    const HqProg *Q = NULL;
    float cfg_x = -2.0f, cfg_y = -2.0f;
    u32 rgba = 0;
    int have_rgba = 0;
    GLuint bound = 0;
    if (s_abs) {
        p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(SasrFoVtx), (const void *)0);
        p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(SasrFoVtx), (const void *)12);
        p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(SasrFoVtx), (const void *)16);
    }
    if (need_n) {
        p_glEnableVertexAttribArray(3);
        if (s_abs) {
            p_glBindBuffer(GL_ARRAY_BUFFER, s_nbo);
            p_glVertexAttribPointer(3, 3, GL_BYTE, GL_TRUE, 4, (const void *)0);
            p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
        }
    }
    if (translucent) p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
    for (int k = 0; k < cnt; k++) {
        const SasrFoPrim *P = &m->prim[s_order[k]];
        /* Multiplied and added parts (shadows, glows) are not surfaces: never lit. */
        int v = P->mode == SASR_FO_MULTIPLY || P->mode == SASR_FO_ADDITIVE ? HQD_LIT_NONE : var;
        if (v != cur_var) {
            Q = use_prog(v, n, wmin, L);
            cur_var = v; cur_node = cur_uvx = -2; cfg_x = -2.0f; have_rgba = 0;
        }
        int c = !P->two_sided && !(g_sasr_glr_exp & 0x20000);
        if (c != cull) { if (c) p_glEnable(GL_CULL_FACE); else p_glDisable(GL_CULL_FACE); cull = c; }
        if (P->mode != mode) {
            mode = P->mode;
            if (var < HQD_SHADOW) switch (mode) {      /* (it multiplies) */
            case SASR_FO_BLEND: p_glEnable(GL_BLEND); p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); break;
            case SASR_FO_MULTIPLY: p_glEnable(GL_BLEND); p_glBlendFunc(GL_DST_COLOR, GL_ZERO); break;
            case SASR_FO_ADDITIVE: p_glEnable(GL_BLEND); p_glBlendFunc(GL_SRC_ALPHA, GL_ONE); break;
            default: p_glDisable(GL_BLEND); break;
            }
            p_glDepthMask(mode >= SASR_FO_BLEND || var >= HQD_SHADOW ? GL_FALSE : GL_TRUE);
        }
        float cx = P->mode == SASR_FO_ALPHATEST ? 0.5f : P->mode >= SASR_FO_BLEND ? P->aref : -1.0f;
        float cy = P->mode < SASR_FO_BLEND ? 1.0f : 0.0f;
        if (cx != cfg_x || cy != cfg_y) { p_glUniform4f(Q->cfg, cx, cy, 0.0f, 0.0f); cfg_x = cx; cfg_y = cy; }
        u32 col = (u32)P->rgba[0] | (u32)P->rgba[1] << 8 | (u32)P->rgba[2] << 16 | (u32)P->rgba[3] << 24;
        if (!have_rgba || col != rgba) {
            p_glUniform4f(Q->mat, P->rgba[0] / 255.0f, P->rgba[1] / 255.0f, P->rgba[2] / 255.0f, P->rgba[3] / 255.0f);
            rgba = col; have_rgba = 1;
        }
        GLuint tex = var >= HQD_SHADOW ? bound : s_white;
        /* The light buffer needs textures only for their holes. */
        if (var < HQD_SHADOW && P->tex >= 0 && P->tex < s_ntex && !(g_sasr_glr_exp & 0x80000) && (v != HQD_LIT_BUFFER || P->mode == SASR_FO_ALPHATEST)) {
            tex = s_tex[P->tex];
            if (tex != bound || (s_tex_wrap[P->tex] != 0xFF && s_tex_wrap[P->tex] != TEX_SET(P->wrap))) hqd_bind(s_tex, s_tex_wrap, P->tex, P->wrap);
            bound = tex;
        }
        if (tex != bound) { p_glBindTexture(GL_TEXTURE_2D, tex); bound = tex; }
        if (!s_abs) {
            const char *base = (const char *)(size_t)(P->vfirst * sizeof(SasrFoVtx));
            p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(SasrFoVtx), base);
            p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(SasrFoVtx), base + 12);
            p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(SasrFoVtx), base + 16);
            if (need_n) {
                p_glBindBuffer(GL_ARRAY_BUFFER, s_nbo);
                p_glVertexAttribPointer(3, 3, GL_BYTE, GL_TRUE, 4, (const void *)(size_t)(P->vfirst * 4u));
                p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
            }
        }
        int want_node = anim ? P->node : -1;
        if (want_node != cur_node) {
            /* row-major M uploaded as is = M^T: u_mvp * p */
            p_glUniformMatrix4fv(Q->mvp, 1, GL_FALSE, want_node >= 0 ? node_mvp(want_node, mvp) : mvp);
            if (need_n) {
                float wv[16];
                if (want_node >= 0) node_mul(want_node, n->world_to_view, wv);
                p_glUniformMatrix4fv(Q->wv, 1, GL_FALSE, want_node >= 0 ? wv : n->world_to_view);
            }
            cur_node = want_node;
        }
        int want_uvx = s_uv && !(g_sasr_glr_exp & 0x2000000) ? P->uvx : -1;   /* debug: no texture transforms */
        if (want_uvx != cur_uvx) {
            static const float ident[6] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
            const float *u = want_uvx >= 0 ? s_uv + 6 * want_uvx : ident;
            p_glUniform3f(Q->uvs, u[0], u[1], u[2]);
            p_glUniform3f(Q->uvt, u[3], u[4], u[5]);
            cur_uvx = want_uvx;
        }
        if (var >= HQD_SHADOW && want_node < 0) { draw_reached(s_order[k], &near_far); continue; }
        if (var == HQD_SHADOW) continue;            /* moving parts: with the far ones */
        p_glDrawElements(GL_TRIANGLES, (GLsizei)P->nidx, GL_UNSIGNED_SHORT, (const void *)(size_t)(P->ifirst * 2u));
    }
    if (need_n) p_glDisableVertexAttribArray(3);
    p_glDisable(GL_CULL_FACE);
    p_glDisable(GL_BLEND);
    p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    if (var < HQD_SHADOW) p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    p_glUseProgram(0);
    return cnt;
}

float hqd_near_w(const float P[16])
{
    /* Along the view axis (view z = t): clip z = t P10 + P14, clip w = t P11 + P15; near: z = -w. */
    float den = P[10] + P[11];
    if (den == 0.0f) return 0.0f;
    float t = -(P[14] + P[15]) / den, w = t * P[11] + P[15];
    return w > 0.0f ? w : 0.0f;
}
