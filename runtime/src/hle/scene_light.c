/* Scene lighting, game side (sasr/scene_light.h). */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/romfs.h"
#include "sasr/hq_track.h"
#include "sasr/scene_light.h"

#define STEP_COUNT  0x021141E8u      /* logic steps run (hle/hq_track.c) */
#define RACE_PTR    0x027E006Cu      /* race object: +0x78C != 0 = paused */
#define RACE_PAUSED 0x78Cu
#define FADER_PTR   0x02114A04u      /* screen fader: +0x14 colour, +0x1C strength, +0x20 target (20.12) */
#define MAX_LIGHTS  128

#define RACE_NRACERS 0x774u
#define RACERS      0x027E0074u     /* pointers to the race's racers */
#define RACER_VT    0x0210592Cu
#define R_POS       0x04u           /* fx32 x, y, z; then the rotation's rows: right, up +0x1C, ahead +0x28 */
#define R_UP        0x1Cu
#define R_AHEAD     0x28u
/* Boost flames, set by 0x0202D9C8 from the drift charge (+0x85C) against Boost Time 1..3 (+0x720..) and
 * the boost state (+0x814): size 1, 2 blue, 4 amber, 6 red; size and colours approached step by step. */
#define R_FLAME     0x77Cu          /* fx32 size */
#define R_FLAMECOL  0x796u          /* BGR555, the outer colour */
#define R_FLAMEOBJ  0x774u          /* the two flame objects (0 = none), placed by 0x0202B8AC */
#define INST_OWNER  0x20u           /* scene instance: its object + 4 */
#define MAX_FLAMES  6
#define FLAME_LIGHTS 2              /* of the frame's lights, for flames and item boxes; the rest stay for the track */
/* Item box (update 0x02019090): base position, steps until it is back (0 = there, blinks below 30). */
#define BOX_VT      0x02104010u
#define B_BASE      0x74u
#define B_GONE      0x84u
#define MAX_BOXES   128
#define MAX_ROWS    24
#define MAX_PIECES  128             /* "object" lines of a file */
#define MAX_GLOWS   64              /* of them on the objects of one picture */
#define ROW_WIDTH   300.0f          /* boxes this near to the first one of a row share a light */

int g_sasr_light_level, g_sasr_light_night, g_sasr_scene_camera;

enum { ANIM_STEADY, ANIM_PULSE, ANIM_BEAT, ANIM_FLICKER };
typedef struct { float pos[3], radius, col[3], period, min, phase; int anim; } Light;

static char s_dir[2][768], s_track[32];
static volatile int s_dirty;
static int s_loaded, s_n, s_marked;     /* loaded: the file has lighting (not only "night") */
static int s_night;                     /* the NIGHT mood applies on this track */
static Light s_light[MAX_LIGHTS];
static float s_ambient[3], s_keep[3], s_steps, s_gain;
static int s_apk;                       /* the data is for the APK model of the track */
static float s_flash[3], s_flash_len;
static u32 s_flash_at, s_last_fade;     /* tick of the last lightning (0 = none), fader strength */
#define BOX_COLOUR { 0.95f, 0.72f, 0.22f }
typedef struct { float pos[3], radius, col[3]; } Flame;
static struct { int n; Flame f[MAX_FLAMES + MAX_ROWS + MAX_GLOWS]; } s_flames[4];  /* all that moves, per list, SasrGxNative.arg */
static struct { u32 obj; float on; } s_box[MAX_BOXES];          /* every item box drawn so far in this race */
static int s_nbox;
static struct { u32 hash; int nth, piece; Light L; } s_piece[MAX_PIECES];  /* piece: its number in the chunk s_piece_file */
static int s_npiece, s_nglow;
static u32 s_piece_file;
static Flame s_glow[MAX_GLOWS];         /* this scene's */
static u32 s_box_race, s_box_tick;
static u32 s_flame_at;
static u32 s_flame_obj[2 * MAX_FLAMES]; /* this scene's flame objects */
static int s_nflame_obj;
static u32 s_ticks, s_last_step;        /* animation clock: logic steps, stops while paused */

