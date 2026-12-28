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
#include "sasr/gx_interp.h"
#include "sasr/frame_tick.h"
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
#include "hq_racer_draw.h"
#include "sasr/hq_track.h"
#include "sasr/scene_light.h"
#include "shiny_draw.h"
#include "bloom_draw.h"

#define SASR_GL_DEF(ret, name, args) PFN_##name p_##name;
SASR_GL_FUNCS(SASR_GL_DEF)
#undef SASR_GL_DEF
void (SASR_GLAPI *p_glRenderbufferStorageMultisample)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
void (SASR_GLAPI *p_glFramebufferTexture2DMultisample)(GLenum, GLenum, GLenum, GLuint, GLint, GLsizei);
void (SASR_GLAPI *p_glBlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
void (SASR_GLAPI *p_glDiscardFramebuffer)(GLenum, GLsizei, const GLenum *);
static SasrGlGetProc s_getproc;

int sasr_gl_load(SasrGlGetProc getproc, const char **missing)
{
#define SASR_GL_LOAD(ret, name, args) \
    p_##name = (PFN_##name)getproc(#name); \
    if (!p_##name) { if (missing) *missing = #name; return 0; }
    SASR_GL_FUNCS(SASR_GL_LOAD)
#undef SASR_GL_LOAD
    s_getproc = getproc;
    return 1;
}

/* ------------------------------------------------------------------ shaders */
static const char *k_pre_desktop = "#version 120\n#define lowp\n#define mediump\n#define highp\n#define HP\n";
static const char *k_pre_es_vs = "#version 100\n#define HP highp\n";
static const char *k_pre_es_fs =
    "#version 100\nprecision mediump float;\n"
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n#define HP highp\n#else\n#define HP mediump\n#endif\n";

/* LSAMP (see "Scene lighting" below): light / 4 at a vertex, from its view position and normal. */
#define VS_VLIGHT \
    "#ifdef LSAMP\n" \
    "uniform HP vec4 u_lpos[NL]; uniform mediump vec3 u_lcol[NL]; varying lowp vec3 v_l;\n" \
    "void vlight(HP vec3 p, HP vec3 n) {\n" \
    "  HP vec3 L = vec3(0.0);\n" \
    "  for (int i = 0; i < NL; i++) {\n" \
    "    HP vec3 d = u_lpos[i].xyz - p; HP float d2 = dot(d, d), a = clamp(1.0 - d2 * u_lpos[i].w, 0.0, 1.0);\n" \
    "    L += u_lcol[i] * (a * a * clamp(dot(n, d) * inversesqrt(d2 + 0.01) * 0.6 + 0.4, 0.0, 1.0));\n" \
    "  }\n" \
    "  v_l = min(L * 0.25, 1.9);\n" \
    "}\n" \
    "#endif\n"
/* UVB variants (multisampling, anisotropic filter): v_ub = the texels the polygon covers, first and last
 * centre. Samples outside a polygon's edge and the filter's reach would otherwise read what lies next to
 * its part of the texture, or on the far side of a repeated one: thin lines along the edges. */
#define FS_UV \
    "#ifdef UVB\n" \
    "varying HP vec4 v_ub;\n" \
    "#define UV clamp(v_uv, v_ub.xy, v_ub.zw)\n" \
    "#else\n" \
    "#define UV v_uv\n" \
    "#endif\n"
static const char *k_vs_3d =
    "invariant gl_Position;\n"
    "attribute vec4 a_pos; attribute vec4 a_col; attribute vec2 a_uv;\n"
    "varying lowp vec4 v_col; varying HP vec2 v_uv;\n"
    "#ifdef UVB\n"
    "attribute vec4 a_ub; varying HP vec4 v_ub;\n"
    "#endif\n"
    "#ifdef FOG\n"
    "uniform HP vec4 u_fog; varying HP float v_fd;\n"
    "#endif\n"
    "#ifdef LIT\n"
    "attribute vec3 a_nrm; uniform HP vec4 u_view; varying HP vec3 v_vp; varying mediump vec3 v_n;\n"
    "#endif\n"
    VS_VLIGHT
    "#ifdef LSAMP\n"
    "attribute vec3 a_nrm; uniform HP vec4 u_view;\n"
    "#endif\n"
    "void main() { gl_Position = a_pos; v_col = a_col; v_uv = a_uv;\n"
    "#ifdef UVB\n"
    "  v_ub = a_ub;\n"
    "#endif\n"
    "#ifdef LIT\n"
    "  v_vp = vec3(a_pos.x * u_view.x + a_pos.w * u_view.y, a_pos.y * u_view.z + a_pos.w * u_view.w, -a_pos.w); v_n = a_nrm;\n"
    "#endif\n"
    "#ifdef LSAMP\n"
    "  vlight(vec3(a_pos.x * u_view.x + a_pos.w * u_view.y, a_pos.y * u_view.z + a_pos.w * u_view.w, -a_pos.w), a_nrm);\n"
    "#endif\n"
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
/* Scene lighting (sasr/scene_light.h), before the fog. Three variants of the 3D programs:
 *   LIT   (HIGH) light per pixel;
 *   LBUF  (LOW)  the opaque scene drawn small (1/LB_DIV) into the light buffer: light / 4 and how
 *                much of it applies (0 where nothing lit is in front, less in fog);
 *   LSAMP (LOW)  translucent lit polygons: light per vertex. (They used to read that buffer, which
 *                holds the light of what is behind them: none on glass roads over the sky.)
 * In LOW the opaque scene itself is drawn by the plain programs and lit afterwards by one pass
 * over the finished picture (k_fs_light): overlapping polygons cost no lighting.
 * v_vp = view-space position (rebuilt from the clip position: u_view inverts the projection and
 * viewport), v_n = the polygon's normal turned to the camera. Matte and wrapped (light reaches half
 * round the edge, so the flat facets of DS walls stay soft), no highlights. u_amb: mood tint, w =
 * light levels. */
#define LB_DIV 4            /* the light buffer's storage; what is drawn may be smaller (lb_div) */
#define FS_LIT_DECL \
    "#ifdef LIT\n" \
    "varying HP vec3 v_vp; varying mediump vec3 v_n;\n" \
    "uniform HP vec4 u_lpos[LIT]; uniform mediump vec3 u_lcol[LIT];\n" \
    "#endif\n" \
    "#ifdef LSAMP\n" \
    "varying lowp vec3 v_l;\n" \
    "#endif\n" \
    "#if defined(LIT) || defined(LSAMP)\n" \
    "uniform mediump vec4 u_amb; uniform lowp vec3 u_keep;\n" \
    "#endif\n" \
    "#ifdef LBUF\n" \
    "uniform mediump vec4 u_mask;\n" \
    "#endif\n"
/* c.rgb lit by l = light / 4. Bright pixels (signs, glows, screens; k) keep their baked colour (x u_keep,
 * 1 but at night) and
 * take little light. alb = the surface as the light sees it: texture x baked shading, partly grey
 * so that coloured light still shows on the strongly coloured walls. Light adds into the room left
 * below white, so it never clips to flat areas. All in lowp range (-2..2, constants too): Tegra 4
 * runs lowp at twice the rate, and this runs at every pixel of the screen. */
#define FS_RELIGHT \
    "    lowp vec3 e = c.rgb;\n" \
    "    lowp float k = clamp(dot(e, vec3(0.75, 1.475, 0.275)) - 0.9, 0.0, 1.0);\n" \
    "    lowp vec3 alb = e * 0.5 + max(e.r, max(e.g, e.b)) * 0.5;\n" \
    "    lowp vec3 b = min(e * mix(u_amb.rgb, u_keep, k), 1.0);\n" \
    "    lowp vec3 g = l.rgb * alb; g = g + g; g = min(g + g, 1.9);\n" \
    "    c.rgb = b + g * (1.0 - b) * (1.0 - 0.85 * k);\n"
#define FS_LIT \
    "#ifdef LIT\n" \
    "  mediump vec3 L = vec3(0.0);\n" \
    "  for (int i = 0; i < LIT; i++) {\n" \
    "    HP vec3 d = u_lpos[i].xyz - v_vp; HP float d2 = dot(d, d);\n" \
    "    mediump float a = clamp(1.0 - d2 * u_lpos[i].w, 0.0, 1.0);\n" \
    "    mediump float nl = clamp(dot(v_n, d) * inversesqrt(d2 + 0.01) * 0.6 + 0.4, 0.0, 1.0);\n" \
    "    L += u_lcol[i] * (a * a * nl);\n" \
    "  }\n" \
    "  if (u_amb.w > 0.0) L = floor(L * u_amb.w + 0.5) / u_amb.w;\n" \
    "  lowp vec4 l = vec4(L * 0.25, 1.0);\n" \
    "#endif\n" \
    "#ifdef LSAMP\n" \
    "  lowp vec4 l = vec4(v_l, 1.0);\n" \
    "  if (u_amb.w > 0.0) { mediump float q = u_amb.w * 4.0; l.rgb = floor(v_l * q + 0.5) / q; }\n" \
    "#endif\n" \
    "#ifdef LBUF\n" \
    "  c = l * u_mask.x;\n" \
    "#ifdef FOG\n" \
    "  if (v_fd > -16.0) c *= 1.0 - texture2D(u_fogt, vec2((clamp(v_fd, 0.0, 32.0) + 0.5) / 64.0, 0.5)).r;\n" \
    "#endif\n" \
    "  gl_FragColor = c; return;\n" \
    "#else\n" \
    "#if defined(LIT) || defined(LSAMP)\n" \
    "  {\n" FS_RELIGHT "  }\n" \
    "#endif\n" \
    "#endif\n"
/* The light buffer's second program: surfaces without see-through texels need no texture. */
static const char *k_fs_lb_solid =
    FS_FOG_DECL
    FS_LIT_DECL
    "void main() {\n"
    "  vec4 c;\n"
    FS_LIT
    "}\n";
/* LOW: lights the finished opaque picture in place, one full-screen pass. The picture comes from
 * framebuffer fetch (FETCH; Tegra: NV_, Adreno / Mali: EXT_shader_framebuffer_fetch) or a copy. */
static const char *k_fs_light =
    "varying HP vec2 v_uv; uniform sampler2D u_lbuf; uniform lowp vec4 u_amb; uniform lowp vec3 u_keep;\n"
    "#ifndef FETCH\n"
    "uniform sampler2D u_pic; uniform HP vec4 u_pics;\n"
    "#define FETCH texture2D(u_pic, v_uv * u_pics.xy)\n"
    "#endif\n"
    "void main() {\n"
    "  lowp vec4 l = texture2D(u_lbuf, v_uv); lowp vec4 c = FETCH; lowp vec3 o = c.rgb;\n"
    "  {\n" FS_RELIGHT "  }\n"
    "  gl_FragColor = vec4(mix(o, c.rgb, l.a), c.a);\n"
    "}\n";
/* u_cfg: x textured, y mode (0 modulate, 1 decal, 2 toon, 3 highlight), z alpha-test threshold,
 * w minimum alpha drawn (0.996 = only fully opaque pixels; see ZW_OPAQUE_PIXELS).
 * u_br: master brightness of the screen the list is drawn for (x towards white, y towards black;
 * UI layout only, 0 when drawing into a 3D target). */
static const char *k_fs_3d =
    "varying lowp vec4 v_col; varying HP vec2 v_uv;\n"
    "uniform sampler2D u_tex; uniform sampler2D u_toon; uniform vec4 u_cfg; uniform vec4 u_br;\n"
    FS_UV
    FS_FOG_DECL
    FS_LIT_DECL
    "void main() {\n"
    "  vec4 v = v_col; vec3 hi = vec3(0.0);\n"
    "  if (u_cfg.y > 1.5) {\n"
    "    vec3 tc = texture2D(u_toon, vec2(v.r * 0.96875 + 0.015625, 0.5)).rgb;\n"
    "    if (u_cfg.y < 2.5) v.rgb = tc; else hi = tc;\n"
    "  }\n"
    "  vec4 c = v;\n"
    "  if (u_cfg.x > 0.5) {\n"
    "    vec4 t = texture2D(u_tex, UV);\n"
    "    if (u_cfg.y > 0.5 && u_cfg.y < 1.5) c = vec4(mix(v.rgb, t.rgb, t.a), v.a); else c = t * v;\n"
    "  }\n"
    "  c.rgb = min(c.rgb + hi, vec3(1.0));\n"
    "  if (c.a < max(u_cfg.z, u_cfg.w)) discard;\n"
    FS_LIT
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
    FS_UV
    FS_FOG_DECL
    FS_LIT_DECL
    "void main() {\n"
    "  vec4 t = texture2D(u_tex, UV);\n"
    "  vec4 c = mix(t * v_col, vec4(mix(v_col.rgb, t.rgb, t.a), v_col.a), u_cfg.y);\n"
    "  if (c.a < max(u_cfg.z, u_cfg.w)) discard;\n"
    FS_LIT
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

static const char *s_fs_pre;       /* fragment preamble in place of the usual one (#extension lines come first) */
static GLuint compile(GLenum type, const char *src)
{
    const char *pre = s_cfg.gles ? (type == GL_VERTEX_SHADER ? k_pre_es_vs : k_pre_es_fs) : k_pre_desktop;
    const char *parts[2] = { type == GL_FRAGMENT_SHADER && s_fs_pre ? s_fs_pre : pre, src };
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
static Prog3 s_p3u[2][2];           /* the UVB variants: [fog][program] */
static Fog3 s_f3u[2];
static int s_uvb_ok, s_uvb_live;    /* 0 not built, 1 ready, -1 failed; used by the pass being drawn */
static int s_fog_live;
/* Scene lighting variants [variant][fog][program], built on first use. */
enum { LV_PIXEL, LV_BUFFER, LV_SAMPLE, LV_COUNT };
typedef struct { GLint view, lpos, lcol, amb, keep, mask; float mask_v; } Lit3;
static Prog3 s_p3l[2 * LV_COUNT][2][2];   /* + LV_COUNT: UVB (the light buffer goes without) */
static Fog3 s_f3l[2 * LV_COUNT][2];
static Lit3 s_l3u[2 * LV_COUNT][2][2];
#define LV(var) ((var) + (s_uvb_live && (var) != LV_BUFFER ? LV_COUNT : 0))
static int s_lit_ok[2 * LV_COUNT];     /* 0 not built, 1 ready, -1 failed */
static int s_lit_live;             /* lit batches of the pass being drawn use the variants ... */
static int s_lit_var;              /* ... of this kind */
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
/* 120 fps: the pictures of this step (sasr/gx_interp.h), their targets; -1 = built, drawn when its turn comes. */
static int s_pic[SASR_INTERP_MAX], s_npic, s_ipic;
static int s_real3d = 1;                            /* s_cur3d holds a list of the game, not one in between */
int g_sasr_glr_want120, g_sasr_glr_want30, g_sasr_glr_late;
int g_sasr_glr_msaa, g_sasr_glr_aniso;
int g_sasr_glr_res3d = 1;
static int s_direct;                                /* 30 fps: the list just built is this picture's, not the next one's */
float g_sasr_glr_display_hz;
int sasr_glr_interp_on(void) { return g_sasr_glr_want120 && g_sasr_glr_display_hz >= 100.0f; }
int sasr_glr_second(void) { return s_ipic < s_npic; }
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
static int s_full_h = 576, s_res_div = 1;    /* s_base_h at full size (the config), and the divisor in use */
/* VIDEO SETTINGS 3D size (g_sasr_glr_res3d), taken at the latch, before the list is built: the new
 * size is used from the next list drawn: draw_3d remakes the targets just before drawing it, after the
 * composite has shown the last picture, so no frame is blank. Kept to the DS 192 lines at least. */
static void res3d_latch(void)
{
    int div = g_sasr_glr_res3d == 4 ? 4 : g_sasr_glr_res3d == 2 ? 2 : 1;
    if (div == s_res_div) return;
    int h = s_full_h / div;
    if (h < 192) h = s_full_h < 192 ? s_full_h : 192;
    s_res_div = div;
    if (h == s_base_h) return;
    s_base_h = h;
    s_base_w = (s_base_h * 4 + 2) / 3;
    SLOG_I("GL: 3D picture %dx%d (%s)", s_base_w, s_base_h, div == 1 ? "full" : div == 2 ? "half" : "quarter");
}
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
    u8 used, solid;         /* solid: no see-through texel */
    u8 cut;                 /* some, and every texel is fully see-through or fully opaque */
    u8 aniso, mips;         /* s_aniso its filter is set for; has a mipmap chain of its contents */
} TexEnt;
static TexEnt s_tc[TEXCACHE_SIZE];
static int s_tc_count;
static u32 s_tc_epoch;             /* bumped on a flush: snapshots holding entry pointers go stale */
static u32 s_decode[1024 * 1024];

/* Anisotropic filter (g_sasr_glr_aniso), races only: 0 off, 1..4 = 2x..16x. DS textures have no mipmaps
 * and are read at the nearest texel; with the filter on, what is farther away than one texel per pixel
 * is read from a mipmap chain made here (close up the texels stay as they are). */
static int s_aniso, s_aniso_max;
static u32 s_mip[1024 * 1024 / 2];

/* Uploads levels 1.. of the w x h picture in s_decode. Colours are averaged by their opacity; see-through
 * texels then take the colour around them, as the filter mixes them in at the edges. */
static void tex_mips(int w, int h, int fill)
{
    const u32 *src = s_decode;
    u32 *lv[12], *dst = s_mip;
    int lw[12], lh[12], n = 0;
    lv[0] = s_decode; lw[0] = w; lh[0] = h;
    while (w > 1 || h > 1) {
        int nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1, dx = w > 1, dy = h > 1 ? w : 0;
        for (int y = 0; y < nh; y++) {
            const u32 *s = src + (size_t)(h > 1 ? 2 * y : y) * (size_t)w;
            for (int x = 0; x < nw; x++, s += 1 + dx) {
                u32 p[4] = { s[0], s[dx], s[dy], s[dx + dy] }, a = 0, r = 0, g = 0, b = 0;
                if ((p[0] & p[1] & p[2] & p[3]) >> 24 == 255u) {
                    /* opaque: a plain average, two channels at a time */
                    u32 rb = 0x00020002u, ga = 0x00020002u;
                    for (int k = 0; k < 4; k++) { rb += p[k] & 0xFF00FFu; ga += (p[k] >> 8) & 0xFF00FFu; }
                    dst[y * nw + x] = ((rb >> 2) & 0xFF00FFu) | (((ga >> 2) & 0xFF00FFu) << 8);
                    continue;
                }
                for (int k = 0; k < 4; k++) {
                    u32 q = p[k] >> 24;
                    a += q; r += (p[k] & 255u) * q; g += ((p[k] >> 8) & 255u) * q; b += ((p[k] >> 16) & 255u) * q;
                }
                dst[y * nw + x] = a ? (r / a) | ((g / a) << 8) | ((b / a) << 16) | (((a + 2u) >> 2) << 24) : 0u;
            }
        }
        n++;
        lv[n] = dst; lw[n] = nw; lh[n] = nh;
        src = dst; dst += (size_t)nw * (size_t)nh; w = nw; h = nh;
    }
    for (int l = n - 1; fill && l >= 0; l--) {
        int sx = lw[l] > 1, sy = lh[l] > 1;
        for (int y = 0; y < lh[l]; y++) for (int x = 0; x < lw[l]; x++) {
            u32 *t = &lv[l][y * lw[l] + x];
            if (!(*t >> 24)) *t = lv[l + 1][(y >> sy) * lw[l + 1] + (x >> sx)] & 0xFFFFFFu;
        }
    }
    for (int l = 1; l <= n; l++) p_glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, lw[l], lh[l], 0, GL_RGBA, GL_UNSIGNED_BYTE, lv[l]);
}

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
    int remip = s_aniso && !e->mips;        /* first use with the filter on */
    if (e->aniso != s_aniso) {
        e->aniso = (u8)s_aniso;
        p_glBindTexture(GL_TEXTURE_2D, e->id);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, s_aniso ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, 1 << s_aniso);
    }
    if (fresh || remip || e->checked != s_frame_counter) {
        e->checked = s_frame_counter;
        u32 g = tex_gen(tex, pltt);
        if (fresh || remip || g != e->gen) {
            /* A write generation change is only a hint (16 KB pages; the game also rewrites
             * unchanged textures): decode and upload only when the bytes really differ. */
            e->gen = g;
            u64 h = sasr_tex_hash(addr, pltt);
            if (!fresh && !remip && h == e->hash) { s_st.hashed++; return e; }
            e->hash = h;
            s_st.dec++; s_st.texels += (u32)e->w * e->h;
            sasr_tex_decode_rgba(addr, pltt, s_decode);
            u32 all = 0xFF000000u, half = 0;
            for (u32 i = 0, n = (u32)e->w * e->h; i < n; i++) { u32 a = s_decode[i] >> 24; all &= s_decode[i]; half |= (a + 1u) & 0xFEu; }
            e->solid = all == 0xFF000000u;
            e->cut = !e->solid && !half;
            p_glBindTexture(GL_TEXTURE_2D, e->id);
            e->mips = s_aniso != 0;
            if (e->mips) tex_mips(e->w, e->h, !e->solid);       /* also fills s_decode's see-through texels */
            p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, e->w, e->h, GL_RGBA, GL_UNSIGNED_BYTE, s_decode);
        }
    }
    return e;
}

