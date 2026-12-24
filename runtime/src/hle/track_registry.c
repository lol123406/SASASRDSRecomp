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
 *     music    SEQ_mk_41 1.6      # sequence of /Audio/ssr.sdat (default: the base world's songs), times as loud
 *     sky      1                  # the sky dome stands still in the world, shown at this many times its size
 *     fog      0004080C...        # the 32 densities of the fog (hexadecimal); LevelProperties has its colour and place
 * Next to it, "/Expansions/<name>.pad" (optional): boost panels of any shape and size, painted on the course
 * model: u32 count, then per triangle s32 throw (fx32 upward speed; 0 = boost), s32 forward speed of the throw and
 * 3 x fx32 x,y,z (world); "/Expansions/<name>.gnd" (optional): the sorts of ground, 'GRND', count, then per sort
 * {f32 share of the top speed, f32 share of the sideways slide stopped each step, u32 sound under the wheels (clip of
 * mk_objects.snd), u32 dust off them (k_dust in track_objects.c)}; a floor's sort is in its colour (ground_kind);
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
#include "sasr/sound.h"
#include "sasr/track_registry.h"

#define TRACK_GLOBALS 0x027E0094u
#define REC_SIZE      0x28u
#define NAME_SIZE     0x0Cu
#define XP_LEVEL_BASE 0x100u

void O_02033E9C(Cpu *c);
void O_020341F8(Cpu *c);
void O_0203421C(Cpu *c);
void O_02032468(Cpu *c);
void O_02031D88(Cpu *c);
void F_02028634(Cpu *c);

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
            else if (!strcmp(key, "music")) { if (sscanf(val, "%39s %f", x->music, &x->music_level) < 2) x->music_level = 1.0f; }
            else if (!strcmp(key, "gravity")) x->gravity = strtof(val, NULL);
            else if (!strcmp(key, "sky")) x->sky = strtof(val, NULL);
            else if (!strcmp(key, "fog")) {
                unsigned b;
                for (x->fog = 0; x->fog < 32u && sscanf(val + 2u * x->fog, "%2x", &b) == 1; x->fog++) x->fog_table[x->fog] = (u8)(b & 127u);
                if (x->fog < 32u) { SLOG_W("tracks: %s: fog needs 32 densities", p); x->fog = 0; }
            }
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
void O_02018E30(Cpu *c);
void O_02019090(Cpu *c);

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
#define R_HEADING 0xD8u                 /* the same, level: what the game makes them of every update */
#define R_AXES 0xFCu                    /* the kart's right, up and forward */
#define R_GRAVITY 0x718u                /* added to the vertical speed every update (-0.18) */
#define R_STICKY 0xB61u                 /* in a StickyTrack zone: gravity follows the track */
#define R_GROUND 0x120u
#define R_STAR 0x814u                   /* 1, 2: racers that hurt others and mind no trap (FUN_02035530), as while */
#define R_PROOF_A 0x94Cu                /* one of these counts down */
#define R_PROOF_B 0x958u
#define SPIN_SPEED 0x8000u              /* what the game's traps pass to SpinOut */
#define R_FLOOR 0x1CCu                  /* the ray down hit something; +0x28 = colour of the face (tc) */
#define R_TOP_SPEED 0x6A8u              /* without a boost */
#define R_GRIP 0x704u                   /* share of the sideways slide that stops each update */
#define R_DRIFT_GRIP 0x708u             /* the same in a drift */
#define R_BOOST_TIME 0x854u             /* what the game's boost pad sets, see BOOST_FRESH */
#define BOOST_FRESH 0x800u              /* FUN_0200E708 (BoostPad update) passes this to FUN_02028B70 */
void F_02028B70(Cpu *c);                /* pad boost (racer, &time): speed, animation, sound */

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

/* STTrack load (FUN_02032468): it picks one of the world's songs, sequence number at +0x50, which the race
 * starts later. A pack track with a "music" line gets its own. */
#define T_SONG 0x50u
void hle_track_load(Cpu *c)
{
    u32 track = c->r[0];
    O_02032468(c);
    sasr_sound_own_channels(-1, 1.0f);
    int i = selected_expansion();
    if (i < 0 || !s_xp[i].music[0]) return;
    int seq = sasr_sound_find_seq(s_xp[i].music);
    if (seq < 0) { SLOG_W("tracks: %s: no sequence %s", s_xp[i].name, s_xp[i].music); return; }
    wr32(track + T_SONG, (u32)seq);
    sasr_sound_own_channels(seq, s_xp[i].music_level);
    SLOG_I("tracks: %s: music %s (%d)", s_xp[i].name, s_xp[i].music, seq);
}

