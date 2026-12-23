/* SASR GPU renderer, GLES2 feature level (see gl_renderer.h).
 *
 * 3D: the SasrGxFrame polygon list is drawn into an offscreen target of s_base_w x s_base_h (4:3;
 *   192*scale lines, or SasrGlConfig.lines, e.g. the output height).
 *   Vertices arrive already clipped in clip space; the DS viewport is folded into the clip-space
 *   position so one GL viewport covers the whole target. Draw order follows the hardware: opaque
 *   polygons in submission order, then translucent ones (y-sorted unless the game asked for manual
 *   order). Consecutive polygons with equal state are merged into one draw call.
 * Textures: decoded once per change into a cache keyed by TEXIMAGE_PARAM/PLTT_BASE and validated
 *   with VRAM page write generations (no per-frame hashing).
 * 2D: the scanline engines produce RGBA8 frames; an engine with a GPU layer comes "split" into
 *   back / fx / anchored front layers that are composited around the hi-res layer here.
 * Dual-screen 3D (title, menus): the game renders one screen's 3D per frame and captures it into
 *   VRAM bank C or D, which the other engine shows on the next frame. ds2d takes such captures on
 *   the GPU: the bank's content is the hi-res 3D target of that frame (s_bank_t3d), so both screens
 *   show native-resolution 3D and the software rasterizer and VRAM capture do not run at all. The
 *   3D targets form a small pool; a target stays reserved while a bank refers to it.
 * Layouts (single screen, any aspect; see gl_renderer.h):
 *   race  engine A shows its 3D directly on the top screen: the 3D fills the output with the
 *         game's projection widened to the output aspect (gx g_sasr_gx_wide), HUD OBJ groups are
 *         anchored to the left/centre/right, and the bottom screen becomes a transparent overlay
 *         (minimap: frame and background layers hidden).
 *   movie the intro's Mobiclip decoder is running: the top screen alone, cropped to the output
 *         aspect (the DS movie is letterboxed 16:9 inside 4:3); the bottom screen only shows a
 *         logo then. Touches anywhere still reach the touch screen (skip).
 *   dual  everything else: the DS screens side by side, bottom (touch) screen on the left.
 * Depth: z/w, or w for w-buffered frames (see build_3d).
 * Polygon-ID translucency rule (a translucent pixel is not drawn over a translucent pixel of the
 * same polygon ID, so a mesh's overlapping layers blend once): stencil = 0x40 | ID where translucent
 * pixels were drawn, when the 3D target can have a stencil buffer (s_stencil; exp 65536 = off).
 * Fog (sasr/fog.h): per fragment in FOG variants of the 3D programs, used when the list's frame has
 * fog on (exp 0x1000000 = off); the rear plane is fogged on the CPU. Translucent pixels are fogged
 * before blending (the DS fogs the finished pixel). Not yet: edge marking, shadow polygons,
 * wireframe; fog in the HQ track program (hq_draw.c). */
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif
#include "sasr/runtime.h"
#include "sasr/gx.h"
#include "sasr/video.h"
#include "sasr/fog.h"
#include "sasr_gl.h"
#include "ui_layout.h"
#include "ui_panels.h"
#include "race_minimap.h"
#include "touch_overlay.h"
#include "sasr/minimap.h"
#include "gl_renderer.h"
#include "hq_draw.h"
#include "sasr/hq_track.h"

#define SASR_GL_DEF(ret, name, args) PFN_##name p_##name;
SASR_GL_FUNCS(SASR_GL_DEF)
#undef SASR_GL_DEF

int sasr_gl_load(SasrGlGetProc getproc, const char **missing)
{
#define SASR_GL_LOAD(ret, name, args) \
    p_##name = (PFN_##name)getproc(#name); \
    if (!p_##name) { if (missing) *missing = #name; return 0; }
    SASR_GL_FUNCS(SASR_GL_LOAD)
#undef SASR_GL_LOAD
    return 1;
}

/* ------------------------------------------------------------------ shaders */
static const char *k_pre_desktop = "#version 120\n#define lowp\n#define mediump\n#define highp\n#define HP\n";
static const char *k_pre_es_vs = "#version 100\n#define HP highp\n";
static const char *k_pre_es_fs =
    "#version 100\nprecision mediump float;\n"
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n#define HP highp\n#else\n#define HP mediump\n#endif\n";

static const char *k_vs_3d =
    "invariant gl_Position;\n"
    "attribute vec4 a_pos; attribute vec4 a_col; attribute vec2 a_uv;\n"
    "varying lowp vec4 v_col; varying HP vec2 v_uv;\n"
    "#ifdef FOG\n"
    "uniform HP vec4 u_fog; varying HP float v_fd;\n"
    "#endif\n"
    "void main() { gl_Position = a_pos; v_col = a_col; v_uv = a_uv;\n"
    "#ifdef FOG\n"
    "  v_fd = a_pos.w * u_fog.x + a_pos.z / max(a_pos.w, 1e-6) * u_fog.y + u_fog.z;\n"
    "#endif\n"
    "}\n";
/* Fog (sasr/fog.h), the FOG variants of both 3D programs: v_fd = the fog table position (u_fog from
 * the frame's FOG_OFFSET / FOG_SHIFT, x per unit of clip w for W-buffered frames, y per unit of
 * NDC z for Z-buffered ones; z = -64 for a polygon without fog). u_fogt: R[0..33] / 127 (linear
 * filter = the hardware's interpolation), u_fogc: fog colour + alpha, u_fogm: x colour weight (0 in
 * alpha-only mode), y alpha weight (opaque batches only: the hardware fogs the finished pixel). */
#define FS_FOG \
    "#ifdef FOG\n" \
    "  if (v_fd > -16.0) {\n" \
    "    float f = texture2D(u_fogt, vec2((clamp(v_fd, 0.0, 32.0) + 0.5) / 64.0, 0.5)).r;\n" \
    "    f = f > 0.995 ? 1.0 : f * 0.9921875;\n" \
    "    c.rgb = mix(c.rgb, u_fogc.rgb, f * u_fogm.x); c.a = mix(c.a, u_fogc.a, f * u_fogm.y);\n" \
    "  }\n" \
    "#endif\n"
#define FS_FOG_DECL \
    "#ifdef FOG\n" \
    "uniform sampler2D u_fogt; uniform vec4 u_fogc; uniform vec4 u_fogm; varying HP float v_fd;\n" \
    "#endif\n"
/* u_cfg: x textured, y mode (0 modulate, 1 decal, 2 toon, 3 highlight), z alpha-test threshold,
 * w minimum alpha drawn (0.996 = only fully opaque pixels; see ZW_OPAQUE_PIXELS).
 * u_br: master brightness of the screen the list is drawn for (x towards white, y towards black;
 * UI layout only, 0 when drawing into a 3D target). */
static const char *k_fs_3d =
    "varying lowp vec4 v_col; varying HP vec2 v_uv;\n"
    "uniform sampler2D u_tex; uniform sampler2D u_toon; uniform vec4 u_cfg; uniform vec4 u_br;\n"
    FS_FOG_DECL
    "void main() {\n"
    "  vec4 v = v_col; vec3 hi = vec3(0.0);\n"
    "  if (u_cfg.y > 1.5) {\n"
    "    vec3 tc = texture2D(u_toon, vec2(v.r * 0.96875 + 0.015625, 0.5)).rgb;\n"
    "    if (u_cfg.y < 2.5) v.rgb = tc; else hi = tc;\n"
    "  }\n"
    "  vec4 c = v;\n"
    "  if (u_cfg.x > 0.5) {\n"
    "    vec4 t = texture2D(u_tex, v_uv);\n"
    "    if (u_cfg.y > 0.5 && u_cfg.y < 1.5) c = vec4(mix(v.rgb, t.rgb, t.a), v.a); else c = t * v;\n"
    "  }\n"
    "  c.rgb = min(c.rgb + hi, vec3(1.0));\n"
    "  if (c.a < max(u_cfg.z, u_cfg.w)) discard;\n"
    FS_FOG
    "  c.rgb = mix(mix(c.rgb, vec3(1.0), u_br.x), vec3(0.0), u_br.y);\n"
    "  gl_FragColor = c;\n"
    "}\n";

/* Modulate / decal polygons (nearly all of them): the same results as k_fs_3d for modes 0 and 1,
 * without its per-pixel branches and toon-table read, which cost Tegra 4 the most in UI scenes
 * (hundreds of polygons over the whole 720p output). Untextured polygons sample a 1x1 white
 * texture (1.0 * colour is exact); u_cfg.y = 1 only for textured decal. */
static const char *k_fs_3d_std =
    "varying lowp vec4 v_col; varying HP vec2 v_uv;\n"
    "uniform sampler2D u_tex; uniform vec4 u_cfg; uniform vec4 u_br;\n"
    FS_FOG_DECL
    "void main() {\n"
    "  vec4 t = texture2D(u_tex, v_uv);\n"
    "  vec4 c = mix(t * v_col, vec4(mix(v_col.rgb, t.rgb, t.a), v_col.a), u_cfg.y);\n"
    "  if (c.a < max(u_cfg.z, u_cfg.w)) discard;\n"
    FS_FOG
    "  c.rgb = mix(mix(c.rgb, vec3(1.0), u_br.x), vec3(0.0), u_br.y);\n"
    "  gl_FragColor = c;\n"
    "}\n";

/* Drop shadows as projected decals (see "Drop shadows" below). The receivers' own vertices are
 * re-drawn (gl_Position exactly as k_vs_3d, depth LEQUAL); u_fs / u_ft / u_fh map the clip position
 * (x, y, w) to the shadow's texture s, t and the height above its plane (in shadow widths), all
 * affine in view space, so GL's perspective-correct interpolation is exact. u_band: the height band
 * kept (x..y fades in, z..w fades out). */
static const char *k_vs_decal =
    "invariant gl_Position;\n"
    "attribute vec4 a_pos; attribute vec4 a_col; attribute vec2 a_uv;\n"
    "uniform HP vec4 u_fs; uniform HP vec4 u_ft; uniform HP vec4 u_fh;\n"
    "varying HP vec3 v_f;\n"
    "void main() {\n"
    "  gl_Position = a_pos;\n"
    "  HP vec3 q = a_pos.xyw;\n"
    "  v_f = vec3(dot(q, u_fs.xyz) + u_fs.w, dot(q, u_ft.xyz) + u_ft.w, dot(q, u_fh.xyz) + u_fh.w);\n"
    "}\n";
static const char *k_fs_decal =
    "varying HP vec3 v_f;\n"
    "uniform sampler2D u_tex; uniform vec4 u_col; uniform HP vec4 u_band;\n"
    "void main() {\n"
    "  if (v_f.x < 0.0 || v_f.x > 1.0 || v_f.y < 0.0 || v_f.y > 1.0) discard;\n"
    "  float k = smoothstep(u_band.x, u_band.y, v_f.z) * (1.0 - smoothstep(u_band.z, u_band.w, v_f.z));\n"
    "  vec4 c = texture2D(u_tex, v_f.xy) * u_col;\n"
    "  c.a *= k;\n"
    "  if (c.a < 0.004) discard;\n"
    "  gl_FragColor = c;\n"
    "}\n";

static const char *k_vs_2d =
    "attribute vec2 a_pos; attribute vec2 a_uv; varying HP vec2 v_uv;\n"
    "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_uv = a_uv; }\n";
/* Plain textured quad; u_cfg.w: 1 = keep the texture's alpha (overlays, with blending); x, y:
 * brightness towards white / black. */
static const char *k_fs_2d =
    "varying HP vec2 v_uv;\n"
    "uniform sampler2D u_front; uniform vec4 u_cfg;\n"
    "void main() {\n"
    "  vec4 f = texture2D(u_front, v_uv);\n"
    "  vec3 c = mix(mix(f.rgb, vec3(1.0), u_cfg.x), vec3(0.0), u_cfg.y);\n"
    "  gl_FragColor = vec4(c, u_cfg.w > 0.5 ? f.a : 1.0);\n"
    "}\n";
/* UI backdrop layer: brightness as k_fs_2d (u_cfg.x, .y); u_ramp: z = 1 fades the layer out from
 * window x = u_ramp.x to u_ramp.y. */
static const char *k_fs_bg =
    "varying HP vec2 v_uv;\n"
    "uniform sampler2D u_front; uniform vec4 u_cfg; uniform HP vec4 u_ramp;\n"
    "void main() {\n"
    "  vec4 f = texture2D(u_front, v_uv);\n"
    "  vec3 c = mix(mix(f.rgb, vec3(1.0), u_cfg.x), vec3(0.0), u_cfg.y);\n"
    "  float a = u_ramp.z > 0.5 ? clamp((u_ramp.y - gl_FragCoord.x) / max(u_ramp.y - u_ramp.x, 1.0), 0.0, 1.0) : 1.0;\n"
    "  gl_FragColor = vec4(c, f.a * a);\n"
    "}\n";
/* Split composite over a rectangle (a_uv 0..1, top-down). u_geo (vertex): x = width of a 4:3 layer as
 * a fraction of the rectangle, y = used u extent of the GPU layer's texture. u_k (fragment): z =
 * master brightness mode (1 up, 2 down), w = its factor. u_m.x = GPU layer alpha rule
 * (SASR_VALPHA_*; the live 3D also follows back's alpha: 0 = not a blend target, the 3D is opaque
 * wherever it has any alpha: races clear it to alpha 1/31 with a visible colour, dark red in
 * Turbine Loop, which came out black). back, the GPU layer and fx stretch over the rectangle; the front layers keep the
 * 4:3 pixel aspect, anchored to the left edge, the centre and the right edge; u_geo.z / u_geo.w move
 * the left / right ones inward by that fraction of the rectangle (display cutouts). Every texture
 * coordinate is affine in a_uv, so all of them come from the vertex shader: no dependent texture
 * reads (slow on Tegra-class GPUs). */
static const char *k_vs_split =
    "attribute vec2 a_pos; attribute vec2 a_uv; uniform HP vec4 u_geo;\n"
    "varying HP vec2 v_uv; varying HP vec2 v_u3; varying HP vec2 v_fl; varying HP vec2 v_fc; varying HP vec2 v_fr;\n"
    "void main() {\n"
    "  gl_Position = vec4(a_pos, 0.0, 1.0); v_uv = a_uv;\n"
    "  v_u3 = vec2(a_uv.x * u_geo.y, 1.0 - a_uv.y);\n"
    "  v_fl = vec2((a_uv.x - u_geo.z) / u_geo.x, a_uv.y);\n"
    "  v_fc = vec2((a_uv.x - 0.5) / u_geo.x + 0.5, a_uv.y);\n"
    "  v_fr = vec2((a_uv.x - 1.0 + u_geo.w) / u_geo.x + 1.0, a_uv.y);\n"
    "}\n";
static const char *k_fs_split =
    "varying HP vec2 v_uv; varying HP vec2 v_u3; varying HP vec2 v_fl; varying HP vec2 v_fc; varying HP vec2 v_fr;\n"
    "uniform sampler2D u_back; uniform sampler2D u_3d; uniform sampler2D u_fx;\n"
    "uniform sampler2D u_fl; uniform sampler2D u_fc; uniform sampler2D u_fr; uniform sampler2D u_sc; uniform vec4 u_k; uniform vec4 u_m;\n"
    "void main() {\n"
    "  vec4 b = texture2D(u_back, v_uv); vec3 c = b.rgb;\n"
    "  vec4 t = texture2D(u_3d, v_u3);\n"
    "  vec4 f = texture2D(u_fx, v_uv);\n"
    "  vec4 s = texture2D(u_sc, v_uv);\n"
    "  vec4 l = texture2D(u_fl, v_fl);\n"
    "  vec4 m = texture2D(u_fc, v_fc);\n"
    "  vec4 r = texture2D(u_fr, v_fr);\n"
    "  if (u_m.x > 1.5) t.a = 1.0; else if (u_m.x > 0.5) t.a = step(0.004, t.a);\n"
    "  else t.a = max(t.a, step(0.004, t.a) * (1.0 - b.a));\n"
    "  c = mix(c, t.rgb, t.a);\n"
    "  c = mix(c, f.rgb, f.a);\n"
    "  c = mix(c, s.rgb, s.a);\n"
    "  l.a *= step(0.0, v_fl.x) * step(v_fl.x, 1.0); m.a *= step(0.0, v_fc.x) * step(v_fc.x, 1.0); r.a *= step(0.0, v_fr.x) * step(v_fr.x, 1.0);\n"
    "  c = mix(c, l.rgb, l.a); c = mix(c, m.rgb, m.a); c = mix(c, r.rgb, r.a);\n"
    "  if (u_k.z > 0.5 && u_k.z < 1.5) c = mix(c, vec3(1.0), u_k.w);\n"
    "  else if (u_k.z > 1.5) c = mix(c, vec3(0.0), u_k.w);\n"
    "  gl_FragColor = vec4(c, 1.0);\n"
    "}\n";

static SasrGlConfig s_cfg;

static GLuint compile(GLenum type, const char *src)
{
    const char *pre = s_cfg.gles ? (type == GL_VERTEX_SHADER ? k_pre_es_vs : k_pre_es_fs) : k_pre_desktop;
    const char *parts[2] = { pre, src };
    GLuint sh = p_glCreateShader(type);
    p_glShaderSource(sh, 2, parts, NULL);
    p_glCompileShader(sh);
    GLint ok = 0;
    p_glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        p_glGetShaderInfoLog(sh, sizeof log, NULL, log);
        SLOG_E("GL shader compile failed: %s", log);
    }
    return sh;
}

static GLuint link(const char *vs, const char *fs, const char *const *attribs, int nattr)
{
    GLuint p = p_glCreateProgram();
    p_glAttachShader(p, compile(GL_VERTEX_SHADER, vs));
    p_glAttachShader(p, compile(GL_FRAGMENT_SHADER, fs));
    for (int i = 0; i < nattr; i++) p_glBindAttribLocation(p, (GLuint)i, attribs[i]);
    p_glLinkProgram(p);
    GLint ok = 0;
    p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        p_glGetProgramInfoLog(p, sizeof log, NULL, log);
        SLOG_E("GL program link failed: %s", log);
    }
    return p;
}

/* ------------------------------------------------------------------ state */
static GLuint s_prog2d, s_progsplit, s_progbg;
/* The two 3D programs: P3_STD (k_fs_3d_std, modes 0/1), P3_TOON (k_fs_3d, toon / highlight; also
 * the native panels). p3_use switches only when the class changes and keeps each program's u_br. */
