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
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/shiny.h"
#include "shiny_draw.h"
#include "hq_racer_draw.h"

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

/* Shadow map (trees, objects): a picture of the casters seen from the sun, MAP_SIZE square, MAP_HALF around a point ahead of
 * the camera, its texels fixed in the world. rg = the way from the sun to the first caster, ba = to where the last shadow ends
 * (16 bits each): not through the ground onto a road below. Two passes: with only the first caster's own end, something small
 * high up took away the shadow of a roof under it. */
#define MAP_SIZE  1024
#define MAP_HALF  (SASR_SHINY_MAP_HALF / 8.0f)
#define MAP_DEPTH (8192.0f / 8.0f)
#define MAP_LONG  (2048.0f / 8.0f)
#define PROP_PAD  (80.0f / 8.0f)        /* shadows end this far below an object's lowest point, */
#define CUT_PAD   (300.0f / 8.0f)       /* and below a polygon's, where the object is not known */
#define CUT_HIGH  (40.0f / 8.0f)        /* cut-out polygons of the course lower than this are edges of the road and its verge */
static const char *k_vs_map =
    "attribute vec4 a_pos; attribute vec2 a_uv; varying HP vec2 v_uv; varying HP float v_d; uniform HP vec4 u_end;\n"
    "void main() { v_d = min(a_pos.z + a_pos.w * u_end.x, 0.999); gl_Position = vec4(a_pos.xy, v_d * u_end.y - u_end.z, 1.0); v_uv = a_uv; }\n";
static const char *k_fs_map =
    "varying HP vec2 v_uv; varying HP float v_d; uniform sampler2D u_tex;\n"
    "void main() {\n"
    "  if (texture2D(u_tex, v_uv).a < 0.5) discard;\n"
    "  HP float d = v_d * 255.0; HP float i = floor(d);\n"
    "  gl_FragColor = vec4(i / 255.0, d - i, i / 255.0, d - i);\n"
    "}\n";
static const char *k_vs_receive =
    "invariant gl_Position;\n"
    "attribute vec4 a_pos; uniform HP vec4 u_sh[3]; varying HP vec3 v_sh;\n"
    "void main() { gl_Position = a_pos; HP vec4 c = vec4(a_pos.xyw, 1.0); v_sh = vec3(dot(u_sh[0], c), dot(u_sh[1], c), dot(u_sh[2], c)); }\n";
/* The picture is multiplied by the result. One pixel of a road seen from low down covers a long strip of the map: the shadow
 * is averaged along it. One look-up per pixel hits a leaf or a gap by chance, another one in every frame: flicker. */
#define SHADOW_TAPS "4"
#define NEAR_TEXELS 1.5f                /* a pixel no longer than this: one look-up */
static const char *const k_shiny_fs_receive =
    "varying HP vec3 v_sh; uniform sampler2D u_tex; uniform lowp vec4 u_shc;\n"
    "mediump float dark(HP vec3 p) {\n"
    "  HP vec4 t = texture2D(u_tex, p.xy); t.rb = floor(t.rb * 255.0 + 0.5);\n"
    "  HP float d = p.z * 255.0;\n"        /* in 1/255 of MAP_DEPTH; 0.31 = 10 world units */
    "  return step(t.r + t.g + 0.3113, d) * step(d, t.b + t.a);\n"
    "}\n"
    "void main() {\n"
    "  if (max(abs(v_sh.x - 0.5), abs(v_sh.y - 0.5)) > 0.499) discard;\n"
    "#ifdef DERIV\n"
    "  HP vec3 a = dFdx(v_sh); HP vec3 b = dFdy(v_sh);\n"
    "  a = (dot(a.xy, a.xy) > dot(b.xy, b.xy) ? a : b) / " SHADOW_TAPS ".0;\n"
    "  mediump float k = 0.0;\n"
    "  for (int i = 0; i < " SHADOW_TAPS "; i++) k += dark(v_sh + a * (float(i) + 0.5 - 0.5 * " SHADOW_TAPS ".0));\n"
    "  k /= " SHADOW_TAPS ".0;\n"
    "#else\n"
    "  mediump float k = dark(v_sh);\n"
    "#endif\n"
    "  if (k == 0.0) discard;\n"
    "  gl_FragColor = vec4(mix(vec3(1.0), u_shc.rgb, k), 1.0);\n"
    "}\n";