static void on_read(const char *path)
{
    if (strncmp(path, "/Tracks/", 8)) return;
    char d[32];
    size_t n = 0;
    for (const char *p = path + 8; *p && *p != '/'; p++) {
        if (n + 1 >= sizeof d) return;
        d[n++] = (char)tolower((unsigned char)*p);
    }
    d[n] = 0;
    if (!strcmp(d, "common") || !strcmp(d, s_track)) return;
    memcpy(s_track, d, n + 1);
    s_dirty = 1;
}

void sasr_light_init(const char *user_dir, const char *dir)
{
    snprintf(s_dir[0], sizeof s_dir[0], "%s", user_dir ? user_dir : "");
    snprintf(s_dir[1], sizeof s_dir[1], "%s", dir);
    sasr_romfs_add_listener(on_read);
}

void sasr_light_reload(void) { s_dirty = 1; }

/* What follows the word: X Y Z RADIUS R G B [anim PERIOD MIN [PHASE]] */
static int parse_light(const char *p, Light *L)
{
    char anim[16] = "";
    memset(L, 0, sizeof *L);
    int n = sscanf(p, "%f %f %f %f %f %f %f %15s %f %f %f", &L->pos[0], &L->pos[1], &L->pos[2], &L->radius,
                   &L->col[0], &L->col[1], &L->col[2], anim, &L->period, &L->min, &L->phase);
    if (n < 7 || !(L->radius > 0.0f)) return 0;
    if (n == 7) return 1;
    L->anim = !strcmp(anim, "pulse") ? ANIM_PULSE : !strcmp(anim, "beat") ? ANIM_BEAT : !strcmp(anim, "flicker") ? ANIM_FLICKER : 0;
    return L->anim && n >= 10 && L->period >= 1.0f;
}

static void load(void)
{
    s_loaded = 0; s_night = 0; s_n = 0; s_steps = 0.0f; s_gain = 1.0f;
    s_ambient[0] = s_ambient[1] = s_ambient[2] = s_keep[0] = s_keep[1] = s_keep[2] = 1.0f;
    s_npiece = 0; s_piece_file = 0;
    s_flash_len = 0.0f; s_flash_at = 0; s_last_fade = ~0u;
    char path[832], line[256];
    FILE *f = NULL;
    /* The APK's models have other lamps than the DS tracks: data of their own, if there is any. */
    for (int i = s_apk ? 0 : 2; i < 4 && !f && s_track[0]; i++) {
        if (!s_dir[i & 1][0]) continue;
        snprintf(path, sizeof path, "%s/%s%s.txt", s_dir[i & 1], i < 2 ? "apk_" : "", s_track);
        f = fopen(path, "r");
    }
    if (!f) { SLOG_I("lighting: no data for track %s", s_track); return; }
    int night = -1, tint = 0;
    for (int no = 1; fgets(line, sizeof line, f); no++) {
        char *h = strchr(line, '#');
        if (h) *h = 0;
        char *p = line;
        while (isspace((unsigned char)*p)) p++;
        if (!*p) continue;
        if (sscanf(p, "ambient %f %f %f", &s_ambient[0], &s_ambient[1], &s_ambient[2]) == 3) { tint = 1; continue; }
        if (sscanf(p, "night %d", &night) == 1) continue;
        if (sscanf(p, "flash %f %f %f %f", &s_flash[0], &s_flash[1], &s_flash[2], &s_flash_len) == 4) continue;
        if (sscanf(p, "gain %f", &s_gain) == 1) continue;
        if (sscanf(p, "keep %f %f %f", &s_keep[0], &s_keep[1], &s_keep[2]) == 3) continue;
        if (sscanf(p, "steps %f", &s_steps) == 1) continue;
        if (s_n < MAX_LIGHTS && !strncmp(p, "light ", 6) && parse_light(p + 6, &s_light[s_n])) { s_n++; continue; }
        int used = 0;
        if (s_npiece < MAX_PIECES && sscanf(p, "object %x %d %n", &s_piece[s_npiece].hash, &s_piece[s_npiece].nth, &used) == 2
            && used && parse_light(p + used, &s_piece[s_npiece].L)) { s_npiece++; continue; }
        SLOG_W("lighting: %s:%d ignored", path, no);
    }
    fclose(f);
    s_loaded = tint || s_n;
    /* Night over a sunny course looked wrong (user): its sky, clouds and light shafts are painted for the day. */
    s_night = night >= 0 ? night != 0 : fminf(s_ambient[0], fminf(s_ambient[1], s_ambient[2])) < 0.99f;
    SLOG_I("lighting: %s, %d lights, %d on objects, night %s", path, s_n, s_npiece, s_night ? "yes" : "no");
}