/* ------------------------------------------------------------------ 3D */
struct GlVtx { float x, y, z, w; u8 r, g, b, a; float s, t; };
typedef struct { u32 first, count; TexEnt *tex; u32 wrap, mode, trans, zwrite, zequal, pid, fog, lit, caster; } Batch;
enum { BATCH_DECAL = 8 };   /* Batch.mode: a drop shadow decal, first = index into s_decal */
/* Batch.zwrite: 0 = no depth writes, 1 = depth writes, ZW_OPAQUE_PIXELS = a translucent-classified
 * polygon (alpha 31 with an A3I5/A5I3 texture, no translucent depth update) whose fully opaque
 * pixels still write depth: the DS decides opaque/translucent per pixel (final alpha 31 = an opaque
 * pixel, depth always written). Without it the lap-time digits and the item boxes' "?" are
 * painted over by later translucent map polygons (waterfalls, glass) behind them. */
enum { ZW_OPAQUE_PIXELS = 2 };

static void draw_batch(const Batch *B, float textured, float mode, float aref);
static u32 s_dbg_wrapchg;   /* debug: texture wrap parameter changes in the current list */
static void p3_use(int k, int lit)
{
    Prog3 *P = lit ? &s_p3l[LV(s_lit_var)][s_fog_live][k] : s_uvb_live ? &s_p3u[s_fog_live][k] : s_fog_live ? &s_p3f[k] : &s_p3[k];
    int key = k + (s_fog_live ? 2 : 0) + (lit ? 4 : 0) + (s_uvb_live ? 8 : 0);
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
    s_lit_live = 0;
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
static void fog_batch(int k, int lit, const Batch *B)
{
    Fog3 *U = lit ? &s_f3l[LV(s_lit_var)][k] : s_uvb_live ? &s_f3u[k] : &s_f3[k];
    int key = (int)(B->fog ? 1u : 0u) | (int)(B->trans ? 0u : 2u);
    if (U->key == key) return;
    U->key = key;
    if (B->fog) p_glUniform4f(U->fog, s_fog.kw, s_fog.kz, s_fog.k0, 0.0f);
    else p_glUniform4f(U->fog, 0.0f, 0.0f, -64.0f, 0.0f);
    p_glUniform4f(U->fogm, s_fog.alpha_only ? 0.0f : 1.0f, B->trans ? 0.0f : 1.0f, 0.0f, 0.0f);
}

static float fog_density(float w, float z)
{
    float v = fmaxf(0.0f, fminf(32.0f, w * s_fog.kw + z * s_fog.kz + s_fog.k0));
    int i = (int)v;
    float f = v - (float)i;
    return ((float)s_fog.lut[i] * (1.0f - f) + (float)s_fog.lut[i < SASR_FOG_LUT - 1 ? i + 1 : i] * f) / 127.0f;
}

/* Frame state of both fog programs and the table texture (unit 2); sets s_fog_live. */
static void fog_begin(void)
{
    s_fog_live = s_fog.on && s_p3f[0].p && s_p3f[1].p && !(g_sasr_glr_exp & 0x1000000) ? 1 : 0;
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
        if (!s_uvb_live) continue;
        p_glUseProgram(s_p3u[1][k].p);
        p_glUniform4f(s_f3u[k].fogc, s_fog.col[0], s_fog.col[1], s_fog.col[2], s_fog.col[3]);
        s_f3u[k].key = -1;
    }
    s_p3_cur = -1;
}