enum { P3_STD, P3_TOON };
typedef struct { GLuint p; GLint cfg, br; float br_up, br_down; } Prog3;
static Prog3 s_p3[2];
static int s_p3_cur = -1;
/* Fog variants (FOG defined), used for a 3D list drawn while its frame has fog on (s_fog_live). */
typedef struct { GLint fog, fogc, fogm; int key; } Fog3;
static Prog3 s_p3f[2];
static Fog3 s_f3[2];
static int s_fog_live;
static float s_br_up, s_br_down;
static GLint u3_cfg;      /* the current 3D program's u_cfg (draw_batch) */
static GLint u3_br;       /* the toon program's u_br (panels) */
static GLint u2_front, u2_cfg, us_k, us_m, us_geo, ub_cfg, ub_ramp;
/* 3D vertices: a ring of buffers, so a frame never re-specifies a buffer the GPU may still read
 * (drivers that do not rename, Tegra, stall on that). Quads use client-side arrays (64 bytes). */
#define N_VBO 3
static GLuint s_vbo[N_VBO], s_vbo_ui[N_VBO];
static int s_vbo_next, s_vbo_ui_next;
/* 3D targets: the live 3D of the frame being shown, plus the captures GPU-owned banks refer to.
 * While a UI scene is active each also keeps the list it was drawn from (built vertices plus one
 * record per polygon), so the UI layout can re-draw it with per-element transforms. */
#define N_T3D 4
struct TexEnt;
typedef struct {
    u32 first, count;               /* vertices in the snapshot (triangles) */
    struct TexEnt *tex;
    u32 wrap, mode, trans, zwrite, zequal;
} PolyRec;
typedef struct GlVtx GlVtx;
typedef struct {
    int valid;                      /* the target's current contents came from this snapshot */
    u32 gen;                        /* changes with every new list */
    u32 disp3d, tex_epoch;
    int scene;                      /* ui_layout scene the list was built in */
    float aref;
    GlVtx *vtx; u32 nv, cap_v;
    PolyRec *rec; UiPoly *ui; int nrec, cap_r;
} Snapshot;
typedef struct { GLuint fbo, tex, depth, stencil; int used_w; Snapshot snap; } Target3D;
static Target3D s_t3d[N_T3D];
static int s_cur3d;                                 /* target with this frame's 3D */
static int s_bank_t3d[4] = { -1, -1, -1, -1 };      /* VRAM bank A-D -> target holding its capture */
static GLuint s_tex_toon, s_tex_clear, s_tex_black, s_tex_white;
/* Textures streamed from the 2D engines every frame, in rings: an upload never targets a texture
 * that an in-flight frame may still sample (drivers stall or copy on that). */
#define N_RING 3
typedef struct { GLuint t[N_RING]; int cur; u32 stamp; const u32 *src; } Ring;
static u32 s_issue_stamp;          /* one per compose_issue: a layer is uploaded once per frame */
static Ring s_ring_frame[2];                                         /* complete engine frames */
static Ring s_ring_back[2], s_ring_fx[2], s_ring_scr[2], s_ring_front[2][SASR_ANCHORS];   /* per engine split layers */
/* Present targets, in a ring: composing frame N must not wait for frame N-1's blit to the window,
 * which is queued behind the display swap (that would tie the game thread to vsync). */
#define N_PRES 3
static GLuint s_pres_fbo[N_PRES], s_pres_tex[N_PRES], s_pres_depth[N_PRES];
static GLuint s_tex_grad;          /* UI background gradient (256 x 1) */
static u32 s_grad_key;
static int s_pres_cur;
static int s_present_w, s_present_h;
#define s_fbo_present (s_pres_fbo[s_pres_cur])
#define s_tex_present (s_pres_tex[s_pres_cur])
static int s_pres_last;     /* the last composited slot (s_pres_cur moves on early: sasr_glr_begin) */
static int s_w3d, s_h3d;          /* allocation of every 3D target */
static int s_layout = SASR_LAYOUT_DUAL;
static u32 s_movie_seen;           /* g_sasr_movie_calls at the last frame */
static int s_movie_hold;           /* frames the movie layout stays after the last decoder call */
static float s_crop_v0, s_crop_v1 = 1.0f;   /* movie: visible rows of the top screen */

/* 3D target width for a widening factor (20.12); the same rounding everywhere. */
static int s_base_w = 768, s_base_h = 576;   /* 3D target size of a 4:3 (unwidened) frame */
static int width_3d(s32 xscale) { return (int)(((s64)s_base_w * (xscale > 4096 ? xscale : 4096) + 4095) >> 12); }
/* Widening factor for an output aspect: (W/H) / (4/3). */
static s32 wide_factor(int W, int H) { return (s32)(4096.0 * ((double)W / (double)H) / (4.0 / 3.0)); }
int g_sasr_glr_probe;
int g_sasr_glr_exp;     /* debug experiments: bit 0 = glFinish after each section (GPU time per section),
                           bit 1 = skip the 3D draw calls, bit 2 = skip the split composite draws,
                           bit 3 = no UI layout (title/menus use the dual layout), bit 4 = no native panels,
                           bit 6 = glFinish between draw_ui sections (GPU time per UI section),
                           bit 7 = UI layout: skip the lists, bit 8 = UI layout: skip the background,
                           bit 9 = every 3D batch through the toon program (no k_fs_3d_std),
                           bit 10 = log 3D batch areas (overdraw) + texture wrap changes every 60 lists,
                           bit 11 = race: the DS minimap (engine B's screen) instead of the native one,
                           bit 17 = HQ track: no face culling, bit 18 = HQ track: draw the DS chunks
                           instead (the native draw is ignored), HQ track debug: bit 19 untextured,
                           bit 20 no blended parts, bit 21 no sky/sea (radius > 8000), bit 22 file
                           order (no depth sort), bit 23 keep the DS props the APK model contains,
                           bit 24 no fog (A/B) */
SasrLayoutParams g_sasr_layout = { 0.42f, 0.015f, 0x2u, 1, 1, 1, 29, 0x1u, 1, 0, 1.0f };
static u32 s_frame_counter, s_last_frame_no = ~0u;
/* Work counters, logged every 600 frames: texture decodes / texels, 3D frames / polygons / draw
 * calls, 2D layer uploads. */
static struct { u32 dec, texels, hashed, frames3d, polys, batches, up2d, uipolys, uidraws; double ms[7]; } s_st;
enum { T_UP2D, T_COMPOSE, T_PRESENT, T_BUILD3D, T_DRAW3D, T_TOTAL, T_ISSUE };   /* s_st.ms sections */
/* draw_ui sections (ms, logged with the rest; with debug exp bit 6 each ends with glFinish, so the
 * numbers are GPU time): vertex build, upload, backdrop layers, background, lists, panels. */
enum { U_BUILD, U_UPLOAD, U_BDLAYER, U_BACKGROUND, U_LISTS, U_PANELS, U_PRE, U_CLEAR, U_N };
static double s_ui_ms[U_N], s_ui_t;
static double now_ms(void);
static void ui_mark(int sec)
{
    if (g_sasr_glr_exp & 64) p_glFinish();
    double t = now_ms();
    if (sec >= 0) s_ui_ms[sec] += t - s_ui_t;
    s_ui_t = t;
}

static double now_ms(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#endif
}
static const SasrGxFrame *s_last_frame;
static int s_rect[2][4];

static GLuint new_texture(int w, int h, GLint filter, const void *data)
{
    GLuint t;
    p_glGenTextures(1, &t);
    p_glBindTexture(GL_TEXTURE_2D, t);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    return t;
}

/* ------------------------------------------------------------------ texture cache */
#define TEXCACHE_SIZE 4096
typedef struct TexEnt {
    u32 k1, k2, gen, checked, wrap;
    u64 hash;               /* content hash of the bytes last decoded */
    GLuint id;
    u16 w, h;
    u8 used;
} TexEnt;
static TexEnt s_tc[TEXCACHE_SIZE];
static int s_tc_count;
static u32 s_tc_epoch;             /* bumped on a flush: snapshots holding entry pointers go stale */
static u32 s_decode[1024 * 1024];

static void tc_flush(void)
{
    for (int i = 0; i < TEXCACHE_SIZE; i++)
        if (s_tc[i].used) p_glDeleteTextures(1, &s_tc[i].id);
    memset(s_tc, 0, sizeof s_tc);
    s_tc_count = 0;
    s_tc_epoch++;
}

static u32 tex_gen(u32 tex, u32 pltt)
{
    u32 to, tl, po, pl;
    u32 xg = sasr_xtex_gen(tex, pltt);  /* extended texture page: its own generation, no VRAM pages */
    if (xg) return xg;
    sasr_tex_ranges(tex, pltt, &to, &tl, &po, &pl);
    u32 g = sasr_vram_tex_gen(to, tl);
    if (((tex >> 26) & 7u) == 5u) {     /* 4x4: index data in slot 1 */
        u32 s1 = 0x20000u + ((to & 0x1FFFFu) >> 1) + (to >= 0x40000u ? 0x10000u : 0u);
        g = g * 31u + sasr_vram_tex_gen(s1, tl / 2u);
    }
    return g * 131u + (pl ? sasr_vram_texpal_gen(po, pl) : 0u) + 1u;
}

static TexEnt *tc_get(u32 tex, u32 pltt)
{
    u32 fmt = (tex >> 26) & 7u;
    /* The key keeps the repeat/flip bits (16-19): a texture drawn with two wrap modes gets one GL
     * texture per mode, so its wrap parameters are set once and never changed while draws that use
     * it are queued (Tegra 4 waits on the GPU for that: Turbine Loop ran at ~17 ms of 3D draw per
     * frame on the Shield with one texture flipping between two modes every list). */
    u32 k1 = tex & 0x3FFFFFFFu, k2 = fmt == 7 ? pltt & ~0x1FFFFu : pltt;   /* direct colour: page only */
    u32 addr = tex & 0x3FF0FFFFu;   /* the image itself (decode / hash) */
    u32 h = (k1 * 2654435761u) ^ (k2 * 40503u);
    TexEnt *e = NULL;
    for (u32 i = 0; i < TEXCACHE_SIZE; i++) {
        TexEnt *c = &s_tc[(h + i) & (TEXCACHE_SIZE - 1)];
        if (!c->used) { e = c; break; }
        if (c->k1 == k1 && c->k2 == k2) { e = c; break; }
    }
    if (!e || (!e->used && s_tc_count >= TEXCACHE_SIZE * 3 / 4)) { tc_flush(); return tc_get(tex, pltt); }
    int fresh = !e->used;
    if (fresh) {
        e->used = 1; e->k1 = k1; e->k2 = k2;
        e->w = (u16)(8u << ((tex >> 20) & 7u)); e->h = (u16)(8u << ((tex >> 23) & 7u));
        e->id = new_texture(e->w, e->h, GL_NEAREST, NULL);
        e->wrap = 0;
        s_tc_count++;
    }
    if (fresh || e->checked != s_frame_counter) {
        e->checked = s_frame_counter;
        u32 g = tex_gen(tex, pltt);
        if (fresh || g != e->gen) {
            /* A write generation change is only a hint (16 KB pages; the game also rewrites
             * unchanged textures): decode and upload only when the bytes really differ. */
            e->gen = g;
            u64 h = sasr_tex_hash(addr, pltt);
            if (!fresh && h == e->hash) { s_st.hashed++; return e; }
            e->hash = h;
            s_st.dec++; s_st.texels += (u32)e->w * e->h;
            sasr_tex_decode_rgba(addr, pltt, s_decode);
            p_glBindTexture(GL_TEXTURE_2D, e->id);
            p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, e->w, e->h, GL_RGBA, GL_UNSIGNED_BYTE, s_decode);
        }
    }
    return e;
}

/* ------------------------------------------------------------------ 3D */
struct GlVtx { float x, y, z, w; u8 r, g, b, a; float s, t; };
typedef struct { u32 first, count; TexEnt *tex; u32 wrap, mode, trans, zwrite, zequal, pid, fog; } Batch;
enum { BATCH_DECAL = 8 };   /* Batch.mode: a drop shadow decal, first = index into s_decal */
/* Batch.zwrite: 0 = no depth writes, 1 = depth writes, ZW_OPAQUE_PIXELS = a translucent-classified
 * polygon (alpha 31 with an A3I5/A5I3 texture, no translucent depth update) whose fully opaque
 * pixels still write depth: the DS decides opaque/translucent per pixel (final alpha 31 = an opaque
 * pixel, depth always written). Without it the lap-time digits and the item boxes' "?" are
 * painted over by later translucent map polygons (waterfalls, glass) behind them. */
enum { ZW_OPAQUE_PIXELS = 2 };

static void draw_batch(const Batch *B, float textured, float mode, float aref);
static u32 s_dbg_wrapchg;   /* debug: texture wrap parameter changes in the current list */
static void p3_use(int k)
{
    Prog3 *P = s_fog_live ? &s_p3f[k] : &s_p3[k];
    int key = s_fog_live ? k + 2 : k;
    if (s_p3_cur != key) { p_glUseProgram(P->p); s_p3_cur = key; u3_cfg = P->cfg; }
    if (P->br_up != s_br_up || P->br_down != s_br_down) {
        P->br_up = s_br_up; P->br_down = s_br_down;
        p_glUniform4f(P->br, s_br_up, s_br_down, 0.0f, 0.0f);
    }
}

/* Start a pass of 3D batches (another program may have been in use since). */
static void p3_begin(float up, float down)
{
    s_p3_cur = -1;
    s_fog_live = 0;
    s_br_up = up; s_br_down = down;
    s_p3[P3_TOON].br_up = -1.0f;
    s_p3f[P3_TOON].br_up = -1.0f;     /* the native panels set the toon program's u_br themselves */
    p_glActiveTexture(GL_TEXTURE1);
    p_glBindTexture(GL_TEXTURE_2D, s_tex_toon);
    p_glActiveTexture(GL_TEXTURE0);
}

/* Fog of the list being drawn (build_3d latches it; sasr/fog.h). */
static struct { int on; float kw, kz, k0; float col[4]; u32 alpha_only; u8 lut[SASR_FOG_LUT]; } s_fog;
static GLuint s_tex_fog;

/* The per-batch fog uniforms of fog program k (the batch's polygons' fog bit; alpha for opaque). */
static void fog_batch(int k, const Batch *B)
{
    int key = (int)(B->fog ? 1u : 0u) | (int)(B->trans ? 0u : 2u);
    if (s_f3[k].key == key) return;
    s_f3[k].key = key;
    if (B->fog) p_glUniform4f(s_f3[k].fog, s_fog.kw, s_fog.kz, s_fog.k0, 0.0f);
    else p_glUniform4f(s_f3[k].fog, 0.0f, 0.0f, -64.0f, 0.0f);
    p_glUniform4f(s_f3[k].fogm, s_fog.alpha_only ? 0.0f : 1.0f, B->trans ? 0.0f : 1.0f, 0.0f, 0.0f);
}

/* Frame state of both fog programs and the table texture (unit 2); sets s_fog_live. */
static void fog_begin(void)
{
    s_fog_live = s_fog.on && s_p3f[0].p && s_p3f[1].p && !(g_sasr_glr_exp & 0x1000000);
    if (!s_fog_live) return;
    u8 px[64 * 4];
    for (int i = 0; i < 64; i++) {
        u8 v = (u8)((s_fog.lut[i < SASR_FOG_LUT ? i : SASR_FOG_LUT - 1] * 255u + 63u) / 127u);
        px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = px[i * 4 + 3] = v;
    }
    p_glActiveTexture(GL_TEXTURE2);
    p_glBindTexture(GL_TEXTURE_2D, s_tex_fog);
    p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 64, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    p_glActiveTexture(GL_TEXTURE0);
    for (int k = 0; k < 2; k++) {
        p_glUseProgram(s_p3f[k].p);
        p_glUniform4f(s_f3[k].fogc, s_fog.col[0], s_fog.col[1], s_fog.col[2], s_fog.col[3]);
        s_f3[k].key = -1;
    }
    s_p3_cur = -1;
}

/* Bind a batch's texture (white for untextured polygons) and pick its program. */
static void p3_batch(const Batch *B, u32 mode, float aref)
{
    if (B->tex) {
        p_glBindTexture(GL_TEXTURE_2D, B->tex->id);
        if (B->tex->wrap != (B->wrap | 0x100u)) {
            s_dbg_wrapchg++;
            B->tex->wrap = B->wrap | 0x100u;
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (B->wrap & 1u) ? ((B->wrap & 4u) ? GL_MIRRORED_REPEAT : GL_REPEAT) : GL_CLAMP_TO_EDGE);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (B->wrap & 2u) ? ((B->wrap & 8u) ? GL_MIRRORED_REPEAT : GL_REPEAT) : GL_CLAMP_TO_EDGE);
        }
    }
    if (mode >= 2 || (g_sasr_glr_exp & 512)) {
        p3_use(P3_TOON);
        if (s_fog_live) fog_batch(P3_TOON, B);
        draw_batch(B, B->tex ? 1.0f : 0.0f, (float)mode, aref);
    } else {
        if (!B->tex) p_glBindTexture(GL_TEXTURE_2D, s_tex_white);
        p3_use(P3_STD);
        if (s_fog_live) fog_batch(P3_STD, B);
        draw_batch(B, 1.0f, B->tex && mode == 1 ? 1.0f : 0.0f, aref);
    }
}

/* Stencil buffer on the 3D targets: 0 none, 1 packed depth24+stencil8, 2 separate STENCIL_INDEX8.
 * s_stencil_live: the polygon-ID rule is active for the batches being drawn (draw_3d only). */
static int s_stencil, s_stencil_live;

static void draw_batch(const Batch *B, float textured, float mode, float aref)
{
    p_glDepthFunc(B->zequal ? GL_LEQUAL : GL_LESS);
    if (B->zwrite == ZW_OPAQUE_PIXELS && !(g_sasr_glr_exp & 32)) {
        /* Opaque pixels first, with depth; then the rest without (the opaque ones fail LESS). */
        p_glUniform4f(u3_cfg, textured, mode, aref, 0.996f);
        p_glDepthMask(GL_TRUE);
        /* An opaque pixel stores its ID without the translucent flag (later same-ID pixels draw). */
        if (s_stencil_live) p_glStencilFunc(GL_ALWAYS, (GLint)B->pid, 0x7Fu);
        p_glDrawArrays(GL_TRIANGLES, (GLint)B->first, (GLsizei)B->count);
        if (s_stencil_live) p_glStencilFunc(GL_NOTEQUAL, (GLint)(0x40u | B->pid), 0x7Fu);
        p_glUniform4f(u3_cfg, textured, mode, aref, 0.0f);
        p_glDepthMask(GL_FALSE);
    } else {
        p_glUniform4f(u3_cfg, textured, mode, aref, 0.0f);
        p_glDepthMask(B->zwrite ? GL_TRUE : GL_FALSE);
    }
    p_glDrawArrays(GL_TRIANGLES, (GLint)B->first, (GLsizei)B->count);
}

