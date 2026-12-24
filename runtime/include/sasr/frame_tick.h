/* Frame tick hook (runtime/src/hle/frame_tick.c): logic/render split of the game's frame and its
 * timing; the base for 120 Hz frame interpolation (docs/FRAME_INTERPOLATION.md). */
#ifndef SASR_FRAME_TICK_H
#define SASR_FRAME_TICK_H

#include "sasr/runtime.h"

extern int g_sasr_tick_log;         /* > 0: log logic/render host time every N frame ticks */
extern double g_sasr_idle_ms;       /* host ms spent in sasr_idle (only counted while tick logging) */
double sasr_host_ms(void);          /* monotonic host clock */


/* 30 fps with 60 Hz logic and input (docs/FRAME_INTERPOLATION.md "30 fps"). The renderer asks for it; every
 * second tick then runs its logic step but no render pass, and the next one renders for both. */
extern int g_sasr_half_rate;
/* During such a tick, up to and including its VBlank: that VBlank has no new picture, the platform only paces and
 * reads the input. The 2D engines' lines of the frame before it are not drawn either. */
extern int g_sasr_frame_skip;
void sasr_frame_skip_done(void);    /* after the platform's VBlank callback */
unsigned sasr_tick_owed_steps(void);     /* logic steps of ticks without a render pass, since the last one; clears them */
int sasr_tick_skip_scene(Cpu *c);        /* 1: this scene render call belongs to a tick without a picture */

#endif
