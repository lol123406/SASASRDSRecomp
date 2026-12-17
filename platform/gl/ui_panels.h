/* Native UI panels for the 16:9 menu layouts (see ui_layout.h, "Native panels"): the selected
 * racer's stats and the selected course's spinning map, drawn from the game's own data files. */
#ifndef SASR_UI_PANELS_H
#define SASR_UI_PANELS_H

#include "sasr_gl.h"

/* prog: the renderer's 3D program (attributes a_pos vec4 = 0, a_col = 1, a_uv = 2), with its
 * u_cfg (x textured, y mode, z alpha ref) and u_br (brightness) uniforms. */
void ui_panels_init(GLuint prog, GLint u_cfg, GLint u_br);
/* Draw this frame's panels into the bound W x H target; t_ms: wall clock (animation);
 * up/down: the top screen's master brightness. */
void ui_panels_draw(int W, int H, double t_ms, float up, float down);

#endif
