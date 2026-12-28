/* Port settings store, persistence and controller map (see sasr/portcfg.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/portcfg.h"
#include "sasr/fidelity.h"
#include "sasr/hq.h"

void (*g_sasr_video_apply)(void);

/* The id ranges of get / set / count must not overlap: the first match answers. */
_Static_assert(SASR_VID_COUNT <= SASR_CFG_HQ, "video setting ids run into the APK switches");
_Static_assert(SASR_CFG_HQ + SASR_HQ_COUNT <= SASR_CFG_HQ_AVAIL, "APK switch ids run into their availability");
_Static_assert(SASR_CFG_HQ_AVAIL + SASR_HQ_COUNT <= SASR_CFG_PAD, "APK availability ids run into the controller map");
_Static_assert(SASR_CFG_PAD + SASR_PAD_COUNT <= SASR_CFG_ANALOG, "controller map ids run into the analog controls");
_Static_assert(SASR_CFG_ANALOG + SASR_AN_COUNT <= SASR_CFG_TOUCH, "analog control ids run into the touch controls");
_Static_assert(SASR_CFG_TOUCH + SASR_TC_COUNT <= SASR_CFG_VIDEO2, "touch control ids run into the second video range");
_Static_assert(SASR_CFG_VIDEO2 + SASR_V2_COUNT <= SASR_CFG_GAME, "second video range runs into the gameplay options");

static const struct { const char *key; int count, def; } k_vid[SASR_VID_COUNT] = {
    [SASR_VID_FIDELITY]   = { "video.fidelity",   2, 0 },
    [SASR_VID_WIDE3D]     = { "video.wide3d",     2, 1 },
    [SASR_VID_HUD_EDGES]  = { "video.hud_edges",  2, 1 },
    [SASR_VID_MAP_NATIVE] = { "video.map_native", 2, 1 },
    [SASR_VID_MAP_FOLLOW] = { "video.map_follow", 2, 0 },
    [SASR_VID_MAP_SIZE]   = { "video.map_size",   3, 1 },
    [SASR_VID_LIGHTING]   = { "video.lighting",   3, 0 },
    [SASR_VID_SHADOW_RACERS] = { "video.shadow_racers", 2, 0 },
    [SASR_VID_SHADOW_TRACK]  = { "video.shadow_track",  2, 0 },
    [SASR_VID_REFLECTIONS]   = { "video.reflections",   2, 0 },
    [SASR_VID_REFL_FILTER]   = { "video.refl_filter",   2, 0 },
    [SASR_VID_MOOD]       = { "video.mood",       2, 0 },
    [SASR_VID_BLOOM]      = { "video.bloom",      2, 0 },
    [SASR_VID_FPS]        = { "video.fps",        3, 2 },
    [SASR_VID_MSAA]       = { "video.msaa",       3, 0 },
    [SASR_VID_ANISO]      = { "video.aniso",      5, 0 },
};

static const char *const k_pad_key[SASR_PAD_COUNT] = {
    "pad.a", "pad.b", "pad.x", "pad.y", "pad.lb", "pad.rb", "pad.lt", "pad.rt",
    "pad.l3", "pad.r3", "pad.start", "pad.back",
    "pad.dpad_up", "pad.dpad_down", "pad.dpad_left", "pad.dpad_right",
    "pad.lstick_up", "pad.lstick_down", "pad.lstick_left", "pad.lstick_right",
    "pad.rstick_up", "pad.rstick_down", "pad.rstick_left", "pad.rstick_right",
};
static const char *const k_act_name[SASR_ACT_COUNT] = {
    "none", "a", "b", "x", "y", "l", "r", "start", "select", "up", "down", "left", "right",
};
/* Default map = the port's original fixed mapping: face buttons by position (a standard pad's
 * bottom button sits where the DS has B), shoulders and triggers on L/R, D-pad and left stick on
 * the D-pad. The right stick, L3 and R3 start unmapped. */
