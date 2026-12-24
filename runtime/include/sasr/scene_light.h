/* Scene lighting: optional coloured point lights and a mood tint on top of the DS's baked colours
 * (docs/SCENE_LIGHTING.md). Off by default; purely visual (no game state is written).
 *
 * Game side (hle/scene_light.c): the track folder being read picks <folder>/<track>.txt (lower case),
 * parsed on the game thread. Racers' boost flames are lights too, in the flame's own colour and size
 * (drift charge: blue, amber, red; boosts), and so are item boxes while they are there, both also on tracks without a file. While a race scene is drawn, one SasrGxNative (SASR_GXN_CAMERA) per
 * list carries the camera. Renderer side: sasr_light_latch() with the game stopped turns the
 * track's lights into view space for that camera, nearest / strongest first.
 *
 * Data file, one item per line, '#' comments, colours 0..1 (lights may exceed 1), world units:
 *   ambient R G B            multiplies the baked picture; bright texels (signs, glows) keep theirs
 *   keep R G B               multiplies what those bright texels keep (default 1 1 1)
 *   gain G                   multiplies every light's colour (default 1)
 *   steps N                  light is quantised to N levels, the DS look (0 = smooth)
 *   night 0|1                whether the NIGHT mood applies here. Default: yes, unless the ambient is
 *                            full daylight (1 1 1). Tracks without a file are sunny: never night
 *   flash R G B TICKS        added to ambient when the game's own lightning strikes (two strokes, gone
 *                            after about TICKS)
 *   object HASH N X Y Z RADIUS R G B [anim as below]   a light on the moving objects of a pack track: on the Nth piece
 *                            (from 0) that uses the texture of that name hash, at X Y Z in the piece's own space
 *   light X Y Z RADIUS R G B [pulse|beat|flicker PERIOD_TICKS MIN [PHASE_TICKS]]   (60 ticks = 1 s) */
#ifndef SASR_SCENE_LIGHT_H
#define SASR_SCENE_LIGHT_H

#include "sasr/cpu.h"
#include "sasr/gx.h"

enum { SASR_LIGHT_OFF, SASR_LIGHT_LOW, SASR_LIGHT_HIGH, SASR_LIGHT_LEVELS };
/* LOW: the light is worked out in a small picture (1/16 of the pixels) and laid over the scene in
 * one pass; HIGH: at every pixel. Both use the same lights. */
#define SASR_LIGHT_MAX 4        /* lights per frame (user test: 8 looked the same) */

extern int g_sasr_light_level;      /* SASR_LIGHT_*; may change at any time */
extern int g_sasr_light_night;      /* 1 = night: tracks that are not in open daylight much darker, lamps and flames stand out */
extern int g_sasr_scene_camera;     /* 1 = lists carry the camera marker without lighting too (bloom) */

typedef struct {
    float ambient[3], steps;
    float keep[3];                  /* the same for pale and bright surfaces (lamps, signs, sky): 1 but at night */
    float pos[SASR_LIGHT_MAX][4];   /* view space (world / 8), w = 1 / radius^2 (same units) */
    float col[SASR_LIGHT_MAX][3];   /* 0 for unused slots */
} SasrLightFrame;

/* Folders of the data files: the player's (NULL = none, looked in first) and the built-in ones;
 * registers the track listener. */
void sasr_light_init(const char *user_dir, const char *dir);
void sasr_light_reload(void);       /* re-read the current track's file at the next scene */
/* Scene render loop hooks (hle/fidelity.c). */
void sasr_light_scene_begin(void);
u8 sasr_light_inst_begin(u32 inst);     /* tag for the instance's polygons: GXP_GLOW or 0 */
void sasr_light_inst_end(u32 inst);
void sasr_light_scene_end(void);
/* A moving object of a pack track is being drawn (hle/track_objects.c): piece of the chunk file, m = rows x, y, z and
 * the place, fx32 world. */
void sasr_light_piece(u32 file, u32 piece, const s32 *m);
/* Fills out for the list's camera; 0 = no lighting for this list. Game stopped. */
int sasr_light_latch(const SasrGxNative *cam, SasrLightFrame *out);

#endif
