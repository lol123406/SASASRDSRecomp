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
 *     base     ff_easy            # registry name of the base track (required)
 *     title    FIGURE-8 CIRCUIT   # menu name (default: <name>)
 *     picture  mk_cross           # Resource/SumoToolResources/PortTextures/Track_<..>, TrackIcon_<..>
 *     logo     mkds               # .../TrackLogo_<..>
 *     gravity  2.4                # times the game's own (default 1): donor games drop karts faster
 * and Grand Prix cups of them by "/Expansions/<any>.cup": title, about, picture (GPCup_<..>,
 * Topboximg_grandprix_<..>), order (number, sorts the cups) and "tracks a b c d".
 * <name> (at most 19 characters) is the folder: "Tracks/<name>/Track.pkg". The port's menus
 * (scripts/ui/fe) list them through the lib 12 natives (fe_natives.c) and race them with
 * Race_SetTrack("<name>", slot of the base track); $g_SelectedTrackIndex stays a real slot. */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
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
static SasrTrackCup s_cup[SASR_TRACK_CUPS_MAX];
static int s_ncup, s_pick_cup = -1, s_pick_track = -1;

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

/* Next "key value..." line of a text file ('#' starts a comment): value = rest of the line, trimmed. */
static int next_line(const u8 *d, u32 size, u32 *o, char key[32], char *val, size_t nval)
{
    while (d && *o < size) {
        char line[256];
        u32 l = 0;
        while (*o < size && d[*o] != '\n') { if (l + 1 < sizeof line) line[l++] = (char)d[*o]; (*o)++; }
        (*o)++;
        line[l] = 0;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        int at = 0;
        if (sscanf(line, "%31s %n", key, &at) != 1 || !line[at]) continue;
        snprintf(val, nval, "%s", line + at);
        for (size_t n = strlen(val); n && isspace((unsigned char)val[n - 1]); n--) val[n - 1] = 0;
        return 1;
    }
    return 0;
}

static int find_track(const char *name)
{
    for (int i = 0; i < s_nxp; i++) if (!strcmp(s_xp[i].name, name)) return i;
    return -1;
}

static void scan_cup(const char *p)
{
    char key[32], val[256];
    u32 size = 0, o = 0;
    const u8 *d = sasr_romfs_file(p, &size);
    SasrTrackCup *x = &s_cup[s_ncup];
    memset(x, 0, sizeof *x);
    int n = 0;
    while (next_line(d, size, &o, key, val, sizeof val)) {
        if (!strcmp(key, "title")) snprintf(x->title, sizeof x->title, "%.47s", val);
        else if (!strcmp(key, "about")) snprintf(x->about, sizeof x->about, "%.47s", val);
        else if (!strcmp(key, "picture")) snprintf(x->picture, sizeof x->picture, "%.47s", val);
        else if (!strcmp(key, "order")) x->order = atoi(val);
        else if (!strcmp(key, "tracks")) {
            for (char *t = strtok(val, " \t"); t; t = strtok(0, " \t")) {
                int i = find_track(t);
                if (i < 0) { SLOG_W("tracks: %s: no track %s", p, t); return; }
                if (n < 4) x->track[n++] = i;
            }
        }
    }
    if (n != 4 || !x->title[0]) { SLOG_W("tracks: %s: needs a title and 4 tracks", p); return; }
    s_ncup++;
}

static int by_cup_order(const void *a, const void *b)
{
    const SasrTrackCup *x = a, *y = b;
    return x->order != y->order ? (x->order < y->order ? -1 : 1) : strcmp(x->title, y->title);
}

static int by_track_order(const void *a, const void *b)
{
    const SasrTrackExpansion *x = a, *y = b;
    return x->order != y->order ? (x->order < y->order ? -1 : 1) : strcmp(x->name, y->name);
}

/* Put the track list in menu order (the cups' tracks first) and point the cups at the new places. */
static void sort_menu(void)
{
    static char names[SASR_TRACK_CUPS_MAX][4][20];
    qsort(s_cup, (size_t)s_ncup, sizeof s_cup[0], by_cup_order);
    for (int i = 0; i < s_nxp; i++) s_xp[i].order = 0x10000;
    for (int c = s_ncup - 1; c >= 0; c--)
        for (int k = 3; k >= 0; k--) {
            memcpy(names[c][k], s_xp[s_cup[c].track[k]].name, 20);
            s_xp[s_cup[c].track[k]].order = c * 4 + k;
        }
    qsort(s_xp, (size_t)s_nxp, sizeof s_xp[0], by_track_order);
    for (int c = 0; c < s_ncup; c++)
        for (int k = 0; k < 4; k++) s_cup[c].track[k] = find_track(names[c][k]);
}

