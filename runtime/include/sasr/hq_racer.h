/* HQ racers: the official APK's racer models (sasr/forest.h) drawn in place of the DS ones in races.
 * docs/APK_FOREST_FORMAT.md "Racers".
 *
 * The remake kept the DS skeletons: same node names, same rest pose, same world units. So nothing of
 * the APK's animation is needed: the APK mesh is skinned to the DS nodes, with the matrices the game
 * itself computes for them (steering, wheel spin, stunts and hits included).
 *
 * Game side (hle/hq_racer.c): a scene instance is a racer's when its LOD 0 model has the header of
 * one of the known DS files (a mod's own model stays as it is). It still draws (the game sees the
 * same GX state), with its polygons marked SasrGxPoly.rep; then its LOD 0 joint matrices run once
 * more as a side sequence, and a SASR_GXN_RACER native draw picks them up from the matrix stack.
 * In interpolated lists that sequence runs again half way, so the pose there is half way too.
 * Renderer side: platform/gl/hq_racer_draw.c. */
#ifndef SASR_HQ_RACER_H
#define SASR_HQ_RACER_H

#include "sasr/cpu.h"
#include "sasr/forest.h"

/* Registers the listener that loads a racer's model with its DS file (once, after the APK is opened). */
void sasr_hqracer_init(void);

/* Scene render loop hooks (hle/fidelity.c). begin: 1 = a replaced racer, call end after its draw. */
void sasr_hqracer_scene_begin(void);
int sasr_hqracer_inst_begin(u32 inst);
void sasr_hqracer_inst_end(Cpu *c, u32 inst);

/* The loaded model of that generation with a reference (sasr_forest_release when done), or NULL.
 * Game stopped. */
SasrForestModel *sasr_hqracer_acquire(u32 gen);

#endif
