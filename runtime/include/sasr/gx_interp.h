/* Frame interpolation (docs/FRAME_INTERPOLATION.md): extra 3D lists per logic step, between
 * the last two, for displays of about 120 Hz.
 *
 * The game's 60 Hz logic and its render pass run once, unchanged. gx.c records the decoded geometry
 * commands of each list with the scene instance that sent them; when a list is complete, its
 * commands run a second time into an extra list with every matrix half way between its value in the
 * previous list and in this one. Nothing of it can be seen by the game: the geometry engine's state
 * is put back afterwards. */
#ifndef SASR_GX_INTERP_H
#define SASR_GX_INTERP_H

#include "sasr/gx.h"

/* Set by the renderer: 1 = record lists and build the ones in between. Read at the start of a list. */
extern int g_sasr_interp;

/* Which pictures a step shows: called on the game thread when a list is complete, returns their number and for each
 * the moment between the list before (0) and this one (below 1); 0 pictures = nothing in between is built.
 * Default: 0 and 0.5. The platform sets its own, for the times its display really refreshes at. */
#define SASR_INTERP_MAX 3
extern int (*g_sasr_interp_plan)(float *t, int max);
/* The pictures between list `from` and list `to` (SasrGxFrame.frame_no); 0: not recorded, a camera cut, or not a race
 * scene. Picture i's list, or NULL = list `from` itself. Valid until the game thread runs again. */
int sasr_gx_mid_count(u32 from, u32 to);
const SasrGxFrame *sasr_gx_mid_frame(int i);

/* HLE hooks: what is drawn until the next call belongs to `key` (an instance or object address;
 * 0 = nothing known). Matrices are matched between lists by key. */
void sasr_interp_key(u32 key);
/* The scene camera (NNS global camera matrix) from here on. */
void sasr_interp_camera(void);

/* Debug: log list number g_sasr_interp_dump (frame_no); statistics every g_sasr_interp_log lists. */
extern s64 g_sasr_interp_dump;
extern int g_sasr_interp_log;
/* 1 = the list "half way" is made from the lists before and after a real one: the second picture of a
 * frame should then look like its first (host -interptest). */
extern int g_sasr_interp_test;

/* ---- gx.c <-> gx_interp.c */
extern int g_sasr_gx_rec;                       /* recording: gx.c calls the sasr_gxr_* below */
void sasr_gxr_command(u32 cmd, const u32 *p, u32 np);
void sasr_gxr_projection(const s32 m[16], s32 xscale);      /* as used, widening included */
void sasr_gxr_event(u32 ev, const void *data, u32 bytes);
enum { GXR_KEY = 0x80, GXR_CAMERA, GXR_PROJ, GXR_TAG, GXR_MESH_BEGIN, GXR_MESH_FILTER, GXR_MESH_CASTS, GXR_MESH_END,
       GXR_NATIVE, GXR_MARK, GXR_RETAG, GXR_REP_BEGIN, GXR_REP_END, GXR_SIDE_BEGIN, GXR_SIDE_END, GXR_MESH_PLACES };
void sasr_gxr_list_begin(void);
void sasr_gxr_list_end(const SasrGxFrame *done);
/* gx.c: run commands into `out` from the state the recorded list began with. */
void sasr_gx_replay_begin(SasrGxFrame *out);
void sasr_gx_replay_command(u32 cmd, const u32 *p);
void sasr_gx_replay_projection(const s32 m[16], s32 xscale);
void sasr_gx_replay_native(const SasrGxNative *n);
void sasr_gx_replay_end(const SasrGxFrame *like);

#endif
