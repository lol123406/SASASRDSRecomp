/* Debug cheats for testing item effects without waiting for the right item box or an AI hit.
 * Off by default; never saved. They act on the human racer from the racer controls hook
 * (runtime/src/hle/analog.c), once per game logic step, through the game's own code.
 *
 *   item     keep the human racer holding this item: whenever its slot is empty the game's SetItem
 *            (0x020296B0) gives it again. Ids (DS = the official Android port's STPickup debug
 *            names): 1 Boost, 2 Boost x3, 3 Shield, 4 Horn, 5 Bullet, 6 Bullet x3, 7 Rocket,
 *            8 Rocket x3, 9 RocketM (giant), 10 Flip rocket, 11 Mortar, 12 Mortar x3, 13 Mine,
 *            14 Mine x3, 15 Smoke (= the rainbow: blinds the racers it hits), 16 Seal,
 *            17 BombTag, 18 SuperStar (All-Star), 19 Detonator. 0 = off.
 *            Host `-dbgitem N`, Android `debug.sasr.item=N`.
 *   rainbow  keep the human racer blinded by a rainbow: whenever its timer (racer+0x964, frames;
 *            a Smoke hit sets 300) runs out it is set to 300 again. Host `-dbgrainbow`, Android
 *            `debug.sasr.rainbow=1`.
 *   track    every track the Grand Prix selects (by world/level, FUN_02034340) becomes this registry
 *            name instead (folder under /Tracks, e.g. CP_easy = Roulette Road, ff_easy = Turbine
 *            Loop): the world/level of that name from the game's own name table. Host
 *            `-dbgtrack NAME`, Android `debug.sasr.track=NAME`. "" = off.
 *   drive    autopilot: the human racer steers along the trail of the AI racers (hold gas in the input
 *            script), so headless runs cover whole laps. Host `-dbgdrive`.
 *   cam_*    race camera for comparisons (host only). `-camrec FILE` writes "frame + 9 hex words" (eye,
 *            target, up: scene +0x2060, +0x206C, +0x2078) per rendered frame. `-camplay FILE FRAME`
 *            holds each camera of a list (9 hex words per line) for SASR_CAM_HOLD frames from FRAME
 *            on; scripts/reference/desmume_cam.py shows the same list in DeSmuME.
 *            `-camsection N` also forces the camera's track section: at fidelity 1 the picture must
 *            not depend on it. */
#ifndef SASR_CHEATS_H
#define SASR_CHEATS_H

#include "sasr/cpu.h"

typedef struct {
    int item;
    int rainbow;
    int drive;
    const char *cam_rec, *cam_play;
    long cam_from;
    int cam_section;        /* forced section + 1, 0 = off */
    char track[20];
} SasrCheats;

extern SasrCheats g_sasr_cheats;

/* Called with the human racer after the game set its controls (game thread). */
void sasr_cheats_player(Cpu *c, u32 racer);
/* Called with an AI racer after its controls were set: records its trail for `drive`. */
void sasr_cheats_ai(u32 racer);
/* Around the race camera update inside the render loop: `after` = 0 before it, 1 after. */
#define SASR_CAM_HOLD 8
void sasr_cheats_camera(Cpu *c, int after);
extern long g_sasr_cheats_frame;    /* host frame number */

#endif