/* STRacing::SkyDomePreRender = FUN_02031D88: sets the world matrix's position (0x027E0148, fx32 >> 3) to the camera's
 * and a projection with a far view distance. A sky that stands still in the world and is drawn at scale k looks the same when it follows the camera by 1 - k. Depth is W, and the sky's projection has another scaleW
 * (0x800) than the race view's (*0x021073FC): with the same one, sky and track cover each other by distance, as in MKDS.
 * Drawn at scale k it is k times as near as it looks: scaleW / k gives it its true depth (Coconut Mall: a sea of the sky under the course). */
extern u32 g_sasr_sky_scale_w;

static void place_fog(int i)
{
    static int own;                     /* the game sets its table (0, 4 ... 124) only once */
    int fog = i >= 0 && s_xp[i].fog;
    if (!fog && !own) return;
    for (u32 k = 0; k < 32u; k += 4u) {
        const u8 *t = fog ? s_xp[i].fog_table + k : 0;
        wr32(0x04000360u + k, t ? (u32)t[0] | (u32)t[1] << 8 | (u32)t[2] << 16 | (u32)t[3] << 24 : 0x0C080400u + 0x10101010u * (k / 4u));
    }
    own = fog;
}

void hle_sky_place(Cpu *c)
{
    int i = selected_expansion();
    place_fog(i);
    int still = i >= 0 && s_xp[i].sky > 0;
    if (still) g_sasr_sky_scale_w = (u32)(rd32(0x021073FCu) / s_xp[i].sky + 0.5f);
    O_02031D88(c);
    g_sasr_sky_scale_w = 0;
    if (!still) return;
    for (u32 a = 0x027E0148u; a < 0x027E0154u; a += 4u) wr32(a, (u32)(s32)((double)(s32)rd32(a) * (1.0 - s_xp[i].sky)));
}

/* Animated textures: the converter (scripts/trackpack/mkds_anim.py) puts a table behind a display list,
 *   'TANM', slides, swaps;
 *   slide {offset of s, t of the batch's texture matrix, frames, keys, keys x {frame, s, t (fx32, 1/16 texels)}};
 *   swap  {offsets of the batch's TEXIMAGE and PLTT parameters, frames, keys, keys x {frame, offsets of the two to copy}}.
 *   and after them, optional, 'TENV', count, count x {offset of a batch's texture matrix, width and height of its texture,
 *   angle, angle per frame (2^32 = a turn), frames}: pictures of the surroundings, looked up by the surface normal as the
 *   camera sees it (NNS_G3dFuncSbc_ENVMAP): the middle of the texture faces the camera, its edges lie at right angles.
 *   last, optional, 'TURN', count, count x {offset of a batch's texture matrix, frames, frames x {rows 0 and 1 (s, t each),
 *   row 3 (s, t)}}: textures that turn or change their size.
 * One frame per logic step; stops while the race is paused. */
#define TANM_MAGIC   0x4D4E4154u
#define TENV_MAGIC   0x564E4554u
#define TURN_MAGIC   0x4E525554u
#define VIEW_MATRIX  0x027E00F0u        /* NNS G3D camera matrix, 4 rows of 3 */
#define LIST_SIZE    0x4B8u             /* tNd header: size of the display list that follows at +0x4BC */
#define LIST_START   0x4BCu
#define STEP_COUNT   0x021141E8u        /* logic steps run (hle/hq_track.c) */
#define RACE_PTR     0x027E006Cu        /* race object: +0x78C != 0 = paused */

static u32 s_anim_ticks, s_anim_step;

static u32 anim_clock(void)
{
    u32 step = rd32(STEP_COUNT), d = step - s_anim_step, race = rd32(RACE_PTR);
    s_anim_step = step;
    if (d <= 8 && !(race && rd8(race + 0x78Cu))) s_anim_ticks += d;
    return s_anim_ticks;
}

