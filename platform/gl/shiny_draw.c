/* Shiny mode, renderer side (see shiny_draw.h, sasr/shiny.h).
 *
 * Shadows: classic stencil shadow volumes. Per caster the triangles facing the sun are found from
 * their geometric normals; an edge that belongs to only one of them is on the silhouette and gets a
 * side wall away from the sun; the lit triangles close the volume at the top and, moved, at the
 * bottom. Meshes need not be closed: whatever faces the sun forms a volume of its own. The volumes are
 * counted where they are *behind* the scene ("depth fail"), so a camera inside one is no problem. They
 * end a little below the ground the game's own drop shadow lies on, so nothing reaches a road below.
 * The casters' own pixels stay unshadowed: at this polygon count self-shadows are only noise.
 *
 * Shine: a 32 x 32 picture of the surroundings in sphere-map layout (view space), shrunk from the last
 * frame, with the sun's glint in its alpha, unfiltered and in DS colours. The racers' shiny polygons are
 * drawn again over their visible pixels and look it up along the reflected view ray. Position and normal
 * are taken at the middle of a block (a grid fixed on the car), so a block has one colour, like the texels
 * of a DS model (GPUs without derivatives: smooth). One texture read per pixel, and only on racers. */
#include <math.h>
#include <stddef.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/shiny.h"
#include "shiny_draw.h"

#define ENV_SIZE   32
#define CAST_FAR   (1800.0f / 8.0f)     /* view units (world / 8): casters farther away only show as a few pixels */
#define SHINE_FAR  (1400.0f / 8.0f)     /* reflections fade out up to here */
#define GROUND_PAD (6.0f / 8.0f)        /* volumes end this far below the ground: bumps, slopes */
#define REACH      (60.0f / 8.0f)       /* without a known ground: how far down a volume goes, */
#define REACH_MAX  (400.0f / 8.0f)      /* and the most in any case */
#define TRACK_FAR  (5000.0f / 8.0f)     /* landmarks */
#define TRACK_REACH (1500.0f / 8.0f)
#define TRACK_SINK (1.0f / 8.0f)        /* their volumes start this far under the surface: no speckles on it */
#define BLOCK      (0.7f / 8.0f)        /* reflection blocks: at least this wide (a car is ~30 units long) */
#define BIAS       0.002f               /* shine: towards the eye, as a fraction of the distance */

typedef struct { float x, y, z, w; } VolVtx;
typedef struct { float x, y, z, w, v[3], s, t; signed char n[4]; } ShineVtx;      /* n[3]: strength x 127 */

static const char *k_vs_vol = "attribute vec4 a_pos; void main() { gl_Position = a_pos; }\n";
static const char *k_fs_vol = "uniform vec4 u_col; void main() { gl_FragColor = u_col; }\n";
static const char *k_vs_env =
    "attribute vec2 a_pos; attribute vec2 a_uv; varying HP vec2 v_uv;\n"
    "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_uv = a_uv; }\n";
/* v_uv = the sphere map position (-1..1). Behind the camera there is no picture: what is ahead stands
 * in for it, mirrored. 16 reads spread over about a texel's share of the picture. */
static const char *k_fs_env =
    "varying HP vec2 v_uv; uniform sampler2D u_pic; uniform HP vec4 u_proj; uniform HP vec3 u_sun; uniform HP vec4 u_used;\n"
    "void main() {\n"
    "  HP vec2 m = v_uv; HP float r2 = dot(m, m);\n"
    "  if (r2 > 0.98) { m *= sqrt(0.98 / r2); r2 = 0.98; }\n"
    "  HP float nz = sqrt(1.0 - r2);\n"
    "  HP vec3 r = vec3(2.0 * nz * m, 2.0 * nz * nz - 1.0);\n"
    "  HP vec2 p = clamp(r.xy / max(abs(r.z), 0.3) * u_proj.xy + u_proj.zw, -0.94, 0.94);\n"
    "  vec3 c = vec3(0.0);\n"
    "  for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) {\n"
    "    HP vec2 q = p + (vec2(float(i), float(j)) - 1.5) * 0.035;\n"
    "    c += texture2D(u_pic, vec2((q.x * 0.5 + 0.5) * u_used.x, q.y * 0.5 + 0.5)).rgb;\n"
    "  }\n"
    "  c = floor(c * (u_used.y / 16.0) + 0.5) / u_used.y;\n"
    "  gl_FragColor = vec4(c, smoothstep(0.90, 0.985, dot(r, u_sun)));\n"
    "}\n";
