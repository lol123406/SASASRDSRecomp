/* Port settings: the options this port adds on top of the DS game (video options, controller
 * mapping), shared by every platform and by the game's own menu scripts.
 *
 * Storage: a small text file (`key = value` lines, unknown keys kept as defaults), separate from
 * the DS save so emulator saves stay byte-compatible. The platform names the file once with
 * sasr_portcfg_load(); the menus call sasr_portcfg_save() when the player leaves a settings screen.
 *
 * Menu scripts reach these through script native library 12 (runtime/src/hle/fe_natives.c,
 * docs/SMOS_FORMAT.md "Port natives"); ids below are that interface, keep them stable.
 *
 * Controller mapping: the platform reports which inputs of a standard modern controller are held
 * (SASR_PAD_* bits, Xbox-style names: A = bottom face button) and sasr_portcfg_pad_keys() turns
 * them into DS key bits (g_sasr_keys layout) through the player's map. */
#ifndef SASR_PORTCFG_H
#define SASR_PORTCFG_H

#include "sasr/cpu.h"

/* ---- video settings (ids 0..SASR_VID_COUNT-1; up to SASR_CFG_HQ, checked in portcfg.c) */
enum {
    SASR_VID_FIDELITY,      /* 0 DS, 1 high fidelity race scene (sasr/fidelity.h) */
    SASR_VID_WIDE3D,        /* race 3D widened to the screen: 0 off (4:3), 1 on */
    SASR_VID_HUD_EDGES,     /* race HUD pinned to the screen edges: 0 DS layout, 1 edges */
    SASR_VID_MAP_NATIVE,    /* race minimap: 0 DS bottom screen, 1 high resolution */
    SASR_VID_MAP_FOLLOW,    /* high resolution minimap: 0 whole course, 1 follows the player */
    SASR_VID_MAP_SIZE,      /* race minimap size: 0 small, 1 medium, 2 large */
    SASR_VID_LIGHTING,      /* scene lighting (sasr/scene_light.h): 0 off, 1 low, 2 high */
    SASR_VID_SHADOW_RACERS, /* the shiny mode's parts (sasr/shiny.h), 0 off, 1 on each: racers' real shadows */
    SASR_VID_SHADOW_TRACK,  /* shadows of track landmarks */
    SASR_VID_REFLECTIONS,   /* highlights and reflections on vehicles */
    SASR_VID_REFL_FILTER,   /* these: 0 pixellated, 1 filtered */
    SASR_VID_MOOD,          /* with the lighting on: 0 normal, 1 night (dark, lamps and flames stand out) */
    SASR_VID_BLOOM,         /* what is bright in races glows (bloom_draw.h): 0 off, 1 on */
    SASR_VID_FPS,           /* pictures in races: 0 30 fps (steps and input stay 60 Hz, sasr/frame_tick.h), 1 60 fps,
                             * 2 120 fps on displays of about 120 Hz (sasr/gx_interp.h) */
    SASR_VID_MSAA,          /* races: smooth polygon edges: 0 off, 1 2x, 2 4x (as far as the GPU goes) */
    SASR_VID_ANISO,         /* races: anisotropic texture filter: 0 off, 1 2x, 2 4x, 3 8x, 4 16x */
    SASR_VID_COUNT
};

/* ---- controller inputs (bit n of a pad mask = input n) */
enum {
    SASR_PAD_A, SASR_PAD_B, SASR_PAD_X, SASR_PAD_Y,
    SASR_PAD_LB, SASR_PAD_RB, SASR_PAD_LT, SASR_PAD_RT,
    SASR_PAD_L3, SASR_PAD_R3, SASR_PAD_START, SASR_PAD_BACK,
    SASR_PAD_DUP, SASR_PAD_DDOWN, SASR_PAD_DLEFT, SASR_PAD_DRIGHT,
    SASR_PAD_LS_UP, SASR_PAD_LS_DOWN, SASR_PAD_LS_LEFT, SASR_PAD_LS_RIGHT,
    SASR_PAD_RS_UP, SASR_PAD_RS_DOWN, SASR_PAD_RS_LEFT, SASR_PAD_RS_RIGHT,
    SASR_PAD_COUNT
};

