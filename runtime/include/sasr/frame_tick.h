/* Frame tick hook (runtime/src/hle/frame_tick.c): logic/render split of the game's frame and its
 * timing; the base for 120 Hz frame interpolation (docs/FRAME_INTERPOLATION.md). */
#ifndef SASR_FRAME_TICK_H
#define SASR_FRAME_TICK_H

extern int g_sasr_tick_log;         /* > 0: log logic/render host time every N frame ticks */
extern double g_sasr_idle_ms;       /* host ms spent in sasr_idle (only counted while tick logging) */
double sasr_host_ms(void);          /* monotonic host clock */

#endif