static const char *k_vs_shine =
    "attribute vec4 a_pos; attribute vec3 a_view; attribute vec4 a_nrm; attribute vec2 a_uv;\n"
    "varying HP vec2 v_t;\n"
    "varying HP vec3 v_v; varying mediump vec3 v_n; varying lowp float v_k;\n"
    "void main() { gl_Position = a_pos; v_v = a_view; v_n = a_nrm.xyz; v_k = a_nrm.w; v_t = a_uv; }\n";
/* Drawn with blending ONE, 1 - SRC_ALPHA: the reflection takes the place of part of the paint, the
 * glint is added. Stronger at grazing angles. */
static const char *k_fs_shine =
    "varying HP vec3 v_v; varying mediump vec3 v_n; varying lowp float v_k;\n"
    "uniform sampler2D u_env; uniform mediump vec4 u_sun; varying HP vec2 v_t;\n"
    "void main() {\n"
    "  HP vec3 p = v_v; HP vec3 q = v_n;\n"
    "#ifdef DERIV\n"
    /* o = the way to the block's middle in screen pixels: J o = d. */
    "  HP vec2 jx = dFdx(v_t); HP vec2 jy = dFdy(v_t); HP vec2 d2 = floor(v_t) + 0.5 - v_t;\n"
    "  HP float det = jx.x * jy.y - jx.y * jy.x;\n"
    "  if (abs(det) > 1e-6) {\n"
    "    HP vec2 o = clamp(vec2(d2.x * jy.y - d2.y * jy.x, jx.x * d2.y - jx.y * d2.x) / det, -40.0, 40.0);\n"
    "    p += dFdx(v_v) * o.x + dFdy(v_v) * o.y; q += dFdx(v_n) * o.x + dFdy(v_n) * o.y;\n"
    "  }\n"
    "#endif\n"
    "  mediump vec3 e = vec3(normalize(p)); mediump vec3 n = vec3(normalize(q));\n"
    "  mediump float d = min(dot(e, n), 0.0);\n"
    "  mediump vec3 r = e - 2.0 * d * n;\n"
    "  mediump vec2 m = r.xy / (2.0 * sqrt(max((r.z + 1.0) * 0.5, 0.01)));\n"
    "  lowp vec4 t = texture2D(u_env, m * 0.5 + 0.5);\n"
    "  mediump float f = 1.0 + d; f = v_k * (0.55 + 0.45 * f * f);\n"
    "  gl_FragColor = vec4(t.rgb * f + u_sun.rgb * (t.a * min(v_k * 2.0, 1.0)), f * 0.8);\n"
    "}\n";

static ShinyLink s_link, s_link_deriv;
static int s_built;                     /* 0 not yet, 1 ready, -1 failed */
static GLuint s_pvol, s_penv, s_pshine[2] /* in blocks, filtered */, s_env_tex, s_env_fbo;
static GLint u_vcol, u_eproj, u_esun, u_eused, u_ssun[2];
#define N_RING 3
static GLuint s_vbo[N_RING][2];
static int s_ring;

/* The latched list */
static struct {
    int on, stencil, shine;             /* shine: the environment picture is there */
    SasrShinyFrame f;
    float P[16];                        /* view -> GL clip x, y, w (row vectors), viewport included */
    float sx, ox, sy, oy, wmin;
    u32 nobj, npoly, nvtx;
} s;
static SasrGxMeshObj s_obj[SASR_GX_MESH_OBJS];
static SasrGxMeshPoly s_poly[SASR_GX_MESH_POLYS];
static SasrGxMeshVertex s_mv[SASR_GX_MESH_VERTS];
static u8 s_hole[SASR_GX_MESH_POLYS];   /* texture with see-through texels */

#define MAX_VOL (SASR_GX_MESH_POLYS * 12)
static VolVtx s_vol[MAX_VOL];
static u32 s_nvol;
static ShineVtx s_sh[SASR_GX_MESH_POLYS * 6];

void shiny_init(ShinyLink link, ShinyLink link_deriv)
{
    s_link = link; s_link_deriv = link_deriv;
    s_built = 0;
    s.on = 0;
    s_env_tex = s_env_fbo = 0;
    s_vbo[0][0] = 0;
}

static int linked(GLuint p)
{
    GLint ok = 0;
    if (p) p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
    return ok != 0;
}

