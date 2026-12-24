/* HQ racer drawing (hq_racer_draw.h).
 *
 * One static vertex buffer per model (default pose, up to 4 DS joints per vertex) and one matrix
 * palette per racer: palette[k] = joint k of the list x SasrForestModel.bone[k], which takes the
 * default pose into the joint's space. The result is view space (world / 8), as for the DS polygons,
 * and goes through the list's own projection, so depths agree with them.
 *
 * Shading: vertex colour x material x texture x the DS lights of that draw, at every vertex, with the
 * mean reflection of the DS model's materials (SasrForestModel.amb, dif): a racer gets darker and
 * tinted where the game does that. The scene lighting (HqdLight) comes on top as for all else. */
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/hq_racer.h"
#include "hq_racer_draw.h"
#include "gl_renderer.h"

#define MAX_MODELS 12
#define IDLE_LISTS 1200u            /* a model not drawn for this many lists leaves the GL (10-20 s) */

static const char *k_vs =
    "attribute vec3 a_pos; attribute vec4 a_col; attribute vec2 a_uv; attribute vec3 a_nrm; attribute vec4 a_bone; attribute vec4 a_wgt;\n"
    "uniform HP vec4 u_b[BONES]; uniform HP mat4 u_proj; uniform HP vec4 u_vp; uniform HP vec4 u_wb; uniform mediump vec4 u_mat;\n"
    "uniform HP vec3 u_uvs; uniform HP vec3 u_uvt;\n"
    "uniform mediump vec3 u_la; uniform HP vec3 u_ld[4]; uniform mediump vec3 u_lc[4];\n"
    "varying lowp vec4 v_col; varying HP vec2 v_uv;\n"
    "#ifdef LIT\n"
    "varying HP vec3 v_vp; varying mediump vec3 v_n;\n"
    "#endif\n"
    "void main() {\n"
    "  ivec4 i = ivec4(a_bone + 0.5);\n"
    "  HP vec4 x = u_b[i.x] * a_wgt.x, y = u_b[i.x + 1] * a_wgt.x, z = u_b[i.x + 2] * a_wgt.x;\n"
    "  if (a_wgt.x < 0.999) {\n"
    "    x += u_b[i.y] * a_wgt.y + u_b[i.z] * a_wgt.z + u_b[i.w] * a_wgt.w;\n"
    "    y += u_b[i.y + 1] * a_wgt.y + u_b[i.z + 1] * a_wgt.z + u_b[i.w + 1] * a_wgt.w;\n"
    "    z += u_b[i.y + 2] * a_wgt.y + u_b[i.z + 2] * a_wgt.z + u_b[i.w + 2] * a_wgt.w;\n"
    "  }\n"
    "  HP vec4 q = vec4(a_pos, 1.0); HP vec3 p = vec3(dot(x, q), dot(y, q), dot(z, q));\n"
    "  HP vec3 n = normalize(vec3(dot(x.xyz, a_nrm), dot(y.xyz, a_nrm), dot(z.xyz, a_nrm)));\n"
    "  HP vec4 c = u_proj * vec4(p, 1.0);\n"
    "  HP float d = u_wb.x > 0.0 ? c.w - 2.0 * u_wb.x : c.z;\n"
    "  gl_Position = vec4(c.x * u_vp.x + c.w * u_vp.y, c.y * u_vp.z + c.w * u_vp.w, d, c.w);\n"
    "  mediump vec3 l = u_la;\n"
    "  for (int k = 0; k < 4; k++) l += u_lc[k] * max(0.0, -dot(u_ld[k], n));\n"
    "  v_col = vec4(a_col.rgb * u_mat.rgb * min(l, 1.0), a_col.a * u_mat.a);\n"
    "  HP vec3 t = vec3(a_uv, 1.0); v_uv = vec2(dot(u_uvs, t), dot(u_uvt, t));\n"
    "#ifdef LIT\n"
    "  v_vp = p; v_n = dot(n, p) > 0.0 ? -n : n;\n"
    "#endif\n"
    "#ifdef LSAMP\n"
    "  vlight(p, dot(n, p) > 0.0 ? -n : n);\n"
    "#endif\n"
    "}\n";