/* ---- what an input does: a DS button (or nothing) */
enum {
    SASR_ACT_NONE, SASR_ACT_A, SASR_ACT_B, SASR_ACT_X, SASR_ACT_Y, SASR_ACT_L, SASR_ACT_R,
    SASR_ACT_START, SASR_ACT_SELECT, SASR_ACT_UP, SASR_ACT_DOWN, SASR_ACT_LEFT, SASR_ACT_RIGHT,
    SASR_ACT_COUNT
};

/* Script-facing setting ids: video settings are 0.., controller inputs SASR_CFG_PAD + input,
 * official-APK asset switches SASR_CFG_HQ + class (sasr/hq.h: 0 tracks, 1 racers, 2 audio; values
 * 0 DS, 1 APK; default 1), and read-only SASR_CFG_HQ_AVAIL + class = 1 when that class can be used
 * (APK found and supported; a menu greys the switch out otherwise; setting it changes nothing).
 * Analog controls (sasr/analog.h), ids SASR_CFG_ANALOG + n; touch controls SASR_CFG_TOUCH + n. */
enum {
    SASR_AN_STEER,          /* left stick steers: 0 off (digital), 1 on */
    SASR_AN_GAS,            /* analog gas: 0 off, 1 right trigger, 2 left trigger */
    SASR_AN_CAMERA,         /* right stick turns the race camera: 0 off, 1 on */
    SASR_AN_COUNT
};
#define SASR_CFG_ANALOG 64      /* was 10, which the video settings grew into: MOOD answered for the gas */
/* On-screen touch controls in races (sasr/touchpad.h), ids SASR_CFG_TOUCH + n. Not part of the
 * controller reset (defaults group 1): they belong to the device, not to the button map. */
enum {
    SASR_TC_ENABLED,        /* 0 off (default), 1 on */
    SASR_TC_SIZE,           /* 0 small, 1 medium (default), 2 large */
    SASR_TC_COUNT
};
#define SASR_CFG_TOUCH 72
/* More video settings (ids 0..15 are full), ids SASR_CFG_VIDEO2 + n; part of the video defaults
 * (group 0) and applied the same way (g_sasr_video_apply). */
enum {
    SASR_V2_RES3D,          /* 3D picture size: 0 full (the screen height), 1 half, 2 quarter (never below the DS 192 lines) */
    SASR_V2_COUNT
};
#define SASR_CFG_VIDEO2 80
/* Gameplay options (EXTRAS screen), ids SASR_CFG_GAME + n; no defaults group (kept by every reset). */
enum {
    SASR_GM_RIVALS,         /* AI opponents: 0 any racer (DS), 1 racers the save owns first (runtime/src/hle/rival_pool.c) */
    SASR_GM_COUNT
};
#define SASR_CFG_GAME 88
#define SASR_CFG_HQ 16
#define SASR_CFG_HQ_AVAIL 24
#define SASR_CFG_PAD 32

void sasr_portcfg_load(const char *path);   /* defaults, then the file if it exists; applies all */
int  sasr_portcfg_save(void);               /* returns 0 on failure (logged) */
int  sasr_portcfg_get(int id);              /* -1 for an unknown id */
int  sasr_portcfg_set(int id, int value);   /* clamps, applies, returns the stored value (-1 unknown) */
int  sasr_portcfg_count(int id);            /* number of values a setting takes (0 unknown) */
void sasr_portcfg_defaults(int group);      /* 0 video, 1 controller map (+ analog), 2 APK asset switches */
/* DS actions with no input mapped to them, as a bit mask over SASR_ACT_* (bit 0 unused): the
 * controls screen warns about A / B / directions the player can no longer reach. */
u32  sasr_portcfg_unmapped(void);

/* Held controller inputs (SASR_PAD_* bits) -> DS key bits (0 A, 1 B, 2 Select, 3 Start, 4 Right,
 * 5 Left, 6 Up, 7 Down, 8 R, 9 L, 10 X, 11 Y). The trigger used for analog gas is left out. */
u32  sasr_portcfg_pad_keys(u32 pad);

/* Set by the platform: applies the video settings it owns (layout, minimap). Called on load and
 * after every change, on the game thread (the renderer latches layout state while it is stopped). */
extern void (*g_sasr_video_apply)(void);

#endif