/* The Final Fortress worlds roll a 1 in 500 chance every step for lightning (0x02031746): a white
 * screen fade from strength 15 to 0 plus the sound. Every other white fade starts at 31. */
static void watch_lightning(void)
{
    u32 f = rd32(FADER_PTR);
    if (!f) return;
    u32 now = rd32(f + 0x1C);
    if (!s_last_fade && now >= 0xB000u && now <= 0xF000u && !rd32(f + 0x20) && rd16(f + 0x14) == 0x7FFFu) {
        s_flash_at = s_ticks ? s_ticks : 1;
        SLOG_D("lighting: lightning at tick %u", s_ticks);
    }
    s_last_fade = now;
}

/* Two strokes, the second weaker: the first is mostly behind the game's white screen (15 steps). */
static float flash_level(void)
{
    if (!s_flash_at || s_flash_len <= 0.0f) return 0.0f;
    float t = (float)(s_ticks - s_flash_at) / s_flash_len;
    if (t >= 1.0f) return 0.0f;
    float k = expf(-t * 5.0f);
    if (t > 0.3f) k += 0.6f * fminf(1.0f, (t - 0.3f) / 0.05f) * expf(-(t - 0.3f) * 6.0f);
    return k * fminf(1.0f, (1.0f - t) * 5.0f);
}

/* The racers' flames as the list being built shows them. */
static void read_flames(void)
{
    u32 race = rd32(RACE_PTR);
    if (!race) return;
    u32 count = rd32(race + RACE_NRACERS);
    for (u32 i = 0; i < count && i < MAX_FLAMES; i++) {
        u32 r = rd32(RACERS + 4u * i);
        if (!sasr_is_ram(r) || rd32(r) != RACER_VT) continue;
        float size = (float)(s32)rd32(r + R_FLAME) / 4096.0f;
        if (size < 0.1f) continue;
        size = fminf(size, 6.0f);
        Flame *L = &s_flames[s_flame_at].f[s_flames[s_flame_at].n++];
        for (u32 c = 0; c < 3; c++)         /* behind the kart, a little above the road */
            L->pos[c] = ((float)(s32)rd32(r + R_POS + 4u * c) - 48.0f * (float)(s32)rd32(r + R_AHEAD + 4u * c)
                         + 12.0f * (float)(s32)rd32(r + R_UP + 4u * c)) / 4096.0f;
        u32 bgr = rd16(r + R_FLAMECOL);
        float v[3] = { (float)(bgr & 31u), (float)((bgr >> 5) & 31u), (float)((bgr >> 10) & 31u) };
        float top = fmaxf(1.0f, fmaxf(v[0], fmaxf(v[1], v[2])));
        u32 h = (s_ticks / 2u + 1u + 7u * i) * 2654435761u;
        float k = (0.28f + 0.05f * size) * fminf(1.0f, size) * (0.92f + 0.08f * (float)((h ^ (h >> 15)) & 255u) / 255.0f);
        for (int c = 0; c < 3; c++) L->col[c] = k * (0.03f + 0.97f * v[c] / top);
        L->radius = 90.0f + 45.0f * size;
    }
}

/* The item boxes glow. They are known from their first draw on, not only while in view: a box beside the
 * camera still lights the road. */