/* u_cfg: x alpha-test threshold, y 1 = write alpha 1. u_fogc: fog colour and density. */
static const char *k_fs_head =
    "varying lowp vec4 v_col; varying HP vec2 v_uv;\n"
    "uniform sampler2D u_tex; uniform vec4 u_cfg; uniform vec4 u_fogc;\n"
    "void main() {\n"
    "  vec4 c = texture2D(u_tex, v_uv) * v_col;\n"
    "  if (c.a < u_cfg.x) discard;\n";
static const char *k_fs_tail =
    "  c.rgb = mix(c.rgb, u_fogc.rgb, u_fogc.a);\n"
    "  if (u_cfg.y > 0.5) c.a = 1.0;\n"
    "  gl_FragColor = c;\n"
    "}\n";

typedef struct { GLuint p; int state; GLint b, proj, vp, wb, mat, uvs, uvt, la, ld, lc, cfg, fogc, lpos, lcol, amb, keep; } Prog;
static Prog s_pr[HQD_LIT_COUNT];
static HqdLinkFn s_link;
static const char *s_lit_vs, *s_lit_decl, *s_lit_body;
static GLuint s_white;

typedef struct { float x, y, z; s8 n[4]; u8 c[4]; float u, v; u8 b[4], w[4]; } Vtx;     /* 36 bytes; b = 3 x joint */
typedef struct {
    SasrForestModel *m;             /* own reference */
    GLuint vbo, ibo, *tex;
    u8 *wrap;
    float *uv;                      /* 6 per texture transform */
    u32 used;
} Gpu;
static Gpu s_gpu[MAX_MODELS];
static u32 s_lists, s_drawn;       /* lists latched; the last one with a racer */

typedef struct {
    SasrForestModel *m;             /* reference taken at the latch */
    SasrGxNative n;
    float pal[SASR_GX_POSE_BONES][12], lvec[4][3], lcol[4][3];
    float alpha, dist, w, z;        /* of its middle: world units, clip w, NDC z */
    float fog[4];
    int foggy;
} Racer;
static Racer s_r[SASR_GX_MAX_POSE];
static int s_nr;
static u32 s_live;                  /* bit i: native draw i */

static int prog_build(int var)
{
    static const char *const attribs[6] = { "a_pos", "a_col", "a_uv", "a_nrm", "a_bone", "a_wgt" };
    static char vs[4096], fs[8192];
    Prog *P = &s_pr[var];
    char def[96];
    GLint ok = 0;
    int n = snprintf(def, sizeof def, "#define BONES %d\n", 3 * SASR_GX_POSE_BONES);
    if (var == HQD_LIT_SAMPLE) snprintf(def + n, sizeof def - (size_t)n, "#define LSAMP\n#define NL %d\n", HQD_LIGHTS);
    else if (var) snprintf(def + n, sizeof def - (size_t)n, "#define LIT %d\n%s", HQD_LIGHTS, var == HQD_LIT_BUFFER ? "#define LBUF\n" : "");
    snprintf(vs, sizeof vs, "%s%s%s", def, var ? s_lit_vs : "", k_vs);
    snprintf(fs, sizeof fs, "%s%s%s%s%s", def, var ? s_lit_decl : "", k_fs_head, var ? s_lit_body : "", k_fs_tail);
    P->p = s_link(vs, fs, attribs, 6);
    if (P->p) p_glGetProgramiv(P->p, GL_LINK_STATUS, &ok);
    P->state = ok ? 1 : -1;
    if (!ok) { SLOG_W("hq racers: program %d failed", var); return 0; }
#define U(f, name) P->f = p_glGetUniformLocation(P->p, name)
    U(b, "u_b"); U(proj, "u_proj"); U(vp, "u_vp"); U(wb, "u_wb"); U(mat, "u_mat"); U(uvs, "u_uvs"); U(uvt, "u_uvt");
    U(la, "u_la"); U(ld, "u_ld"); U(lc, "u_lc"); U(cfg, "u_cfg"); U(fogc, "u_fogc");
    U(lpos, "u_lpos"); U(lcol, "u_lcol"); U(amb, "u_amb"); U(keep, "u_keep");
#undef U
    p_glUseProgram(P->p);
    p_glUniform1i(p_glGetUniformLocation(P->p, "u_tex"), 0);
    p_glUniform4f(p_glGetUniformLocation(P->p, "u_mask"), 1.0f, 0.0f, 0.0f, 0.0f);
    p_glUseProgram(0);
    return 1;
}