static ShinyLink s_link, s_link_deriv;
static int s_built;                     /* 0 not yet, 1 ready, -1 failed */
static GLuint s_pvol, s_penv, s_pshine[2] /* in blocks, filtered */, s_env_tex, s_env_fbo;
static GLuint s_pmap, s_precv[2] /* near, far */, s_map_tex, s_map_fbo, s_map_depth;
static int s_map_state;                 /* 0 not yet, 1 ready, -1 failed */
static GLint u_rrows[2], u_rcol[2], u_mend;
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
typedef struct { void *t; float su, sv; } PolyTex;
static PolyTex s_ptex[SASR_GX_MESH_POLYS];
static ShinyBind s_bind;
typedef struct { float x, y, d, reach, s, t; } MapVtx;
typedef struct { void *tex; u32 teximage, first, count; } MapBatch;
#define MAX_MAP   (SASR_GX_MESH_POLYS * 3)
#define MAX_MAPB  512
static MapVtx s_map[MAX_MAP];
static MapBatch s_mapb[MAX_MAPB];
static u32 s_nmap, s_nmapb;
static void cook(void);
static void keep_casters(ShinyTex tex);
static void map_axes(float A[3][4]);
/* The casters of a list by the map's axes, from the world's origin (view units): x, y across the sun, d away from it. The
 * game leaves out what is outside the picture, though its shadow may lie in it: those are taken over from the list before,
 * objects moved to where they are now (SasrGxFrame.mplace). */
typedef struct { MapVtx v[4]; u32 tex, pltt; void *t; float pivot[3]; u8 count, hole, card /* turned to the sun, about pivot */; } CastPoly;
typedef struct { u32 id, first, count; float mid[3], r; int prop; SasrGxMeshPlace at; /* prop: where it was drawn; id 0 = not known */ } CastObj;
#define KEEP_OBJS  (2 * SASR_GX_MESH_OBJS)
static struct { CastObj obj[KEEP_OBJS]; CastPoly poly[SASR_GX_MESH_POLYS]; u32 nobj, npoly; } s_cast[2];
static SasrGxMeshPlace s_place[SASR_GX_MESH_PLACES];
static u32 s_nplace;
static int s_cur, s_cooked;
static float s_half[2];                 /* the picture's size / 2 */
static float s_rows[17];               /* and the shadow's colour; world units a near pixel may cover x half the picture's height */
/* The map in GRID x GRID cells: the depths the casters in a cell can shadow, near to far. */
#define GRID 32
static float s_grid[GRID][GRID][2];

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
    s_map_state = 0;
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