static void read_boxes(void)
{
    typedef struct { float seed[3], sum[3], on; } Row;
    static Row row[MAX_ROWS];
    int nr = 0, kept = 0;
    u32 d = s_ticks - s_box_tick;
    s_box_tick = s_ticks;
    float step = (float)(d > 12 ? 12 : d) / 8.0f;
    for (int i = 0; i < s_nbox; i++) {
        u32 o = s_box[i].obj;
        if (rd32(o) != BOX_VT) continue;
        float on = s_box[i].on, want = rd32(o + B_GONE) ? 0.0f : 1.0f, p[3];
        on = on < want ? fminf(want, on + step) : fmaxf(want, on - step);
        s_box[kept].obj = o; s_box[kept++].on = on;
        for (u32 c = 0; c < 3; c++) p[c] = (float)(s32)rd32(o + B_BASE + 4u * c) / 4096.0f;
        int k = 0;
        for (; k < nr; k++) {
            float x = p[0] - row[k].seed[0], y = p[1] - row[k].seed[1], z = p[2] - row[k].seed[2];
            if (x * x + y * y + z * z < ROW_WIDTH * ROW_WIDTH) break;
        }
        if (k == nr) {
            if (nr == MAX_ROWS) continue;
            memset(&row[nr], 0, sizeof row[nr]);
            memcpy(row[nr++].seed, p, sizeof p);
        }
        for (int c = 0; c < 3; c++) row[k].sum[c] += on * p[c];
        row[k].on += on;
    }
    s_nbox = kept;
    for (int k = 0; k < nr; k++) {
        if (row[k].on < 0.02f) continue;
        Flame *L = &s_flames[s_flame_at].f[s_flames[s_flame_at].n++];
        for (int c = 0; c < 3; c++) L->pos[c] = row[k].sum[c] / row[k].on;
        float b = fminf(1.0f, row[k].on) * (0.7f + 0.1f * fminf(4.0f, row[k].on));
        static const float col[3] = BOX_COLOUR;
        for (int c = 0; c < 3; c++) L->col[c] = b * col[c];
        L->radius = 220.0f + 30.0f * fminf(4.0f, row[k].on);
    }
}

static u8 box_seen(u32 owner)
{
    if (!sasr_is_ram(owner) || rd32(owner) != BOX_VT) return 0;
    int i = 0;
    while (i < s_nbox && s_box[i].obj != owner) i++;
    if (i == s_nbox && i < MAX_BOXES) { s_box[i].obj = owner; s_box[i].on = 0.0f; s_nbox++; }
    return GXP_GLOW;
}

/* The racers' flame objects: their instances' polygons keep their own colours. */
static void find_flame_objects(void)
{
    s_nflame_obj = 0;
    u32 race = rd32(RACE_PTR), count = race ? rd32(race + RACE_NRACERS) : 0;
    for (u32 i = 0; i < count && i < MAX_FLAMES; i++) {
        u32 r = rd32(RACERS + 4u * i);
        if (!sasr_is_ram(r) || rd32(r) != RACER_VT) continue;
        for (u32 k = 0; k < 2; k++) {
            u32 o = rd32(r + R_FLAMEOBJ + 4u * k);
            if (o) s_flame_obj[s_nflame_obj++] = o;
        }
    }
}

u8 sasr_light_inst_begin(u32 inst)
{
    if (!g_sasr_light_level) return 0;
    u32 owner = rd32(inst + INST_OWNER) - 4u;
    for (int i = 0; i < s_nflame_obj; i++) if (s_flame_obj[i] == owner) return GXP_GLOW;
    return box_seen(owner);
}

void sasr_light_scene_begin(void)
{
    s_marked = 0;
    s_nflame_obj = 0;
    s_nglow = 0;
    if (!g_sasr_light_level) return;
    if (s_apk != sasr_hqtrack_on()) { s_apk = !s_apk; s_dirty = 1; }
    if (s_dirty) { s_dirty = 0; load(); }
    find_flame_objects();
    u32 step = rd32(STEP_COUNT), d = step - s_last_step, race = rd32(RACE_PTR);
    s_last_step = step;
    if (race != s_box_race) { s_box_race = race; s_nbox = 0; }
    if (d <= 8 && !(race && rd8(race + RACE_PAUSED))) s_ticks += d;
    if (s_loaded && s_flash_len > 0.0f) watch_lightning();
}