#define MAX_GL_VTX (SASR_GX_MAX_POLYS * (SASR_GX_MAX_CLIPPED_VERTS - 2) * 3)
/* ---- scene lighting (sasr/scene_light.h) */
static signed char s_nrm[MAX_GL_VTX][4];     /* view-space normals of s_vtx, filled only while lighting is on */
static struct { int on, level; SasrLightFrame f; float view[4]; } s_light;   /* latched by build_3d */
static GLuint s_vbo_nrm[N_VBO];
static u32 s_lrange[SASR_GX_MAX_POLYS][2];   /* lit polygons: s_vtx first, end */
static int s_nlrange;
static void light_normals(void);

static struct { GLuint fbo, tex, depth, copy, prog; int w, h, used_w, used_h, fetch; GLint amb, keep, pics; } s_lb;   /* LOW */

/* A linked 3D program's uniform places and fixed values. */
static void prog3_setup(Prog3 *P, Fog3 *U)
{
    P->cfg = p_glGetUniformLocation(P->p, "u_cfg");
    P->br = p_glGetUniformLocation(P->p, "u_br");
    P->br_up = P->br_down = 0.0f;
    p_glUseProgram(P->p);
    p_glUniform1i(p_glGetUniformLocation(P->p, "u_tex"), 0);
    p_glUniform1i(p_glGetUniformLocation(P->p, "u_toon"), 1);   /* (-1 in P3_STD: ignored) */
    p_glUniform1i(p_glGetUniformLocation(P->p, "u_fogt"), 2);
    p_glUniform4f(P->br, 0.0f, 0.0f, 0.0f, 0.0f);
    if (!U) return;
    U->fog = p_glGetUniformLocation(P->p, "u_fog");
    U->fogc = p_glGetUniformLocation(P->p, "u_fogc");
    U->fogm = p_glGetUniformLocation(P->p, "u_fogm");
    U->key = -1;
}

static int uvb_ready(void)
{
    static const char *const at[] = { "a_pos", "a_col", "a_uv", "a_nrm", "a_ub" };
    static char vs[4096], fs[8192];
    if (s_uvb_ok) return s_uvb_ok > 0;
    s_uvb_ok = 1;
    for (int i = 0; i < 4 && s_uvb_ok > 0; i++) {
        int fog = i >> 1, k = i & 1;
        const char *def = fog ? "#define UVB\n#define FOG\n" : "#define UVB\n";
        GLint ok = 0;
        snprintf(vs, sizeof vs, "%s%s", def, k_vs_3d);
        snprintf(fs, sizeof fs, "%s%s", def, k == P3_TOON ? k_fs_3d : k_fs_3d_std);
        s_p3u[fog][k].p = link(vs, fs, at, 5);
        p_glGetProgramiv(s_p3u[fog][k].p, GL_LINK_STATUS, &ok);
        if (ok) prog3_setup(&s_p3u[fog][k], fog ? &s_f3u[k] : NULL);
        else { SLOG_W("GL: texture edge programs failed: lines along edges with MSAA / AF"); s_uvb_ok = -1; }
    }
    s_p3_cur = -1;
    return s_uvb_ok > 0;
}

static int lit_build(int slot)
{
    static const char *const at[] = { "a_pos", "a_col", "a_uv", "a_nrm", "a_ub" };
    int var = slot % LV_COUNT;
    const char *ub = slot >= LV_COUNT ? "#define UVB\n" : "";
    static char vs[4096], fs[12288];
    char def[96];
    for (int fog = 0; fog < 2; fog++) {
        if (var == LV_SAMPLE) snprintf(def, sizeof def, "%s#define LSAMP\n#define NL %d\n%s", ub, SASR_LIGHT_MAX, fog ? "#define FOG\n" : "");
        else snprintf(def, sizeof def, "%s#define LIT %d\n%s%s", ub, SASR_LIGHT_MAX, var == LV_BUFFER ? "#define LBUF\n" : "", fog ? "#define FOG\n" : "");
        for (int k = 0; k < 2; k++) {
            Prog3 *P = &s_p3l[slot][fog][k];
            Lit3 *U = &s_l3u[slot][fog][k];
            GLint ok = 0;
            snprintf(vs, sizeof vs, "%s%s", def, k_vs_3d);
            snprintf(fs, sizeof fs, "%s%s", def, k != P3_TOON ? k_fs_3d_std : var == LV_BUFFER ? k_fs_lb_solid : k_fs_3d);
            P->p = link(vs, fs, at, 5);
            p_glGetProgramiv(P->p, GL_LINK_STATUS, &ok);
            if (!ok) { SLOG_W("GL: scene lighting programs failed: no lighting"); return -1; }
            P->cfg = p_glGetUniformLocation(P->p, "u_cfg");
            P->br = p_glGetUniformLocation(P->p, "u_br");
            P->br_up = P->br_down = 0.0f;
            U->view = p_glGetUniformLocation(P->p, "u_view");
            U->lpos = p_glGetUniformLocation(P->p, "u_lpos");
            U->lcol = p_glGetUniformLocation(P->p, "u_lcol");
            U->amb = p_glGetUniformLocation(P->p, "u_amb");
            U->keep = p_glGetUniformLocation(P->p, "u_keep");
            U->mask = p_glGetUniformLocation(P->p, "u_mask");
            U->mask_v = -1.0f;
            p_glUseProgram(P->p);
            p_glUniform1i(p_glGetUniformLocation(P->p, "u_tex"), 0);
            p_glUniform1i(p_glGetUniformLocation(P->p, "u_toon"), 1);
            p_glUniform1i(p_glGetUniformLocation(P->p, "u_fogt"), 2);
            p_glUniform4f(P->br, 0.0f, 0.0f, 0.0f, 0.0f);
            if (fog) {
                s_f3l[slot][k].fog = p_glGetUniformLocation(P->p, "u_fog");
                s_f3l[slot][k].fogc = p_glGetUniformLocation(P->p, "u_fogc");
                s_f3l[slot][k].fogm = p_glGetUniformLocation(P->p, "u_fogm");
            }
        }
    }
    return 1;
}

static int s_bench_lv = -1;        /* benchmark: SASR_LIGHT_* to draw with, -1 = the setting */
int g_sasr_light_div;
static int s_bench_div, s_bench_old;   /* benchmark: divisor, 1 = one draw per batch as before */
static int lb_div(void) { int d = s_bench_div ? s_bench_div : g_sasr_light_div; return d < LB_DIV ? LB_DIV : d; }
static double s_bench_cpu[3];      /* ms on the CPU: normals, light buffer draw calls; number of calls */
static int s_bench_time;           /* benchmark: time LOW's own passes (glFinish around them) */
static double s_bench_part[2];     /* ms: light buffer, applying it */
static double s_build_ms;          /* the last build_3d (CPU, game stopped) */
static int lit_level(void) { return !s_light.on ? 0 : s_bench_lv >= 0 ? s_bench_lv : s_light.level; }

static int lit_ready(int var)
{
    var = LV(var);
    if (!s_lit_ok[var]) { s_lit_ok[var] = lit_build(var); s_p3_cur = -1; }
    return s_lit_ok[var] > 0;
}

/* Attribute 3 = the list's normals (in the ring slot lit_begin filled). */
static void lit_normals_attrib(int vbo)
{
    p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo_nrm[vbo]);
    p_glEnableVertexAttribArray(3);
    p_glVertexAttribPointer(3, 3, GL_BYTE, GL_TRUE, 4, (const void *)0);
}

/* After fog_begin: the uniforms of one variant (and the list's normals, for those that light);
 * sets s_lit_live. vbo = the ring slot of the list's vertices. */
static void lit_begin(int var, u32 nv, int vbo)
{
    if (!lit_ready(var)) return;
    s_p3_cur = -1;
    s_lit_live = 1; s_lit_var = var;
    if (var != LV_SAMPLE) {
        double t0 = now_ms();
        light_normals();
        s_bench_cpu[0] += now_ms() - t0;
        if (!s_vbo_nrm[0]) p_glGenBuffers(N_VBO, s_vbo_nrm);
        p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo_nrm[vbo]);
        p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nv * 4u), s_nrm, GL_STREAM_DRAW);
    }
    lit_normals_attrib(vbo);        /* LV_SAMPLE: uploaded for the light buffer */
    const SasrLightFrame *F = &s_light.f;
    for (int k = 0; k < 2; k++) {
        const Lit3 *U = &s_l3u[LV(var)][s_fog_live][k];
        p_glUseProgram(s_p3l[LV(var)][s_fog_live][k].p);
        p_glUniform4f(U->amb, F->ambient[0], F->ambient[1], F->ambient[2], F->steps);
        p_glUniform3f(U->keep, F->keep[0], F->keep[1], F->keep[2]);
        p_glUniform4f(U->view, s_light.view[0], s_light.view[1], s_light.view[2], s_light.view[3]);
        p_glUniform4fv(U->lpos, SASR_LIGHT_MAX, &F->pos[0][0]);
        p_glUniform3fv(U->lcol, SASR_LIGHT_MAX, &F->col[0][0]);
        if (s_fog_live) {
            p_glUniform4f(s_f3l[LV(var)][k].fogc, s_fog.col[0], s_fog.col[1], s_fog.col[2], s_fog.col[3]);
            s_f3l[LV(var)][k].key = -1;
        }
    }
}

/* LOW: the program of the full-screen pass, and the light buffer's storage for the 3D targets. */
static int lb_ready(void)
{
    static int prog_ok;            /* 0 not built, 1 ready, -1 failed */
    static const char *const a2[] = { "a_pos", "a_uv" };
    if (!s_lb.prog) prog_ok = 0;   /* also after a context loss (sasr_glr_init) */
    if (!prog_ok) {
        const char *ext = (const char *)p_glGetString(GL_EXTENSIONS);
        int nv = s_cfg.gles && ext && strstr(ext, "GL_NV_shader_framebuffer_fetch") != NULL;
        int ex = s_cfg.gles && ext && strstr(ext, "GL_EXT_shader_framebuffer_fetch") != NULL;
        GLint ok = 0;
        static char pre[512];
        s_lb.fetch = (nv || ex) && !(g_sasr_glr_exp & 0x8000000);
        if (s_lb.fetch) {
            snprintf(pre, sizeof pre, "#version 100\n#extension GL_%s_shader_framebuffer_fetch : require\nprecision mediump float;\n"
                     "#ifdef GL_FRAGMENT_PRECISION_HIGH\n#define HP highp\n#else\n#define HP mediump\n#endif\n#define FETCH %s\n",
                     nv ? "NV" : "EXT", nv ? "gl_LastFragColor" : "gl_LastFragData[0]");
            s_fs_pre = pre;
            s_lb.prog = link(k_vs_2d, k_fs_light, a2, 2);
            s_fs_pre = NULL;
            p_glGetProgramiv(s_lb.prog, GL_LINK_STATUS, &ok);
        }
        if (!ok) {
            s_lb.fetch = 0;
            s_lb.prog = link(k_vs_2d, k_fs_light, a2, 2);
            p_glGetProgramiv(s_lb.prog, GL_LINK_STATUS, &ok);
        }
        prog_ok = ok ? 1 : -1;
        s_lb.amb = p_glGetUniformLocation(s_lb.prog, "u_amb");
        s_lb.keep = p_glGetUniformLocation(s_lb.prog, "u_keep");
        s_lb.pics = p_glGetUniformLocation(s_lb.prog, "u_pics");
        p_glUseProgram(s_lb.prog);
        p_glUniform1i(p_glGetUniformLocation(s_lb.prog, "u_pic"), 0);
        p_glUniform1i(p_glGetUniformLocation(s_lb.prog, "u_lbuf"), 3);
        s_p3_cur = -1;
        SLOG_I("GL: scene lighting LOW: %s", !ok ? "failed" : s_lb.fetch ? "framebuffer fetch" : "picture copy");
    }
    if (prog_ok < 0 || !lit_ready(LV_BUFFER) || !lit_ready(LV_SAMPLE)) return 0;
    int w = (s_w3d + LB_DIV - 1) / LB_DIV, h = (s_h3d + LB_DIV - 1) / LB_DIV;
    if (s_lb.w == w && s_lb.h == h) return 1;
    if (!s_lb.fbo) { p_glGenFramebuffers(1, &s_lb.fbo); p_glGenRenderbuffers(1, &s_lb.depth); }
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_lb.fbo);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    if (s_lb.tex) p_glDeleteTextures(1, &s_lb.tex);
    if (s_lb.copy) p_glDeleteTextures(1, &s_lb.copy);
    p_glActiveTexture(GL_TEXTURE0);
    s_lb.tex = new_texture(w, h, GL_LINEAR, NULL);
    s_lb.copy = s_lb.fetch ? 0 : new_texture(s_w3d, s_h3d, GL_NEAREST, NULL);
    p_glBindRenderbuffer(GL_RENDERBUFFER, s_lb.depth);
    p_glRenderbufferStorage(GL_RENDERBUFFER, s_cfg.depth24 ? GL_DEPTH_COMPONENT24 : GL_DEPTH_COMPONENT16, w, h);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_lb.tex, 0);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s_lb.depth);
    if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { SLOG_W("GL: light buffer incomplete: no LOW lighting"); prog_ok = -1; return 0; }
    s_lb.w = w; s_lb.h = h;
    return 1;
}