static int build(void)
{
    static const char *const a1[] = { "a_pos" }, *const a2[] = { "a_pos", "a_uv" }, *const a4[] = { "a_pos", "a_view", "a_nrm", "a_uv" };
    s_pvol = s_link(k_vs_vol, k_fs_vol, a1, 1);
    s_penv = s_link(k_vs_env, k_fs_env, a2, 2);
    s_pshine[1] = s_link(k_vs_shine, k_fs_shine, a4, 4);
    s_pshine[0] = s_link_deriv(k_vs_shine, k_fs_shine, a4, 4);
    int blocks = linked(s_pshine[0]);
    if (!blocks) s_pshine[0] = s_pshine[1];
    if (!linked(s_pvol) || !linked(s_penv) || !linked(s_pshine[1])) { SLOG_W("GL: shiny mode programs failed: no shiny mode"); return -1; }
    u_vcol = p_glGetUniformLocation(s_pvol, "u_col");
    u_eproj = p_glGetUniformLocation(s_penv, "u_proj");
    u_esun = p_glGetUniformLocation(s_penv, "u_sun");
    u_eused = p_glGetUniformLocation(s_penv, "u_used");
    p_glUseProgram(s_penv);
    p_glUniform1i(p_glGetUniformLocation(s_penv, "u_pic"), 0);
    for (int i = 0; i < 2; i++) {
        u_ssun[i] = p_glGetUniformLocation(s_pshine[i], "u_sun");
        p_glUseProgram(s_pshine[i]);
        p_glUniform1i(p_glGetUniformLocation(s_pshine[i], "u_env"), 0);
    }
    for (int i = 0; i < N_RING; i++) p_glGenBuffers(2, s_vbo[i]);
    p_glActiveTexture(GL_TEXTURE0);
    p_glGenTextures(1, &s_env_tex);
    p_glBindTexture(GL_TEXTURE_2D, s_env_tex);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ENV_SIZE, ENV_SIZE, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    p_glGenFramebuffers(1, &s_env_fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_env_fbo);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_env_tex, 0);
    if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { SLOG_W("GL: shiny mode: environment target incomplete: no shiny mode"); return -1; }
    SLOG_I("GL: shiny mode ready (%s reflections)", blocks ? "pixellated or filtered" : "only smooth");
    return 1;
}

/* ------------------------------------------------------------------ latch */
int shiny_on(void) { return s.on; }

int shiny_replaces_drop_shadow(s32 w) { return s.on && s.stencil && (s.f.parts & SASR_SHINY_RACERS) && (float)w / 4096.0f < CAST_FAR; }

void shiny_latch(const SasrGxFrame *F, float wmin, int stencil, int (*solid)(u32 tex, u32 pltt))
{
    const SasrGxNative *C = NULL;
    s.on = 0;
    for (u32 i = 0; i < F->nnative; i++) if (F->native[i].kind == SASR_GXN_SHINY) C = &F->native[i];
    if (!C || wmin <= 0.0f || !F->nmobj || !s_link || s_built < 0 || C->proj[0] == 0.0f || C->proj[5] == 0.0f) return;
    if (!sasr_shiny_latch(C, &s.f)) return;
    /* clip = view * P; the viewport is folded in as gl_renderer.c does: x' = x sx + w ox. */
    float vw = (float)(C->vp[2] - C->vp[0] + 1), vh = (float)(C->vp[3] - C->vp[1] + 1);
    s.sx = vw / 256.0f; s.ox = (2.0f * C->vp[0] + vw) / 256.0f - 1.0f;
    s.sy = vh / 192.0f; s.oy = (2.0f * C->vp[1] + vh) / 192.0f - 1.0f;
    for (int r = 0; r < 4; r++) {
        s.P[r * 4 + 3] = C->proj[r * 4 + 3];
        s.P[r * 4] = C->proj[r * 4] * s.sx + C->proj[r * 4 + 3] * s.ox;
        s.P[r * 4 + 1] = C->proj[r * 4 + 1] * s.sy + C->proj[r * 4 + 3] * s.oy;
    }
    s.wmin = wmin; s.stencil = stencil;
    s.nobj = F->nmobj; s.npoly = F->nmpoly; s.nvtx = F->nmvtx;
    memcpy(s_obj, F->mobj, s.nobj * sizeof s_obj[0]);
    memcpy(s_poly, F->mpoly, s.npoly * sizeof s_poly[0]);
    memcpy(s_mv, F->mvtx, s.nvtx * sizeof s_mv[0]);
    for (u32 i = 0; i < s.npoly; i++) {
        const SasrGxMeshPoly *P = &s_poly[i];
        if (i && P->tex == s_poly[i - 1].tex && P->pltt == s_poly[i - 1].pltt) { s_hole[i] = s_hole[i - 1]; continue; }
        s_hole[i] = !P->trans && ((P->tex >> 26) & 7u) && !solid(P->tex, P->pltt);
    }
    s.on = 1; s.shine = 0;
}