#define MAX_GL_VTX (SASR_GX_MAX_POLYS * (SASR_GX_MAX_CLIPPED_VERTS - 2) * 3)
static GlVtx s_vtx[MAX_GL_VTX];
static Batch s_batch[SASR_GX_MAX_POLYS];

/* Debug (exp bit 1024): every 60 lists, log the covered area of the 3D batches in target pixels
 * (sum of triangle areas = overdraw), opaque vs translucent, and the largest batches. */
static void log_batch_area(int nb, float tw, float th)
{
    static u32 n;
    u32 wc = s_dbg_wrapchg;
    s_dbg_wrapchg = 0;
    if (n++ % 60u) return;
    static float area[SASR_GX_MAX_POLYS];   /* static: 72 KB at the largest budget */
    float tot[2] = { 0, 0 };
    for (int b = 0; b < nb; b++) {
        const Batch *B = &s_batch[b];
        float a = 0;
        for (u32 i = B->first; i + 2 < B->first + B->count + 0u; i += 3) {
            const GlVtx *v = &s_vtx[i];
            if (v[0].w <= 0 || v[1].w <= 0 || v[2].w <= 0) continue;
            float x0 = v[0].x / v[0].w, y0 = v[0].y / v[0].w, x1 = v[1].x / v[1].w, y1 = v[1].y / v[1].w;
            float x2 = v[2].x / v[2].w, y2 = v[2].y / v[2].w;
            a += fabsf((x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0)) * 0.125f * tw * th;
        }
        area[b] = a; tot[B->trans ? 1 : 0] += a;
    }
    SLOG_I("3D area @%u: %u wrap changes, %d batches, opaque %.2f screens, translucent %.2f screens (target %dx%d)", s_frame_counter, wc, nb,
           tot[0] / (tw * th), tot[1] / (tw * th), (int)tw, (int)th);
    for (int k = 0; k < 6; k++) {
        int best = -1;
        for (int b = 0; b < nb; b++) if (area[b] > 0 && (best < 0 || area[b] > area[best])) best = b;
        if (best < 0) break;
        const Batch *B = &s_batch[best];
        SLOG_I("  batch %d: %.2f screens, %u tris, tex %08X, mode %u, trans %u, zwrite %u", best, area[best] / (tw * th),
               B->count / 3u, B->tex ? B->tex->k1 : 0u, B->mode, B->trans, B->zwrite);
        area[best] = 0;
    }
}
static PolyRec s_rec[SASR_GX_MAX_POLYS];        /* per drawn polygon, in draw order */
static UiPoly s_uipoly[SASR_GX_MAX_POLYS];
static u16 s_order[SASR_GX_MAX_POLYS];
static const SasrGxFrame *s_sort_frame;

static int cmp_translucent(const void *a, const void *b)
{
    const SasrGxPoly *pa = &s_sort_frame->poly[*(const u16 *)a], *pb = &s_sort_frame->poly[*(const u16 *)b];
    if (pa->ybot != pb->ybot) return pa->ybot < pb->ybot ? -1 : 1;
    if (pa->ytop != pb->ytop) return pa->ytop < pb->ytop ? -1 : 1;
    return *(const u16 *)a < *(const u16 *)b ? -1 : 1;
}

static u16 s_toon_lat[32];          /* TOON_TABLE as latched with the game stopped */
static void upload_toon(void)
{
    static u16 last[32];
    static int valid;
    if (valid && !memcmp(last, s_toon_lat, sizeof last)) return;     /* unchanged: no texture write */
    memcpy(last, s_toon_lat, sizeof last);
    valid = 1;
    u32 px[32];
    for (int i = 0; i < 32; i++) {
        u32 c = s_toon_lat[i], r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
        px[i] = ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16) | 0xFF000000u;
    }
    p_glBindTexture(GL_TEXTURE_2D, s_tex_toon);
    p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 32, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

/* (Re)allocate the 3D targets at w x s_base_h (wider than s_base_w for widescreen frames). Each
 * has its own depth buffer (sharing one between framebuffers serialises some drivers). Contents
 * are lost, so bank aliases are dropped. */
/* Depth (and stencil) storage of a 3D target for the current s_stencil mode. */
static void target_depth(Target3D *T)
{
    p_glBindRenderbuffer(GL_RENDERBUFFER, T->depth);
    p_glRenderbufferStorage(GL_RENDERBUFFER, s_stencil == 1 ? GL_DEPTH24_STENCIL8
                          : s_cfg.depth24 ? GL_DEPTH_COMPONENT24 : GL_DEPTH_COMPONENT16, s_w3d, s_h3d);
    if (s_stencil == 2) {
        if (!T->stencil) p_glGenRenderbuffers(1, &T->stencil);
        p_glBindRenderbuffer(GL_RENDERBUFFER, T->stencil);
        p_glRenderbufferStorage(GL_RENDERBUFFER, GL_STENCIL_INDEX8, s_w3d, s_h3d);
    }
}

static int alloc_3d_targets(int w)
{
    s_w3d = w; s_h3d = s_base_h;
    for (int i = 0; i < N_T3D; i++) {
        Target3D *T = &s_t3d[i];
        if (!T->depth) p_glGenRenderbuffers(1, &T->depth);
        target_depth(T);
        if (!T->fbo) p_glGenFramebuffers(1, &T->fbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, T->fbo);
        if (T->tex) {
            /* Detach before deleting: a texture deleted while attached to an unbound framebuffer stays
             * attached, and drivers that reuse the name (Adreno) then leave the target broken. */
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            p_glDeleteTextures(1, &T->tex);
        }
        T->tex = new_texture(s_w3d, s_h3d, GL_LINEAR, NULL);
        T->used_w = s_base_w;
        p_glBindFramebuffer(GL_FRAMEBUFFER, T->fbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, T->tex, 0);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, T->depth);
        if (s_stencil)
            p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, s_stencil == 1 ? T->depth : T->stencil);
        if (s_stencil && p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            /* No stencil with this depth format here (e.g. Tegra 4 has no packed depth-stencil):
             * the 3D targets go without it, and so without the polygon-ID rule. */
            SLOG_W("GL: 3D target with %s stencil incomplete: polygon-ID translucency rule off",
                   s_stencil == 1 ? "packed" : "separate");
            p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
            s_stencil = 0;
            return alloc_3d_targets(w);
        }
        if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { SLOG_E("GL: 3D framebuffer incomplete"); return 0; }
        p_glClearColor(0, 0, 0, 0);
        p_glClear(GL_COLOR_BUFFER_BIT);
    }
    for (int b = 0; b < 4; b++) s_bank_t3d[b] = -1;
    SLOG_I("GL: %d 3D targets %dx%d, stencil %s", N_T3D, s_w3d, s_h3d, s_stencil == 1 ? "packed" : s_stencil == 2 ? "separate" : "none");
    return 1;
}

/* A target no GPU-owned bank refers to, for the next 3D frame. */
static int free_target(void)
{
    for (int i = 0; i < N_T3D; i++) {
        int busy = 0;
        for (int b = 0; b < 4; b++) busy |= s_bank_t3d[b] == i;
        if (!busy) return i;
    }
    return 0;
}

/* Keep the list just built with its target while a UI scene is active (ui_layout.h). */
static void snapshot(Snapshot *S, u32 nv, int npr, u32 disp3d, float aref)
{
    S->valid = 0;
    if (ui_layout_kind() == UI_LAYOUT_NONE || s_layout == SASR_LAYOUT_RACE || (g_sasr_glr_exp & 8)) return;
    if (nv > S->cap_v) {
        GlVtx *v = realloc(S->vtx, nv * sizeof *v);
        if (!v) return;
        S->vtx = v; S->cap_v = nv;
    }
    if (npr > S->cap_r) {
        PolyRec *r = realloc(S->rec, (size_t)npr * sizeof *r);
        if (r) S->rec = r;
        UiPoly *u = realloc(S->ui, (size_t)npr * sizeof *u);
        if (u) S->ui = u;
        if (!r || !u) return;
        S->cap_r = npr;
    }
    memcpy(S->vtx, s_vtx, nv * sizeof *s_vtx);
    memcpy(S->rec, s_rec, (size_t)npr * sizeof *s_rec);
    memcpy(S->ui, s_uipoly, (size_t)npr * sizeof *s_uipoly);
    S->nv = nv; S->nrec = npr;
    S->disp3d = disp3d; S->aref = aref; S->tex_epoch = s_tc_epoch;
    S->scene = ui_layout_scene_index();
    static u32 gen;
    S->gen = ++gen;
    S->valid = 1;
}

/* ------------------------------------------------------------------ drop shadows
 * The game lays each racer's shadow as one flat textured quad on the ground (hle/shadow.c tags it
 * GXP_DROP_SHADOW). Where the ground under it is not flat (Billy Hatcher's snow) the ground rises
 * through the quad and buries it: the DS shows the same, at 256x192 it is just less visible. A depth
 * bias cannot fix it (the kart's underside is as close to the quad along the view ray as the buried
 * ground). Instead the shadow is projected onto the surfaces under it: the opaque polygons whose
 * screen box meets the shadow's are drawn again (their visible pixels only: depth LEQUAL) with the
 * shadow's texture mapped along its plane's normal, kept within a height band around the plane.
 * Measured (h / quad side): ground under the shadow -0.12..+0.03, the kart's parts above +0.04, so
 * the band covers bumps without darkening the kart (its lowest edge gets a little, like contact
 * shadow). View space comes from the projection the quad was drawn with (SasrGxFrame.proj). */
#define MAX_DECALS 16
#define MAX_DECAL_RANGES 4096
typedef struct { float fs[4], ft[4], fh[4], col[4]; TexEnt *tex; int r0, nr; } Decal;
static Decal s_decal[MAX_DECALS];
static int s_ndecal;
static u32 s_drange[MAX_DECAL_RANGES][2];   /* receiver vertex ranges (first, count) */
static int s_ndrange;
static u8 s_rec_recv[SASR_GX_MAX_POLYS];    /* per PolyRec: may receive a shadow (opaque, perspective) */
static const float k_decal_band[4] = { -0.17f, -0.12f, 0.03f, 0.055f };

static int inv3(const double m[9], double o[9])
{
    double a = m[4] * m[8] - m[5] * m[7], b = m[5] * m[6] - m[3] * m[8], c = m[3] * m[7] - m[4] * m[6];
    double d = m[0] * a + m[1] * b + m[2] * c;
    if (fabs(d) < 1e-12) return 0;
    double k = 1.0 / d;
    o[0] = a * k; o[1] = (m[2] * m[7] - m[1] * m[8]) * k; o[2] = (m[1] * m[5] - m[2] * m[4]) * k;
    o[3] = b * k; o[4] = (m[0] * m[8] - m[2] * m[6]) * k; o[5] = (m[2] * m[3] - m[0] * m[5]) * k;
    o[6] = c * k; o[7] = (m[1] * m[6] - m[0] * m[7]) * k; o[8] = (m[0] * m[4] - m[1] * m[3]) * k;
    return 1;
}
static void mul3(const double a[9], const double b[9], double o[9])    /* o = a * b */
{
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) o[i * 3 + j] = a[i * 3] * b[j] + a[i * 3 + 1] * b[3 + j] + a[i * 3 + 2] * b[6 + j];
}

/* Mapping of a drop shadow polygon (its GL clip vertices pv, normalized texture coordinates) to
 * view space and the decal's (s, t, h). 0 = not usable (draw the quad as it is). */
static int decal_setup(Decal *D, const SasrGxFrame *F, const SasrGxPoly *P, const GlVtx *pv, float sx, float ox, float sy, float oy)
{
    if (P->proj >= F->nproj || P->count < 3) return 0;
    const s32 *m = F->proj[P->proj];
    /* clip = [vx vy vz 1] * M (row vectors): X, Y and W must not have a constant term. */
    if (m[12] || m[13] || m[15]) return 0;
    double B[9] = { m[0], m[1], m[3], m[4], m[5], m[7], m[8], m[9], m[11] }, Bi[9];
    for (int i = 0; i < 9; i++) B[i] /= 4096.0;
    if (!inv3(B, Bi)) return 0;
    /* GL clip (x', y', w') = (X sx + W ox, Y sy + W oy, W) = [X Y W] * S. */
    double S[9] = { sx, 0, 0, 0, sy, 0, ox, oy, 1 }, Si[9], C[9];
    if (!inv3(S, Si)) return 0;
    mul3(Si, Bi, C);                                       /* view = [x' y' w'] * C */
    double V[3][3];
    for (int k = 0; k < 3; k++) {
        double q[3] = { pv[k].x, pv[k].y, pv[k].w };
        for (int j = 0; j < 3; j++) V[k][j] = q[0] * C[j] + q[1] * C[3 + j] + q[2] * C[6 + j];
    }
    double e1[3], e2[3], n[3];
    for (int j = 0; j < 3; j++) { e1[j] = V[1][j] - V[0][j]; e2[j] = V[2][j] - V[0][j]; }
    n[0] = e1[1] * e2[2] - e1[2] * e2[1]; n[1] = e1[2] * e2[0] - e1[0] * e2[2]; n[2] = e1[0] * e2[1] - e1[1] * e2[0];
    double area = sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    double du1 = pv[1].s - pv[0].s, dv1 = pv[1].t - pv[0].t, du2 = pv[2].s - pv[0].s, dv2 = pv[2].t - pv[0].t;
    double auv = fabs(du1 * dv2 - du2 * dv1);
    if (area < 1e-9 || auv < 1e-9) return 0;
    for (int j = 0; j < 3; j++) n[j] /= area;
    if (n[0] * V[0][0] + n[1] * V[0][1] + n[2] * V[0][2] > 0) for (int j = 0; j < 3; j++) n[j] = -n[j];   /* towards the eye */
    double side = sqrt(area / auv);                        /* view units per texture unit: the shadow's width */
    /* p - V0 = a e1 + b e2 + c n  ->  [a b c] = (p - V0) * Ti; then s, t, h = [a b c] * K. */
    double T[9] = { e1[0], e1[1], e1[2], e2[0], e2[1], e2[2], n[0], n[1], n[2] }, Ti[9];
    if (!inv3(T, Ti)) return 0;
    double K[9] = { du1, dv1, 0, du2, dv2, 0, 0, 0, 1.0 / side }, TK[9], A[9];
    mul3(Ti, K, TK);
    mul3(C, TK, A);                                        /* f = [x' y' w'] * A + b */
    double b[3];
    for (int j = 0; j < 3; j++) b[j] = -(V[0][0] * TK[j] + V[0][1] * TK[3 + j] + V[0][2] * TK[6 + j]);
    b[0] += pv[0].s; b[1] += pv[0].t;
    for (int i = 0; i < 3; i++) { D->fs[i] = (float)A[i * 3]; D->ft[i] = (float)A[i * 3 + 1]; D->fh[i] = (float)A[i * 3 + 2]; }
    D->fs[3] = (float)b[0]; D->ft[3] = (float)b[1]; D->fh[3] = (float)b[2];
    D->col[0] = pv[0].r / 255.0f; D->col[1] = pv[0].g / 255.0f; D->col[2] = pv[0].b / 255.0f; D->col[3] = pv[0].a / 255.0f;
    return 1;
}

/* The receivers of a decal with DS-pixel box bx: opaque perspective polygons recorded so far (all
 * opaque ones come first in the draw order), as merged vertex ranges. */
static int decal_receivers(Decal *D, int npr, const float bx[4])
{
    D->r0 = s_ndrange; D->nr = 0;
    for (int i = 0; i < npr; i++) {
        const UiPoly *U = &s_uipoly[i];
        if (!s_rec_recv[i] || U->x1 < bx[0] || U->x0 > bx[2] || U->y1 < bx[1] || U->y0 > bx[3]) continue;
        const PolyRec *R = &s_rec[i];
        if (D->nr && s_drange[s_ndrange - 1][0] + s_drange[s_ndrange - 1][1] == R->first) { s_drange[s_ndrange - 1][1] += R->count; continue; }
        if (s_ndrange >= MAX_DECAL_RANGES) return 0;
        s_drange[s_ndrange][0] = R->first; s_drange[s_ndrange][1] = R->count;
        s_ndrange++; D->nr++;
    }
    return D->nr > 0;
}

/* The 3D list split in two: build_3d reads the list, the 3D registers and texture VRAM while the
 * game is stopped (vertices, batches, UI records into s_vtx / s_batch / s_rec); draw_3d issues the
 * GL work from that while the game runs on. */
static struct {
    int pending; u32 nv, npoly; int nb, npr, want_w; u32 disp3d, clear, fog_clear; float aref;
    /* HQ track (sasr/hq_track.h): the list's SASR_GXN_TRACK native draw and its model (one
     * reference, taken here with the game stopped); its GXP_REPLACED polygons are left out. */
    SasrForestModel *hq_model; SasrGxNative hq; float hq_wmin;
} s_l3;

/* Four triangles around the middle of an unclipped quad, which gets the average of the corners as
 * it does on the DS. The edges stay whole, so there are no cracks to the neighbours. */
static u32 quad_split(const GlVtx *q, u32 nv)
{
    if (nv + 12u > MAX_GL_VTX) return nv;
    GlVtx m = q[0];
#define MID(f) (0.25f * (q[0].f + q[1].f + q[2].f + q[3].f))
#define MIDC(f) (u8)((q[0].f + q[1].f + q[2].f + q[3].f + 2) >> 2)
    m.x = MID(x); m.y = MID(y); m.z = MID(z); m.w = MID(w); m.s = MID(s); m.t = MID(t);
    m.r = MIDC(r); m.g = MIDC(g); m.b = MIDC(b);
#undef MID
#undef MIDC
    for (int i = 0; i < 4; i++) { s_vtx[nv++] = q[i]; s_vtx[nv++] = q[(i + 1) & 3]; s_vtx[nv++] = m; }
    return nv;
}