/* Light buffer: unlit polygons (screen-space 2D) cover the lit ones behind them with "no light". */
static void lb_mask(int k, u32 lit)
{
    Lit3 *U = &s_l3u[LV_BUFFER][s_fog_live][k];
    float m = lit ? 1.0f : 0.0f;
    if (U->mask_v == m) return;
    U->mask_v = m;
    p_glUniform4f(U->mask, m, 0.0f, 0.0f, 0.0f);
}

/* The bound texture's wrapping, set only when it changes. */
static void tex_wrap(TexEnt *te, u32 wrap)
{
    if (te->wrap == (wrap | 0x100u)) return;
    s_dbg_wrapchg++;
    te->wrap = wrap | 0x100u;
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (wrap & 1u) ? ((wrap & 4u) ? GL_MIRRORED_REPEAT : GL_REPEAT) : GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (wrap & 2u) ? ((wrap & 8u) ? GL_MIRRORED_REPEAT : GL_REPEAT) : GL_CLAMP_TO_EDGE);
}

/* Bind a batch's texture (white for untextured polygons) and pick its program. */
static void p3_batch(const Batch *B, u32 mode, float aref)
{
    int lit = s_lit_live && (B->lit || s_lit_var == LV_BUFFER);
    if (B->tex) {
        p_glBindTexture(GL_TEXTURE_2D, B->tex->id);
        tex_wrap(B->tex, B->wrap);
        /* Filtered cut-outs: the edge is where half of what is mixed is see-through. */
        if (B->tex->aniso && B->tex->cut && !B->trans && aref < 0.5f) aref = 0.5f;
    }
    if (mode >= 2 || (g_sasr_glr_exp & 512)) {
        p3_use(P3_TOON, lit);
        if (s_fog_live) fog_batch(P3_TOON, lit, B);
        if (lit && s_lit_var == LV_BUFFER) lb_mask(P3_TOON, B->lit);
        draw_batch(B, B->tex ? 1.0f : 0.0f, (float)mode, aref);
    } else {
        if (!B->tex) p_glBindTexture(GL_TEXTURE_2D, s_tex_white);
        p3_use(P3_STD, lit);
        if (s_fog_live) fog_batch(P3_STD, lit, B);
        if (lit && s_lit_var == LV_BUFFER) lb_mask(P3_STD, B->lit);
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

static GlVtx s_vtx[MAX_GL_VTX];
static Batch s_batch[SASR_GX_MAX_POLYS];

/* Per vertex: its polygon's v_ub (attribute 4), made by build_3d when the list needs it (s_l3.uvb). */
static float s_ub[MAX_GL_VTX][4];
static GLuint s_vbo_ub[N_VBO];
static void poly_uv_bounds(u32 first, u32 end, const TexEnt *te)
{
    float b[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    if (te) {
        float lo[2] = { 1e9f, 1e9f }, hi[2] = { -1e9f, -1e9f }, size[2] = { te->w, te->h };
        for (u32 i = first; i < end; i++) {
            lo[0] = fminf(lo[0], s_vtx[i].s); hi[0] = fmaxf(hi[0], s_vtx[i].s);
            lo[1] = fminf(lo[1], s_vtx[i].t); hi[1] = fmaxf(hi[1], s_vtx[i].t);
        }
        for (int k = 0; k < 2; k++) {
            float a = floorf(lo[k] * size[k] + 0.03f) + 0.5f, z = ceilf(hi[k] * size[k] - 0.03f) - 0.5f;
            if (z < a) a = z = (lo[k] + hi[k]) * 0.5f * size[k];
            b[k] = a / size[k]; b[k + 2] = z / size[k];
        }
    }
    for (u32 i = first; i < end; i++) memcpy(s_ub[i], b, sizeof b);
}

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

/* Multisampling (g_sasr_glr_msaa). MS_TILE: the 3D targets themselves are drawn with several samples
 * that never leave the tile memory (EXT_multisampled_render_to_texture: Adreno, Mali). MS_BLIT: one
 * multisampled framebuffer, s_ms, resolved into the target (Tegra 4's NV extensions, ES 3, desktop). */
enum { MS_NONE, MS_TILE, MS_BLIT };
static int s_ms_kind, s_ms_max, s_msaa;     /* s_msaa: samples in use, 0 = off */
static struct { GLuint fbo, col, depth, stencil; } s_ms;

static void msaa_init(void)
{
    const char *ext = (const char *)p_glGetString(GL_EXTENSIONS), *ver = (const char *)p_glGetString(GL_VERSION);
    const char *rb = NULL, *blit = NULL;
    GLint n = 0;
    if (!ext) ext = "";
    s_ms_kind = MS_NONE; s_ms_max = 0; s_msaa = 0;
    memset(&s_ms, 0, sizeof s_ms);
    p_glDiscardFramebuffer = NULL;
    if (s_cfg.gles && strstr(ext, "GL_EXT_multisampled_render_to_texture")) {
        s_ms_kind = MS_TILE;
        rb = "glRenderbufferStorageMultisampleEXT";
        *(void **)&p_glFramebufferTexture2DMultisample = s_getproc("glFramebufferTexture2DMultisampleEXT");
    } else if (s_cfg.gles && strstr(ext, "GL_NV_framebuffer_multisample") && strstr(ext, "GL_NV_framebuffer_blit")) {
        s_ms_kind = MS_BLIT; rb = "glRenderbufferStorageMultisampleNV"; blit = "glBlitFramebufferNV";
    } else if (s_cfg.gles ? ver && strstr(ver, "OpenGL ES 3") != NULL : strstr(ext, "GL_ARB_framebuffer_object") != NULL) {
        s_ms_kind = MS_BLIT; rb = "glRenderbufferStorageMultisample"; blit = "glBlitFramebuffer";
    }
    if (rb) *(void **)&p_glRenderbufferStorageMultisample = s_getproc(rb);
    if (blit) *(void **)&p_glBlitFramebuffer = s_getproc(blit);
    if (s_ms_kind && (!p_glRenderbufferStorageMultisample || (s_ms_kind == MS_TILE ? !p_glFramebufferTexture2DMultisample : !p_glBlitFramebuffer)))
        s_ms_kind = MS_NONE;
    if (s_cfg.gles && strstr(ext, "GL_EXT_discard_framebuffer")) *(void **)&p_glDiscardFramebuffer = s_getproc("glDiscardFramebufferEXT");
    if (s_ms_kind) { p_glGetIntegerv(GL_MAX_SAMPLES, &n); s_ms_max = n; }
    s_aniso_max = 0;
    if (strstr(ext, "GL_EXT_texture_filter_anisotropic")) {
        n = 0;
        p_glGetIntegerv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &n);
        while (s_aniso_max < 4 && (2 << s_aniso_max) <= n) s_aniso_max++;
    }
    while (p_glGetError()) { }
    SLOG_I("GL: MSAA up to %dx (%s), anisotropic filter up to %dx", s_ms_max,
           s_ms_kind == MS_TILE ? "in tile memory" : s_ms_kind == MS_BLIT ? "resolved by blit" : "none", 1 << s_aniso_max);
}

static void ms_storage(GLuint rb, GLenum fmt)
{
    p_glBindRenderbuffer(GL_RENDERBUFFER, rb);
    if (s_msaa) p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, s_msaa, fmt, s_w3d, s_h3d);
    else p_glRenderbufferStorage(GL_RENDERBUFFER, fmt, s_w3d, s_h3d);
}

/* The current sample count's storage: the 3D targets' attachments (MS_TILE) or s_ms. The targets keep
 * their pictures. Returns 0 when the GPU refuses. */
static int msaa_storage(void)
{
    GLenum dfmt = s_stencil == 1 ? GL_DEPTH24_STENCIL8 : s_cfg.depth24 ? GL_DEPTH_COMPONENT24 : GL_DEPTH_COMPONENT16;
    int ok = 1;
    while (p_glGetError()) { }
    if (s_ms_kind == MS_TILE) {
        for (int i = 0; i < N_T3D; i++) {
            Target3D *T = &s_t3d[i];
            p_glBindFramebuffer(GL_FRAMEBUFFER, T->fbo);
            while (p_glGetError()) { }
            if (s_msaa) p_glFramebufferTexture2DMultisample(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, T->tex, 0, s_msaa);
            else p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, T->tex, 0);
            ms_storage(T->depth, dfmt);
            if (s_stencil == 2) ms_storage(T->stencil, GL_STENCIL_INDEX8);
            /* Attached again: Adreno otherwise goes on with the sample count it had before. */
            p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, T->depth);
            if (s_stencil) p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, s_stencil == 1 ? T->depth : T->stencil);
            GLenum st = p_glCheckFramebufferStatus(GL_FRAMEBUFFER);
            if (st != GL_FRAMEBUFFER_COMPLETE) { SLOG_W("GL: %dx target %d: status %04X", s_msaa, i, st); ok = 0; }
        }
    } else if (s_ms_kind == MS_BLIT) {
        if (s_ms.fbo) {
            /* Made anew each time: no driver has to resize attachments. */
            p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
            p_glDeleteFramebuffers(1, &s_ms.fbo);
            p_glDeleteRenderbuffers(3, &s_ms.col);
            memset(&s_ms, 0, sizeof s_ms);
        }
        if (!s_msaa) return 1;
        p_glGenFramebuffers(1, &s_ms.fbo);
        p_glGenRenderbuffers(3, &s_ms.col);
        ms_storage(s_ms.col, GL_RGBA8);
        ms_storage(s_ms.depth, dfmt);
        if (s_stencil == 2) ms_storage(s_ms.stencil, GL_STENCIL_INDEX8);
        p_glBindFramebuffer(GL_FRAMEBUFFER, s_ms.fbo);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, s_ms.col);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s_ms.depth);
        if (s_stencil) p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, s_stencil == 1 ? s_ms.depth : s_ms.stencil);
        ok = p_glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }
    GLenum err = p_glGetError();
    if (err) SLOG_W("GL: %dx storage: error %04X", s_msaa, err);
    return ok && !err;
}