void sasr_light_inst_end(u32 inst)
{
    /* After a track chunk's draw, which loaded the scene projection and viewport. */
    if (!(g_sasr_light_level || g_sasr_scene_camera) || s_marked || !sasr_hqtrack_is_chunk(inst)) return;
    SasrGxNative n;
    memset(&n, 0, sizeof n);
    n.kind = SASR_GXN_CAMERA;
    sasr_hqtrack_camera(n.world_to_view);
    s_flame_at = (s_flame_at + 1) & 3u;
    s_flames[s_flame_at].n = 0;
    n.arg = s_flame_at;
    s_marked = sasr_gx_add_native(&n);
}

static float level(const Light *L)
{
    if (!L->anim) return 1.0f;
    float t = ((float)(s_ticks % 1000000u) + L->phase) / L->period, f = t - floorf(t), k;
    if (L->anim == ANIM_PULSE) k = 0.5f - 0.5f * cosf(f * 6.2831853f);
    else if (L->anim == ANIM_BEAT) k = f < 0.12f ? f / 0.12f : expf(-(f - 0.12f) * 5.0f);
    else {
        /* Flicker: a new random level every period. */
        u32 h = ((u32)t + 1u) * 2654435761u;
        k = (float)((h ^ (h >> 15)) & 255u) / 255.0f;
    }
    return L->min + (1.0f - L->min) * k;
}

#define DAY_REACH 5.0f              /* by daylight lights this many radii away change nothing one could see */

/* The pieces the "object" lines mean: the chunk's texture table names each texture's place in the list. */
static void find_pieces(u32 file)
{
    s_piece_file = file;
    u32 list = file + 0x4BCu, t = list + rd32(file + 0x420u), np = rd32(t + 8u), ntex = rd32(file + 0x42Cu);
    int found = 0;
    for (int i = 0; i < s_npiece; i++) {
        int nth = s_piece[i].nth;
        s_piece[i].piece = -1;
        for (u32 k = 0; k < np && s_piece[i].piece < 0; k++) {
            u32 from = rd32(t + 16u + 8u * k), to = rd32(t + 20u + 8u * k);
            for (u32 e = 0; e < ntex && e < 64u; e++) {
                u32 at = rd32(file + 0x30u + 16u * e);
                if (rd32(file + 0x2Cu + 16u * e) != s_piece[i].hash || at < from || at >= to) continue;
                if (!nth--) { s_piece[i].piece = (int)k; found++; }
                break;
            }
        }
    }
    SLOG_I("lighting: %d of %d object lights found", found, s_npiece);
}

static float level(const Light *L);

void sasr_light_piece(u32 file, u32 piece, const s32 *m)
{
    if (!g_sasr_light_level || !s_npiece || s_dirty) return;
    if (s_piece_file != file) find_pieces(file);
    for (int i = 0; i < s_npiece && s_nglow < MAX_GLOWS; i++) {
        if (s_piece[i].piece != (int)piece) continue;
        const Light *L = &s_piece[i].L;
        Flame *G = &s_glow[s_nglow++];
        float k = level(L) * s_gain;
        for (int c = 0; c < 3; c++) {
            G->pos[c] = (L->pos[0] * (float)m[c] + L->pos[1] * (float)m[3 + c] + L->pos[2] * (float)m[6 + c] + (float)m[9 + c]) / 4096.0f;
            G->col[c] = L->col[c] * k;
        }
        G->radius = L->radius;
    }
}

/* The scene is built: what moves in it goes with the list that got the camera. */
void sasr_light_scene_end(void)
{
    if (!g_sasr_light_level || !s_marked) return;
    read_flames();
    read_boxes();
    for (int i = 0; i < s_nglow; i++) s_flames[s_flame_at].f[s_flames[s_flame_at].n++] = s_glow[i];
}

