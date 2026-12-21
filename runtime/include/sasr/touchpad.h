/* On-screen touch controls for races (devices without a built-in controller). Off by default:
 * the port setting SASR_CFG_TOUCH + SASR_TC_ENABLED (CONTROLS screen; the menus already take
 * touch, so it can be turned on without a pad).
 *
 * Platform-neutral: this module owns the control layout (window pixels), multi-touch hit testing
 * and the translation into the game's own inputs; the renderer draws it (platform/gl/
 * touch_overlay.c) and moves the minimap out of the thumbs' way; the platform feeds pointers.
 *
 * Modes, chosen by the renderer once per frame from what is on screen:
 *   DRIVE  racing (race layout, the race HUD is up, the race is not paused): a steering bar that is
 *          a 2-way D-pad at its ends and a slider in between (proportional steer, written through
 *          the racer controls hook in hle/analog.c), GAS, BRAKE (drift), ITEM (fire ahead),
 *          ITEM BEHIND (D-pad Down + item, as on the DS; the game decides whether the held item can
 *          be thrown back) and PAUSE.
 *   MENU   race layout but paused, a tutorial hint box, the pre-race flyover (CONTINUE A), or the
 *          results: UP, DOWN, OK (A),
 *          BACK (B) and PAUSE (START), because the race's pause menu is on the top screen and has
 *          no touch areas of its own.
 *   OFF    anything else (menus are touch screens already) or disabled.
 * GAS / BRAKE / ITEM become the DS buttons of the player's race layout (A/B/C, read from the
 * game), so the game's own input logic (drift hops, press-to-fire edges) runs unchanged.
 *
 * Threads: pointer events and sasr_touchpad_frame/_get run on the platform's input/render thread
 * (sasr_touchpad_frame while the game is stopped); sasr_touchpad_keys and sasr_touchpad_steer on
 * the game thread. */
#ifndef SASR_TOUCHPAD_H
#define SASR_TOUCHPAD_H

#include "sasr/cpu.h"

enum { SASR_TP_OFF, SASR_TP_DRIVE, SASR_TP_MENU };
enum {
    SASR_TPB_STEER, SASR_TPB_GAS, SASR_TPB_BRAKE, SASR_TPB_ITEM, SASR_TPB_ITEM_BACK, SASR_TPB_PAUSE,
    SASR_TPB_UP, SASR_TPB_DOWN, SASR_TPB_OK, SASR_TPB_BACK,
    SASR_TPB_COUNT
};
enum { SASR_TP_PTR_DOWN, SASR_TP_PTR_MOVE, SASR_TP_PTR_UP };

typedef struct {
    int mode;                       /* SASR_TP_* */
    int W, H;                       /* output size the layout was made for */
    int unit;                       /* output pixels per control pixel (the DS pixel look) */
    int rect[SASR_TPB_COUNT][4];    /* x, y, w, h (top-left origin); w = 0: not in this mode */
    u32 held;                       /* bit per SASR_TPB_* */
    float steer;                    /* -1 .. 1 (0 when the steering bar is not touched) */
    float steer_x;                  /* finger position on the steering bar, -1 .. 1 */
    int has_item;                   /* 0: the player holds no item (item buttons dimmed), 1 yes/unknown */
} SasrTouchState;

int  sasr_touchpad_enabled(void);
/* Renderer, once per frame with the game stopped. race: the race layout is shown; hud: the race
 * HUD (the minimap) is up; pause_x: output x where the PAUSE button may start (right of the
 * timer strip). Returns the mode. Re-lays out the controls when W/H/size change. */
int  sasr_touchpad_frame(int race, int hud, int W, int H, int pause_x);
/* In DRIVE mode: the free band on the left (output y range) for the minimap: below the held-item
 * icon, above the steering bar. 0 when not in DRIVE mode. */
int  sasr_touchpad_map_band(int *y0, int *y1);
void sasr_touchpad_get(SasrTouchState *out);
/* Platform: pointer id (any stable per-finger id) down / moved / up at window pixel (x, y). Returns
 * 1 when the controls own this pointer: the platform must not pass it on as a DS touch. A DOWN
 * outside every control is also owned in DRIVE mode (a touch-screen tap fires items on the DS). */
int  sasr_touchpad_pointer(int id, int action, float x, float y);
void sasr_touchpad_reset(void);     /* all pointers up (focus loss, cancel) */
int  sasr_touchpad_active(void);    /* mode != OFF */
/* Game thread, once per frame: DS key bits (g_sasr_keys layout) of the held controls; a tap
 * shorter than a frame still shows for one frame. */
u32  sasr_touchpad_keys(void);
/* Game thread (racer controls hook): 1 and the steer value (fx32, -4096..4096) while the steering
 * bar is held off-centre in DRIVE mode. */
int  sasr_touchpad_steer(s32 *fx);
/* Racer controls hook: the human player's racer, so the item buttons can show whether an item is
 * held. */
void sasr_touchpad_player(u32 racer);

#endif