/* ------------------------------------------------------------------ shadow volumes */
static float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static void vpos(const SasrGxMeshVertex *v, float o[3]) { for (int i = 0; i < 3; i++) o[i] = (float)v->v[i] / 4096.0f; }

/* Depth as build_3d in gl_renderer.c: z = w - 2 wmin. */
static VolVtx clip_of(const float v[3])
{
    VolVtx o;
    o.x = v[0] * s.P[0] + v[1] * s.P[4] + v[2] * s.P[8] + s.P[12];
    o.y = v[0] * s.P[1] + v[1] * s.P[5] + v[2] * s.P[9] + s.P[13];
    o.w = v[0] * s.P[3] + v[1] * s.P[7] + v[2] * s.P[11] + s.P[15];
    o.z = o.w - 2.0f * s.wmin;
    return o;
}

typedef struct { float n[3], d, c[3]; } Ground;     /* plane n . p = d, centre of the drop shadow */

/* Vertices of one caster by position, and the edges of its lit triangles. */
#define VHASH 4096
#define EHASH 8192
typedef struct { s32 k[3]; u32 stamp; VolVtx top, bot; } HVert;
typedef struct { u16 a, b; s16 n; u32 stamp; } HEdge;
static HVert s_hv[VHASH];
static HEdge s_he[EHASH];
static u16 s_elist[EHASH];
static u32 s_stamp;

static int vert_id(const SasrGxMeshVertex *v, const float down[3], const Ground *G, float reach, float most, float sink)
{
    u32 h = ((u32)v->v[0] * 73856093u) ^ ((u32)v->v[1] * 19349663u) ^ ((u32)v->v[2] * 83492791u);
    h ^= h >> 15;
    for (u32 i = 0; i < VHASH / 2; i++) {
        HVert *H = &s_hv[(h + i) & (VHASH - 1)];
        if (H->stamp == s_stamp) {
            if (H->k[0] == v->v[0] && H->k[1] == v->v[1] && H->k[2] == v->v[2]) return (int)(H - s_hv);
            continue;
        }
        float p[3], q[3], t = reach;
        vpos(v, p);
        if (G) {
            t = (dot3(G->n, p) - G->d + GROUND_PAD) / -dot3(G->n, down);
            t = t < sink ? sink : t > most ? most : t;
        }
        for (int c = 0; c < 3; c++) q[c] = p[c] + down[c] * t;
        H->stamp = s_stamp;
        memcpy(H->k, v->v, sizeof H->k);
        for (int c = 0; c < 3; c++) p[c] += down[c] * sink;
        H->top = clip_of(p); H->bot = clip_of(q);
        return (int)(H - s_hv);
    }
    return -1;
}

static int edge_add(int a, int b, int *ne)
{
    int lo = a < b ? a : b, hi = a < b ? b : a;
    u32 h = (u32)lo * 40503u ^ (u32)hi * 9973u;
    for (u32 i = 0; i < EHASH / 2; i++) {
        u32 k = (h + i) & (EHASH - 1);
        HEdge *E = &s_he[k];
        if (E->stamp != s_stamp) {
            E->stamp = s_stamp; E->a = (u16)lo; E->b = (u16)hi; E->n = 0;
            s_elist[(*ne)++] = (u16)k;
        } else if (E->a != lo || E->b != hi) continue;
        E->n = (s16)(E->n + (a < b ? 1 : -1));
        return 1;
    }
    return 0;
}

static void vol_tri(const VolVtx *a, const VolVtx *b, const VolVtx *c)
{
    s_vol[s_nvol++] = *a; s_vol[s_nvol++] = *b; s_vol[s_nvol++] = *c;
}

/* The volume of one racer (O), or of a track landmark (O NULL): region `reg`'s polygons, whatever
 * chunks they are in. */
