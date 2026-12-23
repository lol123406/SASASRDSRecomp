/* Debug cheats, see sasr/cheats.h. */
#include <math.h>
#include <stdio.h>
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
    for (u32 i = 0; i < n && i < 512u; i++) {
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

/* Autopilot (drive): breadcrumbs of each AI racer every CRUMB world units; the player aims at the
 * trail LOOKAHEAD crumbs past the nearest one. */
#define R_POS      0x004u
#define R_STEER    0x840u
#define R_VEL      0xA60u
#define TRAILS     8
#define CRUMBS     4096
#define CRUMB      40.0f
#define LOOKAHEAD  6
typedef struct { u32 racer; int n; float x[CRUMBS], y[CRUMBS], z[CRUMBS]; } Trail;
static Trail s_trail[TRAILS];
static float fx(u32 a) { return (float)(s32)rd32(a) / 4096.0f; }

void sasr_cheats_ai(u32 racer)
{
    if (!g_sasr_cheats.drive) return;
    Trail *T = NULL;
    for (int i = 0; i < TRAILS && !T; i++) if (s_trail[i].racer == racer || !s_trail[i].racer) T = &s_trail[i];
    if (!T) return;
    T->racer = racer;
    float x = fx(racer + R_POS), y = fx(racer + R_POS + 4), z = fx(racer + R_POS + 8);
    if (T->n) {
        float dx = x - T->x[T->n - 1], dy = y - T->y[T->n - 1], dz = z - T->z[T->n - 1], d = dx * dx + dy * dy + dz * dz;
        if (d < CRUMB * CRUMB) return;
        if (d > 1000.0f * 1000.0f) T->n = 0;        /* respawn / new race: a new trail */
    }
    if (T->n < CRUMBS) { T->x[T->n] = x; T->y[T->n] = y; T->z[T->n] = z; T->n++; }
}

static void drive_player(u32 racer)
{
    float x = fx(racer + R_POS), y = fx(racer + R_POS + 4), z = fx(racer + R_POS + 8), best = 1e30f;
    const Trail *T = NULL;
    int k = 0;
    for (int i = 0; i < TRAILS; i++)
        for (int j = 0; j + LOOKAHEAD < s_trail[i].n; j++) {
            const Trail *t = &s_trail[i];
            float dx = t->x[j] - x, dy = t->y[j] - y, dz = t->z[j] - z, d = dx * dx + dy * dy * 4.0f + dz * dz;
            if (d < best) { best = d; T = t; k = j; }
        }
    float vx = fx(racer + R_VEL), vz = fx(racer + R_VEL + 8);
    if (!T || vx * vx + vz * vz < 0.01f) return;
    float dx = T->x[k + LOOKAHEAD] - x, dz = T->z[k + LOOKAHEAD] - z;
    float a = atan2f(dz * vx - dx * vz, dx * vx + dz * vz) * 2.5f;     /* > 0: the trail is to the right */
    wr32(racer + R_STEER, (u32)(s32)((a > 1.0f ? 1.0f : a < -1.0f ? -1.0f : a) * 4096.0f));
}

/* Race camera record / playback / forced section (cam_*). */
void F_02033168(Cpu *c);            /* STTrack::SetVisibleSection(track, section) */
long g_sasr_cheats_frame;

void sasr_cheats_camera(Cpu *c, int after)
{
    static const u32 off[9] = { 0x2060, 0x2064, 0x2068, 0x206C, 0x2070, 0x2074, 0x2078, 0x207C, 0x2080 };
    static u32 list[1024][9];
    static int n = -1;
    static FILE *rec;
    const SasrCheats *G = &g_sasr_cheats;
    if (!G->cam_rec && !G->cam_play) return;
    u32 scene = rd32(0x027E0188u);
    if (!scene) return;
    int play = G->cam_play && g_sasr_cheats_frame >= G->cam_from;
    if (after) {
        u32 trk = rd32(0x02114718u);
        if (!play || !G->cam_section || !trk || (s32)rd32(trk + 0x154u) <= 0) return;
        Cpu saved = *c;
        c->r[0] = trk;
        c->r[1] = (u32)(G->cam_section - 1) % rd32(trk + 0x154u);
        c->r[14] = c->ret = 0x02039C85u;
        F_02033168(c);
        *c = saved;
        return;
    }
    if (G->cam_play && n < 0) {
        FILE *f = fopen(G->cam_play, "r");
        n = 0;
        for (int k = 0; f && n < 1024 && fscanf(f, "%x", &list[n][k]) == 1;) if (++k == 9) { k = 0; n++; }
        if (f) fclose(f);
        SLOG_I("camera playback: %d cameras", n);
    }
    if (play && n > 0) {
        long i = (g_sasr_cheats_frame - G->cam_from) / SASR_CAM_HOLD;
        wr32(scene + 0x205Cu, 0);
        for (int k = 0; k < 9; k++) wr32(scene + off[k], list[i < n ? i : n - 1][k]);
    }
    if (G->cam_rec && !rec) rec = fopen(G->cam_rec, "w");
    if (rec) {
        fprintf(rec, "%ld", g_sasr_cheats_frame);
        for (int k = 0; k < 9; k++) fprintf(rec, " %08x", rd32(scene + off[k]));
        fputc('\n', rec);
        fflush(rec);
    }
}

void sasr_cheats_player(Cpu *c, u32 racer)
{
    if (g_sasr_cheats.drive) drive_player(racer);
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