void shiny_latch(const SasrGxFrame *F, float wmin, int stencil, ShinyTex tex, ShinyBind bind)
{
    const SasrGxNative *C = NULL;
    if (s.on && !s_cooked) cook();                  /* a list that was not drawn */
    int kept = s.on;
    s.on = 0; s_cooked = 1;
    for (u32 i = 0; i < F->nnative; i++) if (F->native[i].kind == SASR_GXN_SHINY) C = &F->native[i];
    if (!C || wmin <= 0.0f || !F->nmobj || !s_link || s_built < 0 || C->proj[0] == 0.0f || C->proj[5] == 0.0f) return;
    if (!sasr_shiny_latch(C, &s.f)) return;
    if (!kept || !(s.f.parts & SASR_SHINY_TRACK)) s_cast[s_cur].nobj = s_cast[s_cur].npoly = 0;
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
    s_nplace = F->nmplace;
    memcpy(s_place, F->mplace, s_nplace * sizeof s_place[0]);
    memcpy(s_obj, F->mobj, s.nobj * sizeof s_obj[0]);
    memcpy(s_poly, F->mpoly, s.npoly * sizeof s_poly[0]);
    memcpy(s_mv, F->mvtx, s.nvtx * sizeof s_mv[0]);
    for (u32 i = 0; i < s.npoly; i++) {
        const SasrGxMeshPoly *P = &s_poly[i];
        if (i && P->tex == s_poly[i - 1].tex && P->pltt == s_poly[i - 1].pltt && !P->trans == !s_poly[i - 1].trans) { s_hole[i] = s_hole[i - 1]; s_ptex[i] = s_ptex[i - 1]; continue; }
        int solid = 1;
        s_ptex[i].t = NULL;
        if (!P->trans && ((P->tex >> 26) & 7u)) s_ptex[i].t = tex(P->tex, P->pltt, &solid, &s_ptex[i].su, &s_ptex[i].sv);
        s_hole[i] = !solid;
    }
    s_bind = bind;
    s.on = 1; s.shine = 0; s_nmap = 0; s_cooked = 0;
    keep_casters(tex);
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

GLuint shiny_link_receive(const char *vs, const char *const *attribs, int nattr, int far)
{
    GLuint p = far && s_link_deriv ? s_link_deriv(vs, k_shiny_fs_receive, attribs, nattr) : 0;
    return linked(p) ? p : s_link(vs, k_shiny_fs_receive, attribs, nattr);
}

float shiny_far(const float v[3][4], const float rows[17])
{
    /* 1 / w and coordinate / w change evenly over the screen; the rest is the quotient rule at every corner. */
    float x[3], y[3], z[3], f[3] = { 0 }, q[2][3];
    for (int k = 0; k < 3; k++) {
        if (v[k][3] <= 0.0f) return -1.0f;
        z[k] = 1.0f / v[k][3]; x[k] = v[k][0] * z[k] * s_half[0]; y[k] = v[k][1] * z[k] * s_half[1];
        for (int r = 0; r < 2; r++) q[r][k] = rows[4 * r] * v[k][0] + rows[4 * r + 1] * v[k][1] + rows[4 * r + 2] * v[k][3] + rows[4 * r + 3];
    }
    float x1 = x[1] - x[0], y1 = y[1] - y[0], x2 = x[2] - x[0], y2 = y[2] - y[0], det = x1 * y2 - x2 * y1;
    if (fabsf(det) < 1e-3f) return 2.0f;            /* no pixels */
    det = 1.0f / det;
#define GRAD(a) { ((a[1] - a[0]) * y2 - (a[2] - a[0]) * y1) * det, ((a[2] - a[0]) * x1 - (a[1] - a[0]) * x2) * det }
    float gz[2] = GRAD(z);
    for (int r = 0; r < 2; r++) {
        float o[3] = { q[r][0] * z[0], q[r][1] * z[1], q[r][2] * z[2] }, g[2] = GRAD(o);
        for (int k = 0; k < 3; k++) for (int d = 0; d < 2; d++)
            f[k] = fmaxf(f[k], fabsf(g[d] - q[r][k] * gz[d]) * v[k][3] * (MAP_SIZE / NEAR_TEXELS));
    }
    if (f[0] <= 1.0f && f[1] <= 1.0f && f[2] <= 1.0f) return 2.0f;
    /* On the ground a pixel's length grows with w^2: 1 / its root changes evenly over the screen too, and is 1 on a line across
     * it. The line's lowest point inside the picture, for the corners often lie far outside. */
    float e[3], bottom = fminf(y[0], fminf(y[1], y[2])), x0 = fminf(x[0], fminf(x[1], x[2])), x3 = fmaxf(x[0], fmaxf(x[1], x[2]));
    for (int k = 0; k < 3; k++) e[k] = 1.0f / sqrtf(fmaxf(f[k], 1e-6f));
    float ge[2] = GRAD(e);
#undef GRAD
    x0 = fmaxf(x0, -s_half[0]); x3 = fminf(x3, s_half[0]);
    if (x0 > x3) return 2.0f;
    if (ge[1] < 0.0f) {
        float a = y[0] + (1.0f - e[0] - ge[0] * (x0 - x[0])) / ge[1], b = y[0] + (1.0f - e[0] - ge[0] * (x3 - x[0])) / ge[1];
        bottom = fmaxf(bottom, fminf(a, b));
    }
    return bottom / s_half[1];
}

static int map_ready(void)
{
    static const char *const a2[] = { "a_pos", "a_uv" }, *const a1[] = { "a_pos" };
    if (s_map_state) return s_map_state > 0;
    s_map_state = -1;
    s_pmap = s_link(k_vs_map, k_fs_map, a2, 2);
    for (int i = 0; i < 2; i++) s_precv[i] = shiny_link_receive(k_vs_receive, a1, 1, i);
    if (!linked(s_pmap) || !linked(s_precv[0]) || !linked(s_precv[1])) { SLOG_W("GL: shadow map programs failed: no shadows of trees and objects"); return 0; }
    for (int i = 0; i < 2; i++) {
        u_rrows[i] = p_glGetUniformLocation(s_precv[i], "u_sh");
        u_rcol[i] = p_glGetUniformLocation(s_precv[i], "u_shc");
        p_glUseProgram(s_precv[i]); p_glUniform1i(p_glGetUniformLocation(s_precv[i], "u_tex"), 0);
    }
    u_mend = p_glGetUniformLocation(s_pmap, "u_end");
    p_glUseProgram(s_pmap); p_glUniform1i(p_glGetUniformLocation(s_pmap, "u_tex"), 0);
    p_glActiveTexture(GL_TEXTURE0);
    p_glGenTextures(1, &s_map_tex);
    p_glBindTexture(GL_TEXTURE_2D, s_map_tex);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, MAP_SIZE, MAP_SIZE, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    p_glGenRenderbuffers(1, &s_map_depth);
    p_glBindRenderbuffer(GL_RENDERBUFFER, s_map_depth);
    p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, MAP_SIZE, MAP_SIZE);
    p_glGenFramebuffers(1, &s_map_fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_map_fbo);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_map_tex, 0);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s_map_depth);
    if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { SLOG_W("GL: shadow map incomplete: no shadows of trees and objects"); return 0; }
    SLOG_I("GL: shadow map %dx%d", MAP_SIZE, MAP_SIZE);
    s_map_state = 1;
    return 1;
}