/* Before a list is drawn into a target: the player's sample count. */
static void msaa_update(void)
{
    int want = g_sasr_glr_msaa < 2 ? 0 : g_sasr_glr_msaa < 4 ? 2 : 4;
    while (want > s_ms_max) want = want > 2 ? want / 2 : 0;
    if (want == s_msaa) return;
    s_msaa = want;
    int ok = msaa_storage();
    if (!ok && s_ms_kind == MS_TILE && s_getproc && strstr((const char *)p_glGetString(GL_VERSION), "OpenGL ES 3")) {
        /* Not in tile memory: plain targets again, and the ES 3 way. */
        int n = s_msaa;
        s_msaa = 0; msaa_storage();
        s_ms_kind = MS_BLIT; s_msaa = n;
        *(void **)&p_glRenderbufferStorageMultisample = s_getproc("glRenderbufferStorageMultisample");
        *(void **)&p_glBlitFramebuffer = s_getproc("glBlitFramebuffer");
        ok = p_glRenderbufferStorageMultisample && p_glBlitFramebuffer && msaa_storage();
    }
    if (!ok) {
        SLOG_W("GL: MSAA %dx refused: off", s_msaa);
        s_msaa = 0; s_ms_max = 0;
        msaa_storage();
    }
    SLOG_I("GL: MSAA %dx (%s)", s_msaa, s_ms_kind == MS_TILE ? "tile memory" : "blit");
}

static GLuint scene_fbo(const Target3D *T) { return s_msaa && s_ms_kind == MS_BLIT ? s_ms.fbo : T->fbo; }

/* The picture so far into the target's texture (nothing to do where the driver does it). */
static void scene_resolve(const Target3D *T)
{
    if (!s_msaa || s_ms_kind != MS_BLIT) return;
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, s_ms.fbo);
    p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, T->fbo);
    p_glBlitFramebuffer(0, 0, T->used_w, s_h3d, 0, 0, T->used_w, s_h3d, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_ms.fbo);
}

/* The list is drawn: resolve; the samples' depth is not needed again (saves writing it to memory). */
static void scene_end(const Target3D *T)
{
    if (!s_msaa) return;
    scene_resolve(T);
    static const GLenum at[3] = { GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT, GL_COLOR_ATTACHMENT0 };
    if (p_glDiscardFramebuffer) p_glDiscardFramebuffer(GL_FRAMEBUFFER, s_ms_kind == MS_BLIT ? 3 : 2, at);
}

static int alloc_3d_targets(int w)
{
    int samples = s_msaa;
    s_msaa = 0;                         /* plain storage first */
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
            s_msaa = samples;
            return alloc_3d_targets(w);
        }
        if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { SLOG_E("GL: 3D framebuffer incomplete"); return 0; }
        p_glClearColor(0, 0, 0, 0);
        p_glClear(GL_COLOR_BUFFER_BIT);
    }
    for (int b = 0; b < 4; b++) s_bank_t3d[b] = -1;
    s_msaa = samples;
    if (s_msaa && !msaa_storage()) { s_msaa = 0; s_ms_max = 0; msaa_storage(); }
    SLOG_I("GL: %d 3D targets %dx%d, stencil %s", N_T3D, s_w3d, s_h3d, s_stencil == 1 ? "packed" : s_stencil == 2 ? "separate" : "none");
    return 1;
}

/* A target no GPU-owned bank refers to, for the next 3D frame. */
static int free_target(void)
{
    for (int k = 0; k < N_T3D; k++) {
        int i = g_sasr_interp ? (s_cur3d + 1 + k) % N_T3D : k, busy = 0;       /* 120 fps: the one unused for longest */
        for (int b = 0; b < 4; b++) busy |= s_bank_t3d[b] == i;
        if (g_sasr_interp) { busy |= i == s_cur3d; for (int n = s_ipic; n < s_npic; n++) busy |= i == s_pic[n]; }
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
    int pending, uvb /* s_ub is filled */, racers /* APK racers in it (hq_racer_draw.h) */; u32 nv, npoly; int nb, npr, xscale /* widening, 20.12: the width is taken at the size in use when drawn */, bloom_at /* bloom goes before this batch, the first of the 2D over the scene; -1 = none */; u32 disp3d, clear, fog_clear; float aref;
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

/* Lighting latch: the list's camera -> view-space lights, and the inverse projection. */
static const SasrGxNative *s_light_cam;
static void light_setup(const SasrGxFrame *F)
{
    s_light.on = 0; s_light_cam = NULL;
    for (u32 i = 0; i < F->nnative; i++) if (F->native[i].kind == SASR_GXN_CAMERA) s_light_cam = &F->native[i];
    const SasrGxNative *C = s_light_cam;
    if (!C || !(F->swap_param & 2u) || C->proj[0] == 0.0f || C->proj[5] == 0.0f) return;
    /* clip = view * P with w = -view z (the DS race camera); the viewport maps x' = x sx + w ox. */
    float vw = (float)(C->vp[2] - C->vp[0] + 1), vh = (float)(C->vp[3] - C->vp[1] + 1);
    float sx = vw / 256.0f, ox = (2.0f * C->vp[0] + vw) / 256.0f - 1.0f;
    float sy = vh / 192.0f, oy = (2.0f * C->vp[1] + vh) / 192.0f - 1.0f;
    s_light.view[0] = 1.0f / (sx * C->proj[0]); s_light.view[1] = (C->proj[8] - ox / sx) / C->proj[0];
    s_light.view[2] = 1.0f / (sy * C->proj[5]); s_light.view[3] = (C->proj[9] - oy / sy) / C->proj[5];
    s_light.on = sasr_light_latch(C, &s_light.f);
    s_light.level = g_sasr_light_level;
}

static void light_view_pos(const GlVtx *v, float o[3])
{
    o[0] = v->x * s_light.view[0] + v->w * s_light.view[1];
    o[1] = v->y * s_light.view[2] + v->w * s_light.view[3];
    o[2] = -v->w;
}

/* Normals of the list's lit polygons, turned to the camera, for all their vertices. Runs in the
 * draw (the game runs on); build_3d only notes the ranges. The sum of a polygon's triangle cross
 * products is its area vector, however it was cut up, so bent quads get one normal too. */
static void light_normals(void)
{
    for (int k = 0; k < s_nlrange; k++) {
        u32 first = s_lrange[k][0], end = s_lrange[k][1];
        float N[3] = { 0, 0, 0 }, p0[3] = { 0, 0, 0 };
        for (u32 i = first; i + 2 < end; i += 3) {
            float a[3], b[3], c[3];
            light_view_pos(&s_vtx[i], a); light_view_pos(&s_vtx[i + 1], b); light_view_pos(&s_vtx[i + 2], c);
            for (int j = 0; j < 3; j++) { b[j] -= a[j]; c[j] -= a[j]; }
            N[0] += b[1] * c[2] - b[2] * c[1]; N[1] += b[2] * c[0] - b[0] * c[2]; N[2] += b[0] * c[1] - b[1] * c[0];
            if (i == first) memcpy(p0, a, sizeof p0);
        }
        float l = sqrtf(N[0] * N[0] + N[1] * N[1] + N[2] * N[2]);
        l = l > 0.0f ? 127.0f / l : 0.0f;
        if (N[0] * p0[0] + N[1] * p0[1] + N[2] * p0[2] > 0.0f) l = -l;
        signed char c[4] = { (signed char)(N[0] * l), (signed char)(N[1] * l), (signed char)(N[2] * l), 0 };
        for (u32 i = first; i < end; i++) memcpy(s_nrm[i], c, 4);
    }
}

/* Authoring aid: "FRAME:X,Y;..." (FRAME -N = every N frames; output fractions 0..1, top-left origin) logs the world position
 * of the nearest opaque polygon under each point (host -lightpick). */
const char *g_sasr_glr_pick;
static void light_pick(const GlVtx *v, u32 nv)
{
    static long frame;
    extern long g_sasr_cheats_frame;
    long prev = frame;
    frame = g_sasr_cheats_frame;
    for (const char *p = g_sasr_glr_pick; p && *p; p = strchr(p, ';'), p = p ? p + 1 : p) {
        long f; float px, py, best = 1e30f, hit[3] = { 0, 0, 0 };
        if (sscanf(p, "%ld:%f,%f", &f, &px, &py) != 3) continue;
        if (f < 0) f = frame / -f * -f;            /* -N: every N frames */
        if (f <= prev || f > frame) continue;
        px = px * 2.0f - 1.0f; py = 1.0f - py * 2.0f;
        for (u32 i = 0; i + 2 < nv; i += 3) {
            const GlVtx *t = &v[i];
            if (t[0].w <= 0 || t[1].w <= 0 || t[2].w <= 0 || t[0].a < 255) continue;
            float X[3], Y[3];
            for (int k = 0; k < 3; k++) { X[k] = t[k].x / t[k].w - px; Y[k] = t[k].y / t[k].w - py; }
            float e0 = X[1] * Y[2] - X[2] * Y[1], e1 = X[2] * Y[0] - X[0] * Y[2], e2 = X[0] * Y[1] - X[1] * Y[0], sum = e0 + e1 + e2;
            if (sum == 0.0f || e0 / sum < 0 || e1 / sum < 0 || e2 / sum < 0) continue;
            float w = sum / (e0 / t[0].w + e1 / t[1].w + e2 / t[2].w);
            if (w < best) { GlVtx h = { px * w, py * w, 0, w, 0, 0, 0, 0, 0, 0 }; best = w; light_view_pos(&h, hit); }
        }
        if (best > 1e29f) { SLOG_I("pick %ld: nothing", f); continue; }
        /* world = (view - T) * R^T * 8: M's rows are the rotation / 8. */
        const float *M = s_light_cam->world_to_view;
        float d[3] = { hit[0] - M[12], hit[1] - M[13], hit[2] - M[14] }, W[3];
        for (int r = 0; r < 3; r++) W[r] = (d[0] * M[r * 4] + d[1] * M[r * 4 + 1] + d[2] * M[r * 4 + 2]) * 64.0f;
        SLOG_I("pick %ld (%.2f %.2f): world %.0f %.0f %.0f, %.0f away", f, (px + 1) / 2, (1 - py) / 2, W[0], W[1], W[2], best * 8.0f);
    }
}

/* For the shiny mode (ShinyTex, ShinyBind). */
static void *shiny_tex(u32 tex, u32 pltt, int *solid, float *su, float *sv)
{
    TexEnt *te = tc_get(tex, pltt);
    *solid = te->solid; *su = 1.0f / (16.0f * te->w); *sv = 1.0f / (16.0f * te->h);
    return te;
}
static void tex_wrap(TexEnt *te, u32 wrap);
static void shiny_bind(void *tex, u32 teximage)
{
    TexEnt *te = tex;
    p_glBindTexture(GL_TEXTURE_2D, te ? te->id : s_tex_white);
    if (te) tex_wrap(te, (teximage >> 16) & 15u);
}

static void build_3d(const SasrGxFrame *F)
{
    double t_start = now_ms();
    s_ndecal = 0; s_ndrange = 0;
    u32 disp3d = IO16(0x060);
    int textures_on = disp3d & 1u;
    s_l3.uvb = s_layout == SASR_LAYOUT_RACE && (g_sasr_glr_msaa > 1 || g_sasr_glr_aniso > 1);
    s_aniso = 0;
    if (s_layout == SASR_LAYOUT_RACE) while (s_aniso < s_aniso_max && (2 << s_aniso) <= g_sasr_glr_aniso) s_aniso++;
    g_hqd_aniso = s_aniso;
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
    s_l3.racers = hqr_latch(F);
    light_setup(F);
    /* Bloom: the game's screen-space 2D (popups, pause menu, item warnings) moves behind the scene's
     * translucent polygons, in its own order, so the glow can go between the two. It lies in front of
     * everything, so the picture without the glow stays the same. */
    g_sasr_scene_camera = g_sasr_bloom > 0;
    int bloom = g_sasr_bloom > 0 && s_light_cam != NULL, nscene = nord;
    if (bloom) {
        static u16 screen[SASR_GX_MAX_POLYS];
        int n2 = 0;
        nscene = 0;
        for (int k = 0; k < nord; k++) {
            if (F->poly[s_order[k]].flags & GXP_SCREEN) screen[n2++] = s_order[k];
            else s_order[nscene++] = s_order[k];
        }
        memcpy(s_order + nscene, screen, (size_t)n2 * sizeof screen[0]);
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
        if (s_l3.hq_model || s_l3.racers) {
            float wn = s_l3.hq_model ? hqd_near_w(s_l3.hq.proj) : hqr_near_w();
            if (wn > 0.0f && wn < wmin) wmin = wn;
        }
    }
    s_l3.hq_wmin = wbuf ? wmin : 0.0f;
    shiny_latch(F, s_l3.hq_wmin, s_stencil, shiny_tex, shiny_bind);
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
        if (s_l3.racers && !s_fog.alpha_only) hqr_fog(s_fog.col, fog_density);
    }
    /* Vertices and batches (plus one record per drawn polygon, for UI snapshots). */
    u32 nv = 0;
    int nb = 0, npr = 0, scene_end = -1;
    s_nlrange = 0;
    for (int k = 0; k < nord; k++) {
        const SasrGxPoly *P = &F->poly[s_order[k]];
        if (bloom && scene_end < 0 && k >= nscene) scene_end = nb;
        u32 attr = P->attr, mode = (attr >> 4) & 3u, alpha = (attr >> 16) & 31u;
        if (mode == 3 || alpha == 0) continue;            /* shadow volumes, wireframe: not yet */
        if ((P->flags & skip_flags) || (P->rep && hqr_live(P->rep - 1u))) continue;
        if ((P->flags & GXP_DROP_SHADOW) && shiny_replaces_drop_shadow(F->vtx[P->first].w)) continue;
        u32 fmt = (P->tex >> 26) & 7u;
        TexEnt *te = (textures_on && fmt) ? tc_get(P->tex, P->pltt) : NULL;
        u32 trans = (P->flags & GXP_TRANSLUCENT) ? 1u : 0u;
        u32 zw = !trans || ((attr >> 11) & 1u) ? 1u : (alpha == 31 && (fmt == 1 || fmt == 6)) ? (u32)ZW_OPAQUE_PIXELS : 0u;
        Batch cur = { nv, 0, te, (P->tex >> 16) & 15u, mode, trans, zw, (attr >> 14) & 1u, trans ? (attr >> 24) & 63u : 0u,
                      fog_on ? (attr >> 15) & 1u : 0u,
                      /* Lit: scene geometry. Not the screen-space 2D, nor glows, smoke and other
                       * effects (translucent, A3I5 / A5I3 textures) nor boost flames, which give light themselves. */
                      s_light.on && s_bench_lv && !(P->flags & (GXP_SCREEN | GXP_GLOW)) && !(trans && (fmt == 1 || fmt == 6)), P->flags & GXP_CASTER };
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
                Batch dec = { (u32)s_ndecal++, 0, te, cur.wrap, BATCH_DECAL, 1u, 0u, 0u, 0u, 0u, 0u, 0u };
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
        if (cur.lit) { s_lrange[s_nlrange][0] = cur.first; s_lrange[s_nlrange++][1] = nv; }
        cur.count = nv - cur.first;
        if (s_l3.uvb) poly_uv_bounds(cur.first, nv, te);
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
            last->lit == cur.lit && last->caster == cur.caster && nb != scene_end &&
            last->first + last->count == cur.first)
            last->count += cur.count;
        else
            s_batch[nb++] = cur;
    }
    s_l3.bloom_at = !bloom ? -1 : scene_end < 0 ? nb : scene_end;

    if (g_sasr_glr_pick && s_light.on) light_pick(s_vtx, nv);
    s_l3.pending = 1;
    s_l3.nv = nv; s_l3.npoly = F->npoly; s_l3.nb = nb; s_l3.npr = npr; s_l3.disp3d = disp3d;
    s_l3.xscale = F->xscale;
    s_l3.aref = (disp3d & 4u) ? ((float)(IO16(0x340) & 31u) + 0.5f) / 31.0f : 0.5f / 31.0f;
    s_l3.clear = fog_on ? s_l3.fog_clear : IO32(0x350);
    s_build_ms = now_ms() - t_start;
    s_st.ms[T_BUILD3D] += s_build_ms;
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

/* The list's vertices: upload into the next buffer of the ring; its slot; attributes 0-2. */
static int list_vbo(void) { return (s_vbo_next + N_VBO - 1) % N_VBO; }
static void list_attribs(void)
{
    p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo[list_vbo()]);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1); p_glEnableVertexAttribArray(2);
    p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GlVtx), (const void *)offsetof(GlVtx, x));
    p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GlVtx), (const void *)offsetof(GlVtx, r));
    p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(GlVtx), (const void *)offsetof(GlVtx, s));
    if (!s_uvb_live) return;
    p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo_ub[list_vbo()]);
    p_glEnableVertexAttribArray(4);
    p_glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof s_ub[0], (const void *)0);
}
/* Before a pass with its own vertices: the list's attributes 3 and 4 off (list_attribs, lit_normals_attrib: on again). */
static void list_extras_off(void)
{
    if (s_lit_live) p_glDisableVertexAttribArray(3);
    if (s_uvb_live) p_glDisableVertexAttribArray(4);
}
static void list_upload(u32 nv)
{
    p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo[s_vbo_next]);
    s_vbo_next = (s_vbo_next + 1) % N_VBO;
    p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nv * sizeof(GlVtx)), s_vtx, GL_STREAM_DRAW);
    list_attribs();
}