/* The last of n 12-byte keys that is not after frame f. */
static u32 anim_key(u32 keys, u32 n, u32 f)
{
    u32 lo = 0, hi = n - 1;
    while (lo < hi) {
        u32 mid = (lo + hi + 1) / 2;
        if (rd32(keys + 12u * mid) <= f) lo = mid; else hi = mid - 1;
    }
    return keys + 12u * lo;
}

static void anim_surroundings(u32 list, u32 p, u32 n, u32 tick)
{
    for (u32 e = p; n--; e += 24u) {
        u32 dst = list + rd32(e);
        float w = (float)rd32(e + 4u) * 8.0f, h = (float)rd32(e + 8u) * 8.0f;       /* half the texture, 1/16 texels */
        float turn = (float)(rd32(e + 12u) + rd32(e + 16u) * (tick % rd32(e + 20u))) * (6.2831853f / 4294967296.0f);
        float cs = cosf(turn), sn = sinf(turn);
        for (u32 r = 0; r < 3; r++) {
            float x = (float)(s32)rd32(VIEW_MATRIX + 12u * r), y = -(float)(s32)rd32(VIEW_MATRIX + 12u * r + 4u);
            wr32(dst + 12u * r, (u32)(s32)((x * cs + y * sn) * w));
            wr32(dst + 12u * r + 4u, (u32)(s32)((y * cs - x * sn) * h));
        }
    }
}

void sasr_track_anim(u32 inst)
{
    if (selected_expansion() < 0) return;
    u32 model = rd32(rd32(inst + 0x14u) + 8u * rd32(inst + 0x18u)), file = model ? rd32(model + 0x20u) : 0;
    if (!file) return;
    sasr_track_objects(file, anim_clock());
    u32 list = file + LIST_START, p = list + rd32(file + LIST_SIZE);
    if (!sasr_is_ram(p) || rd32(p) != TANM_MAGIC) return;
    u32 slides = rd32(p + 4u), swaps = rd32(p + 8u), tick = anim_clock();
    for (p += 12u; slides--; ) {
        u32 dst = list + rd32(p), frames = rd32(p + 4u), n = rd32(p + 8u), f = tick % frames, k = anim_key(p + 12u, n, f);
        u32 next = k + 12u < p + 12u + 12u * n ? k + 12u : k, len = rd32(next) - rd32(k);
        for (u32 a = 4u; a <= 8u; a += 4u) {
            s32 v = (s32)rd32(k + a);
            if (len) v += (s32)((s64)((s32)rd32(next + a) - v) * (s64)(f - rd32(k)) / (s64)len);
            wr32(dst + a - 4u, (u32)v);
        }
        p += 12u + 12u * n;
    }
    for (; swaps--; ) {
        u32 n = rd32(p + 12u), k = anim_key(p + 16u, n, tick % rd32(p + 8u));
        wr32(list + rd32(p), rd32(list + rd32(k + 4u)));
        wr32(list + rd32(p + 4u), rd32(list + rd32(k + 8u)));
        p += 16u + 12u * n;
    }
    if (sasr_is_ram(p) && rd32(p) == TENV_MAGIC) {
        u32 n = rd32(p + 4u);
        anim_surroundings(list, p + 8u, n, tick);
        p += 8u + 24u * n;
    }
    if (!sasr_is_ram(p) || rd32(p) != TURN_MAGIC) return;
    u32 turns = rd32(p + 4u);
    for (p += 8u; turns--; ) {
        static const u8 at[6] = { 0, 4, 12, 16, 36, 40 };
        u32 dst = list + rd32(p), frames = rd32(p + 4u), m = p + 8u + 24u * (tick % frames);
        for (u32 k = 0; k < 6; k++) wr32(dst + at[k], rd32(m + 4u * k));
        p += 8u + 24u * frames;
    }
}

/* The sort of ground under a racer, 0 = road. The game has only one, so the converter hides the number in the face's colour: in the lowest
 * bit of each channel (the colour tints karts, too little to see) and the unused one. */
typedef struct { float speed, grip; u32 sound, dust; } Ground;
static Ground s_ground[16];
static u32 s_nground;

static u32 ground_kind(u32 r)
{
    u32 colour = rd32(r + R_FLOOR + 0x28u) & 0xFFFFu;
    if (!rd8(r + R_FLOOR) || (colour & 0x7BDEu) != 0x4210u) return 0;
    u32 g = (colour & 1u) | (colour >> 4 & 2u) | (colour >> 8 & 4u) | (colour >> 12 & 8u);
    return g < s_nground ? g : 0;
}

