/* HQ tracks: the official APK's course models (sasr/forest.h) drawn in place of the DS track
 * chunks, with the game's own camera. docs/APK_FOREST_FORMAT.md "Tracks" (coordinates: APK
 * vertices are DS world units, fx32 / 4096).
 *
 * Game side (hle/hq_track.c): the track folder being read (/Tracks/<dir>/) picks the APK model
 * (16 courses + 3 arenas have one); it is loaded on the game thread. While the scene is drawn, the
 * DS chunk instances still run (all game-visible GX state stays the same) but their polygons are
 * tagged GXP_REPLACED, and one SasrGxNative (SASR_GXN_TRACK) per list carries the camera.
 * DS props (and the track's distant scenery) that the APK model already contains are tagged
 * GXP_REPLACED_PROP: measured at their first draw (their vertices, in world space, against the
 * model's triangles), so it works for any track without per-track tables.
 * Renderer side: sasr_hqtrack_acquire() at latch time (game stopped), upload, draw. */
#ifndef SASR_HQ_TRACK_H
#define SASR_HQ_TRACK_H

#include "sasr/cpu.h"
#include "sasr/forest.h"

/* Registers the track-folder listener (once, after the APK is opened). */
void sasr_hqtrack_init(void);
/* The APK model name for a DS track folder ("BH_easy" -> "billyhatcher_iciclevalley"), or NULL. */
const char *sasr_hqtrack_apk_name(const char *ds_dir);

/* Scene render loop hooks (hle/fidelity.c). */
void sasr_hqtrack_scene_begin(void);
/* Around every instance draw of the render loop: begin returns the GXP_ tag to set while it
 * draws (0 = draw as the DS); end adds the list's native draw after the first chunk (once per
 * scene, with the camera and the projection/viewport that draw used) and finishes a prop's
 * measurement. */
u8 sasr_hqtrack_inst_begin(u32 inst);
void sasr_hqtrack_inst_end(void);

/* Is the track drawn with the APK model? */
int sasr_hqtrack_on(void);
/* Is this instance a chunk (or low-detail stand-in) of the track? */
int sasr_hqtrack_is_chunk(u32 inst);
/* The game's current camera: world units (fx32 / 4096) to view space, row vectors. */
void sasr_hqtrack_camera(float world_to_view[16]);

/* The loaded model if its generation is gen (0 = whatever is current), with a reference
 * (sasr_forest_release when done); NULL when none. */
SasrForestModel *sasr_hqtrack_acquire(u32 gen);

#endif
