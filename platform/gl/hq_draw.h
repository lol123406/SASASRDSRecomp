/* HQ track drawing for the GL renderer: the APK Forest model (sasr/forest.h) a SASR_GXN_TRACK
 * native draw asks for, drawn into the 3D target with the game's camera (sasr/hq_track.h). */
#ifndef SASR_HQ_DRAW_H
#define SASR_HQ_DRAW_H

#include "sasr_gl.h"
#include "sasr/gx.h"
#include "sasr/forest.h"
#include "sasr/scene_light.h"

typedef GLuint (*HqdLinkFn)(const char *vs, const char *fs, const char *const *attribs, int nattr);

/* Scene lighting of a pass, the variants of the 3D batches (gl_renderer.c, "Scene lighting"): per
 * pixel, into the light buffer, or (blended parts in LOW) per vertex. */
enum { HQD_LIT_NONE, HQD_LIT_PIXEL, HQD_LIT_BUFFER, HQD_LIT_SAMPLE,
       HQD_SHADOW /* not lighting: darkens what lies in the shadow map (shiny_draw.h) */,
       HQD_SHADOW_FAR /* averaged */, HQD_LIT_COUNT };
#define HQD_LIGHTS SASR_LIGHT_MAX
typedef struct { int var; const SasrLightFrame *f; const float *rows; /* SHADOW: 3 x 4, clip x, y, w, 1 -> v_sh; its colour; see shiny_draw.h */ int size[2]; /* and the picture's */ } HqdLight;

/* Compiles the program (attributes 0/1/2/3 = position, colour, texcoord, normal, as the 3D batches).
 * lit_vs, lit_decl, lit_body: the lighting's shader text (kept, not copied). */
int hqd_init(HqdLinkFn link, const char *lit_vs, const char *lit_decl, const char *lit_body);
/* Makes m the uploaded model (uploads when its generation is new; keeps its own reference). */
void hqd_use(SasrForestModel *m);
/* Draws the opaque (translucent = 0) or blended (1) primitives of the uploaded model for native
 * draw n. Leaves: program 0 bound, ARRAY/ELEMENT buffers unbound, culling off, colour mask all on,
 * blend function SRC_ALPHA / ONE_MINUS_SRC_ALPHA, blending off. wmin > 0: the list is w-buffered
 * (depth = w - 2 wmin, as the 3D batches; gl_renderer.c build_3d). Unlike the DS polygons (clipped
 * by gx.c) the model is not clipped beforehand: depth must stay linear in w so the GPU's clipping
 * interpolates it right, which also clips the model at w = wmin. Returns primitives drawn. */
/* The w of the projection's near plane (> 0), or 0 when it has none (not a perspective one). */
float hqd_near_w(const float proj[16]);
/* L: scene lighting, NULL = none. */
int hqd_draw(const SasrGxNative *n, int translucent, float wmin, const HqdLight *L);
/* Uploads a model's textures into tex[ntex] (names made here), wrap[ntex] = what hqd_bind needs; returns
 * the texels. hqd_bind binds one with its wrap mode (SasrFoPrim.wrap). */
extern int g_hqd_aniso;         /* anisotropic filter of the textures, 0..4 = off, 2x .. 16x */
u32 hqd_textures(const SasrForestModel *m, GLuint *tex, u8 *wrap);
void hqd_bind(const GLuint *tex, u8 *set, int i, u32 wrap);
/* Drops the GL objects (context loss) or the model (track left). */
void hqd_reset(void);

#endif
