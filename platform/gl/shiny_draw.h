/* Shiny mode, renderer side (sasr/shiny.h, docs/SHINY_MODE.md). Called by gl_renderer.c around its
 * drawing of a race list; every pass works from the list's whole meshes (SasrGxMeshObj), its own
 * programs and buffers. The passes change the program, attributes 0-3, blending, depth function and
 * stencil state: the caller sets its own again. */
#ifndef SASR_SHINY_DRAW_H
#define SASR_SHINY_DRAW_H

#include "sasr/gx.h"
#include "sasr_gl.h"

typedef GLuint (*ShinyLink)(const char *vs, const char *fs, const char *const *attribs, int nattr);
/* New GL context: programs are built on first use with these (gl_renderer.c); link_deriv allows shader
 * derivatives (DERIV defined) and returns 0 where the GPU has none. */
void shiny_init(ShinyLink link, ShinyLink link_deriv);
/* Game stopped: takes what the list needs. wmin = the depth reference of gl_renderer.c's w-buffered
 * lists (0 = z-buffered: no shiny mode); solid(tex, pltt) = the texture has no holes. */
/* tex() finds the texture of a polygon: returns it, *solid, *su, *sv (texcoord units to 0..1); bind() puts it on the current unit. */
typedef void *(*ShinyTex)(u32 tex, u32 pltt, int *solid, float *su, float *sv);
typedef void (*ShinyBind)(void *tex, u32 teximage);
void shiny_latch(const SasrGxFrame *F, float wmin, int stencil, ShinyTex tex, ShinyBind bind);
int shiny_on(void);
/* The latched list casts real shadows: the game's own drop shadow (its first vertex, clip w) is left out. */
int shiny_replaces_drop_shadow(s32 w);
/* Before the 3D target is bound: the reflected surroundings, from the last picture (used = the part of
 * the texture that holds it). */
void shiny_env(GLuint last_picture, float used_u);
/* Before the 3D target is bound: the shadow map of trees and objects. */
void shiny_map(void);
/* The opaque scene is in the bound target, stencil cleared: darkens what the casters shadow. Leaves the
 * stencil cleared. receivers() draws the opaque scene again but for GXP_CASTER polygons (depth test EQUAL and blending are set):
 * the list's vertices with the bound program (position = attribute 0), the APK track with
 * shiny_link_receive and rows as HqdLight.rows. Called with the near program, then the far one (shiny_far), width x height = the picture. */
/* Can a shadow of the map fall into this box (of v_sh)? Drawing again only what says yes matters on the Shield: its
 * GPU and CPU share the memory's bandwidth (the whole scene again made the game thread 1.5 ms slower). */
int shiny_reaches(const float lo[3], const float hi[3]);
/* The program for it: vs has to set HP vec3 v_sh = rows * (clip x, y, w, 1); u_shc = rows[3], the shadow's colour. */
GLuint shiny_link_receive(const char *vs, const char *const *attribs, int nattr, int distant);
/* From which height of the picture (-1..1) up the pixels of a triangle (3 x clip x, y, z, w) cover several texels of the map
 * and want the far program, which averages; 2 = none. The near one looks up once: averaging the whole road
 * cost the Shield 3 fps more. */
float shiny_far(const float v[3][4], const float rows[17]);
void shiny_shadows(int width, int height, void (*receivers)(const float rows[17], int distant));
/* Then (after the scene lighting): highlights and reflections over the racers' visible pixels. */
void shiny_shine(void);

#endif