/* SASR_LOG_RACER=N (host): the human racer every N handling updates: drift, airborne, launch state. */
static void log_racer(u32 r, u32 state)
{
    static int every = -1, all, n;
    if (every < 0) { const char *e = getenv("SASR_LOG_RACER"); every = e ? atoi(e) : 0; if (every < 0) { all = 1; every = -every; } }
    if (!every) return;
    if (all && rd32(r + 0x834u) != 0) {     /* negative: also every AI racer, each update */
        SLOG_I("ai %08X: pos %.0f %.0f %.0f speed %.2f ground %d air %d fall %d nav %d launch %d kind %u", (unsigned)r,
               (s32)rd32(r + 4u) / 4096.0, (s32)rd32(r + 8u) / 4096.0, (s32)rd32(r + 12u) / 4096.0,
               (s32)rd32(r + 0x8C4u) / 4096.0, rd8(r + 0x120u), (int)rd32(r + 0x664u), rd8(r + 0x138u),
               (int)rd32(r + 0xB50u), (int)state, ground_kind(r));
        return;
    }
    if (rd32(r + 0x834u) != 0 || n++ % every) return;
    SLOG_I("racer %d: pos %.0f %.0f %.0f speed %.2f ground %d air %d fall %d drift %d timer %d nav %d launch %d kind %u", n - 1,
           (s32)rd32(r + 4u) / 4096.0, (s32)rd32(r + 8u) / 4096.0, (s32)rd32(r + 12u) / 4096.0,
           (s32)rd32(r + 0x8C4u) / 4096.0, rd8(r + 0x120u), (int)rd32(r + 0x664u), rd8(r + 0x138u),
           rd8(r + 0x85Au), (int)rd32(r + 0x860u), (int)rd32(r + 0xB50u), (int)state, ground_kind(r));
    if (rd32(r + R_BOOST_TIME)) SLOG_I("racer %d: boost %d", n - 1, (int)rd32(r + R_BOOST_TIME));
}

/* Boost panels of the pack track being raced (<name>.pad). */
typedef struct { float up, ahead, x[3], y[3], z[3], x0, x1, z0, z1; } Panel;
static Panel s_panel[1024];
static int s_npanel, s_panel_xp = -1;

static void load_ground(const char *name)
{
    char p[64];
    u32 size = 0, n;
    s_nground = 0;
    snprintf(p, sizeof p, "/Expansions/%s.gnd", name);
    const u8 *d = sasr_romfs_file(p, &size);
    if (!d) return;
    if (size >= 8) memcpy(&n, d + 4, 4);
    if (size < 8 || memcmp(d, "GRND", 4) || !n || n > 16u || size != 8u + n * sizeof(Ground)) { SLOG_W("tracks: %s: bad ground file", p); return; }
    memcpy(s_ground, d + 8, n * sizeof(Ground));
    s_nground = n;
}

static void load_panels(int xp)
{
    char p[64];
    u32 size = 0;
    s_panel_xp = xp;
    s_npanel = 0;
    sasr_track_sounds_load(s_xp[xp].name);
    load_ground(s_xp[xp].name);
    snprintf(p, sizeof p, "/Expansions/%s.pad", s_xp[xp].name);
    const u8 *d = sasr_romfs_file(p, &size);
    if (!d || size < 4) return;
    u32 n;
    memcpy(&n, d, 4);
    if (n > sizeof s_panel / sizeof s_panel[0] || size != 4 + n * 44u) { SLOG_W("tracks: %s: bad size", p); return; }
    for (u32 i = 0; i < n; i++) {
        s32 v[11];
        memcpy(v, d + 4 + i * 44u, 44);
        Panel *q = &s_panel[i];
        q->up = (float)v[0];
        q->ahead = (float)v[1];
        q->x0 = q->z0 = 1e30f; q->x1 = q->z1 = -1e30f;
        for (int k = 0; k < 3; k++) {
            q->x[k] = v[2 + k * 3] / 4096.0f; q->y[k] = v[3 + k * 3] / 4096.0f; q->z[k] = v[4 + k * 3] / 4096.0f;
            q->x0 = fminf(q->x0, q->x[k]); q->x1 = fmaxf(q->x1, q->x[k]);
            q->z0 = fminf(q->z0, q->z[k]); q->z1 = fmaxf(q->z1, q->z[k]);
        }
    }
    s_npanel = (int)n;
    SLOG_I("tracks: %s: %d boost panel faces", s_xp[xp].name, s_npanel);
}