static void build_3d(const SasrGxFrame *F)
{
    double t_start = now_ms();
    s_ndecal = 0; s_ndrange = 0;
    u32 disp3d = IO16(0x060);
    int textures_on = disp3d & 1u;
    /* Draw order. */
    int nord = 0, nt = 0;
    for (u32 i = 0; i < F->npoly; i++) if (!(F->poly[i].flags & GXP_TRANSLUCENT)) s_order[nord++] = (u16)i;
    int tstart = nord;
    for (u32 i = 0; i < F->npoly; i++) if (F->poly[i].flags & GXP_TRANSLUCENT) { s_order[nord++] = (u16)i; nt++; }
    if (!(F->swap_param & 1u) && nt > 1) { s_sort_frame = F; qsort(s_order + tstart, (size_t)nt, sizeof s_order[0], cmp_translucent); }

    /* W-buffered frames (SWAP_BUFFERS bit 1) order pixels by w, not z/w: UI lists with near-constant
     * w and unrelated z depend on it. Clip z = w - 2*wmin gives NDC depth 1 - 2*wmin/w, monotonic in
     * w, linear in 1/w (so exact across a polygon) and never clipped (w >= wmin).
     * The nearest vertices would sit exactly on the near plane (z == -w), and Tegra 4 clips some of
     * them away (w-dependent rounding: "SELECT COURSE", the course list's nearest polygons, vanished
     * on the Shield only). Clamp NDC depth to >= -1 + 2^-10: only vertices within 0.05% of wmin
     * move, every other depth stays bit-identical (a global rescale flipped depth ties in the race). */
    int wbuf = (F->swap_param & 2u) != 0;
    /* HQ track: drawn by hq_draw.c from its native draw; the DS chunks it replaces are left out. */
    if (s_l3.hq_model) { sasr_forest_release(s_l3.hq_model); s_l3.hq_model = NULL; }
    for (u32 i = 0; i < F->nnative && !(g_sasr_glr_exp & 0x40000); i++) {
        if (F->native[i].kind != SASR_GXN_TRACK) continue;
        s_l3.hq_model = sasr_hqtrack_acquire(F->native[i].arg);
        if (s_l3.hq_model) s_l3.hq = F->native[i];
        break;
    }
    /* exp 0x800000 (debug): keep the DS props the APK model contains. */
    u8 skip_flags = s_l3.hq_model ? (u8)(GXP_REPLACED | ((g_sasr_glr_exp & 0x800000) ? 0 : GXP_REPLACED_PROP)) : 0;
    float wmin = 1e30f;
    if (wbuf) {
        for (u32 i = 0; i < F->nvtx; i++) if (F->vtx[i].w > 0 && (float)F->vtx[i].w < wmin) wmin = (float)F->vtx[i].w;
        wmin = wmin < 1e30f ? wmin / 4096.0f : 1.0f / 4096.0f;
        /* With an HQ track: the reference w is the projection's near plane (<= every DS vertex,
         * which gx.c clipped there), so the model, clipped by the GPU at w = wmin, keeps what is
         * between the near plane and the nearest DS vertex (the road under the camera). */
        if (s_l3.hq_model) {
            float wn = hqd_near_w(s_l3.hq.proj);
            if (wn > 0.0f && wn < wmin) wmin = wn;
        }
    }
    s_l3.hq_wmin = wbuf ? wmin : 0.0f;
    /* Fog (sasr/fog.h): latched with the list. Table position per unit of clip w (W-buffered: depth
     * = w in 20.12) or of NDC z (Z-buffered: depth ~ (ndc + 1) * 0x800000). */
    u32 fog_on = (disp3d & 0x80u) != 0;
    s_fog.on = (int)fog_on;
    if (fog_on) {
        u32 shift = (disp3d >> 8) & 15u, off = IO16(0x35C) & 0x7FFFu, fc = IO32(0x358);
        float k = (float)(1u << shift) / 524288.0f;
        s_fog.kw = wbuf ? 4096.0f * k : 0.0f;
        s_fog.kz = wbuf ? 0.0f : 8388608.0f * k;
        s_fog.k0 = ((wbuf ? 0.0f : 8388096.0f) - (float)off * 512.0f) * k;
        s_fog.col[0] = (float)(fc & 31u) / 31.0f; s_fog.col[1] = (float)((fc >> 5) & 31u) / 31.0f;
        s_fog.col[2] = (float)((fc >> 10) & 31u) / 31.0f; s_fog.col[3] = (float)((fc >> 16) & 31u) / 31.0f;
        s_fog.alpha_only = (disp3d >> 6) & 1u;
        sasr_fog_lut(&g_io[0x360], s_fog.lut);
        /* The rear plane, fogged at the clear depth when CLEAR_COLOR bit 15 is set. */
        u32 cc = IO32(0x350);
        if (cc & 0x8000u) {
            u32 cd = IO16(0x354) & 0x7FFFu;
            u32 dn = sasr_fog_density(s_fog.lut, sasr_fog_pos((float)(cd * 0x200u + (!wbuf && cd == 0x7FFFu ? 0x1FFu : 0u)), off, shift));
            u32 o = cc & 0xFFFF8000u;
            for (int sh = 0; sh < 15; sh += 5) {
                u32 a = (cc >> sh) & 31u, f = (fc >> sh) & 31u;
                o |= (s_fog.alpha_only ? a : (f * dn + a * (128u - dn)) >> 7) << sh;
            }
            u32 ca = (cc >> 16) & 31u, fa = (fc >> 16) & 31u;
            s_l3.fog_clear = (o & ~(31u << 16)) | (((fa * dn + ca * (128u - dn)) >> 7) << 16);
        } else s_l3.fog_clear = cc;
    }
    /* Vertices and batches (plus one record per drawn polygon, for UI snapshots). */
    u32 nv = 0;
    int nb = 0, npr = 0;
    for (int k = 0; k < nord; k++) {
        const SasrGxPoly *P = &F->poly[s_order[k]];
        u32 attr = P->attr, mode = (attr >> 4) & 3u, alpha = (attr >> 16) & 31u;
        if (mode == 3 || alpha == 0) continue;            /* shadow volumes, wireframe: not yet */
        if (P->flags & skip_flags) continue;
        u32 fmt = (P->tex >> 26) & 7u;
        TexEnt *te = (textures_on && fmt) ? tc_get(P->tex, P->pltt) : NULL;
        u32 trans = (P->flags & GXP_TRANSLUCENT) ? 1u : 0u;
        u32 zw = !trans || ((attr >> 11) & 1u) ? 1u : (alpha == 31 && (fmt == 1 || fmt == 6)) ? (u32)ZW_OPAQUE_PIXELS : 0u;
        Batch cur = { nv, 0, te, (P->tex >> 16) & 15u, mode, trans, zw, (attr >> 14) & 1u, trans ? (attr >> 24) & 63u : 0u,
                      fog_on ? (attr >> 15) & 1u : 0u };
        float vw = (float)(P->vp[2] - P->vp[0] + 1), vh = (float)(P->vp[3] - P->vp[1] + 1);
        float sx = vw / 256.0f, ox = (2.0f * P->vp[0] + vw) / 256.0f - 1.0f;
        float sy = vh / 192.0f, oy = (2.0f * P->vp[1] + vh) / 192.0f - 1.0f;
        float su = te ? 1.0f / (16.0f * te->w) : 0.0f, tv = te ? 1.0f / (16.0f * te->h) : 0.0f;
        GlVtx pv[SASR_GX_MAX_CLIPPED_VERTS];
        for (int i = 0; i < P->count; i++) {
            const SasrGxVertex *g = &F->vtx[P->first + (u32)i];
            float x = (float)g->x / 4096.0f, y = (float)g->y / 4096.0f, z = (float)g->z / 4096.0f, w = (float)g->w / 4096.0f;
            GlVtx *o = &pv[i];
            o->x = x * sx + w * ox; o->y = y * sy + w * oy; o->z = wbuf ? fmaxf(w - 2.0f * wmin, w * (-1.0f + 1.0f / 1024.0f)) : z; o->w = w;
            if ((P->flags & GXP_SCREEN) && w > 0.0f) {
                /* Screen-space 2D: snap to the DS pixel grid like the hardware (integer screen
                 * coordinates, truncated). The race results' letterbox bars sit at x/y 0.5 and
                 * otherwise leave a sub-DS-pixel gap at the screen edges. Perspective geometry
                 * keeps its sub-pixel precision. */
                float px = floorf((o->x / w + 1.0f) * 128.0f + 0.015625f), py = floorf((1.0f - o->y / w) * 96.0f + 0.015625f);
                o->x = (px / 128.0f - 1.0f) * w; o->y = (1.0f - py / 96.0f) * w;
            }
            o->r = (u8)(g->r * 255u / 31u); o->g = (u8)(g->g * 255u / 31u); o->b = (u8)(g->b * 255u / 31u);
            o->a = (u8)(alpha * 255u / 31u);
            o->s = (float)g->s * su; o->t = (float)g->t * tv;
        }
        if ((P->flags & GXP_DROP_SHADOW) && trans && te && !(g_sasr_glr_exp & 8192) && s_ndecal < MAX_DECALS) {
            /* Drop shadow: drawn as a projected decal onto the polygons under it. */
            Decal *D = &s_decal[s_ndecal];
            float bx[4] = { 1e9f, 1e9f, -1e9f, -1e9f };
            for (int i = 0; i < P->count; i++) {
                float px = (pv[i].x / pv[i].w + 1.0f) * 128.0f, py = (1.0f - pv[i].y / pv[i].w) * 96.0f;
                bx[0] = fminf(bx[0], px); bx[1] = fminf(bx[1], py); bx[2] = fmaxf(bx[2], px); bx[3] = fmaxf(bx[3], py);
            }
            int r0 = s_ndrange;
            if (decal_setup(D, F, P, pv, sx, ox, sy, oy) && decal_receivers(D, npr, bx)) {
                D->tex = te;
                Batch dec = { (u32)s_ndecal++, 0, te, cur.wrap, BATCH_DECAL, 1u, 0u, 0u, 0u, 0u };
                s_batch[nb++] = dec;
                continue;
            }
            s_ndrange = r0;
        }
        if (nv + (u32)(P->count - 2) * 3u > MAX_GL_VTX) break;
        if (P->quad && wbuf && !(g_sasr_glr_exp & 0x4000000)) {
            /* Unevenly shaded quad: a fixed split of the whole quad, clipped by the GPU, so its
             * colours and texture stay put when it crosses a screen edge (exp 0x4000000 = off). */
            GlVtx q[4];
            for (int i = 0; i < 4; i++) {
                const SasrGxVertex *g = &F->quad[P->quad - 1][i];
                float x = (float)g->x / 4096.0f, y = (float)g->y / 4096.0f, w = (float)g->w / 4096.0f;
                GlVtx *o = &q[i];
                o->x = x * sx + w * ox; o->y = y * sy + w * oy; o->z = w - 2.0f * wmin; o->w = w;
                o->r = (u8)(g->r * 255u / 31u); o->g = (u8)(g->g * 255u / 31u); o->b = (u8)(g->b * 255u / 31u);
                o->a = (u8)(alpha * 255u / 31u);
                o->s = (float)g->s * su; o->t = (float)g->t * tv;
            }
            nv = quad_split(q, nv);
        } else
        for (int i = 1; i + 1 < P->count; i++) { s_vtx[nv++] = pv[0]; s_vtx[nv++] = pv[i]; s_vtx[nv++] = pv[i + 1]; }
        cur.count = nv - cur.first;
        {
            /* DS screen-pixel bounding box (y down) and w, for the UI layout rules. */
            PolyRec *R = &s_rec[npr];
            UiPoly *U = &s_uipoly[npr];
            npr++;
            R->first = cur.first; R->count = cur.count; R->tex = te; R->wrap = cur.wrap; R->mode = cur.mode;
            R->trans = cur.trans; R->zwrite = cur.zwrite; R->zequal = cur.zequal;
            s_rec_recv[npr - 1] = (u8)(!cur.trans && !(P->flags & GXP_SCREEN));
            U->x0 = U->y0 = 1e9f; U->x1 = U->y1 = -1e9f;
            U->w = F->vtx[P->first].w;
            U->tex = te != NULL;
            for (int i = 0; i < P->count; i++) {
                float px = (pv[i].x / pv[i].w + 1.0f) * 128.0f, py = (1.0f - pv[i].y / pv[i].w) * 96.0f;
                if (px < U->x0) U->x0 = px;
                if (px > U->x1) U->x1 = px;
                if (py < U->y0) U->y0 = py;
                if (py > U->y1) U->y1 = py;
            }
        }
        Batch *last = nb ? &s_batch[nb - 1] : NULL;
        if (last && last->tex == cur.tex && last->wrap == cur.wrap && last->mode == cur.mode && last->trans == cur.trans &&
            last->zwrite == cur.zwrite && last->zequal == cur.zequal && last->pid == cur.pid && last->fog == cur.fog &&
            last->first + last->count == cur.first)
            last->count += cur.count;
        else
            s_batch[nb++] = cur;
    }

    s_l3.pending = 1;
    s_l3.nv = nv; s_l3.npoly = F->npoly; s_l3.nb = nb; s_l3.npr = npr; s_l3.disp3d = disp3d;
    s_l3.want_w = width_3d(F->xscale);
    s_l3.aref = (disp3d & 4u) ? ((float)(IO16(0x340) & 31u) + 0.5f) / 31.0f : 0.5f / 31.0f;
    s_l3.clear = fog_on ? s_l3.fog_clear : IO32(0x350);
    s_st.ms[T_BUILD3D] += now_ms() - t_start;
}

static GLuint s_progdecal;
static GLint ud_fs, ud_ft, ud_fh, ud_col, ud_band;
static void draw_decal(const Decal *D, int blending)
{
    if (!s_progdecal) return;
    p_glUseProgram(s_progdecal);
    s_p3_cur = -1;                                  /* the next 3D batch selects its program again */
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, D->tex->id);
    p_glUniform4f(ud_fs, D->fs[0], D->fs[1], D->fs[2], D->fs[3]);
    p_glUniform4f(ud_ft, D->ft[0], D->ft[1], D->ft[2], D->ft[3]);
    p_glUniform4f(ud_fh, D->fh[0], D->fh[1], D->fh[2], D->fh[3]);
    if (g_sasr_glr_exp & 16384) p_glUniform4f(ud_col, 1.0f, 0.0f, 1.0f, 1.0f);    /* debug: decal footprint */
    else p_glUniform4f(ud_col, D->col[0], D->col[1], D->col[2], D->col[3]);
    if (blending) p_glEnable(GL_BLEND); else p_glDisable(GL_BLEND);
    p_glDepthFunc(GL_LEQUAL);
    p_glDepthMask(GL_FALSE);
    for (int i = 0; i < D->nr; i++) p_glDrawArrays(GL_TRIANGLES, (GLint)s_drange[D->r0 + i][0], (GLsizei)s_drange[D->r0 + i][1]);
}

/* Blending into a 3D target: colour as usual, alpha as on the DS, where a translucent pixel over an
 * opaque one stays opaque (max(source, destination); a + d(1 - a) is the same for d = 1 and d = 0).
 * With SRC_ALPHA for alpha too the target got see-through there (a*a + 1 - a) and the composite
 * mixed the black backdrop in: dark rings around snowflakes, smoke, glows (user report 2026-12-22). */
static void blend_3d(void) { p_glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA); }

static void draw_3d(void)
{
    if (!s_l3.pending) return;
    s_l3.pending = 0;
    double t_built = now_ms();
    /* The uploaded HQ track stays for the next race on it; 10 s of lists without one frees its
     * GL memory. */
    static int s_hq_idle;
    if (s_l3.hq_model) s_hq_idle = 0;
    else if (++s_hq_idle == 600) hqd_reset();
    u32 nv = s_l3.nv, disp3d = s_l3.disp3d;
    int nb = s_l3.nb, want_w = s_l3.want_w;
    if (want_w > s_w3d) alloc_3d_targets(want_w);
    s_cur3d = free_target();
    Target3D *T = &s_t3d[s_cur3d];
    T->used_w = want_w;
    float aref = s_l3.aref;
    snapshot(&T->snap, nv, s_l3.npr, disp3d, aref);
    /* The UI layout draws kept lists straight into the output: the target image is not shown, so
     * it is neither cleared nor drawn. (A frame that falls back to another layout shows the next
     * list drawn normally.) */
    if (s_layout == SASR_LAYOUT_UI && T->snap.valid) { s_st.ms[T_DRAW3D] += now_ms() - t_built; return; }
    p_glBindFramebuffer(GL_FRAMEBUFFER, T->fbo);
    p_glViewport(0, 0, T->used_w, s_h3d);
    u32 cc = s_l3.clear;
    p_glClearColor((float)(cc & 31u) / 31.0f, (float)((cc >> 5) & 31u) / 31.0f, (float)((cc >> 10) & 31u) / 31.0f,
                   (float)((cc >> 16) & 31u) / 31.0f);
    p_glDepthMask(GL_TRUE);
    if (s_stencil) { p_glStencilMask(0xFFu); p_glClearStencil(0); }
    p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | (s_stencil ? GL_STENCIL_BUFFER_BIT : 0u));
    SasrForestModel *hq = s_l3.hq_model;
    s_l3.hq_model = NULL;
    if (!nb && !hq) { s_st.ms[T_DRAW3D] += now_ms() - t_built; return; }
    int hq_trans_done = !hq;
    if (hq) {
        /* HQ track: its opaque parts first, its blended parts before the list's translucent ones. */
        hqd_use(hq);
        p_glEnable(GL_DEPTH_TEST);
        hqd_draw(&s_l3.hq, 0, s_l3.hq_wmin);
        p_glDisable(GL_DEPTH_TEST);
        p_glDepthMask(GL_TRUE);
        s_p3_cur = -1;
    }

    s_st.frames3d++; s_st.polys += s_l3.npoly; s_st.batches += (u32)nb;
    upload_toon();
    p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo[s_vbo_next]);
    s_vbo_next = (s_vbo_next + 1) % N_VBO;
    p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nv * sizeof(GlVtx)), s_vtx, GL_STREAM_DRAW);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1); p_glEnableVertexAttribArray(2);
    p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GlVtx), (const void *)offsetof(GlVtx, x));
    p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GlVtx), (const void *)offsetof(GlVtx, r));
    p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(GlVtx), (const void *)offsetof(GlVtx, s));
    p3_begin(0.0f, 0.0f);
    fog_begin();
    p_glEnable(GL_DEPTH_TEST);
    blend_3d();
    int blending = (disp3d & 8u) != 0;
    int idrule = s_stencil && !(g_sasr_glr_exp & 65536);
    for (int b = 0; b <= nb; b++) {
        if (!hq_trans_done && (b == nb || s_batch[b].trans)) {
            hq_trans_done = 1;
            if (s_stencil_live) { p_glDisable(GL_STENCIL_TEST); s_stencil_live = 0; }
            int hq_drew = hqd_draw(&s_l3.hq, 1, s_l3.hq_wmin);
            blend_3d();                 /* hqd_draw leaves the default blend function */
            if (hq_drew) {
                s_p3_cur = -1;
                p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo[(s_vbo_next + N_VBO - 1) % N_VBO]);
                p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GlVtx), (const void *)offsetof(GlVtx, x));
                p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GlVtx), (const void *)offsetof(GlVtx, r));
                p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(GlVtx), (const void *)offsetof(GlVtx, s));
            }
        }
        if (b == nb) break;
        const Batch *B = &s_batch[b];
        int st = idrule && B->trans && B->mode != BATCH_DECAL;
        if (st != s_stencil_live) {
            s_stencil_live = st;
            if (st) { p_glEnable(GL_STENCIL_TEST); p_glStencilMask(0x7Fu); p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE); }
            else p_glDisable(GL_STENCIL_TEST);
        }
        if (st) p_glStencilFunc(GL_NOTEQUAL, (GLint)(0x40u | B->pid), 0x7Fu);
        if (B->mode == BATCH_DECAL) { draw_decal(&s_decal[B->first], blending); continue; }
        u32 mode = B->mode == 2 ? ((disp3d & 2u) ? 3u : 2u) : B->mode;
        if (B->trans && blending) p_glEnable(GL_BLEND); else p_glDisable(GL_BLEND);
        if (!(g_sasr_glr_exp & 2)) p3_batch(B, mode, aref);
    }
    if (s_stencil_live) { p_glDisable(GL_STENCIL_TEST); s_stencil_live = 0; }
    sasr_forest_release(hq);
    p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    p_glDisable(GL_BLEND);
    p_glDisable(GL_DEPTH_TEST);
    p_glDepthMask(GL_TRUE);
    p_glDisableVertexAttribArray(0); p_glDisableVertexAttribArray(1); p_glDisableVertexAttribArray(2);
    if (g_sasr_glr_exp & 1024) log_batch_area(nb, (float)T->used_w, (float)s_h3d);
    if (g_sasr_glr_exp & 1) p_glFinish();
    s_st.ms[T_DRAW3D] += now_ms() - t_built;
}