/* view -> map: x, y -1..1, d 0..1 (rows of 4: view x, y, z, 1). */
static void map_axes(float A[3][4])
{
    const SasrShinyFrame *f = &s.f;
    const float texel = 2.0f * MAP_HALF / MAP_SIZE;
    /* The middle: ahead of the camera on the level, snapped to whole texels of the world. */
    float ahead[3] = { 0.0f, 0.0f, -1.0f }, k = dot3(ahead, f->up);
    for (int c = 0; c < 3; c++) ahead[c] -= k * f->up[c];
    float l = sqrtf(dot3(ahead, ahead));
    l = l > 0.05f ? SASR_SHINY_MAP_AHEAD / 8.0f / l : 0.0f;
    for (int c = 0; c < 3; c++) ahead[c] *= l;
    const float *ax[2] = { f->side, f->fore };
    for (int r = 0; r < 2; r++) {
        float mid = floorf((dot3(ax[r], ahead) - f->at[r]) / texel + 0.5f) * texel + f->at[r];      /* of the view-space coordinate */
        for (int c = 0; c < 3; c++) A[r][c] = ax[r][c] / MAP_HALF;
        A[r][3] = -mid / MAP_HALF;
    }
    for (int c = 0; c < 3; c++) A[2][c] = -f->sun[c] / MAP_DEPTH;
    A[2][3] = 0.5f + dot3(f->sun, ahead) / MAP_DEPTH;
}

/* s_rows: clip x, y, w (as drawn) -> map texture coordinates and depth. */
static void map_rows(float A[3][4])
{
    /* clip = view * P for x, y, w: C[i][j] = view i -> clip j. */
    float C[3][3], I[3][3], t[3] = { s.P[12], s.P[13], s.P[15] };
    for (int i = 0; i < 3; i++) { C[i][0] = s.P[i * 4]; C[i][1] = s.P[i * 4 + 1]; C[i][2] = s.P[i * 4 + 3]; }
    float det = C[0][0] * (C[1][1] * C[2][2] - C[1][2] * C[2][1]) - C[0][1] * (C[1][0] * C[2][2] - C[1][2] * C[2][0])
              + C[0][2] * (C[1][0] * C[2][1] - C[1][1] * C[2][0]);
    det = det != 0.0f ? 1.0f / det : 0.0f;
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) {
        int a = (j + 1) % 3, b = (j + 2) % 3, c = (i + 1) % 3, d = (i + 2) % 3;
        I[i][j] = (C[a][c] * C[b][d] - C[a][d] * C[b][c]) * det;       /* clip i -> view j */
    }
    for (int r = 0; r < 3; r++) {
        float *o = &s_rows[r * 4], k = r < 2 ? 0.5f : 1.0f;
        o[3] = A[r][3];
        for (int i = 0; i < 3; i++) {
            o[i] = I[i][0] * A[r][0] + I[i][1] * A[r][1] + I[i][2] * A[r][2];
            o[3] -= t[i] * o[i];
        }
        for (int i = 0; i < 4; i++) o[i] *= k;
        if (r < 2) o[3] += 0.5f;
    }
    memcpy(&s_rows[12], s.f.shadow, sizeof s.f.shadow);
    s_rows[15] = 1.0f;
}

static int cmp_mapb(const void *a, const void *b)
{
    const MapBatch *x = a, *y = b;
    return x->tex != y->tex ? (x->tex < y->tex ? -1 : 1) : x->first < y->first ? -1 : 1;
}

/* A picture of a tree that is turned to the camera (SasrGxMeshPoly.card) shows the sun its whole width too, or its shadow
 * would turn as the camera does: turned about its upright axis to face the sun. Which way it faces now is read off the picture:
 * the game turns it by the camera of the frame before, so in a bend that is not quite the screen's. */
static void card_to_sun(float p[4][3], int n, const s32 pivot[3])
{
    const float *up = s.f.up;
    float a[3], b[3], at[3];
    for (int c = 0; c < 3; c++) { a[c] = p[1][c] - p[0][c]; b[c] = p[2][c] - p[0][c]; at[c] = (float)pivot[c] / 4096.0f; }
    float m[3] = { a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0] };
    float level[3] = { up[1] * m[2] - up[2] * m[1], up[2] * m[0] - up[0] * m[2], up[0] * m[1] - up[1] * m[0] };
    float l = sqrtf(dot3(level, level));
    if (l <= 0.1f * sqrtf(dot3(m, m))) return;      /* lies flat */
    if (level[0] < 0.0f) l = -l;
    for (int i = 0; i < n; i++) {
        float e[3];
        for (int c = 0; c < 3; c++) e[c] = p[i][c] - at[c];
        float x = dot3(e, level) / l, y = dot3(e, up);
        for (int c = 0; c < 3; c++) p[i][c] = at[c] + x * s.f.side[c] + y * up[c];
    }
}