static void gpu_drop(Gpu *G)
{
    if (!G->m) return;
    if (G->vbo) p_glDeleteBuffers(1, &G->vbo);
    if (G->ibo) p_glDeleteBuffers(1, &G->ibo);
    if (G->tex && G->m->ntex) p_glDeleteTextures(G->m->ntex, G->tex);
    free(G->tex); free(G->wrap); free(G->uv);
    sasr_forest_release(G->m);
    memset(G, 0, sizeof *G);
}

void hqr_reset(void) { for (int i = 0; i < MAX_MODELS; i++) gpu_drop(&s_gpu[i]); }

int hqr_init(HqdLinkFn link, const char *lit_vs, const char *lit_decl, const char *lit_body)
{
    /* Also after a context loss: the old names are gone with it. */
    for (int i = 0; i < MAX_MODELS; i++) {
        if (!s_gpu[i].m) continue;
        s_gpu[i].vbo = s_gpu[i].ibo = 0;
        free(s_gpu[i].tex); s_gpu[i].tex = NULL;
        gpu_drop(&s_gpu[i]);
    }
    memset(s_pr, 0, sizeof s_pr);
    s_link = link; s_lit_vs = lit_vs; s_lit_decl = lit_decl; s_lit_body = lit_body;
    if (!prog_build(HQD_LIT_NONE)) return 0;
    static const u32 white = 0xFFFFFFFFu;
    p_glGenTextures(1, &s_white);
    p_glBindTexture(GL_TEXTURE_2D, s_white);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return 1;
}

/* ------------------------------------------------------------------ latch */
int hqr_live(u32 native) { return (s_live >> native) & 1u; }
float hqr_near_w(void) { return s_nr ? hqd_near_w(s_r[0].n.proj) : 0.0f; }

int hqr_latch(const SasrGxFrame *F)
{
    for (int i = 0; i < s_nr; i++) sasr_forest_release(s_r[i].m);
    s_nr = 0; s_live = 0;
    s_lists++;
    if (s_pr[HQD_LIT_NONE].state <= 0 || (g_sasr_glr_exp & 0x20000000)) return 0;
    for (u32 i = 0; i < F->nnative; i++) {
        const SasrGxNative *N = &F->native[i];
        if (N->kind != SASR_GXN_RACER) continue;
        SasrForestModel *m = sasr_hqracer_acquire(N->arg);
        if (!m) continue;
        if (!m->nbone || (u32)m->nbone != N->nbone) { sasr_forest_release(m); continue; }
        Racer *R = &s_r[s_nr++];
        const SasrGxPose *Q = &F->pose[N->pose];
        s_live |= 1u << i;
        R->m = m; R->n = *N; R->alpha = 1.0f; R->foggy = 0;
        memset(R->fog, 0, sizeof R->fog);
        memcpy(R->lvec, Q->lvec, sizeof R->lvec); memcpy(R->lcol, Q->lcol, sizeof R->lcol);
        for (int b = 0; b < m->nbone; b++) {
            const float *A = Q->bone[b], *B = m->bone + 12 * b;
            for (int r = 0; r < 3; r++) for (int k = 0; k < 4; k++)
                R->pal[b][4 * r + k] = A[4 * r] * B[k] + A[4 * r + 1] * B[4 + k] + A[4 * r + 2] * B[8 + k] + (k == 3 ? A[4 * r + 3] : 0.0f);
        }
        /* Where it is: the middle of its default box, with the first joint. */
        const float *P = R->pal[0], *J = N->proj;
        float c[3], v[3];
        for (int k = 0; k < 3; k++) c[k] = 0.5f * (m->bmin[k] + m->bmax[k]);
        for (int r = 0; r < 3; r++) v[r] = P[4 * r] * c[0] + P[4 * r + 1] * c[1] + P[4 * r + 2] * c[2] + P[4 * r + 3];
        R->dist = 8.0f * sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        R->w = v[0] * J[3] + v[1] * J[7] + v[2] * J[11] + J[15];
        R->z = R->w > 0.0f ? (v[0] * J[2] + v[1] * J[6] + v[2] * J[10] + J[14]) / R->w : 0.0f;
    }
    if (s_nr) s_drawn = s_lists;
    else if (s_lists - s_drawn == IDLE_LISTS) hqr_reset();
    if (!s_nr) return 0;
    /* See-through (ghosts) and fog as most of the DS racer's polygons have them. */
    static u32 hist[SASR_GX_MAX_NATIVE][32], fog[SASR_GX_MAX_NATIVE][2];
    memset(hist, 0, sizeof hist); memset(fog, 0, sizeof fog);
    for (u32 i = 0; i < F->npoly; i++) {
        const SasrGxPoly *P = &F->poly[i];
        if (!P->rep || P->rep > SASR_GX_MAX_NATIVE) continue;
        hist[P->rep - 1][(P->attr >> 16) & 31u]++;
        fog[P->rep - 1][(P->attr >> 15) & 1u]++;
    }
    int k = 0;
    for (u32 i = 0; i < F->nnative; i++) {
        if (!hqr_live(i)) continue;
        u32 best = 31;
        for (u32 a = 0; a < 32; a++) if (hist[i][a] > hist[i][best]) best = a;
        s_r[k].alpha = (float)best / 31.0f;
        s_r[k++].foggy = fog[i][1] > fog[i][0];
    }
    return s_nr;
}

