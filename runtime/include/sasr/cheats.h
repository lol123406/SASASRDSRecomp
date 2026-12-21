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
 *            `-dbgtrack NAME`, Android `debug.sasr.track=NAME`. "" = off. */
#ifndef SASR_CHEATS_H
#define SASR_CHEATS_H

#include "sasr/cpu.h"

typedef struct {
    int item;
    int rainbow;
    char track[20];
} SasrCheats;

extern SasrCheats g_sasr_cheats;

/* Called with the human racer after the game set its controls (game thread). */
void sasr_cheats_player(Cpu *c, u32 racer);

#endif