/* How tall a polygon stands, without what the slope of the road it follows adds. */
static float stands(float p[4][3], const float *up, int n)
{
    float along[3] = { 0 }, best = 1e-4f, slope = 0.0f, lo = 1e30f, hi = -1e30f;
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        float h[3], rise = up[j] - up[i];
        for (int c = 0; c < 3; c++) h[c] = p[j][c] - p[i][c] - rise * s.f.up[c];
        float l = dot3(h, h);
        if (l > best) { best = l; slope = rise / l; memcpy(along, h, sizeof along); }
    }
    for (int i = 0; i < n; i++) {
        float y = up[i] - slope * dot3(along, p[i]);
        lo = fminf(lo, y); hi = fmaxf(hi, y);
    }
    return hi - lo;
}

static int cell(float u) { return u <= 0.0f ? 0 : u >= 1.0f ? GRID - 1 : (int)(u * GRID); }
static void grid_add(const MapVtx *v, int n, const float lo[2], const float hi[2])
{
    const float edge = 2.0f / MAP_SIZE;
    float near = 1e30f, far = -1e30f;
    for (int k = 0; k < n; k++) { near = fminf(near, v[k].d); far = fmaxf(far, v[k].d + v[k].reach * MAP_LONG / MAP_DEPTH); }
    int x0 = cell(lo[0] * 0.5f + 0.5f - edge), x1 = cell(hi[0] * 0.5f + 0.5f + edge);
    int y0 = cell(lo[1] * 0.5f + 0.5f - edge), y1 = cell(hi[1] * 0.5f + 0.5f + edge);
    for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) {
        s_grid[y][x][0] = fminf(s_grid[y][x][0], near); s_grid[y][x][1] = fmaxf(s_grid[y][x][1], far);
    }
}
int shiny_reaches(const float lo[3], const float hi[3])
{
    if (hi[0] < 0.0f || lo[0] > 1.0f || hi[1] < 0.0f || lo[1] > 1.0f) return 0;
    int x0 = cell(lo[0]), x1 = cell(hi[0]), y1 = cell(hi[1]);
    for (int y = cell(lo[1]); y <= y1; y++) for (int x = x0; x <= x1; x++)
        if (hi[2] >= s_grid[y][x][0] && lo[2] <= s_grid[y][x][1]) return 1;
    return 0;
}

/* All corners beyond the same edge of the picture (or a hair inside: they are not exactly where the game's own were). */
static int outside(const CastPoly *P, u32 n)
{
    int all = 31;
    for (u32 i = 0; i < n && all; i++) for (int k = 0; k < P[i].count; k++) {
        const MapVtx *V = &P[i].v[k];
        float p[3];
        for (int c = 0; c < 3; c++) p[c] = s.f.side[c] * (V->x + s.f.at[0]) + s.f.fore[c] * (V->y + s.f.at[1]) + s.f.sun[c] * (s.f.at[2] - V->d);
        VolVtx q = clip_of(p);
        float e = 0.97f * q.w;
        all &= (q.x < -e) | (q.x > e) << 1 | (q.y < -e) << 2 | (q.y > e) << 3 | (q.w < s.wmin) << 4;
    }
    return all != 0;
}
static const SasrGxMeshPlace *place_of(u32 id)
{
    for (u32 i = 0; i < s_nplace; i++) if (s_place[i].id == id) return &s_place[i];
    return NULL;
}
/* Moves an object's polygons along with it, from O->at to `to`. 0: its size was nothing. */
static int carry(CastObj *O, CastPoly *P, const SasrGxMeshPlace *to)
{
    float a[4][3], b[4][3], q[3][3], step[3], lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f }, r = 0.0f;
    if (!memcmp(&O->at, to, sizeof *to)) return 1;
    /* Both places by the map's axes (d points away from the sun). */
    for (int i = 0; i < 4; i++) for (int k = 0; k < 3; k++) {
        const float *u = i < 3 ? O->at.r + 3 * i : O->at.t, *v = i < 3 ? to->r + 3 * i : to->t, s1 = k == 2 ? -1.0f : 1.0f;
        a[i][k] = s1 * dot3(u, s.f.axes[k]); b[i][k] = s1 * dot3(v, s.f.axes[k]);
    }
    int turned = memcmp(O->at.r, to->r, sizeof to->r) != 0;
    if (turned) {
        float I[3][3], det = 0.0f, size = 0.0f;
        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) {
            int m = (j + 1) % 3, n = (j + 2) % 3, c = (i + 1) % 3, d = (i + 2) % 3;
            I[i][j] = a[m][c] * a[n][d] - a[m][d] * a[n][c];
            size = fmaxf(size, fabsf(a[i][j]));
        }
        for (int i = 0; i < 3; i++) det += a[0][i] * I[i][0];
        if (fabsf(det) <= 1e-3f * size * size * size) return 0;
        for (int i = 0; i < 3; i++) for (int k = 0; k < 3; k++) q[i][k] = (I[i][0] * b[0][k] + I[i][1] * b[1][k] + I[i][2] * b[2][k]) / det;
    }
    for (int k = 0; k < 3; k++) step[k] = b[3][k] - a[3][k];
    const float up[3] = { s.f.axes[0][1], s.f.axes[1][1], -s.f.axes[2][1] };
    float base = 1e30f;
    for (u32 i = 0; i < O->count; i++) {
        float mv[3];
        for (int v = P[i].card ? -1 : 0; v < P[i].count; v++) {
            float *p = v < 0 ? P[i].pivot : &P[i].v[v].x, e[3];
            if (turned && (v < 0 || !P[i].card)) {
                for (int k = 0; k < 3; k++) e[k] = p[k] - a[3][k];
                for (int k = 0; k < 3; k++) mv[k] = b[3][k] + e[0] * q[0][k] + e[1] * q[1][k] + e[2] * q[2][k] - p[k];
            } else if (!turned) memcpy(mv, step, sizeof mv);
            for (int k = 0; k < 3; k++) p[k] += mv[k];
            if (v < 0) continue;
            for (int k = 0; k < 3; k++) { lo[k] = fminf(lo[k], p[k]); hi[k] = fmaxf(hi[k], p[k]); }
            base = fminf(base, dot3(up, p));
        }
    }
    if (turned) for (u32 i = 0; i < O->count; i++) for (int v = 0; v < P[i].count; v++)
        P[i].v[v].reach = fminf(1.0f, (dot3(up, &P[i].v[v].x) - base + PROP_PAD) / fmaxf(up[2] < 0.0f ? -up[2] : 0.0f, 0.2f) / MAP_LONG);
    for (int k = 0; k < 3; k++) { O->mid[k] = 0.5f * (lo[k] + hi[k]); r += (hi[k] - lo[k]) * (hi[k] - lo[k]); }
    O->r = 0.5f * sqrtf(r);
    O->at = *to;
    return 1;
}

