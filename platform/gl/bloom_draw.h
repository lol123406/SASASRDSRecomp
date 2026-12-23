/* Bloom over the race scene (docs/SCENE_LIGHTING.md "Bloom"): what is bright glows into the dark around it.
 * Called by draw_3d (gl_renderer.c) between the scene and the game's screen-space 2D (popups, pause menu,
 * item warnings), which therefore neither glows nor is glowed over. */
#ifndef SASR_BLOOM_DRAW_H
#define SASR_BLOOM_DRAW_H
#include "sasr_gl.h"
#include "shiny_draw.h"
extern int g_sasr_bloom;            /* strength in percent, 0 = off */
void bloom_init(ShinyLink link);    /* new GL context */
/* tex: the picture, w x h, its first used_w columns in use, attached to fbo. Changes the program, textures
 * of units 0-1, viewport and attributes 0-1; leaves fbo bound, blending and depth test off. */
void bloom_draw(GLuint fbo, GLuint tex, int used_w, int w, int h, float strength /* x g_sasr_bloom */);
#endif