static const u8 k_pad_def[SASR_PAD_COUNT] = {
    SASR_ACT_B, SASR_ACT_A, SASR_ACT_Y, SASR_ACT_X,
    SASR_ACT_L, SASR_ACT_R, SASR_ACT_L, SASR_ACT_R,
    SASR_ACT_NONE, SASR_ACT_NONE, SASR_ACT_START, SASR_ACT_SELECT,
    SASR_ACT_UP, SASR_ACT_DOWN, SASR_ACT_LEFT, SASR_ACT_RIGHT,
    SASR_ACT_UP, SASR_ACT_DOWN, SASR_ACT_LEFT, SASR_ACT_RIGHT,
    SASR_ACT_NONE, SASR_ACT_NONE, SASR_ACT_NONE, SASR_ACT_NONE,
};
/* SASR_ACT_* -> g_sasr_keys bit */
static const u32 k_act_bit[SASR_ACT_COUNT] = {
    0, 1u << 0, 1u << 1, 1u << 10, 1u << 11, 1u << 9, 1u << 8,
    1u << 3, 1u << 2, 1u << 6, 1u << 7, 1u << 5, 1u << 4,
};

/* Official APK asset switches (sasr/hq.h), all on by default: used whenever the APK is there. */
static const char *const k_hq_key[SASR_HQ_COUNT] = { "hq.tracks", "hq.racers", "hq.audio" };
static int s_hq[SASR_HQ_COUNT] = { 1, 1, 1 };

/* Analog controls (sasr/analog.h) */
static const struct { const char *key; int count, def; } k_an[SASR_AN_COUNT] = {
    [SASR_AN_STEER]  = { "pad.analog_steer",  2, 1 },
    [SASR_AN_GAS]    = { "pad.analog_gas",    3, 1 },
    [SASR_AN_CAMERA] = { "pad.camera_stick",  2, 1 },
};
static volatile int s_an[SASR_AN_COUNT] = { 1, 1, 1 };

/* Touch controls (sasr/touchpad.h): off by default, the menus are touch-navigable to turn them on */
static const struct { const char *key; int count, def; } k_tc[SASR_TC_COUNT] = {
    [SASR_TC_ENABLED] = { "touch.enabled", 2, 0 },
    [SASR_TC_SIZE]    = { "touch.size",    3, 1 },
};
static volatile int s_tc[SASR_TC_COUNT] = { 0, 1 };

/* Second video range (sasr/portcfg.h SASR_CFG_VIDEO2) */
static const struct { const char *key; int count, def; } k_v2[SASR_V2_COUNT] = {
    [SASR_V2_RES3D] = { "video.res3d", 3, 0 },
};
static int s_v2[SASR_V2_COUNT] = { 0 };

/* Gameplay options (SASR_CFG_GAME) */
static const struct { const char *key; int count, def; } k_gm[SASR_GM_COUNT] = {
    [SASR_GM_RIVALS] = { "game.rival_pool", 2, 0 },
};
static int s_gm[SASR_GM_COUNT] = { 0 };

/* Defaults until sasr_portcfg_load (headless tools may never call it). */
static int s_vid[SASR_VID_COUNT] = { 0, 1, 1, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0 };
static u8 s_pad[SASR_PAD_COUNT];
static volatile u32 s_pad_bits[SASR_PAD_COUNT] = {   /* read by the input thread */
    1u << 1, 1u << 0, 1u << 11, 1u << 10, 1u << 9, 1u << 8, 1u << 9, 1u << 8, 0, 0, 1u << 3, 1u << 2,
    1u << 6, 1u << 7, 1u << 5, 1u << 4, 1u << 6, 1u << 7, 1u << 5, 1u << 4, 0, 0, 0, 0,
};
static int s_pad_init;
static char s_path[512];

static void ensure_pad(void) { if (!s_pad_init) { memcpy(s_pad, k_pad_def, sizeof s_pad); s_pad_init = 1; } }

static void apply_video(void)
{
    /* Only on a change: a debug preset or custom parts (host -fidparts) survive an unchanged load. */
    if (sasr_fidelity_level() != s_vid[SASR_VID_FIDELITY]) sasr_fidelity_set(s_vid[SASR_VID_FIDELITY]);
    if (g_sasr_video_apply) g_sasr_video_apply();
}

static void apply_pad(void)
{
    for (int i = 0; i < SASR_PAD_COUNT; i++) s_pad_bits[i] = k_act_bit[s_pad[i]];
}