/* Of the list before: the casters this one lacks because they are outside the picture. Something missing inside it is gone,
 * and so is an object that the scene does not have or show any more. */
static void keep_casters(ShinyTex tex)
{
    const int old = s_cur;
    float A[3][4];
    map_axes(A);
    s_cur ^= 1;
    s_cast[s_cur].nobj = s_cast[s_cur].npoly = 0;
    for (u32 o = 0; o < s_cast[old].nobj; o++) {
        CastObj *O = &s_cast[old].obj[o];
        const SasrGxMeshPlace *to = NULL;
        int here = !O->id || s_cast[s_cur].nobj >= KEEP_OBJS / 2;
        for (u32 k = 0; k < s.nobj && !here; k++) here = s_obj[k].id == O->id;
        if (here || (O->prop && (!(to = place_of(O->id)) || to->model != O->at.model || !O->at.id || !carry(O, &s_cast[old].poly[O->first], to)))) continue;
        for (int c = 0; c < 2; c++) here |= fabsf(O->mid[c] / MAP_HALF + A[c][3] + s.f.at[c] / MAP_HALF) > 1.2f + O->r / MAP_HALF;
        if (here) continue;
        if (!outside(&s_cast[old].poly[O->first], O->count)) continue;
        CastObj *N = &s_cast[s_cur].obj[s_cast[s_cur].nobj++];
        *N = *O;
        N->first = s_cast[s_cur].npoly;
        for (u32 i = 0; i < O->count; i++) {
            CastPoly *Q = &s_cast[s_cur].poly[s_cast[s_cur].npoly++];
            *Q = s_cast[old].poly[O->first + i];
            if (!Q->hole) continue;
            float su, sv;
            int solid;
            if (i && Q[-1].hole && Q[-1].tex == Q->tex && Q[-1].pltt == Q->pltt) Q->t = Q[-1].t;
            else Q->t = tex(Q->tex, Q->pltt, &solid, &su, &sv);
        }
    }
}

