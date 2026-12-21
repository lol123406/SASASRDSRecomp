/* Debug cheats, see sasr/cheats.h. */
#include "sasr/runtime.h"
#include "sasr/cheats.h"

void F_020296B0(Cpu *c);   /* racer SetItem(racer, item id, force) */
void O_02034340(Cpu *c);   /* STTrackManager select by (stage, level) */
void O_020343C8(Cpu *c);   /* STTrackManager select by name */

#define R_ITEM     0x938u
#define R_RAINBOW  0x964u
#define RAINBOW_FRAMES 300u   /* what a Smoke hit sets (0x0201EFE0: 0x964 >> 3) */

SasrCheats g_sasr_cheats;

/* Track manager name table (track_registry.c): mgr+0x10 count, +0x18 entries of 12 bytes
 * {case-folded STHash of the name, stage, level}; hash = FUN_0203B034. */
static u32 name_hash(const char *s)
{
    if (!*s) return 0xFFFFFFFFu;
    u32 h = 0;
    for (; *s; s++) {
        s32 ch = (s8)*s;
        if (ch > 0x40 && ch < 0x5B) ch += 0x20;
        h = (h + (u32)ch) * 0x401u;
        h ^= h >> 6;
    }
    h *= 9u;
    return (h ^ (h >> 11)) * 0x8001u;
}

/* The cheat track's (stage, level) from the manager's name table; 0 if it is not registered. */
static int cheat_track(u32 mgr, u32 *stage, u32 *level)
{
    if (!g_sasr_cheats.track[0]) return 0;
    u32 n = rd32(mgr + 0x10u), tab = rd32(mgr + 0x18u), h = name_hash(g_sasr_cheats.track);
    for (u32 i = 0; i < n && i < 64u; i++) {
        if (rd32(tab + i * 12u) != h) continue;
        *stage = rd32(tab + i * 12u + 4u);
        *level = rd32(tab + i * 12u + 8u);
        return 1;
    }
    sasr_log_once(0xC7EAu, "cheats: track %s is not in the registry", g_sasr_cheats.track);
    return 0;
}

void hle_track_select_key(Cpu *c)
{
    u32 st, lv;
    if (cheat_track(c->r[0], &st, &lv)) {
        SLOG_I("cheats: track %u/%u -> %s (%u/%u)", c->r[1], c->r[2], g_sasr_cheats.track, st, lv);
        c->r[1] = st; c->r[2] = lv;
    }
    O_02034340(c);
}

/* By name (mgr, name): the same selection by the cheat track's (stage, level) instead. */
void hle_track_select_name(Cpu *c)
{
    u32 st, lv;
    if (!cheat_track(c->r[0], &st, &lv)) { O_020343C8(c); return; }
    SLOG_I("cheats: track by name -> %s (%u/%u)", g_sasr_cheats.track, st, lv);
    c->r[1] = st; c->r[2] = lv;
    O_02034340(c);
}

void sasr_cheats_player(Cpu *c, u32 racer)
{
    if (g_sasr_cheats.item > 0 && rd32(racer + R_ITEM) == 0) {
        Cpu saved = *c;
        c->r[0] = racer;
        c->r[1] = (u32)g_sasr_cheats.item;
        c->r[2] = 1;
        c->r[14] = c->ret = saved.ret;   /* returns to C here; the guest lr value is not used */
        F_020296B0(c);
        *c = saved;
        SLOG_D("cheats: item %d given", g_sasr_cheats.item);
    }
    if (g_sasr_cheats.rainbow && (s32)rd32(racer + R_RAINBOW) <= 0)
        wr32(racer + R_RAINBOW, RAINBOW_FRAMES);
}