/* The panel under (x, y, z), or NULL. Loops hold faces that stand upright: nearest point in the face's plane. */
static const Panel *panel_at(float x, float y, float z)
{
    for (int i = 0; i < s_npanel; i++) {
        const Panel *q = &s_panel[i];
        if (x < q->x0 - 30 || x > q->x1 + 30 || z < q->z0 - 30 || z > q->z1 + 30) continue;
        float ax = q->x[1] - q->x[0], ay = q->y[1] - q->y[0], az = q->z[1] - q->z[0];
        float bx = q->x[2] - q->x[0], by = q->y[2] - q->y[0], bz = q->z[2] - q->z[0];
        float px = x - q->x[0], py = y - q->y[0], pz = z - q->z[0];
        float nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
        float nn = nx * nx + ny * ny + nz * nz, h = px * nx + py * ny + pz * nz;
        if (nn < 1 || h * h > 30.0f * 30.0f * nn) continue;
        float u = ((py * bz - pz * by) * nx + (pz * bx - px * bz) * ny + (px * by - py * bx) * nz) / nn;
        float v = ((ay * pz - az * py) * nx + (az * px - ax * pz) * ny + (ax * py - ay * px) * nz) / nn;
        if (u >= 0 && v >= 0 && u + v <= 1) return q;
    }
    return 0;
}

/* Boosts a racer on a boosting panel like the game's own pad. Returns the racer's flight if a throwing one sent it
 * up: MKDS sets the upward speed once and holds the kart to a forward speed of the pad's own until it lands, so
 * everybody comes down at the same place whatever they drove at. */
typedef struct { u32 racer; int rest, age; s32 up; float ahead; } Ride;     /* age: updates since the throw, 0 = none */

static Ride *ride_panels(Cpu *c, u32 r)
{
    static Ride seen[16];
    int a = 0;
    while (a < 15 && seen[a].racer && seen[a].racer != r) a++;
    seen[a].racer = r;
    if (seen[a].rest) seen[a].rest--;
    if (!s_npanel) return 0;
    int ground = rd8(r + R_GROUND);
    if (seen[a].age) {
        /* The game derives the speed from the way moved and pulls racers down, so the arc is kept up all the way. The
         * first updates still count as on the ground. */
        if ((ground && seen[a].age > 4) || seen[a].age > 180) seen[a].age = 0;
        else {
            seen[a].age++;
            seen[a].up += (s32)((float)(s32)rd32(r + R_GRAVITY) * s_xp[s_panel_xp].gravity);
            return &seen[a];
        }
    }
    if (!ground) return 0;
    const Panel *q = panel_at((s32)rd32(r + R_POS) / 4096.0f, (s32)rd32(r + R_POS + 4u) / 4096.0f, (s32)rd32(r + R_POS + 8u) / 4096.0f);
    if (q && q->up > 0) {
        seen[a].up = (s32)q->up;
        seen[a].ahead = q->ahead;
        seen[a].age = 1;
        return &seen[a];
    }
    if (!q) return 0;
    if (!seen[a].rest) {
        Cpu saved = *c;
        c->r[13] -= 16;
        wr32(c->r[13], BOOST_FRESH);
        c->r[0] = r;
        c->r[1] = c->r[13];
        c->r[14] = c->ret = saved.ret;      /* returns to C here */
        F_02028B70(c);
        *c = saved;
    } else if ((s32)rd32(r + R_BOOST_TIME) < (s32)BOOST_FRESH) wr32(r + R_BOOST_TIME, BOOST_FRESH);
    seen[a].rest = 10;
    return 0;
}

/* Ground beside the road. As in MKDS (RefreshKartSurface, UpdateKartSpeedLimit) the top speed falls by 5% a step down
 * to the ground's share of it and is back at once on the road; a kart in the air keeps what it had, and a boost or star drives over
 * it at full speed. */
