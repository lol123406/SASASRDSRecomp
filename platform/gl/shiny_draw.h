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
void shiny_latch(const SasrGxFrame *F, float wmin, int stencil, int (*solid)(u32 tex, u32 pltt));
int shiny_on(void);
/* The latched list casts real shadows: the game's own drop shadow (its first vertex, clip w) is left out. */
int shiny_replaces_drop_shadow(s32 w);
/* Before the 3D target is bound: the reflected surroundings, from the last picture (used = the part of
 * the texture that holds it). */
void shiny_env(GLuint last_picture, float used_u);
/* The opaque scene is in the bound target, stencil cleared: darkens what the casters shadow. Leaves the
 * stencil cleared. */
void shiny_shadows(void);
/* Then (after the scene lighting): highlights and reflections over the racers' visible pixels. */
void shiny_shine(void);

#endif
