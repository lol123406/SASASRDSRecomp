/* Track expansion packs: extra entries in the game's track registry (STTrackManager).
 *
 * Reverse engineered (CS3E, Ghidra; docs/TRACK_IMPORT.md "Track registry"):
 *  - FUN_02033E9C = STTrackManager constructor, object at *0x027E0094:
 *      +0x00 current record index (-1 until a track is selected)
 *      +0x04/+0x08/+0x0C record array: count, capacity, pointer (FUN_020341F8(arr, 32))
 *      +0x10/+0x14/+0x18 name array:   count, capacity, pointer (FUN_0203421C(arr, 32))
 *    It registers the 24 tracks and 3 arenas (FUN_02033E7C fills a record, FUN_020344D8 inserts it
 *    in both arrays; neither array ever grows).
 *  - Record (0x28 bytes, sorted by +0): +0 key = stage << 16 | level, +4 name[0x14] (the folder
 *    in "Tracks/%s/Track.pkg"), +0x18 stage (world: minimap BG folder, world-specific code),
 *    +0x1C level (minimap "BG/<world>/MAP_BG*_<level>"), +0x20 track index (records, ghosts),
 *    +0x24 arena flag (byte).
 *  - Name entry (12 bytes, sorted by +0, unsigned): +0 case-folded STHash of the name
 *    (FUN_0203B034), +4 stage, +8 level.
 *  - FUN_020343C8(mgr, name) selects by name: name hash -> (stage, level) -> key -> record index
 *    into +0. The race setup calls it when Race_SetTrack (smos native 8:2) stored a name (setup
 *    +0xB84); otherwise FUN_02034340(mgr, stage, level) selects by key (Grand Prix).
 *  The key only has to be unique: nothing checks that a record's stage/level fields match it. An
 *  expansion therefore gets key (base stage << 16 | 0x100 + n) and otherwise a copy of its base
 *  track's record (world, level, track index, arena flag) with its own name, so everything the
 *  game derives from those fields (minimap, world code, records) behaves as on the base track,
 *  and only the folder differs.
 *
 * Expansions are declared by files "/Expansions/<name>.trk" (normally added by the mod folder):
 *     base  ff_easy      # registry name of the base track (required)
 * <name> (at most 19 characters) is the folder: "Tracks/<name>/Track.pkg". The menus reach it
 * through Race_SetTrack("<name>", slot) (e.g. an edited SetupInGameData table, scripts/ui/smos.py). */
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/romfs.h"
#include "sasr/track_registry.h"

#define TRACK_GLOBALS 0x027E0094u
#define REC_SIZE      0x28u
#define NAME_SIZE     0x0Cu
#define XP_LEVEL_BASE 0x100u

void O_02033E9C(Cpu *c);
void O_020341F8(Cpu *c);
void O_0203421C(Cpu *c);

static SasrTrackExpansion s_xp[SASR_TRACK_EXPANSIONS_MAX];
static int s_nxp, s_scanned;

/* FUN_0203B034: one-at-a-time hash over signed chars, A-Z folded to lower case; "" -> -1. */
static u32 st_hash_fold(const char *s)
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

static void scan(void)
{
    if (s_scanned) return;
    s_scanned = 1;
    int n = sasr_romfs_count();
    for (int i = 0; i < n && s_nxp < SASR_TRACK_EXPANSIONS_MAX; i++) {
        const char *p = sasr_romfs_path_index(i);
        if (!p || !sasr_romfs_match("/Expansions/*.trk", p)) continue;
        const char *stem = strrchr(p, '/') + 1;
        size_t len = strlen(stem) - 4;
        SasrTrackExpansion *x = &s_xp[s_nxp];
        memset(x, 0, sizeof *x);
        if (len == 0 || len >= sizeof x->name) { SLOG_W("tracks: %s: name must be 1-19 characters", p); continue; }
        memcpy(x->name, stem, len);
        u32 size = 0;
        const u8 *d = sasr_romfs_file(p, &size);
        for (u32 o = 0; d && o < size;) {                     /* "key value" lines, '#' comments */
            char line[128];
            u32 l = 0;
            while (o < size && d[o] != '\n') { if (l + 1 < sizeof line) line[l++] = (char)d[o]; o++; }
            o++;
            line[l] = 0;
            char *hash = strchr(line, '#');
            if (hash) *hash = 0;
            char key[32], val[64];
            if (sscanf(line, "%31s %63s", key, val) != 2) continue;
            if (!strcmp(key, "base")) snprintf(x->base, sizeof x->base, "%s", val);
        }
        if (!x->base[0]) { SLOG_W("tracks: %s: no 'base' line", p); continue; }
        s_nxp++;
    }
}

int sasr_track_expansions(const SasrTrackExpansion **list)
{
    scan();
    if (list) *list = s_xp;
    return s_nxp;
}