void sasr_portcfg_defaults(int group)
{
    if (group == 0) {
        for (int i = 0; i < SASR_VID_COUNT; i++) s_vid[i] = k_vid[i].def;
        for (int i = 0; i < SASR_V2_COUNT; i++) s_v2[i] = k_v2[i].def;
        apply_video();
    } else if (group == 2) {
        for (int i = 0; i < SASR_HQ_COUNT; i++) s_hq[i] = 1;
    } else {
        memcpy(s_pad, k_pad_def, sizeof s_pad);
        s_pad_init = 1;
        for (int i = 0; i < SASR_AN_COUNT; i++) s_an[i] = k_an[i].def;
        apply_pad();
    }
}

static int clampv(int v, int n) { return v < 0 ? 0 : v >= n ? n - 1 : v; }

static void parse_line(char *line)
{
    char *eq = strchr(line, '=');
    if (!eq) return;
    *eq = 0;
    char *k = line, *v = eq + 1;
    while (*k == ' ' || *k == '\t') k++;
    for (char *e = k + strlen(k); e > k && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
    while (*v == ' ' || *v == '\t') v++;
    for (char *e = v + strlen(v); e > v && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'); ) *--e = 0;
    if (!strcmp(k, "video.fps120")) { s_vid[SASR_VID_FPS] = 1 + clampv(atoi(v), 2); return; }    /* before 30 fps: 0 60, 1 120 */
    for (int i = 0; i < SASR_VID_COUNT; i++)
        if (!strcmp(k, k_vid[i].key)) { s_vid[i] = clampv(atoi(v), k_vid[i].count); return; }
    for (int i = 0; i < SASR_V2_COUNT; i++)
        if (!strcmp(k, k_v2[i].key)) { s_v2[i] = clampv(atoi(v), k_v2[i].count); return; }
    for (int i = 0; i < SASR_HQ_COUNT; i++)
        if (!strcmp(k, k_hq_key[i])) { s_hq[i] = clampv(atoi(v), 2); return; }
    for (int i = 0; i < SASR_AN_COUNT; i++)
        if (!strcmp(k, k_an[i].key)) { s_an[i] = clampv(atoi(v), k_an[i].count); return; }
    for (int i = 0; i < SASR_TC_COUNT; i++)
        if (!strcmp(k, k_tc[i].key)) { s_tc[i] = clampv(atoi(v), k_tc[i].count); return; }
    for (int i = 0; i < SASR_GM_COUNT; i++)
        if (!strcmp(k, k_gm[i].key)) { s_gm[i] = clampv(atoi(v), k_gm[i].count); return; }
    for (int i = 0; i < SASR_PAD_COUNT; i++)
        if (!strcmp(k, k_pad_key[i])) {
            for (int a = 0; a < SASR_ACT_COUNT; a++)
                if (!strcmp(v, k_act_name[a])) { s_pad[i] = (u8)a; return; }
            return;
        }
}

void sasr_portcfg_load(const char *path)
{
    for (int i = 0; i < SASR_VID_COUNT; i++) s_vid[i] = k_vid[i].def;
    for (int i = 0; i < SASR_V2_COUNT; i++) s_v2[i] = k_v2[i].def;
    for (int i = 0; i < SASR_HQ_COUNT; i++) s_hq[i] = 1;
    for (int i = 0; i < SASR_AN_COUNT; i++) s_an[i] = k_an[i].def;
    for (int i = 0; i < SASR_TC_COUNT; i++) s_tc[i] = k_tc[i].def;
    for (int i = 0; i < SASR_GM_COUNT; i++) s_gm[i] = k_gm[i].def;
    memcpy(s_pad, k_pad_def, sizeof s_pad);
    s_pad_init = 1;
    s_path[0] = 0;
    if (path) {
        snprintf(s_path, sizeof s_path, "%s", path);
        FILE *f = fopen(path, "rb");
        if (f) {
            char line[256];
            while (fgets(line, sizeof line, f)) if (line[0] != '#') parse_line(line);
            fclose(f);
            SLOG_I("portcfg: loaded %s", path);
        }
    }
    apply_pad();
    apply_video();
}

int sasr_portcfg_save(void)
{
    ensure_pad();
    if (!s_path[0]) return 0;
    char tmp[520];
    snprintf(tmp, sizeof tmp, "%s.tmp", s_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { SLOG_E("portcfg: cannot write %s", tmp); return 0; }
    fprintf(f, "# SASR port settings (written by the game's settings screens; safe to edit)\n");
    fprintf(f, "# video: fidelity 0-1, wide3d 0-1, hud_edges 0-1, map_native 0-1, map_follow 0-1, map_size 0-2, lighting 0-2, shadow_racers 0-1, shadow_track 0-1, reflections 0-1, refl_filter 0-1, mood 0-1, bloom 0-1, fps 0-2 (races: 30, 60, 120 on 120 Hz displays), msaa 0-2 (off, 2x, 4x), aniso 0-4 (off, 2x, 4x, 8x, 16x)\n");
    for (int i = 0; i < SASR_VID_COUNT; i++) fprintf(f, "%s = %d\n", k_vid[i].key, sasr_portcfg_get(i));
    fprintf(f, "# res3d 0-2: 3D picture size full, half, quarter\n");
    for (int i = 0; i < SASR_V2_COUNT; i++) fprintf(f, "%s = %d\n", k_v2[i].key, s_v2[i]);
    fprintf(f, "# official Android APK assets next to the ROM: 0 DS, 1 APK (used only when the APK is found)\n");
    for (int i = 0; i < SASR_HQ_COUNT; i++) fprintf(f, "%s = %d\n", k_hq_key[i], s_hq[i]);
    fprintf(f, "# controller: none a b x y l r start select up down left right\n");
    for (int i = 0; i < SASR_PAD_COUNT; i++) fprintf(f, "%s = %s\n", k_pad_key[i], k_act_name[s_pad[i]]);
    fprintf(f, "# analog: steer 0-1 (left stick), gas 0 off 1 right trigger 2 left trigger, camera_stick 0-1 (right stick)\n");
    for (int i = 0; i < SASR_AN_COUNT; i++) fprintf(f, "%s = %d\n", k_an[i].key, s_an[i]);
    fprintf(f, "# on-screen touch controls in races: enabled 0-1, size 0 small 1 medium 2 large\n");
    for (int i = 0; i < SASR_TC_COUNT; i++) fprintf(f, "%s = %d\n", k_tc[i].key, s_tc[i]);
    fprintf(f, "# gameplay: rival_pool 0 any racer (DS), 1 AI opponents from the racers you own\n");
    for (int i = 0; i < SASR_GM_COUNT; i++) fprintf(f, "%s = %d\n", k_gm[i].key, s_gm[i]);
    int ok = fclose(f) == 0;
    remove(s_path);   /* Windows rename does not replace */
    if (ok) ok = rename(tmp, s_path) == 0;
    if (!ok) SLOG_E("portcfg: cannot save %s", s_path);
    return ok;
}

int sasr_portcfg_count(int id)
{
    if (id >= 0 && id < SASR_VID_COUNT) return k_vid[id].count;
    if (id >= SASR_CFG_VIDEO2 && id < SASR_CFG_VIDEO2 + SASR_V2_COUNT) return k_v2[id - SASR_CFG_VIDEO2].count;
    if (id >= SASR_CFG_ANALOG && id < SASR_CFG_ANALOG + SASR_AN_COUNT) return k_an[id - SASR_CFG_ANALOG].count;
    if (id >= SASR_CFG_TOUCH && id < SASR_CFG_TOUCH + SASR_TC_COUNT) return k_tc[id - SASR_CFG_TOUCH].count;
    if (id >= SASR_CFG_GAME && id < SASR_CFG_GAME + SASR_GM_COUNT) return k_gm[id - SASR_CFG_GAME].count;
    if (id >= SASR_CFG_HQ && id < SASR_CFG_HQ + SASR_HQ_COUNT) return 2;
    if (id >= SASR_CFG_HQ_AVAIL && id < SASR_CFG_HQ_AVAIL + SASR_HQ_COUNT) return 2;
    if (id >= SASR_CFG_PAD && id < SASR_CFG_PAD + SASR_PAD_COUNT) return SASR_ACT_COUNT;
    return 0;
}

int sasr_portcfg_get(int id)
{
    ensure_pad();
    if (id == SASR_VID_FIDELITY) return sasr_fidelity_level();   /* also set by debug options */
    if (id >= 0 && id < SASR_VID_COUNT) return s_vid[id];
    if (id >= SASR_CFG_VIDEO2 && id < SASR_CFG_VIDEO2 + SASR_V2_COUNT) return s_v2[id - SASR_CFG_VIDEO2];
    if (id >= SASR_CFG_ANALOG && id < SASR_CFG_ANALOG + SASR_AN_COUNT) return s_an[id - SASR_CFG_ANALOG];
    if (id >= SASR_CFG_TOUCH && id < SASR_CFG_TOUCH + SASR_TC_COUNT) return s_tc[id - SASR_CFG_TOUCH];
    if (id >= SASR_CFG_GAME && id < SASR_CFG_GAME + SASR_GM_COUNT) return s_gm[id - SASR_CFG_GAME];
    if (id >= SASR_CFG_HQ && id < SASR_CFG_HQ + SASR_HQ_COUNT) return s_hq[id - SASR_CFG_HQ];
    if (id >= SASR_CFG_HQ_AVAIL && id < SASR_CFG_HQ_AVAIL + SASR_HQ_COUNT) return sasr_hq_available(id - SASR_CFG_HQ_AVAIL);
    if (id >= SASR_CFG_PAD && id < SASR_CFG_PAD + SASR_PAD_COUNT) return s_pad[id - SASR_CFG_PAD];
    return -1;
}

int sasr_portcfg_set(int id, int value)
{
    ensure_pad();
    if (id >= 0 && id < SASR_VID_COUNT) {
        s_vid[id] = clampv(value, k_vid[id].count);
        apply_video();
        return s_vid[id];
    }
    if (id >= SASR_CFG_VIDEO2 && id < SASR_CFG_VIDEO2 + SASR_V2_COUNT) {
        s_v2[id - SASR_CFG_VIDEO2] = clampv(value, k_v2[id - SASR_CFG_VIDEO2].count);
        apply_video();
        return s_v2[id - SASR_CFG_VIDEO2];
    }
    if (id >= SASR_CFG_ANALOG && id < SASR_CFG_ANALOG + SASR_AN_COUNT)
        return s_an[id - SASR_CFG_ANALOG] = clampv(value, k_an[id - SASR_CFG_ANALOG].count);
    if (id >= SASR_CFG_TOUCH && id < SASR_CFG_TOUCH + SASR_TC_COUNT)
        return s_tc[id - SASR_CFG_TOUCH] = clampv(value, k_tc[id - SASR_CFG_TOUCH].count);
    if (id >= SASR_CFG_GAME && id < SASR_CFG_GAME + SASR_GM_COUNT)
        return s_gm[id - SASR_CFG_GAME] = clampv(value, k_gm[id - SASR_CFG_GAME].count);
    if (id >= SASR_CFG_HQ && id < SASR_CFG_HQ + SASR_HQ_COUNT) {
        /* Picked up by the users (snd_music.c checks every driver interval). */
        return s_hq[id - SASR_CFG_HQ] = clampv(value, 2);
    }
    if (id >= SASR_CFG_HQ_AVAIL && id < SASR_CFG_HQ_AVAIL + SASR_HQ_COUNT) return sasr_portcfg_get(id);
    if (id >= SASR_CFG_PAD && id < SASR_CFG_PAD + SASR_PAD_COUNT) {
        s_pad[id - SASR_CFG_PAD] = (u8)clampv(value, SASR_ACT_COUNT);
        apply_pad();
        return s_pad[id - SASR_CFG_PAD];
    }
    return -1;
}

u32 sasr_portcfg_unmapped(void)
{
    ensure_pad();
    u32 have = 0;
    for (int i = 0; i < SASR_PAD_COUNT; i++) have |= 1u << s_pad[i];
    return ~have & ((1u << SASR_ACT_COUNT) - 2u);
}

u32 sasr_portcfg_pad_keys(u32 pad)
{
    u32 k = 0;
    if (s_an[SASR_AN_GAS] == 1) pad &= ~(1u << SASR_PAD_RT);       /* the gas trigger is analog */
    else if (s_an[SASR_AN_GAS] == 2) pad &= ~(1u << SASR_PAD_LT);
    for (int i = 0; pad; i++, pad >>= 1) if (pad & 1u) k |= s_pad_bits[i];
    return k;
}