static float slow_ground(u32 r)
{
    static struct { u32 racer; float goal, now; } seen[16];
    static u32 next;                    /* racers move in memory from race to race: a new one takes the oldest place */
    int a = 0;
    while (a < 16 && seen[a].racer != r) a++;
    if (a == 16) { a = (int)(next++ % 16u); seen[a].racer = r; seen[a].goal = seen[a].now = 1; }
    u32 star = rd32(r + R_STAR);
    if (star == 1 || star == 2 || (s32)rd32(r + R_PROOF_B) > 0) seen[a].goal = 1;
    else if (rd8(r + R_GROUND)) { u32 g = ground_kind(r); seen[a].goal = g ? s_ground[g].speed : 1; }
    seen[a].now = fmaxf(seen[a].goal, seen[a].now * 0.951f);
    return seen[a].now;
}

/* Map objects in a racer's way. Spins it out as the game's own traps do (FUN_02035530 -> STRacer::SpinOut, FUN_02028634);
 * walls and bumpers are left to the caller: (nx, nz) = the way out. */
static int touch_objects(Cpu *c, u32 r, float *nx, float *nz)
{
    static struct { u32 racer, rest; } seen[16];
    int a = 0;
    while (a < 15 && seen[a].racer && seen[a].racer != r) a++;
    seen[a].racer = r;
    if (seen[a].rest) seen[a].rest--;
    u32 star = rd32(r + R_STAR);
    int proof = star == 1 || star == 2 || (s32)rd32(r + R_PROOF_A) > 0 || (s32)rd32(r + R_PROOF_B) > 0;
    int what = sasr_track_objects_touch(r, anim_clock(), star == 1 || star == 2 ? 2 : proof || seen[a].rest, nx, nz);
    if (what != SASR_TOUCH_SPIN) {
        if (what != SASR_TOUCH_NONE && getenv("SASR_LOG_HITS"))
            SLOG_I("objects: racer %08X against a %s, speed %.1f, out %.2f %.2f", r, what == SASR_TOUCH_BUMP ? "bumper" : "wall",
                   (s32)rd32(r + 0x8C4u) / 4096.0, *nx, *nz);
        return what;
    }
    seen[a].rest = 90;
    float to = (float)(s32)rd32(r + R_VEL) * *nx + (float)(s32)rd32(r + R_VEL + 8u) * *nz;
    Cpu saved = *c;
    c->r[13] -= 24;
    u32 v = c->r[13];                   /* SpinOut mirrors the racer's way at this; hit from behind it keeps its way */
    wr32(v, to < 0 ? (u32)(s32)(*nx * 4096.0f) : 0);
    wr32(v + 4u, 0);
    wr32(v + 8u, to < 0 ? (u32)(s32)(*nz * 4096.0f) : 0);
    wr32(v + 12u, SPIN_SPEED);
    c->r[0] = r;
    c->r[1] = v;
    c->r[2] = v + 12u;
    c->r[14] = c->ret = saved.ret;      /* returns to C here */
    F_02028634(c);
    *c = saved;
    if (getenv("SASR_LOG_HITS")) SLOG_I("objects: racer %08X spun out", r);
    return what;
}

/* Flight through a cannon, as MKDS has it (AdvanceKartToKeyedPlacement, 0x020708A4): 30 units a step, four times
 * the top speed, and from 1000 units before the landing point on 20 + a hundredth of the way left; the kart points
 * where it flies. World units here are 1.6 of theirs. */
#define CANNON_SPEED 48.0f
#define CANNON_LAND 32.0f
#define CANNON_TILT 0.03f               /* radians a step */
static float s_view_pitch;              /* of the player's flight; the camera follows it (hle/analog.c) */

float sasr_track_view_pitch(void) { return s_view_pitch; }

static float toward(float v, float to, float step) { return v < to ? fminf(v + step, to) : fmaxf(v - step, to); }

/* Turns (x, z) at a and a + 8 about the vertical. */
static void turn_at(u32 a, float cs, float sn)
{
    float x = (float)(s32)rd32(a), z = (float)(s32)rd32(a + 8u);
    wr32(a, (u32)(s32)lrintf(x * cs + z * sn));
    wr32(a + 8u, (u32)(s32)lrintf(z * cs - x * sn));
}