/* The frame's candidates, nearest first. */
typedef struct { float d, v[3], w, col[3]; } Near;

static void consider(Near *best, int *n, int want, const float M[16], const float pos[3], float radius, const float col[3], float k)
{
    float v[3], r = radius / 8.0f;
    for (int c = 0; c < 3; c++) v[c] = pos[0] * M[c] + pos[1] * M[4 + c] + pos[2] * M[8 + c] + M[12 + c];
    /* Distance in the light's own radii: how much of the picture it can reach. */
    float d = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) / r;
    /* Behind the camera (it looks along -z): ranks lower the less it can reach into the picture.
     * Gradual, as the fade below depends on every rank. */
    if (v[2] > 0.0f) d *= 1.0f + 2.0f * v[2] / r;
    int at = *n < want + 1 ? *n : want + 1;
    while (at > 0 && best[at - 1].d > d) { if (at <= want) best[at] = best[at - 1]; at--; }
    if (at > want) return;
    best[at].d = d; best[at].w = 1.0f / (r * r);
    memcpy(best[at].v, v, sizeof v);
    for (int c = 0; c < 3; c++) best[at].col[c] = col[c] * k;
    if (*n <= want) ++*n;
}

/* The first light left out sets where the others fade out, so none pops when ranks change. slots may lie
 * between two counts: then the last light is on its way out. */
static float cut_at(const Near *best, int n, float slots)
{
    int i = (int)slots;
    float f = slots - (float)i, a = i < n ? best[i].d : 1e9f, b = i + 1 < n ? best[i + 1].d : 1e9f;
    if (f <= 0.0f) return a;
    /* No light beyond: the last one leaves over the range its own distance gives. */
    if (b > 1e8f) b = a < 1e8f ? a / 0.7f : b;
    return a > 1e8f ? a : a + f * (b - a);
}
static int emit(SasrLightFrame *out, int at, const Near *best, int n, int want, float cut, const float *weight)
{
    for (int k = 0; k < n && k < want; k++, at++) {
        float a = cut < 1e8f ? fmaxf(0.0f, fminf(1.0f, (cut - best[k].d) / (0.2f * cut))) : 1.0f;
        if (weight) a *= weight[k];
        memcpy(out->pos[at], best[k].v, sizeof best[k].v);
        out->pos[at][3] = best[k].w;
        for (int c = 0; c < 3; c++) out->col[at][c] = best[k].col[c] * a;
    }
    return at;
}

/* Night. The track's own tint at a fixed darkness; sunny ones get moonlight. Its lamps are
 * stronger, warm ones less so and paler: on the dark picture they stained the karts. */
#define NIGHT_AMBIENT 0.24f
#define NIGHT_GAIN    1.45f
static void night_ambient(float a[3], float keep[3])
{
    static const float moon[3] = { 0.62f, 0.72f, 1.0f };
    /* What is pale is a lamp on a dark track, but sky, snow and road on a sunny one: that gets dark too. */
    float top = fmaxf(a[0], fmaxf(a[1], a[2])), day = fmaxf(0.0f, fminf(1.0f, (top - 0.65f) / 0.35f));
    for (int c = 0; c < 3; c++) {
        float hue = top > 0.0f ? a[c] / top : 0.0f;
        hue += day * (moon[c] - hue);
        a[c] = fminf(top, NIGHT_AMBIENT + 0.18f * day) * hue;
        keep[c] = 1.0f + day * (0.50f * hue - 1.0f);
    }
}
static float night_light(float col[3])
{
    float top = fmaxf(col[0], fmaxf(col[1], col[2]));
    float warm = top > 0.0f ? fmaxf(0.0f, (col[0] - col[2]) / top) : 0.0f;
    for (int c = 0; c < 3; c++) col[c] += 0.15f * warm * (top - col[c]);
    return NIGHT_GAIN - 0.35f * warm;
}