static void volume(const SasrGxMeshObj *O, int reg, const Ground *G)
{
    const float *sun = s.f.sun;
    float down[3] = { -sun[0], -sun[1], -sun[2] }, most = O ? REACH_MAX : TRACK_REACH, sink = O ? 0.0f : TRACK_SINK;
    u32 start = s_nvol;
    int ne = 0;
    s_stamp++;
    u32 o1 = O ? (u32)(O - s_obj) : 0, o2 = O ? o1 + 1 : s.nobj;
    for (u32 o = o1; o < o2; o++) if (O || s_obj[o].kind == SASR_MESH_TRACK)
    for (u32 i = s_obj[o].first; i < s_obj[o].first + s_obj[o].count; i++) {
        const SasrGxMeshPoly *P = &s_poly[i];
        if (P->trans || s_hole[i] || (!O && P->cls != reg)) continue;
        for (int t = 0; t + 2 < P->count; t++) {
            const SasrGxMeshVertex *V[3] = { &s_mv[P->first], &s_mv[P->first + (u32)t + 1], &s_mv[P->first + (u32)t + 2] };
            float p[3][3], e1[3], e2[3];
            for (int k = 0; k < 3; k++) vpos(V[k], p[k]);
            for (int k = 0; k < 3; k++) { e1[k] = p[1][k] - p[0][k]; e2[k] = p[2][k] - p[0][k]; }
            /* Counter-clockwise from the front (gx.c: front = positive area, y up). */
            float n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
            float l = dot3(n, sun);
            int flip = P->sides == 1 || (P->sides == 3 && l < 0.0f);
            if (flip) l = -l;
            if (l <= 0.0f) continue;
            int a = vert_id(V[0], down, G, REACH, most, sink), b = vert_id(V[flip ? 2 : 1], down, G, REACH, most, sink),
                c = vert_id(V[flip ? 1 : 2], down, G, REACH, most, sink);
            if (a < 0 || b < 0 || c < 0 || a == b || b == c || a == c) continue;
            if (s_nvol + 6 > MAX_VOL || !edge_add(a, b, &ne) || !edge_add(b, c, &ne) || !edge_add(c, a, &ne)) { s_nvol = start; return; }
            vol_tri(&s_hv[a].top, &s_hv[b].top, &s_hv[c].top);
            vol_tri(&s_hv[a].bot, &s_hv[c].bot, &s_hv[b].bot);
        }
    }
    for (int i = 0; i < ne; i++) {
        const HEdge *E = &s_he[s_elist[i]];
        int m = E->n;
        const HVert *a = &s_hv[m > 0 ? E->a : E->b], *b = &s_hv[m > 0 ? E->b : E->a];
        for (m = m < 0 ? -m : m; m > 0; m--) {
            if (s_nvol + 6 > MAX_VOL) { s_nvol = start; return; }    /* an open volume would shadow half the screen */
            vol_tri(&b->top, &a->top, &a->bot);
            vol_tri(&b->top, &a->bot, &b->bot);
        }
    }
}

static int find_grounds(Ground *G)
{
    int n = 0;
    for (u32 o = 0; o < s.nobj; o++) {
        const SasrGxMeshObj *O = &s_obj[o];
        if (O->kind != SASR_MESH_GROUND) continue;
        const SasrGxMeshPoly *P = &s_poly[O->first];
        float p[4][3], e1[3], e2[3];
        Ground *D = &G[n];
        memset(D, 0, sizeof *D);
        for (int k = 0; k < P->count; k++) {
            vpos(&s_mv[P->first + (u32)k], p[k]);
            for (int c = 0; c < 3; c++) D->c[c] += p[k][c] / (float)P->count;
        }
        for (int c = 0; c < 3; c++) { e1[c] = p[1][c] - p[0][c]; e2[c] = p[2][c] - p[0][c]; }
        D->n[0] = e1[1] * e2[2] - e1[2] * e2[1]; D->n[1] = e1[2] * e2[0] - e1[0] * e2[2]; D->n[2] = e1[0] * e2[1] - e1[1] * e2[0];
        float l = sqrtf(dot3(D->n, D->n));
        if (l <= 0.0f) continue;
        if (dot3(D->n, s.f.up) < 0.0f) l = -l;
        for (int c = 0; c < 3; c++) D->n[c] /= l;
        D->d = dot3(D->n, D->c);
        /* Seen by the sun at a flat angle (walls of a loop): no use as an end for the volume. */
        if (dot3(D->n, s.f.sun) > 0.25f) n++;
    }
    return n;
}