void hqr_fog(const float col[3], float (*at)(float w, float z))
{
    for (int i = 0; i < s_nr; i++) {
        if (!s_r[i].foggy) continue;
        memcpy(s_r[i].fog, col, 3 * sizeof *col);
        s_r[i].fog[3] = at(s_r[i].w, s_r[i].z);
    }
}

/* ------------------------------------------------------------------ upload */
static Gpu *gpu_get(SasrForestModel *m)
{
    Gpu *G = NULL;
    for (int i = 0; i < MAX_MODELS; i++) {
        if (s_gpu[i].m == m) { s_gpu[i].used = s_lists; return &s_gpu[i]; }
        if (s_gpu[i].m && s_lists - s_gpu[i].used > IDLE_LISTS) gpu_drop(&s_gpu[i]);
        if (!G || (G->m && (!s_gpu[i].m || s_gpu[i].used < G->used))) G = &s_gpu[i];
    }
    if (m->nvtx > 65536u) return NULL;
    gpu_drop(G);
    Vtx *v = malloc(m->nvtx * sizeof *v);
    u16 *ix = malloc(m->nidx * 2u);
    G->tex = calloc((size_t)(m->ntex ? m->ntex : 1), sizeof *G->tex);
    G->wrap = calloc((size_t)(m->ntex ? m->ntex : 1), 1);
    G->uv = m->nuvx ? malloc((size_t)m->nuvx * 6u * sizeof *G->uv) : NULL;
    if (!v || !ix || !G->tex || !G->wrap || (m->nuvx && !G->uv)) {
        free(v); free(ix); free(G->tex); free(G->wrap); free(G->uv);
        memset(G, 0, sizeof *G);
        return NULL;
    }
    sasr_forest_ref(m);
    G->m = m; G->used = s_lists;
    for (u32 i = 0; i < m->nvtx; i++) {
        const SasrFoVtx *a = &m->vtx[i];
        const SasrFoSkin *S = &m->skin[i];
        Vtx *o = &v[i];
        int top = 0;                                /* heaviest first: the shader stops there for one bone */
        for (int k = 1; k < 4; k++) if (S->w[k] > S->w[top]) top = k;
        o->x = a->x; o->y = a->y; o->z = a->z; o->u = a->u; o->v = a->v;
        memcpy(o->n, S->n, 4);
        o->c[0] = a->r; o->c[1] = a->g; o->c[2] = a->b; o->c[3] = a->a;
        for (int k = 0; k < 4; k++) {
            int s = k == 0 ? top : k == top ? 0 : k;
            o->b[k] = (u8)(3 * S->b[s]); o->w[k] = S->w[s];
        }
    }
    for (int i = 0; i < m->nprim; i++)
        for (u32 k = 0; k < m->prim[i].nidx; k++) ix[m->prim[i].ifirst + k] = (u16)(m->idx[m->prim[i].ifirst + k] + m->prim[i].vfirst);
    p_glGenBuffers(1, &G->vbo);
    p_glBindBuffer(GL_ARRAY_BUFFER, G->vbo);
    p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(m->nvtx * sizeof *v), v, GL_STATIC_DRAW);
    p_glGenBuffers(1, &G->ibo);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, G->ibo);
    p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(m->nidx * 2u), ix, GL_STATIC_DRAW);
    free(v); free(ix);
    u32 texels = hqd_textures(m, G->tex, G->wrap);
    if (G->uv) sasr_forest_uv(m, 0, 0.0f, G->uv);
    SLOG_I("hq racers: uploaded %s: %u vertices, %u triangles, %d textures (%u texels)", m->name, m->nvtx, m->nidx / 3, m->ntex, texels);
    return G;
}