/* ------------------------------------------------------------------ 2D + present */
static void draw_quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1)
{
    /* NDC rectangle with texture coordinates; triangle strip order TL, BL, TR, BR. */
    float q[16] = { x0, y1, u0, v0, x0, y0, u0, v1, x1, y1, u1, v0, x1, y0, u1, v1 };
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1);
    p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, q);
    p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, q + 2);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    p_glDisableVertexAttribArray(0); p_glDisableVertexAttribArray(1);
}

static void upload_2d(GLuint tex, const u32 *px)
{
    double t0 = now_ms();
    s_st.up2d++;
    p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, SASR_SCREEN_W, SASR_SCREEN_H, GL_RGBA, GL_UNSIGNED_BYTE, px);
    if (g_sasr_glr_exp & 1) p_glFinish();
    s_st.ms[T_UP2D] += now_ms() - t0;
}

static GLuint ring_upload(Ring *r, const u32 *px)
{
    if (r->stamp == s_issue_stamp && r->src == px) return r->t[r->cur];    /* drawn twice this frame */
    r->stamp = s_issue_stamp; r->src = px;
    r->cur = (r->cur + 1) % N_RING;
    upload_2d(r->t[r->cur], px);
    return r->t[r->cur];
}

static void ring_init(Ring *r)
{
    for (int i = 0; i < N_RING; i++) r->t[i] = new_texture(SASR_SCREEN_W, SASR_SCREEN_H, GL_NEAREST, NULL);
    r->cur = 0;
}

/* Window-pixel rectangle (top-left origin) -> NDC of the w x h target. */
static void rect_ndc(const int r[4], int w, int h, float *x0, float *y0, float *x1, float *y1)
{
    *x0 = (float)r[0] / (float)w * 2.0f - 1.0f;
    *x1 = (float)(r[0] + r[2]) / (float)w * 2.0f - 1.0f;
    *y1 = 1.0f - (float)r[1] / (float)h * 2.0f;
    *y0 = 1.0f - (float)(r[1] + r[3]) / (float)h * 2.0f;
}

static int cutout_inset(int side, int y0, int y1, int W, int H);   /* display cutouts, below */
static void cutout_shift(const SasrSplitFrame *sp, const int r[4], int W, int H, float *il, float *ir);

static void set_rect(int which, int x, int y, int w, int h)
{
    s_rect[which][0] = x; s_rect[which][1] = y; s_rect[which][2] = w; s_rect[which][3] = h;
}

/* Choose the layout for this frame and set the runtime controls for the next one (2D layer
 * selection and 3D widening take effect from the next scanline / projection load). */
static u32 s_blank_rgb;            /* BLANK layout colour */
static int s_blank_hold;           /* frames BLANK still stands in for DUAL after the fade */
static void choose_layout(int race_frame, int ui_ok, u32 top_blank, int W, int H)
{
    const SasrLayoutParams *L = &g_sasr_layout;
    u32 mc = g_sasr_movie_calls;
    if (mc != s_movie_seen) { s_movie_seen = mc; s_movie_hold = 8; }
    else if (s_movie_hold > 0) s_movie_hold--;
    s_layout = race_frame ? SASR_LAYOUT_RACE : (s_movie_hold > 0 && L->movie_single) ? SASR_LAYOUT_MOVIE
             : ui_ok ? SASR_LAYOUT_UI : SASR_LAYOUT_DUAL;
    /* Scene transitions fade through white or black; while both screens are one colour, the top
     * screen's colour is the frame (instead of the two screens side by side). The
     * colour also holds a few frames into DUAL: when dual-screen 3D starts, the engines swap
     * screens a frame before the new scene's first capture is shown. */
    if (s_layout == SASR_LAYOUT_DUAL && top_blank) {
        s_layout = SASR_LAYOUT_BLANK;
        s_blank_rgb = top_blank & 0xFFFFFFu;
        s_blank_hold = 3;
    } else if (s_layout == SASR_LAYOUT_DUAL && s_blank_hold > 0) {
        s_layout = SASR_LAYOUT_BLANK;
        s_blank_hold--;
    } else if (s_layout != SASR_LAYOUT_BLANK) s_blank_hold = 0;
    int race = s_layout == SASR_LAYOUT_RACE;
    g_sasr_video_layout[0].anchor_objs = race && L->anchor_hud;
    g_sasr_video_layout[1].hide = race ? L->map_hide : 0u;
    g_sasr_video_layout[1].cut = race ? L->map_cut : 0u;
    g_sasr_video_layout[1].clear_backdrop = race;
    /* Split engines are drawn from their split layers (draw_split / the UI lists), except the race
     * overlay (the bottom screen, drawn from sasr_video_frame). */
    int bottom = !sasr_video_top_engine();
    for (int e = 0; e < 2; e++) g_sasr_video_layout[e].no_split_composite = !(race && e == bottom);
    s32 wide = wide_factor(W, H);
    g_sasr_gx_wide = (race && L->wide3d && wide > 4096) ? wide : 4096;
    s_crop_v0 = 0.0f; s_crop_v1 = 1.0f;
    if (s_layout == SASR_LAYOUT_UI) {
        ui_layout_begin(W, H);
        for (int i = 0; i < 2; i++) ui_layout_screen_rect(i, s_rect[i]);
        return;
    }
    if (s_layout == SASR_LAYOUT_MOVIE) {
        /* Fill the output with the middle band of the 4:3 top screen that matches its aspect. */
        float vis = (4.0f / 3.0f) / ((float)W / (float)H);
        if (vis < 1.0f) { s_crop_v0 = (1.0f - vis) * 0.5f; s_crop_v1 = 1.0f - s_crop_v0; set_rect(0, 0, 0, W, H); }
        else { int w = H * 4 / 3; set_rect(0, (W - w) / 2, 0, w, H); }
        set_rect(1, 0, 0, W, H);
        return;
    }
    if (race) {
        int mh = (int)(L->map_h * (float)H), mw = mh * 4 / 3, m = (int)(L->map_margin * (float)H);
        set_rect(0, 0, 0, W, H);
        int my0 = H - mh - m + mh * L->timer_rows / SASR_SCREEN_H;   /* the map part (TIME/BEST go to the top) */
        int ml = cutout_inset(0, my0, H - m, W, H);
        set_rect(1, m > ml ? m : ml, H - mh - m, mw, mh);
    } else {
        int w = W / 2, h;
        if (w * 3 > H * 4) w = H * 4 / 3;
        h = w * 3 / 4;
        int x0 = (W - 2 * w) / 2, y0 = (H - h) / 2;
        set_rect(1, x0, y0, w, h);
        set_rect(0, x0 + w, y0, w, h);
    }
}

/* ------------------------------------------------------------------ display cutouts */
/* Camera holes / notches the platform reports (sasr_glr_set_cutouts), as window fractions. Only the
 * HUD parts pinned to the left / right edges move: the 3D and backgrounds still fill the screen. */
#define MAX_CUTOUTS 4
static float s_cut[MAX_CUTOUTS][4];
static int s_ncut;

void sasr_glr_set_cutouts(const float *rects, int n)
{
    if (n > MAX_CUTOUTS) n = MAX_CUTOUTS;
    if (n < 0) n = 0;
    int changed = n != s_ncut || (n && memcmp(s_cut, rects, sizeof(float) * 4u * (size_t)n));
    if (n) memcpy(s_cut, rects, sizeof(float) * 4u * (size_t)n);
    s_ncut = n;
    if (changed) {
        SLOG_I("display cutouts: %d", n);
        for (int i = 0; i < n; i++) SLOG_I("  cutout %.3f,%.3f - %.3f,%.3f", s_cut[i][0], s_cut[i][1], s_cut[i][2], s_cut[i][3]);
    }
}

/* Pixels a left (side 0) / right (side 1) edge element spanning window rows y0..y1 must move inward
 * to clear every cutout on that side of the window, plus a small gap. */
static int cutout_inset(int side, int y0, int y1, int W, int H)
{
    int need = 0;
    for (int i = 0; i < s_ncut; i++) {
        const float *c = s_cut[i];
        int cy0 = (int)(c[1] * (float)H), cy1 = (int)(c[3] * (float)H) + 1;
        if (cy1 <= y0 || cy0 >= y1) continue;
        int n = side == 0 ? (c[0] < 0.5f ? (int)(c[2] * (float)W) + 1 : 0)
                          : (c[2] > 0.5f ? W - (int)(c[0] * (float)W) : 0);
        if (n > 0 && n < W / 3) { n += H / 96; if (n > need) need = n; }
    }
    return need;
}

/* Shift of the left / right anchored front layers of a split frame drawn in r, as a fraction of
 * r's width: only when the rows they use meet a cutout on that side. */
static void cutout_shift(const SasrSplitFrame *sp, const int r[4], int W, int H, float *il, float *ir)
{
    *il = *ir = 0.0f;
    if (!s_ncut || r[2] <= 0) return;
    for (int side = 0; side < 2; side++) {
        int a = side == 0 ? SASR_ANCHOR_LEFT : SASR_ANCHOR_RIGHT;
        if (!(sp->used & (1u << a)) || sp->anc_y0[a] >= sp->anc_y1[a]) continue;
        int y0 = r[1] + sp->anc_y0[a] * r[3] / SASR_SCREEN_H, y1 = r[1] + sp->anc_y1[a] * r[3] / SASR_SCREEN_H;
        int px = cutout_inset(side, y0, y1, W, H) - (side == 0 ? r[0] : W - r[0] - r[2]);
        if (px > 0) *(side == 0 ? il : ir) = (float)px / (float)r[2];
    }
}

/* Binds the split composite of engine e (program, layers, uniforms) for a w x h rectangle; returns
 * the GPU layer's target (NULL: none). */
static const Target3D *bind_split(int e, const SasrSplitFrame *sp, int w, int h, float il, float ir);
static void draw_split(int e, const SasrSplitFrame *sp, const int r[4], int W, int H)
{
    float x0, y0, x1, y1;
    rect_ndc(r, W, H, &x0, &y0, &x1, &y1);
    float il, ir;
    cutout_shift(sp, r, W, H, &il, &ir);
    const Target3D *T = bind_split(e, sp, r[2], r[3], il, ir);
    if (!(g_sasr_glr_exp & 4)) draw_quad(x0, y0, x1, y1, 0.0f, 0.0f, 1.0f, 1.0f);
    if (g_sasr_glr_probe && s_frame_counter % 600 == 0 && T) {
        /* Diagnostics: composite centre, GPU layer centre, uniforms, GL error. */
        u8 px[4] = { 0 }, p3[4] = { 0 };
        p_glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        p_glBindFramebuffer(GL_FRAMEBUFFER, T->fbo);
        p_glReadPixels(T->used_w / 2, s_h3d / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, s_fbo_present);
        SLOG_I("probe: engine %d vsrc %d out %02X%02X%02X%02X 3d %02X%02X%02X%02X bright %04X used %X back[c] %08X err %04X",
               e, sp->vsrc, px[0], px[1], px[2], px[3], p3[0], p3[1], p3[2], p3[3],
               sp->bright, sp->used, sp->back[96 * 256 + 128], p_glGetError());
    }
}

static const Target3D *bind_split(int e, const SasrSplitFrame *sp, int w, int h, float il, float ir)
{
    GLuint tback = (sp->used & 16u) ? ring_upload(&s_ring_back[e], sp->back) : s_tex_black;
    GLuint tfx = (sp->used & 8u) ? ring_upload(&s_ring_fx[e], sp->fx) : s_tex_clear;
    GLuint tscr = (sp->used & 32u) ? ring_upload(&s_ring_scr[e], sp->scr) : s_tex_clear;
    GLuint tfront[SASR_ANCHORS];
    for (int a = 0; a < SASR_ANCHORS; a++) tfront[a] = (sp->used & (1u << a)) ? ring_upload(&s_ring_front[e][a], sp->front[a]) : s_tex_clear;
    /* The GPU layer: live 3D, or the capture a GPU-owned bank refers to. */
    const Target3D *T = sp->vsrc == SASR_VSRC_3D ? &s_t3d[s_cur3d]
                      : (sp->vsrc >= 0 && sp->vsrc < 4 && s_bank_t3d[sp->vsrc] >= 0) ? &s_t3d[s_bank_t3d[sp->vsrc]] : NULL;
    static const int unit_of[SASR_ANCHORS] = { 4, 3, 5 };    /* centre, left, right */
    p_glUseProgram(s_progsplit);
    for (int a = 0; a < SASR_ANCHORS; a++) {
        p_glActiveTexture(GL_TEXTURE0 + (GLenum)unit_of[a]);
        p_glBindTexture(GL_TEXTURE_2D, tfront[a]);
    }
    p_glActiveTexture(GL_TEXTURE0 + 6); p_glBindTexture(GL_TEXTURE_2D, tscr);
    p_glActiveTexture(GL_TEXTURE2); p_glBindTexture(GL_TEXTURE_2D, tfx);
    p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, T ? T->tex : s_tex_clear);
    p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tback);
    u32 bm = sp->bright >> 14, f = sp->bright & 31u;
    float k43 = (float)h * 4.0f / 3.0f / (float)w;
    p_glUniform4f(us_geo, k43 > 1.0f ? 1.0f : k43, T ? (float)T->used_w / (float)s_w3d : 1.0f, il, ir);
    p_glUniform4f(us_k, 0.0f, 0.0f, (float)(bm == 1 || bm == 2 ? bm : 0), (float)(f > 16 ? 16 : f) / 16.0f);
    p_glUniform4f(us_m, (float)sp->valpha, 0.0f, 0.0f, 0.0f);
    return T;
}

static void draw_tex_br(GLuint tex, const int r[4], int W, int H, int overlay, float v0, float v1, float up, float down)
{
    float x0, y0, x1, y1;
    rect_ndc(r, W, H, &x0, &y0, &x1, &y1);
    p_glUseProgram(s_prog2d);
    p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glUniform4f(u2_cfg, up, down, 0.0f, overlay ? 1.0f : 0.0f);
    if (overlay) p_glEnable(GL_BLEND);
    draw_quad(x0, y0, x1, y1, 0.0f, v0, 1.0f, v1);
    if (overlay) p_glDisable(GL_BLEND);
}

static void draw_tex(GLuint tex, const int r[4], int W, int H, int overlay, float v0, float v1)
{
    draw_tex_br(tex, r, W, H, overlay, v0, v1, 0.0f, 0.0f);
}

/* 2D state as latched with the game stopped (compose_latch): the split frames, with the layers this
 * frame draws copied out of ds2d (which renders the next frame into its own buffers meanwhile). */
static struct {
    SasrSplitFrame sp[2];
    int split[2], top;
    u32 dispcnt[2];
    const u32 *frame[2];
} s_lc;
static u32 s_stage[2][SASR_ANCHORS + 4][SASR_SCREEN_W * SASR_SCREEN_H];   /* front[a], fx, back, frame, scr */
static const u32 *stage(int e, int slot, const u32 *src)
{
    memcpy(s_stage[e][slot], src, sizeof s_stage[e][slot]);
    return s_stage[e][slot];
}

static void draw_frame(int e, const int r[4], int W, int H, int overlay, float v0, float v1)
{
    draw_tex(ring_upload(&s_ring_frame[e], s_lc.frame[e]), r, W, H, overlay, v0, v1);
}

/* DUAL bars: the output around the two 4:3 screens takes the colour of the screen on its side when
 * that screen's border (top and bottom rows, left and right columns) is one colour (boot logos,
 * plain-background pictures), else the neutral bezel. All on the GPU, so it also covers screens
 * whose content only exists there (GPU-owned captures, live 3D): each screen's composite is drawn
 * once more for its four border lines into a 256 x 8 target (rows 4*scr + top, bottom, left,
 * right), then a 2 x 1 pass reduces each screen's lines to one colour, which the bars sample. */