/* The light buffer only needs textures for their holes: solid batches use a program without one, and
 * those that follow each other are drawn together. All of them go first: changing the program costs
 * the Shield's driver about 0.06 ms (mixed: 25 calls took 1.9 ms, 70 calls with one program 0.5). */
static int lb_solid(const Batch *B) { return !B->tex || B->tex->solid || B->mode == 1; }
static void lb_draw(int nb, float aref)
{
    int holes = 0;
    for (int b = 0; b < nb && !s_batch[b].trans;) {
        Batch B = s_batch[b++];
        if (!lb_solid(&B)) { holes = 1; continue; }
        while (b < nb && !s_batch[b].trans && lb_solid(&s_batch[b]) && s_batch[b].lit == B.lit && s_batch[b].fog == B.fog &&
               s_batch[b].zequal == B.zequal && s_batch[b].zwrite == B.zwrite && s_batch[b].first == B.first + B.count)
            B.count += s_batch[b++].count;
        p3_use(P3_TOON, 1);
        if (s_fog_live) fog_batch(P3_TOON, 1, &B);
        lb_mask(P3_TOON, B.lit);
        draw_batch(&B, 0.0f, 0.0f, aref);
        s_bench_cpu[2]++;
    }
    for (int b = 0; holes && b < nb && !s_batch[b].trans; b++)
        if (!lb_solid(&s_batch[b])) { p3_batch(&s_batch[b], 0, aref); s_bench_cpu[2]++; }
}

/* The APK track's and racers' opaque or blended parts, lit as level asks: the racers in front of the
 * track, their see-through parts over the track's. */
static int hq_pass(int track, int translucent, int var)
{
    HqdLight L = { var, &s_light.f, NULL, { 0, 0 } };
    int n = 0;
    if (!translucent) n += hqr_draw(0, s_l3.hq_wmin, var ? &L : NULL);
    if (track) n += hqd_draw(&s_l3.hq, translucent, s_l3.hq_wmin, var ? &L : NULL);
    if (translucent) n += hqr_draw(1, s_l3.hq_wmin, var ? &L : NULL);
    return n;
}

/* LOW, before the scene: uploads the list and draws the opaque scene into the light buffer. */
static int light_buffer(u32 nv, int nb, int used_w, float aref, SasrForestModel *hq)
{
    if (!lb_ready()) { list_upload(nv); return 0; }
    int div = lb_div();
    s_lb.used_w = (used_w + div - 1) / div; s_lb.used_h = (s_h3d + div - 1) / div;
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_lb.fbo);
    p_glViewport(0, 0, s_lb.used_w, s_lb.used_h);
    p_glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    p_glDepthMask(GL_TRUE);
    p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    if (hq || s_l3.racers) {
        hqd_use(hq);
        p_glEnable(GL_DEPTH_TEST);
        p_glDepthMask(GL_TRUE);
        hq_pass(hq != NULL, 0, HQD_LIT_BUFFER);
        p_glDepthMask(GL_TRUE);
    }
    list_upload(nv);
    p3_begin(0.0f, 0.0f);
    fog_begin();
    lit_begin(LV_BUFFER, nv, list_vbo());
    p_glEnable(GL_DEPTH_TEST);
    p_glDisable(GL_BLEND);
    double t0 = now_ms();
    if (s_bench_old || (g_sasr_glr_exp & 0x10000000)) {
        for (int b = 0; b < nb && !s_batch[b].trans; b++) { p3_batch(&s_batch[b], 0, aref); s_bench_cpu[2]++; }
    } else lb_draw(nb, aref);
    s_bench_cpu[1] += now_ms() - t0;
    p_glDisable(GL_DEPTH_TEST);
    p_glDisableVertexAttribArray(3);
    p_glActiveTexture(GL_TEXTURE3);
    p_glBindTexture(GL_TEXTURE_2D, s_lb.tex);
    p_glActiveTexture(GL_TEXTURE0);
    return 1;
}

static void draw_quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1);

/* LOW, after the opaque scene: lights the picture in the bound target. */
static void light_apply(const Target3D *T)
{
    int used_w = T->used_w;
    const SasrLightFrame *F = &s_light.f;
    p_glUseProgram(s_lb.prog);
    p_glUniform4f(s_lb.amb, F->ambient[0], F->ambient[1], F->ambient[2], F->steps);
    p_glUniform3f(s_lb.keep, F->keep[0], F->keep[1], F->keep[2]);
    float lu = (float)s_lb.used_w / (float)s_lb.w, lv = (float)s_lb.used_h / (float)s_lb.h;
    if (!s_lb.fetch) p_glUniform4f(s_lb.pics, (float)used_w / (float)s_w3d / lu, 1.0f / lv, 0.0f, 0.0f);
    if (!s_lb.fetch) {
        p_glBindTexture(GL_TEXTURE_2D, s_lb.copy);
        scene_resolve(T);
        p_glBindFramebuffer(GL_FRAMEBUFFER, T->fbo);
        p_glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, used_w, s_h3d);
        p_glBindFramebuffer(GL_FRAMEBUFFER, scene_fbo(T));
    }
    if (s_uvb_live) p_glDisableVertexAttribArray(4);
    p_glDisable(GL_DEPTH_TEST);
    p_glDepthMask(GL_FALSE);
    p_glDisable(GL_BLEND);
    draw_quad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, lv, lu, 0.0f);     /* v_uv = light buffer coordinates */
    p_glEnable(GL_DEPTH_TEST);
    s_p3_cur = -1;
    list_attribs();
}

/* link() for a fragment shader that uses derivatives (DERIV defined); 0 where the GPU has none. */
static GLuint link_deriv(const char *vs, const char *fs, const char *const *attribs, int nattr)
{
    const char *ext = (const char *)p_glGetString(GL_EXTENSIONS);
    if (s_cfg.gles && !(ext && strstr(ext, "GL_OES_standard_derivatives"))) return 0;
    s_fs_pre = s_cfg.gles ? "#version 100\n#extension GL_OES_standard_derivatives : require\nprecision mediump float;\n"
                            "#ifdef GL_FRAGMENT_PRECISION_HIGH\n#define HP highp\n#else\n#define HP mediump\n#endif\n#define DERIV\n"
                          : "#version 120\n#define lowp\n#define mediump\n#define highp\n#define HP\n#define DERIV\n";
    GLuint p = link(vs, fs, attribs, nattr);
    s_fs_pre = NULL;
    return p;
}

/* The list's own GL state after a pass of the shiny mode or the bloom. */
static void shiny_restore(void)
{
    s_p3_cur = -1;
    list_attribs();
    if (s_lit_live) lit_normals_attrib(list_vbo());
    p_glActiveTexture(GL_TEXTURE0);
    p_glEnable(GL_DEPTH_TEST);
    blend_3d();
}