/* ------------------------------------------------------------------ draw */
static const Prog *use_prog(int var, float wmin, const HqdLight *L)
{
    const Prog *P = &s_pr[var];
    p_glUseProgram(P->p);
    p_glUniform4f(P->wb, wmin, 0.0f, 0.0f, 0.0f);
    if (!var) return P;
    p_glUniform4f(P->amb, L->f->ambient[0], L->f->ambient[1], L->f->ambient[2], L->f->steps);
    p_glUniform3f(P->keep, L->f->keep[0], L->f->keep[1], L->f->keep[2]);
    p_glUniform4fv(P->lpos, HQD_LIGHTS, &L->f->pos[0][0]);
    p_glUniform3fv(P->lcol, HQD_LIGHTS, &L->f->col[0][0]);
    return P;
}

static void racer_uniforms(const Prog *P, const Racer *R)
{
    const SasrGxNative *n = &R->n;
    float vw = (float)(n->vp[2] - n->vp[0] + 1), vh = (float)(n->vp[3] - n->vp[1] + 1), lc[4][3];
    p_glUniform4fv(P->b, 3 * R->m->nbone, &R->pal[0][0]);
    p_glUniformMatrix4fv(P->proj, 1, GL_FALSE, n->proj);        /* row vectors as is = column vectors */
    p_glUniform4f(P->vp, vw / 256.0f, (2.0f * n->vp[0] + vw) / 256.0f - 1.0f, vh / 192.0f, (2.0f * n->vp[1] + vh) / 192.0f - 1.0f);
    p_glUniform4f(P->fogc, R->fog[0], R->fog[1], R->fog[2], R->fog[3]);
    for (int i = 0; i < 4; i++) for (int k = 0; k < 3; k++) lc[i][k] = R->lcol[i][k] * R->m->dif;
    p_glUniform3fv(P->ld, 4, &R->lvec[0][0]);
    p_glUniform3fv(P->lc, 4, &lc[0][0]);
}

/* One pass over a racer's parts. ghost: every part, blended with the racer's alpha. */
static void parts(const Racer *R, const Gpu *G, const Prog *P, int translucent, int ghost)
{
    const SasrForestModel *m = R->m;
    float la[3] = { 0, 0, 0 };
    for (int i = 0; i < 4; i++) for (int k = 0; k < 3; k++) la[k] += R->lcol[i][k] * m->amb;
    int dark = la[0] + la[1] + la[2] <= 0.0f;                   /* no DS light on: unlit */
    for (int i = 0; i < m->nprim; i++) {
        const SasrFoPrim *p = &m->prim[i];
        int blended = p->mode >= SASR_FO_BLEND;
        if (!ghost && blended != translucent) continue;
        if (p->lod >= 0) {
            const SasrFoLod *D = &m->lod[p->lod];
            u8 e = 0;
            while (e + 1 < D->n && R->dist >= D->dist[e]) e++;
            if (e != p->lod_entry) continue;
        }
        if (p->unlit || dark) p_glUniform3f(P->la, 1.0f, 1.0f, 1.0f);
        else p_glUniform3f(P->la, la[0], la[1], la[2]);
        if (p->two_sided) p_glDisable(GL_CULL_FACE); else p_glEnable(GL_CULL_FACE);
        if (blended || ghost) {
            p_glEnable(GL_BLEND);
            if (p->mode == SASR_FO_MULTIPLY && !ghost) p_glBlendFunc(GL_DST_COLOR, GL_ZERO);
            else p_glBlendFunc(GL_SRC_ALPHA, p->mode == SASR_FO_ADDITIVE ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA);
        } else p_glDisable(GL_BLEND);
        p_glDepthMask(blended || ghost ? GL_FALSE : GL_TRUE);
        p_glUniform4f(P->cfg, p->mode == SASR_FO_ALPHATEST ? 0.5f * R->alpha : blended ? p->aref * R->alpha : -1.0f, blended || ghost ? 0.0f : 1.0f, 0.0f, 0.0f);
        p_glUniform4f(P->mat, p->rgba[0] / 255.0f, p->rgba[1] / 255.0f, p->rgba[2] / 255.0f, p->rgba[3] / 255.0f * R->alpha);
        static const float ident[6] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
        const float *u = p->uvx >= 0 && G->uv ? G->uv + 6 * p->uvx : ident;
        p_glUniform3f(P->uvs, u[0], u[1], u[2]);
        p_glUniform3f(P->uvt, u[3], u[4], u[5]);
        if (p->tex >= 0 && p->tex < m->ntex) hqd_bind(G->tex, G->wrap, p->tex, p->wrap);
        else p_glBindTexture(GL_TEXTURE_2D, s_white);
        p_glDrawElements(GL_TRIANGLES, (GLsizei)p->nidx, GL_UNSIGNED_SHORT, (const void *)(size_t)(p->ifirst * 2u));
    }
}