#define EDGE_W 256
static GLuint s_edge_fbo, s_edge_tex, s_edgec_fbo, s_edgec_tex, s_progedge;
static GLint ue_bezel;
static const float k_bezel[3] = { 0.08f, 0.08f, 0.1f };
static const char *k_fs_edge =
    "varying HP vec2 v_uv;\n"
    "uniform sampler2D u_front; uniform vec4 u_bezel;\n"
    "void main() {\n"
    "  float s = floor(gl_FragCoord.x);\n"
    "  vec3 c0 = texture2D(u_front, vec2(0.5 / 256.0, (s * 4.0 + 0.5) / 8.0)).rgb;\n"
    "  vec3 lo = c0, hi = c0;\n"
    "  for (int i = 0; i < 4; i++) {\n"
    "    float v = (s * 4.0 + float(i) + 0.5) / 8.0;\n"
    "    for (int j = 0; j < 32; j++) {\n"
    "      vec3 c = texture2D(u_front, vec2((float(j) * 8.0 + 4.0) / 256.0, v)).rgb;\n"
    "      lo = min(lo, c); hi = max(hi, c);\n"
    "    }\n"
    "  }\n"
    "  vec3 d = hi - lo;\n"
    "  gl_FragColor = vec4(max(max(d.r, d.g), d.b) < 3.5 / 255.0 ? c0 : u_bezel.rgb, 1.0);\n"
    "}\n";

static int edges_init(void)
{
    static const char *const a2[] = { "a_pos", "a_uv" };
    s_progedge = link(k_vs_2d, k_fs_edge, a2, 2);
    if (!s_progedge) return 0;
    p_glUseProgram(s_progedge);
    p_glUniform1i(p_glGetUniformLocation(s_progedge, "u_front"), 0);
    ue_bezel = p_glGetUniformLocation(s_progedge, "u_bezel");
    p_glUniform4f(ue_bezel, k_bezel[0], k_bezel[1], k_bezel[2], 1.0f);
    s_edge_tex = new_texture(EDGE_W, 8, GL_NEAREST, NULL);
    s_edgec_tex = new_texture(2, 1, GL_NEAREST, NULL);
    GLuint fb[2];
    p_glGenFramebuffers(2, fb);
    s_edge_fbo = fb[0]; s_edgec_fbo = fb[1];
    for (int i = 0; i < 2; i++) {
        p_glBindFramebuffer(GL_FRAMEBUFFER, fb[i]);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, i ? s_edgec_tex : s_edge_tex, 0);
        if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { SLOG_E("GL: edge framebuffer incomplete"); return 0; }
    }
    return 1;
}

/* Quad with a texture coordinate per corner (TL, BL, TR, BR). */
static void draw_quad_uv(float x0, float y0, float x1, float y1, const float uv[8])
{
    float q[16] = { x0, y1, uv[0], uv[1], x0, y0, uv[2], uv[3], x1, y1, uv[4], uv[5], x1, y0, uv[6], uv[7] };
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1);
    p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, q);
    p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, q + 2);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    p_glDisableVertexAttribArray(0); p_glDisableVertexAttribArray(1);
}

static int s_edges_ok;
static void dual_edges(const SasrSplitFrame *sp, const int *split, int top, int W, int H)
{
    if (!s_edge_fbo) return;
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_edge_fbo);
    p_glViewport(0, 0, EDGE_W, 8);
    /* Sample centres of the screen's outer texels: u across 256, v across 192. */
    const float a = 0.5f / 256.0f, b = 0.5f / 192.0f;
    const float lines[4][8] = {
        { 0, b, 0, b, 1, b, 1, b },                     /* top row */
        { 0, 1 - b, 0, 1 - b, 1, 1 - b, 1, 1 - b },     /* bottom row */
        { a, 0, a, 0, a, 1, a, 1 },                     /* left column (top..bottom along x) */
        { 1 - a, 0, 1 - a, 0, 1 - a, 1, 1 - a, 1 },     /* right column */
    };
    for (int scr = 0; scr < 2; scr++) {
        int e = scr == 0 ? top : !top;
        if (split[e]) bind_split(e, &sp[e], s_rect[scr][2], s_rect[scr][3], 0.0f, 0.0f);
        else {
            p_glUseProgram(s_prog2d);
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, ring_upload(&s_ring_frame[e], s_lc.frame[e]));
            p_glUniform4f(u2_cfg, 0.0f, 0.0f, 0.0f, 0.0f);
        }
        for (int l = 0; l < 4; l++) {
            float y0 = (float)(scr * 4 + l) / 4.0f - 1.0f;
            draw_quad_uv(-1.0f, y0, 1.0f, y0 + 0.25f, lines[l]);
        }
    }
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_edgec_fbo);
    p_glViewport(0, 0, 2, 1);
    p_glUseProgram(s_progedge);
    p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, s_edge_tex);
    draw_quad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_fbo_present);
    p_glViewport(0, 0, W, H);
    s_edges_ok = 1;
}

/* The bars: each output half minus its screen's rectangle, in the colour dual_edges found. */
static void dual_bars(int W, int H)
{
    if (!s_edges_ok) return;
    s_edges_ok = 0;
    p_glUseProgram(s_prog2d);
    p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, s_edgec_tex);
    p_glUniform4f(u2_cfg, 0.0f, 0.0f, 0.0f, 0.0f);
    for (int scr = 0; scr < 2; scr++) {
        const int *r = s_rect[scr];
        int hx0 = scr == 1 ? 0 : W / 2, hx1 = scr == 1 ? W / 2 : W;
        int bars[4][4] = {
            { hx0, 0, hx1 - hx0, r[1] },                                 /* above */
            { hx0, r[1] + r[3], hx1 - hx0, H - r[1] - r[3] },            /* below */
            { hx0, r[1], r[0] - hx0, r[3] },                             /* left of it */
            { r[0] + r[2], r[1], hx1 - r[0] - r[2], r[3] },              /* right of it */
        };
        float u = scr == 0 ? 0.25f : 0.75f;     /* result texel: x = 0 for screen 0, 1 for screen 1 */
        for (int i = 0; i < 4; i++) {
            if (bars[i][2] <= 0 || bars[i][3] <= 0) continue;
            float x0, y0, x1, y1;
            rect_ndc(bars[i], W, H, &x0, &y0, &x1, &y1);
            draw_quad(x0, y0, x1, y1, u, 0.5f, u, 0.5f);
        }
    }
}

/* Native race minimap (race_minimap.c): the game's minimap state, read with the game stopped. It
 * is drawn while the bottom screen shows the race HUD (the DS map, BG2, is on), and then ds2d
 * renders only the bottom screen's TIME / BEST rows (from the next frame: the latch sets it). */
static SasrMinimap s_mm;
static int s_mm_ok;
static float s_mm_up, s_mm_down;
static void mm_latch(int top)
{
    const SasrLayoutParams *L = &g_sasr_layout;
    int e = !top, rows = L->timer_rows;
    s_mm_ok = s_layout == SASR_LAYOUT_RACE && L->map_native && !(g_sasr_glr_exp & 2048) && rows > 0 && rows < SASR_SCREEN_H &&
              sasr_minimap_read(&s_mm);
    /* The overlay lies on the top screen in this layout, so it fades with both screens' master
     * brightness (scene transitions fade the top screen through white, and the game may show the
     * map again for a frame while the top screen is already white). */
    s_mm_up = s_mm_down = 0.0f;
    for (int i = 0; i < 2; i++) {
        u32 b = sasr_video_bright(i), bm = b >> 14, f = b & 31u;
        if (f > 16) f = 16;
        if (bm == 1) s_mm_up = fmaxf(s_mm_up, (float)f / 16.0f);
        if (bm == 2) s_mm_down = fmaxf(s_mm_down, (float)f / 16.0f);
    }
    for (int i = 0; i < 2; i++) {
        g_sasr_video_layout[i].rows = s_mm_ok && i == e ? rows : 0;
        g_sasr_video_layout[i].rows_when = 0x400u;      /* while BG2 (the DS map) is on */
    }
}

/* On-screen touch controls (sasr/touchpad.h): mode and layout with the game stopped. While they
 * are shown during the race HUD, the minimap moves up the left edge into the band between the
 * held-item icon and the steering bar (shrunk if it does not fit), so the thumbs do not cover it. */
static SasrTouchState s_tp;
static int s_tp_map[4], s_tp_map_ok;
static void touch_latch(int top, int W, int H)
{
    int race = s_layout == SASR_LAYOUT_RACE;
    int hud = race && (s_lc.dispcnt[!top] & 0x400u) != 0;
    const int *r = s_rect[1];
    int pause_x = race ? (W - r[2]) / 2 + r[2] + H / 48 : 0;     /* right of the TIME / BEST strip */
    sasr_touchpad_frame(race, hud, W, H, pause_x);
    sasr_touchpad_get(&s_tp);
    s_tp_map_ok = 0;
    int y0, y1, rows = g_sasr_layout.timer_rows;
    if (race && rows > 0 && rows < SASR_SCREEN_H && r[2] > 0 && sasr_touchpad_map_band(&y0, &y1)) {
        int cut = r[3] * rows / SASR_SCREEN_H, mw = r[2], mh = r[3] - cut, avail = y1 - y0;
        if (mh > avail) { mw = mw * avail / mh; mh = avail; }
        s_tp_map[0] = r[0]; s_tp_map[1] = y1 - mh; s_tp_map[2] = mw; s_tp_map[3] = mh;
        s_tp_map_ok = 1;
    }
}

/* Race: the bottom screen as a transparent overlay. r = where the whole screen would be (touch
 * maps through it); its TIME / BEST strip (the first timer_rows rows) goes to the top centre at
 * the same scale, and the rows below it (the minimap) are drawn inside r: natively when the game's
 * minimap state is known, else as the DS picture. */
static void draw_race_overlay(int e, const int r[4], int W, int H)
{
    GLuint tex = ring_upload(&s_ring_frame[e], s_lc.frame[e]);
    int rows = g_sasr_layout.timer_rows;
    /* Only while the bottom screen shows the race HUD (the minimap track, BG2, is on). The
     * results list after the finish turns BG2 off and keeps its rows together. */
    int hud = (s_lc.dispcnt[e] & 0x400u) != 0;
    if (!hud || rows <= 0 || rows >= SASR_SCREEN_H) { draw_tex_br(tex, r, W, H, 1, 0.0f, 1.0f, s_mm_up, s_mm_down); return; }
    int cut = r[3] * rows / SASR_SCREEN_H;
    int map[4] = { r[0], r[1] + cut, r[2], r[3] - cut };
    if (s_tp_map_ok) memcpy(map, s_tp_map, sizeof map);       /* moved for the touch controls */
    int strip[4] = { (W - r[2]) / 2, 0, r[2], cut };
    float v = (float)rows / (float)SASR_SCREEN_H;
    if (s_mm_ok) race_minimap_draw(&s_mm, map, W, H, g_sasr_layout.map_follow, rows, g_sasr_layout.map_icon, s_mm_up, s_mm_down);
    else draw_tex_br(tex, map, W, H, 1, v, 1.0f, s_mm_up, s_mm_down);
    draw_tex_br(tex, strip, W, H, 1, 0.0f, v, s_mm_up, s_mm_down);
}

/* ------------------------------------------------------------------ UI layout */
/* The snapshot of the list a screen's GPU layer shows, if it is usable. */
static const Snapshot *screen_snap(const SasrSplitFrame *sp)
{
    int t = sp->vsrc == SASR_VSRC_3D ? s_cur3d : (sp->vsrc >= 0 && sp->vsrc < 4) ? s_bank_t3d[sp->vsrc] : -1;
    if (t < 0) return NULL;
    const Snapshot *S = &s_t3d[t].snap;
    return S->valid && S->tex_epoch == s_tc_epoch ? S : NULL;
}

static void bright_of(const SasrSplitFrame *sp, float *up, float *down)
{
    u32 bm = sp->bright >> 14, f = sp->bright & 31u;
    if (f > 16) f = 16;
    *up = bm == 1 ? (float)f / 16.0f : 0.0f;
    *down = bm == 2 ? (float)f / 16.0f : 0.0f;
}

/* A screen's fx layer as one fade of its GPU layer. Screens fade either with master brightness or
 * with BLDY on the GPU layer (logos, title and menu transitions use both, one per engine, in step);
 * ds2d writes the latter as white (up) or black (down) with alpha BLDY/16 wherever the GPU layer is
 * on top and 0 elsewhere. s_fx_ok[e] = 0 if the layer holds anything else (which the UI layout
 * cannot place); s_fx_full[e] = 1 white / 2 black when it covers the whole screen at full strength. */
static float s_fx_up[2], s_fx_down[2];
static int s_fx_ok[2], s_fx_full[2];
static void fx_fade(int e, int split, const SasrSplitFrame *sp)
{
    s_fx_up[e] = s_fx_down[e] = 0.0f;
    s_fx_ok[e] = 1;
    s_fx_full[e] = 0;
    if (!split || !(sp->used & 8u)) return;
    u32 v = 0;
    int n = 0;
    for (int i = 0; i < SASR_SCREEN_W * SASR_SCREEN_H; i++) {
        u32 p = sp->fx[i];
        if (!p) continue;
        n++;
        if (p == v) continue;
        if (v) { s_fx_ok[e] = 0; return; }
        v = p;
    }
    float a = (float)(v >> 24) / 255.0f;
    if ((v & 0xFFFFFFu) == 0xFFFFFFu) s_fx_up[e] = a;
    else if ((v & 0xFFFFFFu) == 0) s_fx_down[e] = a;
    else { s_fx_ok[e] = 0; return; }
    if (n == SASR_SCREEN_W * SASR_SCREEN_H && (v >> 24) == 0xFFu) s_fx_full[e] = (v & 0xFFFFFFu) ? 1 : 2;
}

/* The one colour an engine's screen shows (0x01000000 | RGB), or 0: fully faded by master
 * brightness or an fx fade, or a finished 2D frame of a single colour (the race -> results
 * transition shows a captured white frame through bitmap OBJs). */
static u32 screen_blank(int e, int split)
{
    u32 b = sasr_video_bright(e), m = b >> 14;
    if ((b & 31u) >= 16u && (m == 1u || m == 2u)) return m == 1u ? 0x01FFFFFFu : 0x01000000u;
    if (s_fx_full[e]) return s_fx_full[e] == 1 ? 0x01FFFFFFu : 0x01000000u;
    if (split) return 0;
    const u32 *f = sasr_video_frame(e);
    u32 c = f[0] & 0xFFFFFFu;
    for (int i = 1; i < SASR_SCREEN_W * SASR_SCREEN_H; i++)
        if ((f[i] & 0xFFFFFFu) != c) return 0;
    return 0x01000000u | c;
}

/* Master brightness after the GPU layer's own fade (both brighten: 1 - (1 - a)(1 - b)). */
static void screen_fade(int e, const SasrSplitFrame *sp, float *up, float *down)
{
    bright_of(sp, up, down);
    *up = 1.0f - (1.0f - *up) * (1.0f - s_fx_up[e]);
    *down = 1.0f - (1.0f - *down) * (1.0f - s_fx_down[e]);
}

static void update_gradient(const float *pos, const u32 *rgb, int n)
{
    u32 key = 2166136261u;
    for (int i = 0; i < n; i++) {
        u32 p;
        memcpy(&p, &pos[i], 4);
        key = (key ^ p) * 16777619u;
        key = (key ^ rgb[i]) * 16777619u;
    }
    if (key == s_grad_key && s_tex_grad) return;
    s_grad_key = key;
    u32 px[256];
    for (int x = 0; x < 256; x++) {
        float u = (float)x / 255.0f;
        int k = 0;
        while (k + 1 < n && pos[k + 1] <= u) k++;
        u32 a = rgb[k], b = k + 1 < n ? rgb[k + 1] : rgb[k];
        float span = k + 1 < n ? pos[k + 1] - pos[k] : 1.0f, f = span > 0.0f ? (u - pos[k]) / span : 0.0f;
        if (u < pos[0]) f = 0.0f;
        if (f < 0.0f) f = 0.0f;
        if (f > 1.0f) f = 1.0f;
        u32 o = 0xFF000000u;
        for (int sh = 0; sh < 24; sh += 8) {
            float c = (float)((a >> (16 - sh)) & 255u) * (1.0f - f) + (float)((b >> (16 - sh)) & 255u) * f;
            o |= (u32)(c + 0.5f) << sh;         /* RRGGBB -> R in the low byte */
        }
        px[x] = o;
    }
    if (!s_tex_grad) s_tex_grad = new_texture(256, 1, GL_LINEAR, px);
    else { p_glBindTexture(GL_TEXTURE_2D, s_tex_grad); p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 1, GL_RGBA, GL_UNSIGNED_BYTE, px); }
}

static GlVtx s_uivtx[MAX_GL_VTX];
static Batch s_uibatch[2][SASR_GX_MAX_POLYS];
static UiXform s_uixf[SASR_GX_MAX_POLYS];
static u8 s_uivis[SASR_GX_MAX_POLYS];

/* Backdrop layers (one per screen): the polygons the rules send to the backdrop, drawn at the 3D
 * scale. Re-drawn only when what they would draw changes (s_bd_key: vertices, texture contents,
 * state), not at every new list: the menus re-submit the same background every other frame per
 * screen. A change renders into the next slot of a 3-deep ring, never into the texture the GPU may
 * still be sampling for the previous frame (Tegra 4 stalls the CPU until the GPU is done
 * otherwise: that was the menus' 5-7 ms "GL issue" on the Shield). s_bd_tex = the current slot. */
#define N_BD 3
static GLuint s_bd_fbo[2][N_BD], s_bd_ring[2][N_BD], s_bd_tex[2];
static int s_bd_slot_w[2][N_BD], s_bd_slot_h[2][N_BD], s_bd_cur[2];
static u32 s_bd_gen[2], s_bd_ok[2];
static u64 s_bd_key[2];
static u32 s_bd_redraws, s_bd_skips;      /* counters, logged with the UI times */

static u64 fnv64(u64 h, const void *p, size_t n)
{
    const u8 *b = (const u8 *)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}

static void bind_ui_vbo(void)
{
    p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo_ui[(s_vbo_ui_next + N_VBO - 1) % N_VBO]);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1); p_glEnableVertexAttribArray(2);
    p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GlVtx), (const void *)offsetof(GlVtx, x));
    p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GlVtx), (const void *)offsetof(GlVtx, r));
    p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(GlVtx), (const void *)offsetof(GlVtx, s));
}