/* The drop shadow under a racer: the nearest one, measured along the ground. */
static const Ground *ground_of(const float c[3], const Ground *G, int n)
{
    const Ground *best = NULL;
    float bd = 40.0f / 8.0f;
    for (int i = 0; i < n; i++) {
        float d[3] = { c[0] - G[i].c[0], c[1] - G[i].c[1], c[2] - G[i].c[2] }, h = dot3(d, G[i].n);
        if (h < -GROUND_PAD) continue;
        float r = sqrtf(fmaxf(dot3(d, d) - h * h, 0.0f));
        if (r < bd) { bd = r; best = &G[i]; }
    }
    return best;
}

static void screen_quad(float uv)
{
    float q[16] = { -1, 1, -uv, uv, -1, -1, -uv, -uv, 1, 1, uv, uv, 1, -1, uv, -uv };
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1); p_glDisableVertexAttribArray(2);
    p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, q);
    p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, q + 2);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void vol_attribs(GLuint vbo, const void *data, u32 bytes, int stride)
{
    p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
    p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)bytes, data, GL_STREAM_DRAW);
    p_glEnableVertexAttribArray(0);
    p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, stride, (const void *)0);
}

void shiny_shadows(void)
{
    if (!s.on || !s.stencil || s_built <= 0 || !(s.f.parts & (SASR_SHINY_RACERS | SASR_SHINY_TRACK))) return;
    int racers = s.f.parts & SASR_SHINY_RACERS;
    static Ground G[SASR_GX_MESH_OBJS];
    int ng = find_grounds(G);
    s_nvol = 0;
    if (racers) for (u32 o = 0; o < s.nobj; o++) {
        const SasrGxMeshObj *O = &s_obj[o];
        if (O->kind != SASR_MESH_RACER) continue;
        u32 a = s_poly[O->first].first, b = s_poly[O->first + O->count - 1].first + s_poly[O->first + O->count - 1].count;
        float c[3] = { 0, 0, 0 };
        for (u32 i = a; i < b; i++) for (int k = 0; k < 3; k++) c[k] += (float)s_mv[i].v[k] / 4096.0f;
        for (int k = 0; k < 3; k++) c[k] /= (float)(b - a);
        if (-c[2] > CAST_FAR) continue;
        volume(O, 0, ground_of(c, G, ng));
    }
    u32 nv = s_nvol;
    /* The casters' visible polygons, to take their own pixels out again. */
    if (nv) for (u32 o = 0; o < s.nobj; o++) {
        if (s_obj[o].kind != SASR_MESH_RACER) continue;
        for (u32 i = s_obj[o].first; i < s_obj[o].first + s_obj[o].count; i++) {
            const SasrGxMeshPoly *P = &s_poly[i];
            if (P->trans || s_hole[i]) continue;
            for (int t = 0; t + 2 < P->count && s_nvol + 3 <= MAX_VOL; t++)
                for (int k = 0; k < 3; k++) {
                    const SasrGxMeshVertex *V = &s_mv[P->first + (u32)(k ? t + k : 0)];
                    float w = (float)V->w / 4096.0f;
                    VolVtx x = { (float)V->x / 4096.0f * s.sx + w * s.ox, (float)V->y / 4096.0f * s.sy + w * s.oy, w - 2.0f * s.wmin * (1.0f + BIAS), w };
                    s_vol[s_nvol++] = x;
                }
        }
    }
    /* The track's landmarks, after that: their shadows do fall on the racers. */
    u32 nr = s_nvol;
    u8 used[SASR_SHINY_CASTS + 1] = { 0 };
    for (u32 o = 0; o < s.nobj; o++)
        if (s_obj[o].kind == SASR_MESH_TRACK)
            for (u32 i = s_obj[o].first; i < s_obj[o].first + s_obj[o].count; i++)
                if (s_poly[i].cls <= SASR_SHINY_CASTS && (float)-s_mv[s_poly[i].first].v[2] / 4096.0f < TRACK_FAR) used[s_poly[i].cls] = 1;
    for (int k = 1; k <= s.f.ncast; k++) {
        if (!used[k]) continue;
        Ground E;
        memcpy(E.n, s.f.ground[k], sizeof E.n);
        E.d = s.f.ground[k][3];
        volume(NULL, k, &E);
    }
    if (!s_nvol) return;
    s_ring = (s_ring + 1) % N_RING;
    vol_attribs(s_vbo[s_ring][0], s_vol, s_nvol * (u32)sizeof s_vol[0], sizeof s_vol[0]);
    p_glDisableVertexAttribArray(1); p_glDisableVertexAttribArray(2);
    p_glUseProgram(s_pvol);
    p_glUniform4f(u_vcol, s.f.shadow[0], s.f.shadow[1], s.f.shadow[2], 1.0f);
    p_glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    p_glDisable(GL_BLEND);
    p_glEnable(GL_DEPTH_TEST);
    p_glDepthMask(GL_FALSE);
    p_glDepthFunc(GL_LESS);
    p_glEnable(GL_STENCIL_TEST);
    p_glStencilMask(0xFFu);
    p_glStencilFunc(GL_ALWAYS, 0, 0xFFu);
    p_glFrontFace(GL_CCW);
    p_glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_DECR_WRAP, GL_KEEP);
    p_glStencilOpSeparate(GL_BACK, GL_KEEP, GL_INCR_WRAP, GL_KEEP);
    p_glDrawArrays(GL_TRIANGLES, 0, (GLsizei)nv);
    p_glDepthFunc(GL_LEQUAL);
    p_glStencilOp(GL_KEEP, GL_KEEP, GL_ZERO);
    p_glDrawArrays(GL_TRIANGLES, (GLint)nv, (GLsizei)(nr - nv));
    if (s_nvol > nr) {
        p_glDepthFunc(GL_LESS);
        p_glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_DECR_WRAP, GL_KEEP);
        p_glStencilOpSeparate(GL_BACK, GL_KEEP, GL_INCR_WRAP, GL_KEEP);
        p_glDrawArrays(GL_TRIANGLES, (GLint)nr, (GLsizei)(s_nvol - nr));
    }
    p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    p_glDisable(GL_DEPTH_TEST);
    p_glStencilFunc(GL_NOTEQUAL, 0, 0xFFu);
    p_glEnable(GL_BLEND);
    p_glBlendFuncSeparate(GL_DST_COLOR, GL_ZERO, GL_ZERO, GL_ONE);
    screen_quad(1.0f);
    p_glDisable(GL_BLEND);
    p_glDisable(GL_STENCIL_TEST);
    p_glClear(GL_STENCIL_BUFFER_BIT);
    p_glEnable(GL_DEPTH_TEST);
}

