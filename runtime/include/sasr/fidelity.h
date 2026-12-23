/* Render fidelity of the game's own 3D scene (races).
 *
 * The DS game hides most of the track on purpose so a frame fits the hardware's 2048 polygons:
 * a section system (only the camera section's neighbours are drawn, far chunks swap to low-detail
 * stand-ins), per-object draw distances, distance LODs and a tight sphere-vs-frustum cull. On the
 * target devices the renderer is not bound by the DS polygon RAM, so these can be relaxed:
 *
 *   level 0  DS behaviour (default): byte-exact with the original game.
 *   level 1  "high fidelity": every track section visible at full detail (no low-detail stand-ins,
 *            no section pop-in), LOD 0 and smooth animation for every object, bounding spheres
 *            grown 25% before the frustum test, object draw distances x16 (item boxes,
 *            boost pads, props, hazards: as far as the track), the track's
 *            chunks in one fixed draw order (the DS changes it with the camera's section), and the geometry engine's polygon / vertex budget
 *            x3 (the whole track needs up to ~3500 polygons; the DS holds 2048).
 *
 * Costs CPU on the game thread (more display lists through gx) and GPU fill: a toggle for devices
 * with headroom. It changes what is drawn, never game logic: the drawing work it adds costs no
 * emulated time (the game would otherwise measure slow frames and drop to 30 Hz logic), and every
 * change is applied only inside the render loop, so the race is the same at every level
 * (fixed-RTC A/B: a whole Grand Prix race gives identical results). Known limit: props in sections
 * the DS hides keep their DS behaviour (animation held) while they are now visible.
 * Not yet exposed in a settings screen: call sasr_fidelity_set() (host -fidelity N, Android
 * property debug.sasr.fidelity=N). Safe to change at any time, also mid-race (takes effect on the
 * next frame). Implementation and the reverse-engineering notes: runtime/src/hle/fidelity.c. */
#ifndef SASR_FIDELITY_H
#define SASR_FIDELITY_H

#include "sasr/cpu.h"

typedef struct {
    int all_sections;   /* draw every track section (low-detail stand-ins stay hidden), in a fixed order */
    int max_lod;        /* always LOD 0, animation interpolated at any distance */
    s32 radius_grow;    /* 20.12 factor on each object's bounding radius for the frustum test (4096 = DS) */
    s32 draw_dist;      /* 20.12 factor on each object's draw distance (4096 = DS) */
    int geom_budget;    /* geometry engine polygon / vertex budget, x DS hardware (1..SASR_GX_MAX_BUDGET) */
} SasrFidelity;

/* Current settings (read by the game thread every frame). Change them through sasr_fidelity_set
 * or set fields directly for experiments; level presets are below. */
extern SasrFidelity g_sasr_fidelity;

/* Applies a preset level (0 = DS, 1 = high fidelity) and returns the level applied. */
int sasr_fidelity_set(int level);
int sasr_fidelity_level(void);

/* Debug: log scene culling statistics (per object class) every N rendered frames; 0 = off. */
extern int g_sasr_fidelity_log;

#endif