static void unbind_ui_vbo(void)
{
    p_glDisableVertexAttribArray(0); p_glDisableVertexAttribArray(1); p_glDisableVertexAttribArray(2);
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
}

/* Draw one pass's batches (3D program, UI vertex buffer bound). */
static void draw_ui_batches(const Batch *bt, int n, const Snapshot *P, float up, float down)
{
    p3_begin(up, down);
    int blending = (P->disp3d & 8u) != 0;
    for (int b = 0; b < n; b++) {
        const Batch *B = &bt[b];
        u32 mode = B->mode == 2 ? ((P->disp3d & 2u) ? 3u : 2u) : B->mode;
        if (B->trans && blending) p_glEnable(GL_BLEND); else p_glDisable(GL_BLEND);
        int probe = (g_sasr_glr_exp & 64) && s_frame_counter % 600 == 300;
        double t0 = 0;
        if (probe) { p_glFinish(); t0 = now_ms(); }
        p3_batch(B, mode, P->aref);
        if (probe) {
            /* Debug: per-batch GPU time and output-pixel bounding box (one frame per 600). */
            p_glFinish();
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            for (u32 k = B->first; k < B->first + B->count; k++) {
                const GlVtx *v = &s_uivtx[k];
                float x = v->w != 0.0f ? v->x / v->w : 0.0f, y = v->w != 0.0f ? v->y / v->w : 0.0f;
                if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y;
            }
            SLOG_I("ui batch %2d: %3u vtx tex %dx%d mode %u trans %u zw %u blend %d  ndc %.2f,%.2f..%.2f,%.2f  %.3f ms", b, B->count,
                   B->tex ? B->tex->w : 0, B->tex ? B->tex->h : 0, mode, B->trans, B->zwrite, B->trans && blending, x0, y0, x1, y1,
                   now_ms() - t0);
        }
    }
    p_glDisable(GL_BLEND);
    p_glDepthMask(GL_TRUE);
}

/* Background quad with the backdrop shader: pixel rectangle (top-left origin) of the output. */
static void bg_quad(float x0, float y0, float x1, float y1, int W, int H)
{
    draw_quad(x0 / (float)W * 2.0f - 1.0f, 1.0f - y1 / (float)H * 2.0f, x1 / (float)W * 2.0f - 1.0f, 1.0f - y0 / (float)H * 2.0f,
              0.0f, 1.0f, 1.0f, 0.0f);
}

/* The screens' backdrops over the whole output: the right layer first, then the left one fading
 * out between x0 and x1. Returns 0 when a layer is missing (the caller draws the gradient). */
/* Draws the backdrop layers that are ready (each screen's comes with its first list of the scene);
 * returns 1 if both were. */
static int draw_backdrop(int W, int H, const float up[2], const float down[2])
{
    int scr[2], mode[2];
    float fx0, fx1;
    if (!ui_layout_backdrop(scr, mode, &fx0, &fx1) || (!s_bd_ok[scr[0]] && !s_bd_ok[scr[1]])) return 0;
    p_glUseProgram(s_progbg);
    p_glActiveTexture(GL_TEXTURE0);
    p_glEnable(GL_BLEND);
    for (int pass = 1; pass >= 0; pass--) {
        int sc = scr[pass];
        int r[4];
        if (!s_bd_ok[sc]) continue;
        ui_layout_screen_rect(sc, r);
        p_glBindTexture(GL_TEXTURE_2D, s_bd_tex[sc]);
        p_glUniform4f(ub_cfg, up[sc], down[sc], 0.0f, 0.0f);
        if (pass == 0) p_glUniform4f(ub_ramp, fx0 * (float)W, fx1 * (float)W, 1.0f, 0.0f);
        else p_glUniform4f(ub_ramp, 0.0f, 0.0f, 0.0f, 0.0f);
        if (mode[pass] == 1) {
            /* Cover: the full height at its own aspect, against its side; wider when needed to
             * reach the other layer's fade. */
            float s = (float)H / 192.0f, need = pass ? (1.0f - fx0) * (float)W : fx1 * (float)W;
            if (256.0f * s < need) s = need / 256.0f;
            float w = 256.0f * s, h = 192.0f * s, y0 = ((float)H - h) * 0.5f;
            if (pass) bg_quad((float)W - w, y0, (float)W, y0 + h, W, H);
            else bg_quad(0.0f, y0, w, y0 + h, W, H);
        } else {
            /* Tile: repeated at the screen's scale, aligned with the screen itself. */
            float tw = r[2] > 0 ? (float)r[2] : 256.0f * (float)H / 192.0f, th = r[3] > 0 ? (float)r[3] : (float)H;
            float ox = r[2] > 0 ? (float)r[0] : 0.0f, oy = r[3] > 0 ? (float)r[1] : 0.0f;
            float xs = pass ? fx0 * (float)W : 0.0f, xe = pass ? (float)W : fx1 * (float)W;
            for (float y = oy - th * ceilf(oy / th); y < (float)H; y += th)
                for (float x = ox - tw * ceilf((ox - xs) / tw); x < xe; x += tw) bg_quad(x, y, x + tw, y + th, W, H);
        }
    }
    p_glDisable(GL_BLEND);
    return s_bd_ok[scr[0]] && s_bd_ok[scr[1]];
}

static Batch s_uibatch_bd[2][SASR_GX_MAX_POLYS];

/* Shared background, then each screen's list re-drawn through the layout's per-polygon transforms
 * (DS screen pixel -> output pixel, applied in clip space so it stays perspective-correct). */
static void draw_ui(const SasrSplitFrame sp[2], int top, int W, int H)
{
    float up[2], down[2];
    const Snapshot *S[2];
    int stale[2];
    ui_mark(-1);
    for (int scr = 0; scr < 2; scr++) {
        int e = scr == 0 ? top : !top;
        screen_fade(e, &sp[e], &up[scr], &down[scr]);
        S[scr] = screen_snap(&sp[e]);
        /* A screen still showing the previous scene's last list (the title's car art for a few
         * frames into the license menu) was meant for that scene's rules: only its backdrop (the
         * title sky behind the menu's clouds) is used until the screen shows a list of its own. */
        stale[scr] = S[scr] && S[scr]->scene != ui_layout_scene_index();
    }
    /* Build all passes' vertices into one upload: output passes per screen, then the backdrop
     * passes of screens that show a new list. */
    u32 nv = 0;
    int nb[2] = { 0, 0 }, nbd[2] = { 0, 0 }, redraw_bd[2] = { 0, 0 };
    for (int scr = 0; scr < 2; scr++) {
        const Snapshot *P = S[scr];
        if (!P) continue;
        redraw_bd[scr] = P->gen != s_bd_gen[scr] || !s_bd_ok[scr];
        ui_layout_screen(scr, P->ui, P->nrec, s_uixf, s_uivis);
        for (int i = 0; i < P->nrec; i++) {
            int bd = s_uivis[i] == 2;
            if (!s_uivis[i] || (bd && !redraw_bd[scr]) || (!bd && stale[scr])) continue;
            const PolyRec *R = &P->rec[i];
            const UiXform *X = &s_uixf[i];
            if (nv + R->count > MAX_GL_VTX) break;
            float ax = 1.0f, bx = 0.0f, ay = 1.0f, by = 0.0f;
            if (!bd) {
                ax = 256.0f * X->sx / (float)W; bx = 2.0f * (128.0f * X->sx + X->ox) / (float)W - 1.0f;
                ay = 192.0f * X->sy / (float)H; by = 1.0f - 2.0f * (96.0f * X->sy + X->oy) / (float)H;
            }
            Batch cur = { nv, R->count, R->tex, R->wrap, R->mode, R->trans, R->zwrite, R->zequal, 0u, 0u };   /* the UI layout draws without the ID rule */
            for (u32 k = 0; k < R->count; k++) {
                GlVtx v = P->vtx[R->first + k];
                /* Snap to the DS pixel grid first: the hardware rasterizes from integer screen
                 * coordinates (truncated), and UI quads rely on that to meet the screen edges and
                 * each other (the title draws its sky at half-pixel offsets). */
                float px = floorf((v.x / v.w + 1.0f) * 128.0f + 0.015625f), py = floorf((1.0f - v.y / v.w) * 96.0f + 0.015625f);
                v.x = (px / 128.0f - 1.0f) * v.w;
                v.y = (1.0f - py / 96.0f) * v.w;
                v.x = ax * v.x + bx * v.w;
                v.y = ay * v.y + by * v.w;
                s_uivtx[nv++] = v;
            }
            Batch *list = bd ? s_uibatch_bd[scr] : s_uibatch[scr];
            int *cnt = bd ? &nbd[scr] : &nb[scr];
            Batch *last = *cnt ? &list[*cnt - 1] : NULL;
            if (last && last->tex == cur.tex && last->wrap == cur.wrap && last->mode == cur.mode && last->trans == cur.trans &&
                last->zwrite == cur.zwrite && last->zequal == cur.zequal && last->first + last->count == cur.first)
                last->count += cur.count;
            else
                list[(*cnt)++] = cur;
        }
    }
    s_st.uipolys += (u32)((S[0] ? S[0]->nrec : 0) + (S[1] ? S[1]->nrec : 0));
    s_st.uidraws += (u32)(nb[0] + nb[1] + nbd[0] + nbd[1]);
    ui_mark(U_BUILD);
    if (nv) {
        p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo_ui[s_vbo_ui_next]);
        s_vbo_ui_next = (s_vbo_ui_next + 1) % N_VBO;
        p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nv * sizeof(GlVtx)), s_uivtx, GL_STREAM_DRAW);
        upload_toon();
    }
    ui_mark(U_UPLOAD);
    /* Backdrop layers. */
    int want_w = s_base_w, want_h = s_base_h;
    for (int scr = 0; scr < 2; scr++) {
        if (!S[scr] || !redraw_bd[scr]) continue;
        s_bd_gen[scr] = S[scr]->gen;
        /* What this layer would draw: unchanged = keep the current slot. */
        u64 key = 0xCBF29CE484222325ull ^ (u64)nbd[scr];
        key = fnv64(key, &want_w, sizeof want_w);
        key = fnv64(key, &want_h, sizeof want_h);
        key = fnv64(key, &S[scr]->disp3d, sizeof S[scr]->disp3d);
        key = fnv64(key, &S[scr]->aref, sizeof S[scr]->aref);
        key = fnv64(key, &g_io[0x380], 64);           /* toon table (toon / highlight polygons) */
        for (int b = 0; b < nbd[scr]; b++) {
            const Batch *B = &s_uibatch_bd[scr][b];
            u32 st[6] = { B->count, B->wrap, B->mode, B->trans, B->zwrite, B->zequal };
            key = fnv64(key, st, sizeof st);
            if (B->tex) { key = fnv64(key, &B->tex->id, sizeof B->tex->id); key = fnv64(key, &B->tex->hash, sizeof B->tex->hash); }
            key = fnv64(key, &s_uivtx[B->first], sizeof(GlVtx) * B->count);
        }
        if (s_bd_ok[scr] && key == s_bd_key[scr]) { s_bd_skips++; continue; }
        if (!nbd[scr]) { s_bd_ok[scr] = 0; s_bd_key[scr] = key; continue; }
        s_bd_redraws++;
        int k = (s_bd_cur[scr] + 1) % N_BD;
        if (!s_bd_fbo[scr][k] || s_bd_slot_w[scr][k] != want_w || s_bd_slot_h[scr][k] != want_h) {
            if (!s_bd_fbo[scr][k]) p_glGenFramebuffers(1, &s_bd_fbo[scr][k]);
            p_glBindFramebuffer(GL_FRAMEBUFFER, s_bd_fbo[scr][k]);
            if (s_bd_ring[scr][k]) {
                p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
                p_glDeleteTextures(1, &s_bd_ring[scr][k]);
            }
            s_bd_ring[scr][k] = new_texture(want_w, want_h, GL_LINEAR, NULL);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_bd_ring[scr][k], 0);
            s_bd_slot_w[scr][k] = want_w; s_bd_slot_h[scr][k] = want_h;
        }
        s_bd_cur[scr] = k;
        s_bd_tex[scr] = s_bd_ring[scr][k];
        s_bd_key[scr] = key;
        s_bd_ok[scr] = 1;
        p_glBindFramebuffer(GL_FRAMEBUFFER, s_bd_fbo[scr][k]);
        p_glViewport(0, 0, want_w, want_h);
        p_glClearColor(0, 0, 0, 0);
        p_glClear(GL_COLOR_BUFFER_BIT);
        bind_ui_vbo();
        draw_ui_batches(s_uibatch_bd[scr], nbd[scr], S[scr], 0.0f, 0.0f);
        unbind_ui_vbo();
    }
    ui_mark(U_BDLAYER);
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_fbo_present);
    p_glViewport(0, 0, W, H);
    /* Background: the screens' backdrops, over the gradient while one is not ready yet. */
    int scr_bd[2], mode_bd[2];
    float bx0, bx1;
    if (!ui_layout_backdrop(scr_bd, mode_bd, &bx0, &bx1) || !s_bd_ok[scr_bd[0]] || !s_bd_ok[scr_bd[1]]) {
        const float *pos;
        const u32 *rgb;
        int ns = ui_layout_background(&pos, &rgb);
        if (ns > 0) {
            update_gradient(pos, rgb, ns);
            p_glUseProgram(s_prog2d);
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, s_tex_grad);
            p_glUniform4f(u2_cfg, up[0] > up[1] ? up[0] : up[1], down[0] > down[1] ? down[0] : down[1], 0.0f, 0.0f);
            draw_quad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f);
        }
    }
    if (!(g_sasr_glr_exp & 256)) draw_backdrop(W, H, up, down);
    ui_mark(U_BACKGROUND);
    if ((nb[0] || nb[1]) && !(g_sasr_glr_exp & 128)) {
        bind_ui_vbo();
        p_glEnable(GL_DEPTH_TEST);
        for (int scr = 0; scr < 2; scr++) {
            if (!S[scr] || !nb[scr]) continue;
            p_glDepthMask(GL_TRUE);
            p_glClear(GL_DEPTH_BUFFER_BIT);         /* each screen's list has its own depth */
            draw_ui_batches(s_uibatch[scr], nb[scr], S[scr], up[scr], down[scr]);
        }
        p_glDisable(GL_DEPTH_TEST);
        unbind_ui_vbo();
    }
    /* Native panels (stats, map) in front, faded with the top screen. */
    ui_mark(U_LISTS);
    if (!(g_sasr_glr_exp & 16)) ui_panels_draw(W, H, now_ms(), up[0], down[0]);
    ui_mark(U_PANELS);
}

/* Start the next present target: size the ring, advance it, bind and clear. Touches no guest
 * state, so a platform calls it ahead of the frame (sasr_glr_begin, right after the swap): Tegra 4
 * blocks a frame's first GL command until an earlier frame has gone through the display chain, and
 * that wait then overlaps emulation instead of stopping the game. */
static int s_pres_begun, s_begun_w, s_begun_h;
static void begin_present(int W, int H)
{
    if (W != s_present_w || H != s_present_h) {
        for (int i = 0; i < N_PRES; i++) {
            p_glBindFramebuffer(GL_FRAMEBUFFER, s_pres_fbo[i]);
            if (s_pres_tex[i]) {
                p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
                p_glDeleteTextures(1, &s_pres_tex[i]);
            }
            s_pres_tex[i] = new_texture(W, H, GL_NEAREST, NULL);
            /* Depth for the UI layout, which draws polygon lists straight into the output. */
            if (!s_pres_depth[i]) p_glGenRenderbuffers(1, &s_pres_depth[i]);
            p_glBindRenderbuffer(GL_RENDERBUFFER, s_pres_depth[i]);
            p_glRenderbufferStorage(GL_RENDERBUFFER, s_cfg.depth24 ? GL_DEPTH_COMPONENT24 : GL_DEPTH_COMPONENT16, W, H);
            p_glBindFramebuffer(GL_FRAMEBUFFER, s_pres_fbo[i]);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_pres_tex[i], 0);
            p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s_pres_depth[i]);
            if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) SLOG_E("GL: present framebuffer incomplete");
        }
        s_present_w = W; s_present_h = H;
    }
    s_pres_cur = (s_pres_cur + 1) % N_PRES;
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_fbo_present);
    p_glViewport(0, 0, W, H);
    p_glClearColor(k_bezel[0], k_bezel[1], k_bezel[2], 1.0f);
    p_glClear(GL_COLOR_BUFFER_BIT);
    s_pres_begun = 1; s_begun_w = W; s_begun_h = H;
}

void sasr_glr_begin(int out_w, int out_h)
{
    if (!s_pres_begun) begin_present(out_w, out_h);
}

static double s_compose_t0;
/* With the game stopped: the frame's split layers, layout decision (whose runtime controls take
 * effect from the next scanline) and copies of the 2D layers the drawing will upload. */
