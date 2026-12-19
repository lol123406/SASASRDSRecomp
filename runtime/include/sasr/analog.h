/* Analog controls: the platform reports the raw sticks and triggers of a standard controller;
 * runtime/src/hle/analog.c feeds them into the race (settings in sasr/portcfg.h, SASR_CFG_ANALOG):
 *   - steering: the left stick's X replaces the player's digital steer (-1.0 .. 1.0 fx32), the
 *     game's own racer controls setter (0x02027294) gets the analog value; AI racers already pass
 *     graded values there, so the handling takes them as is. Inside the dead zone the D-pad works.
 *   - gas: a trigger sets a target speed (trigger x the racer's Max Speed); the game's accelerate
 *     flag is held while the racer is slower than that, so the car accelerates to it and coasts.
 *     Fully pressed = the plain accelerate button. The trigger's digital mapping is off meanwhile.
 *   - camera: the right stick turns the race camera around the car (direction of the stick =
 *     direction the camera looks: up ahead, sideways, down behind), eased, back when released.
 * Only the human player's racer is touched; with the sticks at rest nothing changes (replays and
 * state hashes stay identical). */
#ifndef SASR_ANALOG_H
#define SASR_ANALOG_H

#include "sasr/cpu.h"

typedef struct {
    volatile s16 lx, ly, rx, ry;   /* sticks, -4096..4096, y positive = down (Android / XInput flipped) */
    volatile s16 lt, rt;           /* triggers, 0..4096 */
} SasrAnalogIn;

extern SasrAnalogIn g_sasr_analog;   /* written by the platform input code */

#endif