static void cannon_fly(u32 r, u32 vel, const s32 *aim, float *pitch)
{
    float d[3], far;
    for (u32 k = 0; k < 3; k++) d[k] = (float)(aim[k] - (s32)rd32(r + R_POS + 4u * k)) / 4096.0f;
    float flat = sqrtf(d[0] * d[0] + d[2] * d[2]);
    far = sqrtf(flat * flat + d[1] * d[1]);
    if (flat < 1.0f) return;
    float v = fminf(CANNON_SPEED, CANNON_LAND + 0.01f * far) / far * 4096.0f;
    for (u32 k = 0; k < 3; k++) {
        wr32(r + R_VEL + 4u * k, (u32)(s32)(d[k] * v));
        wr32(vel + 4u * k, (u32)(s32)(d[k] * v));
    }
    *pitch = toward(*pitch, atan2f(d[1], flat), CANNON_TILT);
    float cs = cosf(*pitch), sn = sinf(*pitch), x = d[0] / flat, z = d[2] / flat;
    float m[9] = { z, 0, -x, -x * sn, cs, -z * sn, x * cs, sn, z * cs };
    for (u32 k = 0; k < 9; k++) wr32(r + R_AXES + 4u * k, (u32)(s32)(m[k] * 4096.0f));
}

/* Item box: setup (box, place, comes back) and update. */
void hle_item_box_setup(Cpu *c)
{
    s32 at[3];
    for (u32 k = 0; k < 3; k++) at[k] = (s32)rd32(c->r[1] + 4u * k);
    sasr_track_box_set(c->r[0], at);
    O_02018E30(c);
}

void hle_item_box_update(Cpu *c)
{
    if (selected_expansion() >= 0) sasr_track_box_move(c->r[0], anim_clock());
    O_02019090(c);
}