/* A flame takes one of the track's lights: that one fades out first, then the flame's fades in, and
 * back. s_share = steps done, two per flame. Returns the lights taken (fractions while fading). */
#define SHARE_TICKS 6.0f
#define FLAME_REACH 4.0f            /* flames this many radii away light nothing worth a lamp */
static float s_share;
static u32 s_share_tick;
static float share_flames(int near, float weight[FLAME_LIGHTS])
{
    u32 d = s_ticks - s_share_tick;
    s_share_tick = s_ticks;
    float want = 2.0f * (float)near, step = (float)(d > 12 ? 12 : d) / SHARE_TICKS, taken = 0.0f;
    s_share = s_share < want ? fminf(want, s_share + step) : fmaxf(want, s_share - step);
    for (int i = 0; i < FLAME_LIGHTS; i++) {
        taken += fmaxf(0.0f, fminf(1.0f, s_share - 2.0f * (float)i));
        weight[i] = fmaxf(0.0f, fminf(1.0f, s_share - 2.0f * (float)i - 1.0f));
    }
    return taken;
}

int sasr_light_latch(const SasrGxNative *cam, SasrLightFrame *out)
{
    if (g_sasr_light_level <= 0) return 0;
    int night = g_sasr_light_night && s_night, nflames = s_flames[cam->arg & 3u].n;
    if (!s_loaded && !night && !nflames) return 0;
    const float *M = cam->world_to_view;
    const Flame *F = s_flames[cam->arg & 3u].f;
    Near best[SASR_LIGHT_MAX + 1];
    memset(out, 0, sizeof *out);
    out->steps = s_steps;
    int day = !night && s_ambient[0] == 1.0f && s_ambient[1] == 1.0f && s_ambient[2] == 1.0f;
    float fl = flash_level(), amb[3] = { s_ambient[0], s_ambient[1], s_ambient[2] };
    for (int c = 0; c < 3; c++) out->keep[c] = 1.0f;
    if (night) night_ambient(amb, out->keep);
    for (int c = 0; c < 3; c++) out->keep[c] *= s_keep[c];
    for (int c = 0; c < 3; c++) out->ambient[c] = fminf(1.9f, amb[c] + s_flash[c] * fl);    /* < 2: lowp in the shaders */
    int n = 0, at = 0;
    for (int i = 0; i < nflames; i++) consider(best, &n, FLAME_LIGHTS, M, F[i].pos, F[i].radius, F[i].col, 1.0f);
    float weight[FLAME_LIGHTS];
    int near = 0;
    while (near < n && near < FLAME_LIGHTS && best[near].d < FLAME_REACH) near++;
    float slots = (float)SASR_LIGHT_MAX - share_flames(near, weight);
    for (int i = 0; i < near; i++) weight[i] *= fminf(1.0f, FLAME_REACH - best[i].d);
    int lamps = SASR_LIGHT_MAX - near;      /* the slots left; a flame without its share yet has weight 0 */
    if ((float)lamps < slots) { near = SASR_LIGHT_MAX - (int)ceilf(slots); lamps = SASR_LIGHT_MAX - near; }
    at = emit(out, 0, best, near, near, cut_at(best, n, (float)FLAME_LIGHTS), weight);
    n = 0;
    for (int i = 0; i < s_n; i++) {
        float col[3], k = level(&s_light[i]) * s_gain;
        memcpy(col, s_light[i].col, sizeof col);
        if (night) k *= night_light(col);
        consider(best, &n, SASR_LIGHT_MAX, M, s_light[i].pos, s_light[i].radius, col, k);
    }
    float cut = cut_at(best, n, slots);
    emit(out, at, best, n, lamps, day ? fminf(cut, DAY_REACH) : cut, NULL);
    if (!day || fl > 0.0f) return 1;
    /* The plain picture, unless a light shines: nothing to pay for in between. */
    for (int i = 0; i < SASR_LIGHT_MAX; i++) if (out->col[i][0] + out->col[i][1] + out->col[i][2] > 0.004f) return 1;
    return 0;
}
