/* Rival pool (port setting "game.rival_pool", sasr/portcfg.h SASR_GM_RIVALS): with it on, the AI
 * opponents of single races and Grand Prix are drawn from the racers the save owns (bought in the
 * shop or unlocked from the start), as the console versions reportedly do; off (default) = DS.
 *
 * Reverse engineered: script native 8:7 Race_AddAIRacer = F_0204D02C, called by SetupInGameData
 * (racers - 1) times after Race_SetPlayerRacer. Race setup G = *0x027E0064:
 *   +0xB0C racer count n   +0xB24 + 4i = 1 for an AI racer   +0xB44 + 4i racer id (0..19)
 * It lists every id 0..19 not yet in the race, steps the game's 64-bit LCG at 0x02114974
 * (state lo/hi +0/+4, multiplier +8/+C, increment +10/+14; state = state * mul + inc) and takes
 * list[(state_hi * len) >> 32].
 * Ownership (Save_GetSetting 0xd984a039 -> F_020131D4(G + 0x174, k)): bit k&7 of byte
 * G + 0x1B8 + k/8, k < 20. k is the racer's FrontEndParams 'Racers' index (column 0x17fd3550),
 * a different order from the race ids; k_owned_index maps them (FE_char_select k2 = racer hash
 * per race id, matched to the 'Racers' rows).
 *
 * Owned racers are used first; when none is left the full DS pool fills the race, so a race never
 * runs short. One LCG step per call either way, as the original. */
#include "sasr/runtime.h"
#include "sasr/portcfg.h"

void O_0204D02C(Cpu *c);

#define RACE_SETUP_PTR 0x027E0064u
#define LCG            0x02114974u
#define RACER_IDS      20u

/* race id -> 'Racers' index (ownership bit) */
static const u8 k_owned_index[RACER_IDS] = {
    0,  /*  0 Sonic */          1,  /*  1 Tails */          7,  /*  2 Amigo */
    18, /*  3 Mobo */           15, /*  4 Alex Kidd */      16, /*  5 Ryo */
    4,  /*  6 Shadow */         8,  /*  7 Knuckles */       3,  /*  8 Eggman */
    9,  /*  9 Big */            2,  /* 10 Amy */            19, /* 11 Opa-Opa */
    13, /* 12 Ulala */          6,  /* 13 Billy Hatcher */  5,  /* 14 AiAi */
    14, /* 15 B.D. Joe */       10, /* 16 Zobio & Zobiko */ 12, /* 17 Jacky */
    17, /* 18 ChuChus */        11, /* 19 Beat */
};

static int owned(u32 g, u32 id)
{
    u32 k = k_owned_index[id];
    return (rd8(g + 0x1B8u + (k >> 3)) >> (k & 7u)) & 1u;
}

void hle_race_add_ai(Cpu *c)
{
    if (sasr_portcfg_get(SASR_CFG_GAME + SASR_GM_RIVALS) != 1) { O_0204D02C(c); return; }
    u32 g = rd32(RACE_SETUP_PTR);
    u32 n = rd32(g + 0xB0Cu);
    if (n >= 8u) { O_0204D02C(c); return; }      /* not a setup this was written for */
    u8 any[RACER_IDS], mine[RACER_IDS];
    u32 nany = 0, nmine = 0;
    for (u32 id = 0; id < RACER_IDS; id++) {
        int used = 0;
        for (u32 i = 0; i < n && !used; i++) used = rd32(g + 0xB44u + 4u * i) == id;
        if (used) continue;
        any[nany++] = (u8)id;
        if (owned(g, id)) mine[nmine++] = (u8)id;
    }
    if (!nany) { O_0204D02C(c); return; }
    const u8 *pool = nmine ? mine : any;
    u32 len = nmine ? nmine : nany;

    u64 st  = (u64)rd32(LCG + 0x0u)  | (u64)rd32(LCG + 0x4u)  << 32;
    u64 mul = (u64)rd32(LCG + 0x8u)  | (u64)rd32(LCG + 0xCu)  << 32;
    u64 inc = (u64)rd32(LCG + 0x10u) | (u64)rd32(LCG + 0x14u) << 32;
    st = st * mul + inc;
    wr32(LCG + 0x0u, (u32)st);
    wr32(LCG + 0x4u, (u32)(st >> 32));
    u32 pick = pool[((u64)(u32)(st >> 32) * len) >> 32];

    wr32(g + 0xB24u + 4u * n, 1u);
    wr32(g + 0xB44u + 4u * n, pick);
    wr32(g + 0xB0Cu, n + 1u);
    c->r[0] = n + 1u;
    SLOG_D("rivals: AI %u = racer %u (%s, %u owned / %u free, ownership bits %06x)", n, pick,
           nmine ? "owned" : "any", nmine, nany, rd8(g + 0x1B8u) | rd8(g + 0x1B9u) << 8 | rd8(g + 0x1BAu) << 16);
}