void hle_racer_handling(Cpu *c)
{
    u32 r = c->r[0], state = rd32(r + R_JUMP_STATE);
    log_racer(r, state);
    if (rd32(r + 0x834u) == 0 && state != 2) s_view_pitch = toward(s_view_pitch, 0, CANNON_TILT);
    int xp = selected_expansion();
    if (xp < 0) { O_01FFB00C(c); return; }
    if (state != 1 && state != 2) {
        if (xp != s_panel_xp) load_panels(xp);
        u32 out = c->r[1];
        const Ride *fly = ride_panels(c, r);
        float nx = 0, nz = 0, way[3], turn;
        int wall = touch_objects(c, r, &nx, &nz);
        if (rd8(r + 0x120u) && sasr_track_objects_carry(r, anim_clock(), way, &turn)) {
            for (u32 k = 0; k < 3; k++) wr32(r + R_POS + 4u * k, rd32(r + R_POS + 4u * k) + (u32)(s32)(way[k] * 4096.0f));
            if (turn != 0) {
                float cs = cosf(turn), sn = sinf(turn);
                for (u32 k = 0; k < 6; k++) turn_at(r + R_HEADING + 12u * k, cs, sn);     /* and R_AXES behind it */
                turn_at(r + R_VEL, cs, sn);
            }
            if (rd32(r + 0x834u) == 0 && getenv("SASR_LOG_HITS")) SLOG_I("objects: carried %.2f %.2f %.2f, turned %.3f to %.3f", way[0], way[1], way[2],
                turn * 57.29578f, atan2f((float)(s32)rd32(r + R_AXES + 24u), (float)(s32)rd32(r + R_AXES + 32u)) * 57.29578f);
        }
        /* Pack tracks carry the donor's gravity, else every crest of theirs becomes a flight into the next bend. */
        u32 own = rd32(r + R_GRAVITY);
        if (!rd8(r + 0x120u) && !rd8(r + R_STICKY)) wr32(r + R_GRAVITY, (u32)(s32)((float)(s32)own * s_xp[xp].gravity));
        /* Less grip on ice, sand and such, as mTurnedForwardEaseFactor there: of both games' shares of the slide that stops, the
         * smaller. Players only: the AI steers for the game's own grip (0.2) and slides off every bend with less. */
        u32 top = rd32(r + R_TOP_SPEED), star = rd32(r + R_STAR), g = rd8(r + R_GROUND) && s_nground ? ground_kind(r) : 0;
        s32 grip = (s32)rd32(r + R_GRIP), drift = (s32)rd32(r + R_DRIFT_GRIP), most = g ? (s32)(s_ground[g].grip * 4096.0f) : 4096;
        if (rd32(r + 0x834u) != 1 && star != 2 && (s32)rd32(r + R_PROOF_B) <= 0) {
            if (grip > most) wr32(r + R_GRIP, (u32)most);
            if (drift > most) wr32(r + R_DRIFT_GRIP, (u32)most);
        }
        if (g && s_ground[g].dust) sasr_track_dust(r, s_ground[g].dust, anim_clock());
        if (g && s_ground[g].sound) sasr_track_sounds_roll(r, s_ground[g].sound, anim_clock());
        wr32(r + R_TOP_SPEED, (u32)(s32)((float)(s32)top * slow_ground(r)));
        O_01FFB00C(c);
        wr32(r + R_TOP_SPEED, top);
        wr32(r + R_GRIP, (u32)grip);
        wr32(r + R_DRIFT_GRIP, (u32)drift);
        wr32(r + R_GRAVITY, own);
        if (wall == SASR_TOUCH_SOLID || wall == SASR_TOUCH_BUMP) {
            float vx = (float)(s32)rd32(r + R_VEL), vz = (float)(s32)rd32(r + R_VEL + 8u), to = vx * nx + vz * nz;
            float want = (wall == SASR_TOUCH_BUMP ? 8.0f : 1.0f) * 4096.0f;
            if (wall == SASR_TOUCH_SOLID && -0.3f * to > want) want = -0.3f * to;
            if (to < want) {
                vx += (want - to) * nx; vz += (want - to) * nz;
                wr32(r + R_VEL, (u32)(s32)vx); wr32(out, (u32)(s32)vx);
                wr32(r + R_VEL + 8u, (u32)(s32)vz); wr32(out + 8u, (u32)(s32)vz);
            }
        }
        if (fly) {
            float vx = (float)(s32)rd32(r + R_VEL), vz = (float)(s32)rd32(r + R_VEL + 8u), v = sqrtf(vx * vx + vz * vz);
            /* MKDS: the limit falls by 5% a step down to the pad's. A slow kart gets there on its own; racers here take
             * longer, and one that respawns in front of the pit would fall in forever, so the pad pushes it. */
            if (v > 3 * 4096.0f) {
                float to = (v > fly->ahead ? fmaxf(fly->ahead, v * 0.94f) : fminf(fly->ahead, v + 1.5f * 4096.0f)) / v;
                wr32(r + R_VEL, (u32)(s32)(vx * to)); wr32(out, (u32)(s32)(vx * to));
                wr32(r + R_VEL + 8u, (u32)(s32)(vz * to)); wr32(out + 8u, (u32)(s32)(vz * to));
            }
            wr32(r + R_VEL + 4u, (u32)fly->up); wr32(out + 4u, (u32)fly->up);
        }
        return;
    }
    double dx = (double)((s32)rd32(r + R_JUMP_TARGET) - (s32)rd32(r + R_POS));
    double dz = (double)((s32)rd32(r + R_JUMP_TARGET + 8u) - (s32)rd32(r + R_POS + 8u));
    double left = sqrt(dx * dx + dz * dz);
    if ((state == 2 ? (double)(s32)rd32(r + R_JUMP_DIST) : left) < CANNON_DIST) { O_01FFB00C(c); return; }
    /* The game ends a launch only within 50 units of the target on every axis, and steering drags the target along:
     * a racer passing a little above climbs on. End the flight, level, once it reaches or passes the place the
     * launcher named (kept here from state 1). */
    static struct { u32 racer; s32 x, y, z; float pitch; } aim[16];
    int a = 0;
    while (a < 15 && aim[a].racer && aim[a].racer != r) a++;
    if (state == 1 || aim[a].racer != r) {
        aim[a].racer = r;
        aim[a].x = (s32)rd32(r + R_JUMP_TARGET);
        aim[a].y = (s32)rd32(r + R_JUMP_TARGET + 4u);
        aim[a].z = (s32)rd32(r + R_JUMP_TARGET + 8u);
        aim[a].pitch = 0;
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
    u32 vel = c->r[1];
    O_01FFB00C(c);
    wr32(r + R_JUMP_TARGET + 4u, (u32)aim[a].y);
    if (state != 2) return;
    const s32 to[3] = { aim[a].x, aim[a].y, aim[a].z };
    cannon_fly(r, vel, to, &aim[a].pitch);
    if (rd32(r + 0x834u) == 0) s_view_pitch = aim[a].pitch;
}

int sasr_track_expansion_selected(void)
{
    return selected_expansion() >= 0;
}