/* The list's own casters. */
static void cook(void)
{
    s_cooked = 1;
    if (!(s.f.parts & SASR_SHINY_TRACK)) return;
    const float over = 1.0f / fmaxf(dot3(s.f.sun, s.f.up), 0.2f);
    for (u32 o = 0; o < s.nobj; o++) {
        const SasrGxMeshObj *O = &s_obj[o];
        int prop = O->kind == SASR_MESH_PROP;
        if (!prop && O->kind != SASR_MESH_PROPS && O->kind != SASR_MESH_TRACK) continue;
        if (s_cast[s_cur].nobj >= KEEP_OBJS) break;
        CastObj *N = &s_cast[s_cur].obj[s_cast[s_cur].nobj];
        float base = 1e30f, p[4][3], lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f }, r = 0.0f;
        N->id = O->id; N->first = s_cast[s_cur].npoly; N->prop = prop; N->at.id = 0;
        const SasrGxMeshPlace *at = prop ? place_of(O->id) : NULL;
        if (at) N->at = *at;
        if (prop) for (u32 i = O->first; i < O->first + O->count; i++)
            for (int k = 0; k < s_poly[i].count; k++) { vpos(&s_mv[s_poly[i].first + (u32)k], p[0]); base = fminf(base, dot3(s.f.up, p[0])); }
        for (u32 i = O->first; i < O->first + O->count && s_cast[s_cur].npoly < SASR_GX_MESH_POLYS; i++) {
            const SasrGxMeshPoly *P = &s_poly[i];
            if (P->trans || (O->kind == SASR_MESH_TRACK && (P->cls != SASR_MESH_CUTOUT || !s_hole[i]))) continue;
            float low = 1e30f, up[4];
            for (int k = 0; k < P->count; k++) {
                vpos(&s_mv[P->first + (u32)k], p[k]);
                up[k] = dot3(s.f.up, p[k]); low = fminf(low, up[k]);
            }
            if (O->kind == SASR_MESH_TRACK && stands(p, up, P->count) < CUT_HIGH) continue;
            CastPoly *Q = &s_cast[s_cur].poly[s_cast[s_cur].npoly++];
            Q->card = P->card && s_hole[i];
            if (Q->card) {
                float v[3];
                card_to_sun(p, P->count, P->pivot);
                for (int c = 0; c < 3; c++) v[c] = (float)P->pivot[c] / 4096.0f;
                Q->pivot[0] = dot3(s.f.side, v) - s.f.at[0]; Q->pivot[1] = dot3(s.f.fore, v) - s.f.at[1]; Q->pivot[2] = s.f.at[2] - dot3(s.f.sun, v);
            }
            Q->tex = P->tex; Q->pltt = P->pltt; Q->hole = s_hole[i]; Q->t = s_hole[i] ? s_ptex[i].t : NULL; Q->count = P->count;
            float end = prop ? base - PROP_PAD : low - CUT_PAD;
            for (int k = 0; k < P->count; k++) {
                const SasrGxMeshVertex *V = &s_mv[P->first + (u32)k];
                float w[3] = { dot3(s.f.side, p[k]) - s.f.at[0], dot3(s.f.fore, p[k]) - s.f.at[1], s.f.at[2] - dot3(s.f.sun, p[k]) };
                Q->v[k].x = w[0]; Q->v[k].y = w[1]; Q->v[k].d = w[2];
                Q->v[k].s = (float)V->s * s_ptex[i].su; Q->v[k].t = (float)V->t * s_ptex[i].sv;
                Q->v[k].reach = fminf(1.0f, (up[k] - end) * over / MAP_LONG);
                for (int c = 0; c < 3; c++) { lo[c] = fminf(lo[c], w[c]); hi[c] = fmaxf(hi[c], w[c]); }
            }
        }
        N->count = s_cast[s_cur].npoly - N->first;
        if (!N->count) continue;
        for (int c = 0; c < 3; c++) { N->mid[c] = 0.5f * (lo[c] + hi[c]); r += (hi[c] - lo[c]) * (hi[c] - lo[c]); }
        N->r = 0.5f * sqrtf(r);
        s_cast[s_cur].nobj++;
    }
}