static void scan(void)
{
    if (s_scanned) return;
    s_scanned = 1;
    int n = sasr_romfs_count();
    for (int i = 0; i < n; i++) {
        const char *p = sasr_romfs_path_index(i);
        if (!p || !sasr_romfs_match("/Expansions/*.trk", p)) continue;
        if (s_nxp >= SASR_TRACK_EXPANSIONS_MAX) { SLOG_W("tracks: more than %d expansions, %s skipped", s_nxp, p); continue; }
        const char *stem = strrchr(p, '/') + 1;
        size_t len = strlen(stem) - 4;
        SasrTrackExpansion *x = &s_xp[s_nxp];
        memset(x, 0, sizeof *x);
        if (len == 0 || len >= sizeof x->name) { SLOG_W("tracks: %s: name must be 1-19 characters", p); continue; }
        x->gravity = 1.0f;
        memcpy(x->name, stem, len);
        snprintf(x->title, sizeof x->title, "%s", x->name);
        u32 size = 0, o = 0;
        const u8 *d = sasr_romfs_file(p, &size);
        char key[32], val[256];
        while (next_line(d, size, &o, key, val, sizeof val)) {
            if (!strcmp(key, "base")) snprintf(x->base, sizeof x->base, "%.19s", val);
            else if (!strcmp(key, "title")) snprintf(x->title, sizeof x->title, "%.47s", val);
            else if (!strcmp(key, "picture")) snprintf(x->picture, sizeof x->picture, "%.47s", val);
            else if (!strcmp(key, "logo")) snprintf(x->logo, sizeof x->logo, "%.47s", val);
            else if (!strcmp(key, "gravity")) x->gravity = strtof(val, NULL);
        }
        if (!x->base[0]) { SLOG_W("tracks: %s: no 'base' line", p); continue; }
        s_nxp++;
    }
    for (int i = 0; i < n && s_ncup < SASR_TRACK_CUPS_MAX; i++) {
        const char *p = sasr_romfs_path_index(i);
        if (p && sasr_romfs_match("/Expansions/*.cup", p)) scan_cup(p);
    }
    sort_menu();
    if (s_nxp) SLOG_I("tracks: %d expansion tracks, %d cups", s_nxp, s_ncup);
}

int sasr_track_cups(const SasrTrackCup **list)
{
    scan();
    if (list) *list = s_cup;
    return s_ncup;
}

void sasr_track_pick_cup(int cup)     { s_pick_cup = cup >= 0 && cup < s_ncup ? cup : -1; }
void sasr_track_pick_track(int track) { s_pick_track = track >= 0 && track < s_nxp ? track : -1; }