static void compose_latch(int W, int H)
{
    /* A 3D capture taken on the GPU during the frame: the bank now holds this frame's 3D target. */
    int cap = sasr_video_gpu_capture();
    if (cap >= 0 && cap < 4) s_bank_t3d[cap] = s_cur3d;
    SasrSplitFrame *sp = s_lc.sp;
    int *split = s_lc.split;
    for (int e = 0; e < 2; e++) split[e] = sasr_video_split(e, &sp[e]);
    int top = sasr_video_top_engine();
    s_lc.top = top;
    /* UI layout: a UI scene whose two screens are both GPU layers with a kept list, and no 2D
     * content of their own (which the per-polygon layout could not place) apart from a fade. */
    for (int e = 0; e < 2; e++) fx_fade(e, split[e], &sp[e]);
    int ui_ok = ui_layout_kind() != UI_LAYOUT_NONE && !(g_sasr_glr_exp & 8) && split[0] && split[1] &&
                !((sp[0].used | sp[1].used) & 7u) && s_fx_ok[0] && s_fx_ok[1] && screen_snap(&sp[0]) && screen_snap(&sp[1]);
    if (ui_layout_kind() != UI_LAYOUT_NONE && !ui_ok && !(g_sasr_glr_exp & 8) && s_frame_counter % 120 == 0)
        SLOG_I("ui_layout: scene '%s' shown dual: split %d/%d used %X/%X vsrc %d/%d kept lists %d/%d", ui_layout_scene(), split[0], split[1],
               sp[0].used, sp[1].used, sp[0].vsrc, sp[1].vsrc, screen_snap(&sp[0]) != NULL, screen_snap(&sp[1]) != NULL);
    /* Race: engine A shows 3D directly on the top screen, outside UI scenes (UI screens also do
     * that in transitions, e.g. the title's car art after START). */
    int prev_layout = s_layout;
    choose_layout(split[0] && sp[0].vsrc == SASR_VSRC_3D && top == 0 && ui_layout_kind() == UI_LAYOUT_NONE, ui_ok,
                  screen_blank(!top, split[!top]) ? screen_blank(top, split[top]) : 0u, W, H);
    if (s_layout != prev_layout) {
        static const char *const names[] = { "dual", "race", "movie", "ui", "blank" };
        SLOG_I("layout: %s -> %s at render %u, scene '%s', split %d/%d used %X/%X vsrc %d/%d top %d kept %d/%d",
               names[prev_layout], names[s_layout], s_frame_counter, ui_layout_scene(), split[0], split[1], sp[0].used,
               sp[1].used, sp[0].vsrc, sp[1].vsrc, top, screen_snap(&sp[0]) != NULL, screen_snap(&sp[1]) != NULL);
    }
    for (int e = 0; e < 2; e++) { s_lc.dispcnt[e] = IO32(e ? 0x1000u : 0u); s_lc.frame[e] = NULL; }
    mm_latch(top);
    touch_latch(top, W, H);
    if (s_layout == SASR_LAYOUT_BLANK || s_layout == SASR_LAYOUT_UI) return;   /* no 2D layer is drawn */
    /* The same choice as compose_issue's loop: copy exactly the layers it uploads. */
    for (int scr = 0; scr < 2; scr++) {
        int e = scr == 0 ? top : !top;
        if (s_layout == SASR_LAYOUT_MOVIE && scr == 1) continue;
        int overlay = s_layout == SASR_LAYOUT_RACE && scr == 1;
        if (split[e] && !overlay) {
            SasrSplitFrame *f = &sp[e];
            if (f->used & 16u) f->back = stage(e, SASR_ANCHORS + 1, f->back);
            if (f->used & 8u) f->fx = stage(e, SASR_ANCHORS, f->fx);
            if (f->used & 32u) f->scr = stage(e, SASR_ANCHORS + 3, f->scr);
            for (int a = 0; a < SASR_ANCHORS; a++) if (f->used & (1u << a)) f->front[a] = stage(e, a, f->front[a]);
        } else s_lc.frame[e] = stage(e, SASR_ANCHORS + 2, sasr_video_frame(e));
    }
}

/* With the game running: draw the latched frame into the present target. */
static void compose_issue(int W, int H)
{
    s_compose_t0 = now_ms();
    if (!s_pres_begun || s_begun_w != W || s_begun_h != H) { s_pres_begun = 0; begin_present(W, H); }
    s_pres_begun = 0;
    s_pres_last = s_pres_cur;
    s_issue_stamp++;
    const SasrSplitFrame *sp = s_lc.sp;
    const int *split = s_lc.split;
    int top = s_lc.top;
    ui_mark(-1);
    s_ui_ms[U_PRE] += s_ui_t - s_compose_t0;
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_fbo_present);     /* (already bound by begin_present) */
    p_glViewport(0, 0, W, H);
    ui_mark(U_CLEAR);
    if (s_layout == SASR_LAYOUT_BLANK) {
        p_glClearColor((float)(s_blank_rgb & 255u) / 255.0f, (float)((s_blank_rgb >> 8) & 255u) / 255.0f,
                       (float)((s_blank_rgb >> 16) & 255u) / 255.0f, 1.0f);
        p_glClear(GL_COLOR_BUFFER_BIT);
        return;
    }
    if (s_layout == SASR_LAYOUT_UI) { draw_ui(sp, top, W, H); return; }
    int edges = s_layout == SASR_LAYOUT_DUAL && !(g_sasr_glr_exp & 4096);
    if (edges) dual_edges(sp, split, top, W, H);
    for (int scr = 0; scr < 2; scr++) {
        int e = scr == 0 ? top : !top;
        if (s_layout == SASR_LAYOUT_MOVIE && scr == 1) continue;          /* touch only */
        int overlay = s_layout == SASR_LAYOUT_RACE && scr == 1;
        if (split[e] && !overlay) draw_split(e, &sp[e], s_rect[scr], W, H);
        else if (scr == 0) draw_frame(e, s_rect[scr], W, H, 0, s_crop_v0, s_crop_v1);
        else if (overlay) draw_race_overlay(e, s_rect[scr], W, H);
        else draw_frame(e, s_rect[scr], W, H, 0, 0.0f, 1.0f);
    }
    if (s_layout == SASR_LAYOUT_RACE) touch_overlay_draw(&s_tp, W, H, s_mm_up, s_mm_down);
    if (edges) dual_bars(W, H);
}

int sasr_glr_layout(void) { return s_layout; }

void sasr_glr_latch(int out_w, int out_h)
{
    s_frame_counter++;
    if (s_frame_counter % 600 == 0) {
        SLOG_I("GL work per frame: %.1f texture decodes (%.0f texels), %.1f unchanged, %.2f 3D frames, %.0f polys, %.1f draws, %.1f 2D uploads; UI layout %.0f polys, %.1f draws",
               s_st.dec / 600.0, s_st.texels / 600.0, s_st.hashed / 600.0, s_st.frames3d / 600.0, s_st.polys / 600.0, s_st.batches / 600.0, s_st.up2d / 600.0,
               s_st.uipolys / 600.0, s_st.uidraws / 600.0);
        SLOG_I("GL ms per frame: latch (game stopped) %.2f incl. 3D build %.2f; issue %.2f = compose %.2f (2D uploads %.2f) + 3D draw %.2f; present %.2f",
               s_st.ms[T_TOTAL] / 600.0, s_st.ms[T_BUILD3D] / 600.0, s_st.ms[T_ISSUE] / 600.0, s_st.ms[T_COMPOSE] / 600.0,
               s_st.ms[T_UP2D] / 600.0, s_st.ms[T_DRAW3D] / 600.0, s_st.ms[T_PRESENT] / 600.0);
        if (s_st.uipolys)
            SLOG_I("UI ms per frame%s: build %.2f, upload %.2f, backdrop layers %.2f (%u redrawn, %u unchanged), background %.2f, lists %.2f, panels %.2f",
                   (g_sasr_glr_exp & 64) ? " (GPU, glFinish per section)" : "", s_ui_ms[U_BUILD] / 600.0, s_ui_ms[U_UPLOAD] / 600.0,
                   s_ui_ms[U_BDLAYER] / 600.0, s_bd_redraws, s_bd_skips, s_ui_ms[U_BACKGROUND] / 600.0, s_ui_ms[U_LISTS] / 600.0,
                   s_ui_ms[U_PANELS] / 600.0);
        SLOG_I("compose ms per frame: before the present target %.2f, bind %.2f", s_ui_ms[U_PRE] / 600.0, s_ui_ms[U_CLEAR] / 600.0);
        s_bd_redraws = s_bd_skips = 0;
        memset(&s_st, 0, sizeof s_st);
        memset(s_ui_ms, 0, sizeof s_ui_ms);
    }
    double t0 = now_ms();
    ui_layout_latch();
    memcpy(s_toon_lat, &g_io[0x380], sizeof s_toon_lat);
    /* The 3D list swapped in at this VBlank (drawn after the composite, which still shows the
     * previous list's target, like the DS). Built before the 2D decisions: a texture cache flush
     * here invalidates kept lists, and the decisions must see that. */
    const SasrGxFrame *F = sasr_gx_render_frame();
    if (F != s_last_frame || F->frame_no != s_last_frame_no) {
        s_last_frame = F;
        s_last_frame_no = F->frame_no;
        build_3d(F);
    }
    compose_latch(out_w, out_h);
    s_st.ms[T_TOTAL] += now_ms() - t0;
}

void sasr_glr_issue(int out_w, int out_h)
{
    double t0 = now_ms();
    if (g_sasr_glr_exp & 1) { p_glFinish(); t0 = now_ms(); }
    compose_issue(out_w, out_h);
    if (g_sasr_glr_exp & 1) p_glFinish();
    s_st.ms[T_COMPOSE] += now_ms() - t0;
    draw_3d();
    s_st.ms[T_ISSUE] += now_ms() - t0;
}

void sasr_glr_frame(int out_w, int out_h)
{
    sasr_glr_latch(out_w, out_h);
    sasr_glr_issue(out_w, out_h);
}

void sasr_glr_present(int out_w, int out_h)
{
    /* The first draw into the window framebuffer is where drivers wait for a free window buffer
     * (display backpressure), so it comes after the guest-facing work. */
    double t0 = now_ms();
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    p_glViewport(0, 0, out_w, out_h);
    p_glUseProgram(s_prog2d);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, s_pres_tex[s_pres_last]);
    p_glUniform4f(u2_cfg, 0.0f, 0.0f, 0.0f, 0.0f);
    draw_quad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f);
    s_st.ms[T_PRESENT] += now_ms() - t0;
}

void sasr_glr_read(u32 *rgba, int w, int h)
{
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_pres_fbo[s_pres_last]);
    p_glPixelStorei(GL_PACK_ALIGNMENT, 4);
    p_glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    for (int y = 0; y < h / 2; y++)
        for (int x = 0; x < w; x++) {
            u32 t = rgba[y * w + x];
            rgba[y * w + x] = rgba[(h - 1 - y) * w + x];
            rgba[(h - 1 - y) * w + x] = t;
        }
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

int sasr_glr_touch(float px, float py, int *tx, int *ty)
{
    if (s_layout == SASR_LAYOUT_UI) return ui_layout_touch(px, py, tx, ty);
    const int *r = s_rect[1];
    if (r[2] <= 0 || r[3] <= 0) return 0;
    *tx = (int)((px - (float)r[0]) * 256.0f / (float)r[2]);
    *ty = (int)((py - (float)r[1]) * 192.0f / (float)r[3]);
    return *tx >= 0 && *ty >= 0 && *tx < 256 && *ty < 192;
}

void sasr_glr_screen_rect(int which, int *x, int *y, int *w, int *h)
{
    *x = s_rect[which & 1][0]; *y = s_rect[which & 1][1]; *w = s_rect[which & 1][2]; *h = s_rect[which & 1][3];
}

int sasr_glr_init(const SasrGlConfig *cfg)
{
    s_cfg = *cfg;
    if (s_cfg.scale < 1) s_cfg.scale = 1;
    {
        /* Stencil for the polygon-ID rule: packed with the depth buffer where the context has it,
         * else a separate 8-bit stencil (checked when the targets are made, dropped if incomplete). */
        const char *ext = (const char *)p_glGetString(GL_EXTENSIONS);
        s_stencil = !s_cfg.gles || (ext && strstr(ext, "GL_OES_packed_depth_stencil")) ? 1 : 2;
    }
    s_base_h = s_cfg.lines > 0 ? s_cfg.lines : 192 * s_cfg.scale;
    s_base_w = (s_base_h * 4 + 2) / 3;
    SLOG_I("GL: %s / %s, 3D %dx%d (widened to the output aspect in the race)", (const char *)p_glGetString(GL_VERSION),
           (const char *)p_glGetString(GL_RENDERER), s_base_w, s_base_h);
    static const char *const a3[] = { "a_pos", "a_col", "a_uv" };
    static const char *const a2[] = { "a_pos", "a_uv" };
    s_p3[P3_STD].p = link(k_vs_3d, k_fs_3d_std, a3, 3);
    s_p3[P3_TOON].p = link(k_vs_3d, k_fs_3d, a3, 3);
    for (int k = 0; k < 2; k++) {
        Prog3 *P = &s_p3[k];
        P->cfg = p_glGetUniformLocation(P->p, "u_cfg");
        P->br = p_glGetUniformLocation(P->p, "u_br");
        P->br_up = P->br_down = 0.0f;
        p_glUseProgram(P->p);
        p_glUniform1i(p_glGetUniformLocation(P->p, "u_tex"), 0);
        p_glUniform1i(p_glGetUniformLocation(P->p, "u_toon"), 1);   /* (-1 in P3_STD: ignored) */
        p_glUniform4f(P->br, 0.0f, 0.0f, 0.0f, 0.0f);
    }
    u3_br = s_p3[P3_TOON].br;
    {
        /* Fog variants: the same sources with FOG defined. */
        static char vs[4096], fs0[8192], fs1[8192];
        snprintf(vs, sizeof vs, "#define FOG\n%s", k_vs_3d);
        snprintf(fs0, sizeof fs0, "#define FOG\n%s", k_fs_3d_std);
        snprintf(fs1, sizeof fs1, "#define FOG\n%s", k_fs_3d);
        s_p3f[P3_STD].p = link(vs, fs0, a3, 3);
        s_p3f[P3_TOON].p = link(vs, fs1, a3, 3);
        GLint ok0 = 0, ok1 = 0;
        p_glGetProgramiv(s_p3f[0].p, GL_LINK_STATUS, &ok0);
        p_glGetProgramiv(s_p3f[1].p, GL_LINK_STATUS, &ok1);
        if (!ok0 || !ok1) { SLOG_W("GL: fog programs failed: no fog"); s_p3f[0].p = s_p3f[1].p = 0; }
        for (int k = 0; k < 2 && s_p3f[0].p; k++) {
            Prog3 *P = &s_p3f[k];
            P->cfg = p_glGetUniformLocation(P->p, "u_cfg");
            P->br = p_glGetUniformLocation(P->p, "u_br");
            P->br_up = P->br_down = 0.0f;
            s_f3[k].fog = p_glGetUniformLocation(P->p, "u_fog");
            s_f3[k].fogc = p_glGetUniformLocation(P->p, "u_fogc");
            s_f3[k].fogm = p_glGetUniformLocation(P->p, "u_fogm");
            s_f3[k].key = -1;
            p_glUseProgram(P->p);
            p_glUniform1i(p_glGetUniformLocation(P->p, "u_tex"), 0);
            p_glUniform1i(p_glGetUniformLocation(P->p, "u_toon"), 1);
            p_glUniform1i(p_glGetUniformLocation(P->p, "u_fogt"), 2);
            p_glUniform4f(P->br, 0.0f, 0.0f, 0.0f, 0.0f);
        }
    }
    s_prog2d = link(k_vs_2d, k_fs_2d, a2, 2);
    s_progsplit = link(k_vs_split, k_fs_split, a2, 2);
    s_progbg = link(k_vs_2d, k_fs_bg, a2, 2);
    s_progdecal = link(k_vs_decal, k_fs_decal, a3, 3);
    if (!hqd_init(link)) SLOG_W("GL: HQ track program failed: DS tracks only");
    if (s_progdecal) {
        ud_fs = p_glGetUniformLocation(s_progdecal, "u_fs"); ud_ft = p_glGetUniformLocation(s_progdecal, "u_ft");
        ud_fh = p_glGetUniformLocation(s_progdecal, "u_fh"); ud_col = p_glGetUniformLocation(s_progdecal, "u_col");
        ud_band = p_glGetUniformLocation(s_progdecal, "u_band");
        p_glUseProgram(s_progdecal);
        p_glUniform1i(p_glGetUniformLocation(s_progdecal, "u_tex"), 0);
        p_glUniform4f(ud_band, k_decal_band[0], k_decal_band[1], k_decal_band[2], k_decal_band[3]);
    }
    ub_cfg = p_glGetUniformLocation(s_progbg, "u_cfg");
    ub_ramp = p_glGetUniformLocation(s_progbg, "u_ramp");
    p_glUseProgram(s_progbg);
    p_glUniform1i(p_glGetUniformLocation(s_progbg, "u_front"), 0);
    u2_front = p_glGetUniformLocation(s_prog2d, "u_front");
    u2_cfg = p_glGetUniformLocation(s_prog2d, "u_cfg");
    us_k = p_glGetUniformLocation(s_progsplit, "u_k");
    us_m = p_glGetUniformLocation(s_progsplit, "u_m");
    us_geo = p_glGetUniformLocation(s_progsplit, "u_geo");
    p_glUseProgram(s_prog2d);
    p_glUniform1i(u2_front, 0);
    p_glUseProgram(s_progsplit);
    static const char *const samplers[7] = { "u_back", "u_3d", "u_fx", "u_fl", "u_fc", "u_fr", "u_sc" };
    for (int i = 0; i < 7; i++) p_glUniform1i(p_glGetUniformLocation(s_progsplit, samplers[i]), i);
    p_glGenBuffers(N_VBO, s_vbo);
    p_glGenBuffers(N_VBO, s_vbo_ui);
    ui_layout_init();
    ui_panels_init(s_p3[P3_TOON].p, s_p3[P3_TOON].cfg, s_p3[P3_TOON].br);
    race_minimap_init(s_p3[P3_TOON].p, s_p3[P3_TOON].cfg, s_p3[P3_TOON].br);
    touch_overlay_init(s_p3[P3_TOON].p, s_p3[P3_TOON].cfg, s_p3[P3_TOON].br);
    if (!edges_init()) SLOG_W("GL: DUAL edge colour unavailable (neutral bezel)");

    /* 3D target: wide enough for 16:9 from the start (reallocated if a wider frame comes). */
    if (!alloc_3d_targets(width_3d(wide_factor(16, 9)))) return 0;
    s_cur3d = 0;
    p_glGenFramebuffers(N_PRES, s_pres_fbo);

    s_tex_toon = new_texture(32, 1, GL_NEAREST, NULL);
    s_tex_fog = new_texture(64, 1, GL_LINEAR, NULL);
    for (int i = 0; i < 2; i++) ring_init(&s_ring_frame[i]);
    for (int e = 0; e < 2; e++) {
        for (int a = 0; a < SASR_ANCHORS; a++) ring_init(&s_ring_front[e][a]);
        ring_init(&s_ring_back[e]);
        ring_init(&s_ring_fx[e]);
        ring_init(&s_ring_scr[e]);
    }
    static const u32 clear_px = 0, black_px = 0xFF000000u, white_px = 0xFFFFFFFFu;
    s_tex_white = new_texture(1, 1, GL_NEAREST, &white_px);
    s_tex_clear = new_texture(1, 1, GL_NEAREST, &clear_px);
    s_tex_black = new_texture(1, 1, GL_NEAREST, &black_px);
    p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return 1;
}