/* Binary search of a sorted u32 key at +0 of n entries of size sz; returns the index or -(ins+1). */
static int find(u32 arr, u32 n, u32 sz, u32 key)
{
    int lo = 0, hi = (int)n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        u32 k = rd32(arr + (u32)mid * sz);
        if (k < key) lo = mid + 1;
        else if (k > key) hi = mid - 1;
        else return mid;
    }
    return -(lo + 1);
}

/* Open a gap at index at of an array of n entries of size sz (guest memory). */
static void gap(u32 arr, u32 n, u32 sz, u32 at)
{
    for (u32 i = n; i > at; i--)
        for (u32 b = 0; b < sz; b += 4) wr32(arr + i * sz + b, rd32(arr + (i - 1) * sz + b));
}

static void insert(u32 mgr, SasrTrackExpansion *x, u32 serial)
{
    u32 nrec = rd32(mgr + 0x04u), caprec = rd32(mgr + 0x08u), recs = rd32(mgr + 0x0Cu);
    u32 nnam = rd32(mgr + 0x10u), capnam = rd32(mgr + 0x14u), names = rd32(mgr + 0x18u);
    if (nrec >= caprec || nnam >= capnam) { SLOG_W("tracks: registry full, %s skipped", x->name); return; }
    u32 h = st_hash_fold(x->name);
    if (find(names, nnam, NAME_SIZE, h) >= 0) { SLOG_W("tracks: %s is already registered", x->name); return; }
    int bn = find(names, nnam, NAME_SIZE, st_hash_fold(x->base));
    if (bn < 0) { SLOG_W("tracks: %s: base track %s is not registered", x->name, x->base); return; }
    u32 stage = rd32(names + (u32)bn * NAME_SIZE + 4u), level = rd32(names + (u32)bn * NAME_SIZE + 8u);
    int br = find(recs, nrec, REC_SIZE, stage << 16 | level);
    if (br < 0) { SLOG_W("tracks: %s: base record missing", x->name); return; }
    u32 xlevel = XP_LEVEL_BASE + serial, key = stage << 16 | xlevel;
    if (find(recs, nrec, REC_SIZE, key) >= 0) { SLOG_W("tracks: %s: key in use", x->name); return; }

    u32 base[REC_SIZE / 4];
    for (u32 b = 0; b < REC_SIZE / 4; b++) base[b] = rd32(recs + (u32)br * REC_SIZE + b * 4u);
    int at = -(find(recs, nrec, REC_SIZE, key) + 1);
    gap(recs, nrec, REC_SIZE, (u32)at);
    u32 r = recs + (u32)at * REC_SIZE;
    for (u32 b = 0; b < REC_SIZE / 4; b++) wr32(r + b * 4u, base[b]);
    wr32(r, key);
    for (u32 i = 0; i < 0x14u; i++) wr8(r + 4u + i, i < strlen(x->name) ? (u8)x->name[i] : 0);
    wr32(mgr + 0x04u, nrec + 1);

    at = -(find(names, nnam, NAME_SIZE, h) + 1);
    gap(names, nnam, NAME_SIZE, (u32)at);
    wr32(names + (u32)at * NAME_SIZE, h);
    wr32(names + (u32)at * NAME_SIZE + 4u, stage);
    wr32(names + (u32)at * NAME_SIZE + 8u, xlevel);
    wr32(mgr + 0x10u, nnam + 1);

    x->stage = stage;
    x->level = level;
    x->track_index = (s32)base[0x20 / 4];
    x->registered = 1;
    SLOG_I("tracks: expansion %s registered (base %s: world %u level %u, key level 0x%X)",
           x->name, x->base, stage, level, xlevel);
}

void hle_track_mgr_ctor(Cpu *c)
{
    u32 mgr = c->r[0];
    scan();
    O_02033E9C(c);
    for (int i = 0; i < s_nxp; i++) insert(mgr, &s_xp[i], (u32)i);
}

/* The two array constructors take the capacity in r1 (the constructor passes 32 for 27 entries). */
void hle_track_rec_array_init(Cpu *c)  { scan(); c->r[1] += (u32)s_nxp; O_020341F8(c); }
void hle_track_name_array_init(Cpu *c) { scan(); c->r[1] += (u32)s_nxp; O_0203421C(c); }

int sasr_track_expansion_selected(void)
{
    u32 g = rd32(TRACK_GLOBALS);
    if (!sasr_is_ram(g)) return 0;
    s32 cur = (s32)rd32(g);
    u32 n = rd32(g + 4u), recs = rd32(g + 0xCu);
    if (cur < 0 || (u32)cur >= n || !sasr_is_ram(recs)) return 0;
    return (rd32(recs + (u32)cur * REC_SIZE) & 0xFFFFu) >= XP_LEVEL_BASE;
}
