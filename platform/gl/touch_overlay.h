/* On-screen touch controls (sasr/touchpad.h) drawn in the race layout: pixel-art buttons in the
 * style of the game's own menus (dark outline, white rim, blue body that turns orange when held,
 * white lettering with a drop shadow), drawn at a whole number of output pixels per control pixel
 * with nearest filtering so they keep the DS's low-resolution look. */
#ifndef SASR_TOUCH_OVERLAY_H
#define SASR_TOUCH_OVERLAY_H

#include "sasr_gl.h"
#include "sasr/touchpad.h"

/* prog: the renderer's 3D program (as race_minimap_init). */
void touch_overlay_init(GLuint prog, GLint u_cfg, GLint u_br);
/* Draw st's controls into the bound W x H target. up/down: brightness fades (as the minimap). */
void touch_overlay_draw(const SasrTouchState *st, int W, int H, float up, float down);

#endif