/* ------------------------------------------------------------------ shine */
void shiny_env(GLuint last_picture, float used_u)
{
    if (!s.on) return;
    if (!s_built) s_built = build();
    if (s_built < 0) { s.on = 0; return; }
    if (!(s.f.parts & SASR_SHINY_SHINE)) return;
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_env_fbo);
    p_glViewport(0, 0, ENV_SIZE, ENV_SIZE);
    p_glDisable(GL_DEPTH_TEST);
    p_glDisable(GL_BLEND);
    p_glUseProgram(s_penv);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, last_picture);
    p_glUniform4f(u_eproj, s.P[0], s.P[5], -s.P[8], -s.P[9]);
    p_glUniform3f(u_esun, s.f.sun[0], s.f.sun[1], s.f.sun[2]);
    p_glUniform4f(u_eused, used_u, s.f.parts & SASR_SHINY_FILTER ? 255.0f : 31.0f, 0.0f, 0.0f);
    screen_quad(1.0f);
    s.shine = 1;
}

void shiny_shine(void)
{
    static const float k_strength[SASR_SHINE_CLASSES] = { 0.0f, 0.30f, 0.62f, 0.38f, 0.55f };
    if (!s.on || !s.shine || s_built <= 0) return;
    u32 n = 0;
    for (u32 o = 0; o < s.nobj; o++) if (s_obj[o].kind == SASR_MESH_RACER)    /* (a landmark's cls is its region) */
    for (u32 i = s_obj[o].first; i < s_obj[o].first + s_obj[o].count; i++) {
        const SasrGxMeshPoly *P = &s_poly[i];
        if (!P->cls || P->cls >= SASR_SHINE_CLASSES || P->trans || s_hole[i]) continue;
        float w0 = (float)s_mv[P->first].w / 4096.0f;
        if (w0 <= 0.0f || w0 > SHINE_FAR) continue;
        float k = k_strength[P->cls] * s.f.reflect * fminf(1.0f, 2.0f * (1.0f - w0 / SHINE_FAR));
        ShineVtx q[4];
        float p[3][3], e1[3], e2[3], N[3];
        for (int c = 0; c < 3; c++) vpos(&s_mv[P->first + (u32)c], p[c]);
        for (int c = 0; c < 3; c++) { e1[c] = p[1][c] - p[0][c]; e2[c] = p[2][c] - p[0][c]; }
        N[0] = e1[1] * e2[2] - e1[2] * e2[1]; N[1] = e1[2] * e2[0] - e1[0] * e2[2]; N[2] = e1[0] * e2[1] - e1[1] * e2[0];
        float l = sqrtf(dot3(N, N));
        if (l <= 0.0f) continue;
        /* Blocks: a grid in model space, across the two axes the polygon mostly lies along, so it stays
         * fixed on the car. The cell is a power of two of model units, BLOCK..2 BLOCK wide. */
        const SasrGxMeshVertex *A = &s_mv[P->first];
        float a1[3], a2[3], M[3];
        for (int c = 0; c < 3; c++) { a1[c] = (float)(A[1].o[c] - A[0].o[c]); a2[c] = (float)(A[2].o[c] - A[0].o[c]); }
        M[0] = fabsf(a1[1] * a2[2] - a1[2] * a2[1]); M[1] = fabsf(a1[2] * a2[0] - a1[0] * a2[2]); M[2] = fabsf(a1[0] * a2[1] - a1[1] * a2[0]);
        int ax = M[0] > M[1] ? (M[0] > M[2] ? 0 : 2) : (M[1] > M[2] ? 1 : 2), gs = ax == 0 ? 1 : 0, gt = ax == 2 ? 1 : 2;
        float ml = sqrtf(dot3(M, M)), grid = ml > 0.0f ? exp2f(floorf(log2f(sqrtf(l / ml) / BLOCK))) : 0.0f;
        int front = dot3(N, p[0]) < 0.0f;               /* the eye is on its front side */
        if (!(P->sides & (front ? 2u : 1u))) continue;
        for (int v = 0; v < P->count; v++) {
            const SasrGxMeshVertex *V = &s_mv[P->first + (u32)v];
            ShineVtx *o = &q[v];
            float w = (float)V->w / 4096.0f;
            o->x = (float)V->x / 4096.0f * s.sx + w * s.ox; o->y = (float)V->y / 4096.0f * s.sy + w * s.oy;
            o->z = w - 2.0f * s.wmin * (1.0f + BIAS); o->w = w;
            vpos(V, o->v);
            o->s = (float)V->o[gs] * grid; o->t = (float)V->o[gt] * grid;
            if (V->n[0] || V->n[1] || V->n[2]) memcpy(o->n, V->n, 3);
            else for (int c = 0; c < 3; c++) o->n[c] = (signed char)(N[c] / l * (front ? 127.0f : -127.0f));
            o->n[3] = (signed char)(fminf(k, 1.0f) * 127.0f);
        }
        for (int t = 0; t + 2 < P->count; t++) { s_sh[n++] = q[0]; s_sh[n++] = q[t + 1]; s_sh[n++] = q[t + 2]; }
    }
    if (!n) return;
    vol_attribs(s_vbo[s_ring][1], s_sh, n * (u32)sizeof s_sh[0], sizeof s_sh[0]);
    p_glEnableVertexAttribArray(1); p_glEnableVertexAttribArray(2); p_glEnableVertexAttribArray(3);
    p_glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, sizeof(ShineVtx), (const void *)offsetof(ShineVtx, s));
    p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(ShineVtx), (const void *)offsetof(ShineVtx, v));
    p_glVertexAttribPointer(2, 4, GL_BYTE, GL_TRUE, sizeof(ShineVtx), (const void *)offsetof(ShineVtx, n));
    int smooth = s.f.parts & SASR_SHINY_FILTER ? 1 : 0;
    p_glUseProgram(s_pshine[smooth]);
    p_glUniform4f(u_ssun[smooth], s.f.suncol[0], s.f.suncol[1], s.f.suncol[2], 0.0f);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, s_env_tex);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, smooth ? GL_LINEAR : GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, smooth ? GL_LINEAR : GL_NEAREST);
    p_glEnable(GL_DEPTH_TEST);
    p_glDepthFunc(GL_LEQUAL);
    p_glDepthMask(GL_FALSE);
    p_glEnable(GL_BLEND);
    p_glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
    p_glDrawArrays(GL_TRIANGLES, 0, (GLsizei)n);
    p_glDisableVertexAttribArray(3);
    p_glDisable(GL_BLEND);
}