int sasr_track_race_track(int mode, int race)
{
    if (mode == 1) return s_pick_track;
    if (mode == 2 && s_pick_cup >= 0 && race >= 0 && race < 4) return s_cup[s_pick_cup].track[race];
    return -1;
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

int sasr_track_expansion_selected(void);
void O_01FFB00C(Cpu *c);

/* Racer handling. A racer launched by a JumpLauncher (state +0xAD0: 1 registered, 2 flying) steers at its
 * target (+0xAD4 xyz) plus a quarter of the horizontal distance left, which lofts the flight. Fine for the
 * game's own short jumps, but Mario Kart DS cannons are several times longer and fly up through a tube:
 * lofted, the kart leaves it through the roof. Long launches of pack tracks take that height off the
 * target again, i.e. fly straight. The call moves the target a little (steering), so only the
 * correction is undone afterwards. */
#define R_POS 0x04u
#define R_JUMP_STATE 0xAD0u
#define R_JUMP_TARGET 0xAD4u
#define R_JUMP_DIST 0xAE0u              /* horizontal distance at the launch, set entering state 2 */
#define CANNON_DIST (2500 << 12)
#define R_VEL 0xA60u                    /* xyz per update */
#define R_GRAVITY 0x718u                /* added to the vertical speed every update (-0.18) */
#define R_STICKY 0xB61u                 /* in a StickyTrack zone: gravity follows the track */

/* Index of the pack track being raced, or -1. */
static int selected_expansion(void)
{
    u32 g = rd32(TRACK_GLOBALS);
    if (!sasr_is_ram(g)) return -1;
    s32 cur = (s32)rd32(g);
    u32 n = rd32(g + 4u), recs = rd32(g + 0xCu);
    if (cur < 0 || (u32)cur >= n || !sasr_is_ram(recs)) return -1;
    u32 level = rd32(recs + (u32)cur * REC_SIZE) & 0xFFFFu;
    return level >= XP_LEVEL_BASE && level - XP_LEVEL_BASE < (u32)s_nxp ? (int)(level - XP_LEVEL_BASE) : -1;
}

/* SASR_LOG_RACER=N (host): the human racer every N handling updates: drift, airborne, launch state. */
static void log_racer(u32 r, u32 state)
{
    static int every = -1, all, n;
    if (every < 0) { const char *e = getenv("SASR_LOG_RACER"); every = e ? atoi(e) : 0; if (every < 0) { all = 1; every = -every; } }
    if (!every) return;
    if (all && rd32(r + 0x834u) != 0) {     /* negative: also every AI racer, each update */
        SLOG_I("ai %08X: pos %.0f %.0f %.0f speed %.2f ground %d air %d fall %d nav %d launch %d", (unsigned)r,
               (s32)rd32(r + 4u) / 4096.0, (s32)rd32(r + 8u) / 4096.0, (s32)rd32(r + 12u) / 4096.0,
               (s32)rd32(r + 0x8C4u) / 4096.0, rd8(r + 0x120u), (int)rd32(r + 0x664u), rd8(r + 0x138u),
               (int)rd32(r + 0xB50u), (int)state);
        return;
    }
    if (rd32(r + 0x834u) != 0 || n++ % every) return;
    SLOG_I("racer %d: pos %.0f %.0f %.0f speed %.2f ground %d air %d fall %d drift %d timer %d nav %d launch %d", n - 1,
           (s32)rd32(r + 4u) / 4096.0, (s32)rd32(r + 8u) / 4096.0, (s32)rd32(r + 12u) / 4096.0,
           (s32)rd32(r + 0x8C4u) / 4096.0, rd8(r + 0x120u), (int)rd32(r + 0x664u), rd8(r + 0x138u),
           rd8(r + 0x85Au), (int)rd32(r + 0x860u), (int)rd32(r + 0xB50u), (int)state);
}

void hle_racer_handling(Cpu *c)
{
    u32 r = c->r[0], state = rd32(r + R_JUMP_STATE);
    log_racer(r, state);
    int xp = selected_expansion();
    if (xp < 0) { O_01FFB00C(c); return; }
    if (state != 1 && state != 2) {
        /* Pack tracks carry the donor's gravity, else every crest of theirs becomes a flight into the next bend. */
        u32 own = rd32(r + R_GRAVITY);
        if (!rd8(r + 0x120u) && !rd8(r + R_STICKY)) wr32(r + R_GRAVITY, (u32)(s32)((float)(s32)own * s_xp[xp].gravity));
        O_01FFB00C(c);
        wr32(r + R_GRAVITY, own);
        return;
    }
    double dx = (double)((s32)rd32(r + R_JUMP_TARGET) - (s32)rd32(r + R_POS));
    double dz = (double)((s32)rd32(r + R_JUMP_TARGET + 8u) - (s32)rd32(r + R_POS + 8u));
    double left = sqrt(dx * dx + dz * dz);
    if ((state == 2 ? (double)(s32)rd32(r + R_JUMP_DIST) : left) < CANNON_DIST) { O_01FFB00C(c); return; }
    /* The game ends a launch only within 50 units of the target on every axis, and steering drags the target along:
     * a racer passing a little above climbs on. End the flight, level, once it reaches or passes the place the
     * launcher named (kept here from state 1). */
    static struct { u32 racer; s32 x, y, z; } aim[16];
    int a = 0;
    while (a < 15 && aim[a].racer && aim[a].racer != r) a++;
    if (state == 1 || aim[a].racer != r) {
        aim[a].racer = r;
        aim[a].x = (s32)rd32(r + R_JUMP_TARGET);
        aim[a].y = (s32)rd32(r + R_JUMP_TARGET + 4u);
        aim[a].z = (s32)rd32(r + R_JUMP_TARGET + 8u);
    }
    double ax = (double)(aim[a].x - (s32)rd32(r + R_POS)), az = (double)(aim[a].z - (s32)rd32(r + R_POS + 8u));
    if (state == 2 && (sqrt(ax * ax + az * az) < (double)(60 << 12) ||
                       ax * (s32)rd32(r + R_VEL) + az * (s32)rd32(r + R_VEL + 8u) < 0)) {
        wr32(r + R_JUMP_STATE, 0);
        wr32(r + R_VEL + 4u, 0);
        O_01FFB00C(c);
        return;
    }
    /* Held on its place every update, so the flight stays a straight line and cannot be steered out of the tube. */
    left = sqrt(ax * ax + az * az);
    wr32(r + R_JUMP_TARGET, (u32)aim[a].x);
    wr32(r + R_JUMP_TARGET + 4u, (u32)(aim[a].y - (s32)(left / 4.0)));
    wr32(r + R_JUMP_TARGET + 8u, (u32)aim[a].z);
    O_01FFB00C(c);
    wr32(r + R_JUMP_TARGET + 4u, (u32)aim[a].y);
}

int sasr_track_expansion_selected(void)
{
    return selected_expansion() >= 0;
}
