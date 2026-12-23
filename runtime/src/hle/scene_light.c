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

int g_sasr_light_level;

enum { ANIM_STEADY, ANIM_PULSE, ANIM_BEAT, ANIM_FLICKER };
typedef struct { float pos[3], radius, col[3], period, min, phase; int anim; } Light;

static char s_dir[2][768], s_track[32];
static volatile int s_dirty;
static int s_loaded, s_n, s_marked;
static Light s_light[MAX_LIGHTS];
static float s_ambient[3], s_steps, s_gain;
static float s_flash[3], s_flash_len;
static u32 s_flash_at, s_last_fade;     /* tick of the last lightning (0 = none), fader strength */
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

static int parse_light(const char *p, Light *L)
{
    char anim[16] = "";
    memset(L, 0, sizeof *L);
    int n = sscanf(p, "light %f %f %f %f %f %f %f %15s %f %f %f", &L->pos[0], &L->pos[1], &L->pos[2], &L->radius,
                   &L->col[0], &L->col[1], &L->col[2], anim, &L->period, &L->min, &L->phase);
    if (n < 7 || !(L->radius > 0.0f)) return 0;
    if (n == 7) return 1;
    L->anim = !strcmp(anim, "pulse") ? ANIM_PULSE : !strcmp(anim, "beat") ? ANIM_BEAT : !strcmp(anim, "flicker") ? ANIM_FLICKER : 0;
    return L->anim && n >= 10 && L->period >= 1.0f;
}

static void load(void)
{
    s_loaded = 0; s_n = 0; s_steps = 0.0f; s_gain = 1.0f;
    s_ambient[0] = s_ambient[1] = s_ambient[2] = 1.0f;
    s_flash_len = 0.0f; s_flash_at = 0; s_last_fade = ~0u;
    char path[832], line[256];
    FILE *f = NULL;
    for (int i = 0; i < 2 && !f && s_track[0]; i++) {
        if (!s_dir[i][0]) continue;
        snprintf(path, sizeof path, "%s/%s.txt", s_dir[i], s_track);
        f = fopen(path, "r");
    }
    if (!f) { SLOG_I("lighting: no data for track %s", s_track); return; }
    for (int no = 1; fgets(line, sizeof line, f); no++) {
        char *h = strchr(line, '#');
        if (h) *h = 0;
        char *p = line;
        while (isspace((unsigned char)*p)) p++;
        if (!*p) continue;
        if (sscanf(p, "ambient %f %f %f", &s_ambient[0], &s_ambient[1], &s_ambient[2]) == 3) continue;
        if (sscanf(p, "flash %f %f %f %f", &s_flash[0], &s_flash[1], &s_flash[2], &s_flash_len) == 4) continue;
        if (sscanf(p, "gain %f", &s_gain) == 1) continue;
        if (sscanf(p, "steps %f", &s_steps) == 1) continue;
        if (s_n < MAX_LIGHTS && parse_light(p, &s_light[s_n])) { s_n++; continue; }
        SLOG_W("lighting: %s:%d ignored", path, no);
    }
    fclose(f);
    s_loaded = 1;
    SLOG_I("lighting: %s, %d lights", path, s_n);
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

void sasr_light_scene_begin(void)
{
    s_marked = 0;
    if (!g_sasr_light_level) return;
    if (s_dirty) { s_dirty = 0; load(); }
    u32 step = rd32(STEP_COUNT), d = step - s_last_step, race = rd32(RACE_PTR);
    s_last_step = step;
    if (d <= 8 && !(race && rd8(race + RACE_PAUSED))) s_ticks += d;
    if (s_loaded && s_flash_len > 0.0f) watch_lightning();
}

void sasr_light_inst_end(u32 inst)
{
    /* After a track chunk's draw, which loaded the scene projection and viewport. */
    if (!g_sasr_light_level || !s_loaded || s_marked || !sasr_hqtrack_is_chunk(inst)) return;
    SasrGxNative n;
    memset(&n, 0, sizeof n);
    n.kind = SASR_GXN_CAMERA;
    sasr_hqtrack_camera(n.world_to_view);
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

int sasr_light_latch(const SasrGxNative *cam, SasrLightFrame *out)
{
    if (g_sasr_light_level <= 0 || !s_loaded) return 0;
    const float *M = cam->world_to_view;
    int want = SASR_LIGHT_MAX, n = 0;
    struct { float d, v[3]; int i; } best[SASR_LIGHT_MAX + 1];
    for (int i = 0; i < s_n; i++) {
        const Light *L = &s_light[i];
        float v[3], r = L->radius / 8.0f;
        for (int c = 0; c < 3; c++) v[c] = L->pos[0] * M[c] + L->pos[1] * M[4 + c] + L->pos[2] * M[8 + c] + M[12 + c];
        /* Distance in the light's own radii: how much of the picture it can reach. */
        float d = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) / r;
        /* Behind the camera (it looks along -z): ranks lower the less it can reach into the picture.
         * Gradual, as the fade below depends on every rank. */
        if (v[2] > 0.0f) d *= 1.0f + 2.0f * v[2] / r;
        int k = n < want + 1 ? n : want + 1;
        while (k > 0 && best[k - 1].d > d) { if (k <= want) best[k] = best[k - 1]; k--; }
        if (k > want) continue;
        best[k].d = d; best[k].i = i; memcpy(best[k].v, v, sizeof v);
        if (n <= want) n++;
    }
    memset(out, 0, sizeof *out);
    out->steps = s_steps;
    float fl = flash_level();
    for (int c = 0; c < 3; c++) out->ambient[c] = fminf(1.9f, s_ambient[c] + s_flash[c] * fl);  /* < 2: lowp in the shaders */
    /* The first light left out sets where the others fade out, so none pops when ranks change. */
    float cut = n > want ? best[want].d : 0.0f;
    for (int k = 0; k < n && k < want; k++) {
        const Light *L = &s_light[best[k].i];
        float r = L->radius / 8.0f, a = level(L) * s_gain;
        if (cut > 0.0f) a *= fminf(1.0f, (cut - best[k].d) / (0.2f * cut));
        memcpy(out->pos[k], best[k].v, sizeof best[k].v);
        out->pos[k][3] = 1.0f / (r * r);
        for (int c = 0; c < 3; c++) out->col[k][c] = L->col[c] * a;
    }
    return 1;
}