/* What a shadow of the map can fall on: the opaque scene's triangles, nothing but positions, in one draw. */
static u32 s_recv_nb;
static GLuint s_recv_vbo[N_VBO];
static int s_recv_hq;
static float s_recv[MAX_GL_VTX][4];
#define RECV_BANDS 8                        /* of the picture's height: where the far program begins for a triangle; the last: nowhere */
static void shadow_receivers(const float rows[17], int distant)
{
    static u32 first[RECV_BANDS + 2];
    static u8 band[MAX_GL_VTX / 3];
    static u32 from[MAX_GL_VTX / 3];
    if (!distant) {
        u32 n = 0, at[RECV_BANDS + 1];
        memset(first, 0, sizeof first);
        for (u32 b = 0; b < s_recv_nb && !s_batch[b].trans; b++) {
            const Batch *B = &s_batch[b];
            if (B->caster) continue;
            for (u32 i = B->first; i + 3 <= B->first + B->count; i += 3) {
                float lo[3], hi[3], v[3][4];
                for (int r = 0; r < 3; r++) {
                    const float *R = rows + 4 * r;
                    float q[3];
                    for (u32 k = 0; k < 3; k++) q[k] = R[0] * s_vtx[i + k].x + R[1] * s_vtx[i + k].y + R[2] * s_vtx[i + k].w + R[3];
                    lo[r] = q[0] < q[1] ? q[0] : q[1]; if (q[2] < lo[r]) lo[r] = q[2];
                    hi[r] = q[0] > q[1] ? q[0] : q[1]; if (q[2] > hi[r]) hi[r] = q[2];
                }
                if (!shiny_reaches(lo, hi)) continue;
                for (u32 k = 0; k < 3; k++) memcpy(v[k], &s_vtx[i + k].x, sizeof v[k]);
                float y = (shiny_far((const float (*)[4])v, rows) * 0.5f + 0.5f) * RECV_BANDS;
                from[n] = i;
                band[n] = (u8)(y <= 0.0f ? 0 : y >= RECV_BANDS ? RECV_BANDS : (int)y);
                first[band[n++] + 1] += 3;
            }
        }
        for (int b = 0; b <= RECV_BANDS; b++) { at[b] = first[b]; first[b + 1] += first[b]; }
        for (u32 i = 0; i < n; i++) for (u32 k = 0; k < 3; k++) memcpy(s_recv[at[band[i]]++], &s_vtx[from[i] + k].x, sizeof s_recv[0]);
        if (n) {
            p_glBindBuffer(GL_ARRAY_BUFFER, s_recv_vbo[list_vbo()]);
            p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(3u * n * sizeof s_recv[0]), s_recv, GL_STREAM_DRAW);
        }
    }
    if (first[RECV_BANDS + 1]) {
        p_glBindBuffer(GL_ARRAY_BUFFER, s_recv_vbo[list_vbo()]);
        p_glEnableVertexAttribArray(0); p_glDisableVertexAttribArray(1); p_glDisableVertexAttribArray(2);
        p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof s_recv[0], (const void *)0);
        p_glEnable(GL_SCISSOR_TEST);
        for (int b = distant ? 0 : 1; b <= RECV_BANDS - distant; b++) {
            int y = s_h3d * b / RECV_BANDS;
            if (first[b + 1] == first[b]) continue;
            p_glScissor(0, distant ? y : 0, s_w3d, distant ? s_h3d - y : y);
            p_glDrawArrays(GL_TRIANGLES, (GLint)first[b], (GLsizei)(first[b + 1] - first[b]));
        }
        p_glDisable(GL_SCISSOR_TEST);
    }
    if (s_recv_hq) { HqdLight L = { distant ? HQD_SHADOW_FAR : HQD_SHADOW, NULL, rows, { s_w3d, s_h3d } }; hqd_draw(&s_l3.hq, 0, s_l3.hq_wmin, &L); }
}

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
    int nb = s_l3.nb, want_w = width_3d(s_l3.xscale);
    if (s_h3d != s_base_h) {
        /* 3D size changed (res3d_latch): at least the 16:9 width, as at start, so widening does not remake them again. */
        int w = width_3d(wide_factor(16, 9));
        alloc_3d_targets(want_w > w ? want_w : w);
    } else if (want_w > s_w3d) alloc_3d_targets(want_w);
    const Target3D *shown = &s_t3d[s_cur3d];
    s_cur3d = free_target();
    Target3D *T = &s_t3d[s_cur3d];
    T->used_w = want_w;
    float aref = s_l3.aref;
    snapshot(&T->snap, nv, s_l3.npr, disp3d, aref);
    /* The UI layout draws kept lists straight into the output: the target image is not shown, so
     * it is neither cleared nor drawn. (A frame that falls back to another layout shows the next
     * list drawn normally.) */
    if (s_layout == SASR_LAYOUT_UI && T->snap.valid) { s_st.ms[T_DRAW3D] += now_ms() - t_built; return; }
    msaa_update();
    /* Shiny mode reflects the last picture: read before its target is cleared. */
    int shiny = nb && shiny_on();
    if (shiny) { shiny_env(shown->tex, (float)shown->used_w / (float)s_w3d); shiny_map(); }
    int level = nb ? lit_level() : 0;
    double t_lb = s_bench_time ? now_ms() : 0.0;
    if (level == SASR_LIGHT_LOW && !light_buffer(nv, nb, T->used_w, aref, s_l3.hq_model)) level = 0;
    if (s_bench_time) { p_glFinish(); s_bench_part[0] += now_ms() - t_lb; }
    p_glBindFramebuffer(GL_FRAMEBUFFER, scene_fbo(T));
    p_glViewport(0, 0, T->used_w, s_h3d);
    u32 cc = s_l3.clear;
    p_glClearColor((float)(cc & 31u) / 31.0f, (float)((cc >> 5) & 31u) / 31.0f, (float)((cc >> 10) & 31u) / 31.0f,
                   (float)((cc >> 16) & 31u) / 31.0f);
    p_glDepthMask(GL_TRUE);
    if (s_stencil) { p_glStencilMask(0xFFu); p_glClearStencil(0); }
    p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | (s_stencil ? GL_STENCIL_BUFFER_BIT : 0u));
    SasrForestModel *hq = s_l3.hq_model;
    s_l3.hq_model = NULL;
    int apk = hq || s_l3.racers;
    if (!nb && !apk) { scene_end(T); s_st.ms[T_DRAW3D] += now_ms() - t_built; return; }
    int hq_trans_done = !apk;
    if (apk) {
        /* HQ track and racers: the opaque parts first, the blended parts before the list's translucent ones. */
        hqd_use(hq);
        p_glEnable(GL_DEPTH_TEST);
        hq_pass(hq != NULL, 0, level == SASR_LIGHT_HIGH ? HQD_LIT_PIXEL : HQD_LIT_NONE);
        p_glDisable(GL_DEPTH_TEST);
        p_glDepthMask(GL_TRUE);
        s_p3_cur = -1;
    }

    s_st.frames3d++; s_st.polys += s_l3.npoly; s_st.batches += (u32)nb;
    upload_toon();
    s_uvb_live = s_l3.uvb && uvb_ready();
    if (s_uvb_live) {
        /* In the ring slot the vertices have, or are about to get. */
        int slot = level == SASR_LIGHT_LOW ? list_vbo() : s_vbo_next;
        if (!s_vbo_ub[0]) p_glGenBuffers(N_VBO, s_vbo_ub);
        p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo_ub[slot]);
        p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nv * sizeof s_ub[0]), s_ub, GL_STREAM_DRAW);
    }
    if (level != SASR_LIGHT_LOW) list_upload(nv);
    else if (apk || s_uvb_live) list_attribs();                   /* uploaded for the light buffer; the HQ models have their own attributes */
    p3_begin(0.0f, 0.0f);
    fog_begin();
    if (level == SASR_LIGHT_HIGH) lit_begin(LV_PIXEL, nv, list_vbo());
    p_glEnable(GL_DEPTH_TEST);
    blend_3d();
    int blending = (disp3d & 8u) != 0, relit = 0;
    int idrule = s_stencil && !(g_sasr_glr_exp & 65536);
    int shade = shiny, shine = shiny;
    s_recv_nb = (u32)nb; s_recv_hq = hq != NULL;
    for (int b = 0; b <= nb; b++) {
        int opaque_done = b == nb || s_batch[b].trans || b == s_l3.bloom_at;
        if (shade && opaque_done) {
            /* Shiny mode: the opaque scene is complete, its shadows; light and glass go over them. */
            shade = 0;
            list_extras_off();
            shiny_shadows(T->used_w, s_h3d, shadow_receivers);
            shiny_restore();
        }
        if (level == SASR_LIGHT_LOW && !relit && opaque_done) {
            /* The opaque scene is complete: light it, then the translucent polygons on top. */
            relit = 1;
            if (s_bench_time) { p_glFinish(); t_lb = now_ms(); }
            light_apply(T);
            if (s_bench_time) { p_glFinish(); s_bench_part[1] += now_ms() - t_lb; }
            lit_begin(LV_SAMPLE, nv, list_vbo());
        }
        if (!hq_trans_done && opaque_done) {
            hq_trans_done = 1;
            if (s_stencil_live) { p_glDisable(GL_STENCIL_TEST); s_stencil_live = 0; }
            list_extras_off();
            int hq_drew = hq_pass(hq != NULL, 1, level == SASR_LIGHT_HIGH ? HQD_LIT_PIXEL : level == SASR_LIGHT_LOW ? HQD_LIT_SAMPLE : HQD_LIT_NONE);
            blend_3d();                 /* hqd_draw leaves the default blend function */
            if (hq_drew || s_uvb_live) {
                s_p3_cur = -1;
                list_attribs();
                if (s_lit_live) lit_normals_attrib(list_vbo());     /* hqd_draw used attribute 3 */
            }
        }
        if (shine && opaque_done) {
            shine = 0;
            list_extras_off();
            shiny_shine();
            shiny_restore();
        }
        if (b == s_l3.bloom_at) {
            if (s_stencil_live) { p_glDisable(GL_STENCIL_TEST); s_stencil_live = 0; }
            list_extras_off();
            /* Half as strong by daylight, where most of the picture is bright, full on dark scenes. */
            const float *amb = s_light.f.ambient;
            float top = level ? fmaxf(amb[0], fmaxf(amb[1], amb[2])) : 1.0f;
            scene_resolve(T);
            bloom_draw(scene_fbo(T), T->tex, T->used_w, s_w3d, s_h3d, 1.0f - 0.55f * fmaxf(0.0f, fminf(1.0f, (top - 0.65f) / 0.35f)));
            shiny_restore();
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
    if (level) p_glDisableVertexAttribArray(3);
    if (s_uvb_live) p_glDisableVertexAttribArray(4);
    s_lit_live = s_uvb_live = 0;
    scene_end(T);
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
    g_sasr_interp = race && sasr_glr_interp_on() && !g_sasr_light_bench;
    g_sasr_half_rate = race && g_sasr_glr_want30 && !g_sasr_light_bench;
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
    if (g_sasr_video_anchor_watch) {   /* debug (host -anchorwatch): the shift changes */
        static float pl = -1.0f, pr = -1.0f;
        if (*il != pl || *ir != pr)
            SLOG_I("anchorwatch f%ld cutout shift left %.4f right %.4f (rows L %d..%d R %d..%d)", g_sasr_video_anchor_frame,
                   *il, *ir, sp->anc_y0[SASR_ANCHOR_LEFT], sp->anc_y1[SASR_ANCHOR_LEFT],
                   sp->anc_y0[SASR_ANCHOR_RIGHT], sp->anc_y1[SASR_ANCHOR_RIGHT]);
        pl = *il; pr = *ir;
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
            Batch cur = { nv, R->count, R->tex, R->wrap, R->mode, R->trans, R->zwrite, R->zequal, 0u, 0u, 0u, 0u };   /* the UI layout draws without the ID rule */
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
static int s_second;
static void compose_issue(int W, int H)
{
    s_compose_t0 = now_ms();
    if (!s_pres_begun || s_begun_w != W || s_begun_h != H) { s_pres_begun = 0; begin_present(W, H); }
    s_pres_begun = 0;
    s_pres_last = s_pres_cur;
    if (!s_second) s_issue_stamp++;             /* the further pictures show the same 2D layers */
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
    s_npic = s_ipic = s_direct = 0;
    res3d_latch();
    ui_layout_latch();
    memcpy(s_toon_lat, &g_io[0x380], sizeof s_toon_lat);
    /* The 3D list swapped in at this VBlank (drawn after the composite, which still shows the
     * previous list's target, like the DS). Built before the 2D decisions: a texture cache flush
     * here invalidates kept lists, and the decisions must see that. */
    const SasrGxFrame *F = sasr_gx_render_frame();
    if (F != s_last_frame || F->frame_no != s_last_frame_no) {
        /* 120 fps: the lists in between, drawn while the game is stopped (their textures are the guest's
         * now, and the builder's buffers are needed for the next one); the last one can wait for its turn. */
        int race = g_sasr_interp && s_layout == SASR_LAYOUT_RACE, whole = 0;
        int n = race && s_last_frame && !__atomic_load_n(&g_sasr_glr_late, __ATOMIC_RELAXED) ? sasr_gx_mid_count(s_last_frame_no, F->frame_no) : 0;
        for (int i = 0; i < n; i++) whole |= !sasr_gx_mid_frame(i);
        if (whole && !s_real3d) n = 0;
        s_last_frame = F;
        s_last_frame_no = F->frame_no;
        int shown = s_cur3d;
        for (int i = 0; i < n; i++) {
            const SasrGxFrame *M = sasr_gx_mid_frame(i);
            int t = shown;
            if (M) {
                build_3d(M);
                t = -1;
                if (i == 0 || whole || i < n - 1) { draw_3d(); t = s_cur3d; }
            }
            s_pic[i] = t;
            s_npic = i + 1;
        }
        if (n) {
            s_cur3d = s_pic[0];
            if (whole) build_3d(F);             /* drawn after the last picture, for the next step */
            s_real3d = whole;
        } else {
            build_3d(F);
            /* 30 fps: a picture shows the list that is ready at its VBlank. One picture later, like the DS at 60,
             * would be two more steps between the buttons and the screen. */
            if (g_sasr_half_rate) s_direct = s_real3d = 1;
            /* No list of the game to show (the last step showed only ones in between): this one, a step early.
             * Races stay with that (camera cut, behind schedule) until there are pictures in between again. */
            if (!s_real3d) { draw_3d(); s_real3d = !race; }
        }
    }
    compose_latch(out_w, out_h);
    if (s_npic && s_layout != SASR_LAYOUT_RACE) {
        s_npic = 0;
        if (!s_real3d) s_l3.pending = 0;
    }
    s_st.ms[T_TOTAL] += now_ms() - t0;
}

int g_sasr_light_bench;
#define BENCH_LISTS (g_sasr_light_bench == 2 ? 1300u : 4400u)     /* 4400 = about one lap of Turbine Loop */
#define BENCH_BLOCK 300

/* g_sasr_light_bench 3: the ways of drawing LOW against each other. Every 4th list is drawn in each
 * way, timed; then normal play in turns, as below. */
static void bench_low(void)
{
    static const struct { const char *name; int lv, div, old; } V[] = {
        { "off", 0, 0, 0 }, { "1/4 old", 1, 4, 1 }, { "1/4", 1, 4, 0 }, { "1/6", 1, 6, 0 }, { "1/8", 1, 8, 0 } };
    enum { NV = 5, LISTS = 3200, BLOCK = 60, LOG = 10 };   /* short turns: every way sees the whole track */
    static double sum[NV], cpu[NV][3], play[NV], last;
    static u32 lists, n, frames[NV], late[NV];
    int lit = s_l3.pending && s_light.on, v = NV - 1, timed = 0;
    double now = now_ms();
    if (lit) lists++;
    if (lists > LISTS) {
        u32 k = (lists - LISTS - 1) % (NV * BLOCK * LOG), in = k % BLOCK;
        v = (int)(k / BLOCK % NV);
        if (lit && in >= 10 && last > 0.0) { frames[v]++; play[v] += now - last; if (now - last > 25.0) late[v]++; }
        last = lit ? now : 0.0;
        if (lit && k == NV * BLOCK * LOG - 1)
            for (int i = 0; i < NV; i++)
                SLOG_I("lightbench: normal play, %-7s %.2f ms per frame, %u late of %u", V[i].name, play[i] / frames[i], late[i], frames[i]);
    } else if (lit && lists > 60 && lists % 4 == 0) timed = 1;
    for (int p = timed ? -1 : NV; p <= NV; p++) {    /* -1: warm-up; NV: the picture that is shown */
        int i = !timed ? v : p < 0 ? 2 : p == NV ? NV - 1 : (int)(((u32)p + n) % NV);
        if (timed) s_l3.pending = 1;
        s_bench_lv = V[i].lv; s_bench_div = V[i].div; s_bench_old = V[i].old;
        if (!timed) { draw_3d(); break; }
        p_glFinish();
        memset(s_bench_cpu, 0, sizeof s_bench_cpu);
        double t0 = now_ms();
        draw_3d();
        p_glFinish();
        if (p < 0 || p == NV) continue;
        sum[i] += now_ms() - t0;
        for (int c = 0; c < 3; c++) cpu[i][c] += s_bench_cpu[c];
    }
    s_bench_lv = -1; s_bench_div = s_bench_old = 0;
    if (timed && ++n % 100 == 0)
        for (int i = 0; i < NV; i++)
            SLOG_I("lightbench: 3D pass %-7s %.2f ms incl. GPU (CPU: normals %.2f, light buffer draws %.2f, %.0f calls), %u lists", V[i].name,
                   sum[i] / n, cpu[i][0] / n, cpu[i][1] / n, cpu[i][2] / n, n);
}

/* Draws the pending list off / low / high, timed (g_sasr_light_bench). HIGH comes last, so the
 * picture shown is steady; off and low swap places every list, after an untimed warm-up pass. */
static void bench_draw(void)
{
    if (g_sasr_light_bench == 3) { bench_low(); return; }
    static const char *const nm[3] = { "off", "low", "high" };
    int nlv = g_sasr_light_bench == 2 ? 2 : 3;      /* 2: without HIGH, for GPUs it is too heavy for */
    static double sum[3], late_ms[3], last;
    static float worst[3];
    static u32 lists, n, frames[3], late[3];
    int lit = s_l3.pending && s_light.on;
    double now = now_ms();
    if (lists >= BENCH_LISTS) {
        /* Normal drawing: time between frames at each level (the first 30 of a block settle). */
        static double build[3];
        u32 k = (lists - BENCH_LISTS) % BENCH_BLOCK;
        int lv = (int)((lists - BENCH_LISTS) / BENCH_BLOCK) % nlv;
        s_bench_lv = lv;
        if (lit && k >= 30 && last > 0.0) {
            frames[lv]++; late_ms[lv] += now - last; build[lv] += s_build_ms;
            if (now - last > 25.0) late[lv]++;
        }
        last = lit ? now : 0.0;
        if (lit && k == 0) SLOG_I("lightbench: block %s", nm[lv]);
        if (lit && ++lists && (lists - BENCH_LISTS) % ((u32)nlv * BENCH_BLOCK) == 0)
            for (int i = 0; i < nlv; i++)
                SLOG_I("lightbench: normal play, %-4s %.2f ms per frame, %u late of %u, CPU list build %.2f ms", nm[i],
                       late_ms[i] / (frames[i] ? frames[i] : 1), late[i], frames[i], build[i] / (frames[i] ? frames[i] : 1));
        draw_3d();
        return;
    }
    if (!lit) { draw_3d(); return; }
    int order[4] = { 1, lists & 1 ? 1 : 0, lists & 1 ? 0 : 1, 2 };
    for (int p = 0; p < 4; p++) {
        int lv = order[p];
        if (lv >= nlv) break;
        s_l3.pending = 1;
        s_bench_lv = lv;
        s_bench_time = !p && lists >= 60;           /* the warm-up pass (LOW) */
        p_glFinish();
        double t0 = now_ms();
        draw_3d();
        s_bench_time = 0;
        p_glFinish();
        float ms = (float)(now_ms() - t0);
        if (!p || lists < 60) continue;             /* warm-up; the first lists also build programs */
        sum[lv] += ms;
        if (ms > worst[lv]) worst[lv] = ms;
    }
    s_bench_lv = -1;
    if (lists >= 60) n++;
    if (++lists % 440 == 0) SLOG_I("lightbench: 3D pass ms incl. GPU, mean (worst): off %.2f (%.1f) low %.2f (%.1f) high %.2f (%.1f), %u lists; low's light buffer %.2f, applying it %.2f",
                                   sum[0] / n, worst[0], sum[1] / n, worst[1], sum[2] / n, worst[2], n, s_bench_part[0] / n, s_bench_part[1] / n);
}

void sasr_glr_issue(int out_w, int out_h)
{
    double t0 = now_ms();
    if (g_sasr_glr_exp & 1) { p_glFinish(); t0 = now_ms(); }
    if (s_direct) draw_3d();
    compose_issue(out_w, out_h);
    if (g_sasr_glr_exp & 1) p_glFinish();
    s_st.ms[T_COMPOSE] += now_ms() - t0;
    s_ipic = 1;
    if (s_ipic < s_npic) { }                    /* what is left to draw goes with the further pictures */
    else if (g_sasr_light_bench) bench_draw(); else draw_3d();
    s_st.ms[T_ISSUE] += now_ms() - t0;
}

void sasr_glr_issue_second(int out_w, int out_h)
{
    if (s_ipic >= s_npic) return;
    double t0 = now_ms();
    if (s_pic[s_ipic] < 0) draw_3d(); else s_cur3d = s_pic[s_ipic];
    double t1 = now_ms();
    s_second = 1;
    compose_issue(out_w, out_h);
    s_second = 0;
    s_st.ms[T_COMPOSE] += now_ms() - t1;
    if (++s_ipic == s_npic) draw_3d();          /* the new list, when the next step shows it itself */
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
    msaa_init();
    s_base_h = s_full_h = s_cfg.lines > 0 ? s_cfg.lines : 192 * s_cfg.scale;
    s_base_w = (s_base_h * 4 + 2) / 3;
    s_res_div = 1;
    res3d_latch();      /* the saved setting, before the targets are first made */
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
    memset(s_lit_ok, 0, sizeof s_lit_ok); memset(&s_lb, 0, sizeof s_lb); s_vbo_nrm[0] = 0; s_vbo_ub[0] = 0; s_uvb_ok = 0;     /* scene lighting: rebuilt on first use */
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
    shiny_init(link, link_deriv);
    bloom_init(link);
    if (!hqd_init(link, VS_VLIGHT, FS_LIT_DECL, FS_LIT)) SLOG_W("GL: HQ track program failed: DS tracks only");
    if (!hqr_init(link, VS_VLIGHT, FS_LIT_DECL, FS_LIT)) SLOG_W("GL: HQ racer program failed: DS racers only");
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
    p_glGenBuffers(N_VBO, s_recv_vbo);
    ui_layout_init();
    ui_panels_init(s_p3[P3_TOON].p, s_p3[P3_TOON].cfg, s_p3[P3_TOON].br);
    race_minimap_init(s_p3[P3_TOON].p, s_p3[P3_TOON].cfg, s_p3[P3_TOON].br);
    touch_overlay_init(s_p3[P3_TOON].p, s_p3[P3_TOON].cfg, s_p3[P3_TOON].br);
    if (!edges_init()) SLOG_W("GL: DUAL edge colour unavailable (neutral bezel)");

    /* 3D target: wide enough for 16:9 from the start (reallocated if a wider frame comes). */
    if (!alloc_3d_targets(width_3d(wide_factor(16, 9)))) return 0;
    s_cur3d = 0; s_npic = s_ipic = 0;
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
