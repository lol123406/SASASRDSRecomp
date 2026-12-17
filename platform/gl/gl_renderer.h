/* SASR GPU renderer (GLES2 feature level): draws the geometry engine's polygon list at native
 * resolution and composites it with the 2D engines' output. Platform-neutral: the platform makes
 * a context current, loads functions with sasr_gl_load, then drives these calls from its VBlank. */
#ifndef SASR_GL_RENDERER_H
#define SASR_GL_RENDERER_H

#include "sasr/cpu.h"

typedef struct {
    int gles;           /* 1: OpenGL ES 2.0+ context, 0: desktop GL 2.1+ */
    int scale;          /* 3D internal resolution = 256*scale x 192*scale */
    int depth24;        /* 24-bit depth available (desktop, or GL_OES_depth24) */
} SasrGlConfig;

int sasr_glr_init(const SasrGlConfig *cfg);
/* Once per emulated frame, at VBlank: composite the frame just scanned out (2D + the 3D rendered
 * from the previous list) into the present target of out_w x out_h, draw it to framebuffer 0,
 * then render the newly swapped 3D list for the next frame. */
void sasr_glr_frame(int out_w, int out_h);
/* Read the last composited frame (bottom-up rows flipped to top-down), RGBA8. */
void sasr_glr_read(u32 *rgba, int w, int h);
/* Screen rectangles of the last layout, in window pixels, top-left origin: [0] top, [1] bottom. */
void sasr_glr_screen_rect(int which, int *x, int *y, int *w, int *h);

#endif
