/* Native race minimap (see sasr/minimap.h): the course map and the racer icons drawn at output
 * resolution from the game's own image files and its minimap state, instead of the DS bottom
 * screen. */
#ifndef SASR_RACE_MINIMAP_H
#define SASR_RACE_MINIMAP_H

#include "sasr_gl.h"
#include "sasr/minimap.h"

/* prog: the renderer's 3D program (as ui_panels_init). */
void race_minimap_init(GLuint prog, GLint u_cfg, GLint u_br);

/* Draw m into the output rectangle box (x, y, w, h; top-left origin) of the bound W x H target.
 * follow = 0: the whole course fitted into box; 1: the DS view (a 256-pixel wide window that
 * keeps the player at the DS position; top_rows = DS rows above the window). icon_scale: icon
 * size relative to the DS (1 = the DS icon to map proportion). up/down: brightness. */
void race_minimap_draw(const SasrMinimap *m, const int box[4], int W, int H, int follow, int top_rows,
                       float icon_scale, float up, float down);

#endif