void shiny_map(void)
{
    s_nmap = s_nmapb = 0;
    if (!s.on || !s.stencil || !(s.f.parts & SASR_SHINY_TRACK)) return;
    if (!s_cooked) cook();
    float A[3][4], from[3];
    map_axes(A);
    from[0] = A[0][3] + s.f.at[0] / MAP_HALF; from[1] = A[1][3] + s.f.at[1] / MAP_HALF; from[2] = A[2][3] - s.f.at[2] / MAP_DEPTH;
    for (int y = 0; y < GRID; y++) for (int x = 0; x < GRID; x++) { s_grid[y][x][0] = 1e30f; s_grid[y][x][1] = -1e30f; }
    for (u32 i = 0; i < s_cast[s_cur].npoly; i++) {
        const CastPoly *P = &s_cast[s_cur].poly[i];
        MapVtx v[4];
        float lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f };
        for (int k = 0; k < P->count; k++) {
            v[k] = P->v[k];
            v[k].x = v[k].x / MAP_HALF + from[0]; v[k].y = v[k].y / MAP_HALF + from[1]; v[k].d = v[k].d / MAP_DEPTH + from[2];
            lo[0] = fminf(lo[0], v[k].x); hi[0] = fmaxf(hi[0], v[k].x); lo[1] = fminf(lo[1], v[k].y); hi[1] = fmaxf(hi[1], v[k].y);
        }
        if (lo[0] > 1.0f || lo[1] > 1.0f || hi[0] < -1.0f || hi[1] < -1.0f) continue;
        MapBatch *B = s_nmapb ? &s_mapb[s_nmapb - 1] : NULL;
        if (!B || B->tex != P->t || (P->t && B->teximage != P->tex)) {
            if (s_nmapb >= MAX_MAPB) break;
            B = &s_mapb[s_nmapb++];
            B->tex = P->t; B->teximage = P->tex; B->first = s_nmap; B->count = 0;
        }
        grid_add(v, P->count, lo, hi);
        for (int t = 0; t + 2 < P->count && s_nmap + 3 <= MAX_MAP; t++) {
            s_map[s_nmap++] = v[0]; s_map[s_nmap++] = v[t + 1]; s_map[s_nmap++] = v[t + 2]; B->count += 3;
        }
    }
    if (!s_nmap || !map_ready()) { s_nmap = 0; return; }
    map_rows(A);
    qsort(s_mapb, s_nmapb, sizeof s_mapb[0], cmp_mapb);
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_map_fbo);
    p_glViewport(0, 0, MAP_SIZE, MAP_SIZE);
    p_glDisable(GL_BLEND);
    p_glDepthMask(GL_TRUE);
    p_glClearColor(1.0f, 1.0f, 0.0f, 0.0f);
    p_glClear(GL_COLOR_BUFFER_BIT);
    p_glEnable(GL_DEPTH_TEST);
    p_glDepthFunc(GL_LESS);
    p_glUseProgram(s_pmap);
    s_ring = (s_ring + 1) % N_RING;
    p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo[s_ring][1]);
    p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(s_nmap * sizeof s_map[0]), s_map, GL_STREAM_DRAW);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1);
    p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof s_map[0], (const void *)0);
    p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof s_map[0], (const void *)offsetof(MapVtx, s));
    p_glActiveTexture(GL_TEXTURE0);
    for (int end = 0; end < 2; end++) {
        p_glClear(GL_DEPTH_BUFFER_BIT);
        p_glColorMask(!end, !end, (GLboolean)end, (GLboolean)end);
        if (end) p_glUniform4f(u_mend, MAP_LONG / MAP_DEPTH, -2.0f, -1.0f, 0.0f);     /* the farthest in front */
        else p_glUniform4f(u_mend, 0.0f, 2.0f, 1.0f, 0.0f);
        for (u32 i = 0; i < s_nmapb; i++) {
            s_bind(s_mapb[i].tex, s_mapb[i].teximage);
            p_glDrawArrays(GL_TRIANGLES, (GLint)s_mapb[i].first, (GLsizei)s_mapb[i].count);
        }
    }
    p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    p_glDepthFunc(GL_LEQUAL);
    p_glDisable(GL_DEPTH_TEST);
    p_glDisableVertexAttribArray(0); p_glDisableVertexAttribArray(1);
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

void shiny_shadows(int width, int height, void (*receivers)(const float rows[17], int far))
{
    s_half[0] = 0.5f * (float)width; s_half[1] = 0.5f * (float)height;
    s_rows[16] = NEAR_TEXELS * 2.0f * SASR_SHINY_MAP_HALF / MAP_SIZE * s_half[1];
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
    if (!s_nvol && !s_nmap) return;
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
    p_glEnable(GL_BLEND);
    p_glBlendFuncSeparate(GL_DST_COLOR, GL_ZERO, GL_ZERO, GL_ONE);
    p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    if (s_nvol) {
        p_glDisable(GL_DEPTH_TEST);
        p_glStencilFunc(GL_NOTEQUAL, 0, 0xFFu);
        screen_quad(1.0f);
        p_glEnable(GL_DEPTH_TEST);
    }
    if (s_nmap) {
        /* Trees and objects, where nothing is dark yet, each pixel once. */
        p_glDepthFunc(GL_EQUAL);
        p_glStencilFunc(GL_EQUAL, 0, 0xFFu);
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_INCR_WRAP);
        p_glActiveTexture(GL_TEXTURE0);
        p_glBindTexture(GL_TEXTURE_2D, s_map_tex);
        for (int far = 0; far < 2; far++) {
            p_glUseProgram(s_precv[far]);
            p_glUniform4fv(u_rrows[far], 3, s_rows);
            p_glUniform4fv(u_rcol[far], 1, s_rows + 12);
            receivers(s_rows, far);
            p_glEnable(GL_BLEND);
            p_glBlendFuncSeparate(GL_DST_COLOR, GL_ZERO, GL_ZERO, GL_ONE);
        }
        p_glDepthFunc(GL_LEQUAL);
    }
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
    for (u32 o = 0; o < s.nobj; o++) if (s_obj[o].kind == SASR_MESH_RACER    /* (a landmark's cls is its region) */
        && !(s_obj[o].rep && hqr_live(s_obj[o].rep - 1)))       /* the DS surface is not what is seen */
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