int hqr_draw(int translucent, float wmin, const HqdLight *L)
{
    if (!s_nr) return 0;
    int var = L ? L->var : HQD_LIT_NONE;
    if (var == HQD_SHADOW) return 0;
    if (translucent) {
        int any = 0;
        for (int i = 0; i < s_nr && !any; i++) {
            any = s_r[i].alpha < 0.99f;
            for (int k = 0; k < s_r[i].m->nprim && !any; k++) any = s_r[i].m->prim[k].mode >= SASR_FO_BLEND;
        }
        if (!any) return 0;                         /* before any GL state changes */
    }
    if (var && !s_pr[var].state) prog_build(var);
    if (var && s_pr[var].state < 0) { if (var == HQD_LIT_BUFFER) return 0; var = HQD_LIT_NONE; }
    const Prog *P = use_prog(var, wmin, L);
    p_glActiveTexture(GL_TEXTURE0);
    p_glFrontFace(GL_CCW);
    p_glCullFace(GL_BACK);
    p_glDepthFunc(GL_LESS);
    for (int i = 0; i < 6; i++) p_glEnableVertexAttribArray((GLuint)i);
    /* Opaque: nearest first, blended: farthest first. */
    int order[SASR_GX_MAX_POSE];
    for (int i = 0; i < s_nr; i++) {
        int k = i;
        while (k > 0 && (translucent ? s_r[order[k - 1]].dist < s_r[i].dist : s_r[order[k - 1]].dist > s_r[i].dist)) { order[k] = order[k - 1]; k--; }
        order[k] = i;
    }
    for (int q = 0; q < s_nr; q++) {
        const Racer *R = &s_r[order[q]];
        int ghost = R->alpha < 0.99f;
        if ((ghost && !translucent) || R->alpha <= 0.0f) continue;
        const Gpu *G = gpu_get(R->m);
        if (!G) continue;
        racer_uniforms(P, R);
        p_glBindBuffer(GL_ARRAY_BUFFER, G->vbo);
        p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, G->ibo);
        p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vtx), (const void *)offsetof(Vtx, x));
        p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vtx), (const void *)offsetof(Vtx, c));
        p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(Vtx), (const void *)offsetof(Vtx, u));
        p_glVertexAttribPointer(3, 3, GL_BYTE, GL_TRUE, sizeof(Vtx), (const void *)offsetof(Vtx, n));
        p_glVertexAttribPointer(4, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Vtx), (const void *)offsetof(Vtx, b));
        p_glVertexAttribPointer(5, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vtx), (const void *)offsetof(Vtx, w));
        p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, !translucent);
        if (ghost) {
            /* Depth first, so that only its nearest surfaces are blended. */
            Racer D = *R;
            D.alpha = 1.0f;
            p_glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
            parts(&D, G, P, 0, 0);
            p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
            p_glDepthFunc(GL_LEQUAL);
            parts(R, G, P, 1, 1);
            p_glDepthFunc(GL_LESS);
        } else parts(R, G, P, translucent, 0);
    }
    for (int i = 3; i < 6; i++) p_glDisableVertexAttribArray((GLuint)i);
    p_glDisable(GL_CULL_FACE);
    p_glDisable(GL_BLEND);
    p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    p_glUseProgram(0);
    return 1;
}
