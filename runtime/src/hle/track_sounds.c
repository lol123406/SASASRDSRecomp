/* What the map objects of pack tracks sound like (Mario Kart DS's rules: github.com/SMarioMan/mkds, SoundFalloff.c).
 *
 * /Expansions/<name>.snd (scripts/trackpack/mkds_sounds.py): 'MKSC', cues, then per cue {how, object, clip, falloff, flags,
 * first value, values}, then the values: steps of the object's motion, see Cue there. The clips play in sound/snd_fx.c.
 * Run once per step of the tracks' animation clock, from track_objects.c. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/romfs.h"
#include "sasr/sound.h"
#include "sasr/track_registry.h"
#include "../sound/snd_internal.h"

enum { LOOP = 1, SHOT, HIT, AFTER, LUNGE, AMBIENT };
enum { DOPPLER = 1, FIXED = 2, INVERTED = 4 };
#define CUES 256
#define UNIT 1.6f                       /* world units per MKDS unit */
#define SCENE 0x027E0188u               /* -> scene: camera's eye, target and up at +0x2060 */
#define SETTINGS 0x027E0064u            /* -> settings: +0x11F = effects volume, 0..10 */
#define STAR 0xE8                       /* a racer that nothing stops runs into something */
#define HITS 4096                       /* voices of hits: from this key on */
#define ROLLS 8192                      /* and of the ground */
#define TOP_SPEED 15.0f                 /* of racers, world units a step */

typedef struct { u32 how, object, clip, falloff, flags, first, n; } Cue;
typedef struct { float outer, mid, mid_volume, inner, volume; } Falloff;
/* gSoundFalloffs[0..4] and what is heard of the other karts, MKDS units */
static const Falloff k_falloff[] = {
    { 800, 500, 47, 150, 127 }, { 1100, 500, 71, 150, 95 }, { 380, 304, 66, 150, 95 }, { 800, 500, 57, 150, 95 }, { 1100, 550, 47, 150, 95 },
    { 800, 500, 47, 150, 95 } };
enum { OWN = 0, OTHERS = 5 };

static Cue s_cue[CUES];
static struct { float far, change; u32 tick; float x, y, z; } s_state[CUES];
static u32 s_ncue, s_nvalue, s_tick;
static const u8 *s_values;
static struct { float eye[3], side[3], ahead[3]; } s_ear;
static struct { int key; float x, y, z; u32 falloff; } s_hit[8];
static struct { u32 racer, object, tick; } s_contact[32];
static struct { u32 racer, clip, playing, tick; } s_roll[8];       /* ground under the wheels */
static struct { float level, still; s32 wait; } s_around;

static s32 value(const Cue *c, u32 i)
{
    s32 v;
    memcpy(&v, s_values + 4u * (c->first + i), 4);
    return v;
}

void sasr_track_sounds_load(const char *name)
{
    char p[64];
    u32 size = 0, n;
    s_ncue = 0;
    s_tick = 0;
    memset(s_state, 0, sizeof s_state);
    memset(s_hit, 0, sizeof s_hit);
    memset(s_contact, 0, sizeof s_contact);
    memset(s_roll, 0, sizeof s_roll);
    memset(&s_around, 0, sizeof s_around);
    sasr_fx_stop_all();
    snprintf(p, sizeof p, "/Expansions/%s.snd", name);
    const u8 *d = sasr_romfs_file(p, &size);
    if (!d) return;
    if (size < 8 || memcmp(d, "MKSC", 4)) { SLOG_W("tracks: %s: not a cue file", p); return; }
    memcpy(&n, d + 4, 4);
    if (n > CUES || size < 8u + n * sizeof(Cue)) { SLOG_W("tracks: %s: bad size", p); return; }
    memcpy(s_cue, d + 8, n * sizeof(Cue));
    s_values = d + 8 + n * sizeof(Cue);
    s_nvalue = (size - 8u - n * (u32)sizeof(Cue)) / 4u;
    for (u32 i = 0; i < n; i++)
        if (s_cue[i].first > s_nvalue || s_cue[i].n > s_nvalue - s_cue[i].first || s_cue[i].falloff > OTHERS || (s_cue[i].how == AMBIENT && s_cue[i].n < 3u)) {
            SLOG_W("tracks: %s: bad cue %u", p, i);
            return;
        }
    s_ncue = n;
    s_around.wait = 600;
    SLOG_I("tracks: %s: %u cues", p, n);
}

static int listen(void)
{
    u32 scene = rd32(SCENE);
    if (!sasr_is_ram(scene)) return 0;
    float to[3], up[3], n = 0;
    for (u32 i = 0; i < 3; i++) {
        s_ear.eye[i] = (float)(s32)rd32(scene + 0x2060u + 4u * i) / 4096.0f;
        to[i] = (float)(s32)rd32(scene + 0x206Cu + 4u * i) / 4096.0f - s_ear.eye[i];
        up[i] = (float)(s32)rd32(scene + 0x2078u + 4u * i) / 4096.0f;
        n += to[i] * to[i];
    }
    if (n < 0.01f) return 0;
    for (u32 i = 0; i < 3; i++) s_ear.ahead[i] = to[i] /= sqrtf(n);
    float s[3] = { to[1] * up[2] - to[2] * up[1], to[2] * up[0] - to[0] * up[2], to[0] * up[1] - to[1] * up[0] };
    n = sqrtf(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
    for (u32 i = 0; i < 3; i++) s_ear.side[i] = n > 0.01f ? s[i] / n : 0;
    return 1;
}

static float master(void)
{
    u32 s = rd32(SETTINGS), v = sasr_is_ram(s) ? rd8(s + 0x11Fu) : 10u;
    return v == 0 ? 0.0f : v >= 10 ? 1.0f : powf(10.0f, -0.25f * (float)(10u - v));       /* 5 dB a step (0x0205EB78) */
}

static float loudness(float volume)     /* of a sequence's volume, 0..127 */
{
    return volume < 1.0f ? 0.0f : powf(10.0f, (float)g_snd_db_sq[volume > 127.0f ? 127 : (int)volume] / 200.0f);
}

/* Volume and side of a sound (func_0210bf24): 0 = out of hearing. */
static int heard(float x, float y, float z, const Falloff *f, float *left, float *right)
{
    float v[3] = { (x - s_ear.eye[0]) / UNIT, (y - s_ear.eye[1]) / UNIT, (z - s_ear.eye[2]) / UNIT };
    float far = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (far >= f->outer) return 0;
    float vol = far <= f->inner ? f->volume : far <= f->mid ? f->mid_volume + (f->volume - f->mid_volume) * (f->mid - far) / (f->mid - f->inner)
              : f->mid_volume * (f->outer - far) / (f->outer - f->mid);
    float side = 0, ahead = 0;
    for (u32 i = 0; i < 3; i++) { side += v[i] * s_ear.side[i]; ahead += v[i] * s_ear.ahead[i]; }
    if (ahead < 54.0f) {                /* beside or behind the camera: down to 0.6 */
        float k = 1.0f - 0.4f * (54.0f - ahead) / (f->inner + 54.0f);
        vol *= k < 0.6f ? 0.6f : k;
    }
    vol = loudness(vol) * master();
    if (vol <= 0.0f) return 0;
    float pan = 64.0f + 127.0f - 255.0f * atan2f(fabsf(ahead), side) / 3.1415927f;
    pan = pan < 0 ? 0 : pan > 127 ? 127 : pan;
    *left = vol * (128.0f - pan) / 128.0f;
    *right = vol * pan / 128.0f;
    return 1;
}

/* Does the motion of a cue's object pass one of its steps, or lie in one of its spans? */
static int on(const Cue *c, u32 step)
{
    u32 lo = 0, hi = c->n;              /* values not after step */
    while (lo < hi) { u32 m = (lo + hi) / 2; if ((u32)value(c, m) <= step) lo = m + 1; else hi = m; }
    return c->how == LOOP ? (int)(lo & 1u) : lo && (u32)value(c, lo - 1u) == step;
}

/* The pitch of something that comes nearer or goes away, semitones (AdvanceSoundDistanceSquaredChange). */
static float doppler(u32 i, float x, float z, u32 tick)
{
    float dx = (x - s_ear.eye[0]) / UNIT, dz = (z - s_ear.eye[2]) / UNIT, far = dx * dx + dz * dz;
    u32 gone = tick - s_state[i].tick;
    if (gone && gone <= 8u) {
        float d = (s_state[i].far - far) / 64.0f / (float)gone;
        if (fabsf(d) <= 1536.0f) s_state[i].change += (d - s_state[i].change) * 0.25f;
    } else if (gone) s_state[i].change = 0;
    s_state[i].far = far;
    s_state[i].tick = tick;
    float p = s_state[i].change / 64.0f;
    return p > 24 ? 24 : p < -24 ? -24 : p;
}

static void ambient(u32 i, const Cue *c, u32 steps, int key, int endless)
{
    u32 r = sasr_track_objects_player();
    if (!r) return;
    float dx = (float)((s32)rd32(r + 4u) - value(c, 0)) / 4096.0f, dz = (float)((s32)rd32(r + 12u) - value(c, 1)) / 4096.0f;
    int in = hypotf(dx, dz) < (float)value(c, 2) / 4096.0f;
    if (c->flags & INVERTED) in = !in;
    float *level = &s_state[i].change;
    *level += (in ? 4.0f : -4.0f) * (float)steps;
    *level = *level < 0 ? 0 : *level > 127 ? 127 : *level;
    float vol = *level;
    if (!endless) {                     /* now and then, and hardly while driving */
        if (sasr_fx_playing(key)) {
            float v = hypotf((float)(s32)rd32(r + 0xA60u), (float)(s32)rd32(r + 0xA68u)) / 4096.0f / 12.0f;
            s_around.still -= (v > 1.0f ? 1.0f : v) * (float)steps;
            if (s_around.still < 12.0f) s_around.still = 12.0f;
        } else {
            s_around.wait -= (s32)steps;
            if (!in || s_around.wait > 0) return;
            s_around.wait = 120 + rand() % 60;
            s_around.still = 127.0f;
        }
        if (vol > s_around.still) vol = s_around.still;
    }
    vol = loudness(vol) * master() * 0.5f;
    if (sasr_fx_playing(key)) sasr_fx_move(key, vol, vol, 0);
    else if (in) sasr_fx_start(key, (int)c->clip, vol, vol, 0);
}

/* A racer drives over ground that makes a sound. */
void sasr_track_sounds_roll(u32 racer, u32 clip, u32 tick)
{
    u32 i = 0, old = 0;
    for (; i < 8u && s_roll[i].racer != racer; i++) if (tick - s_roll[i].tick > tick - s_roll[old].tick) old = i;
    if (i == 8u) i = old;
    s_roll[i].racer = racer; s_roll[i].clip = clip; s_roll[i].tick = tick ? tick : 1u;
    if (!s_ncue) sasr_track_sounds(tick);           /* a track without map objects has nothing else that calls it */
}

/* StartKartSurfaceSoundWhileRequested: its pitch climbs by 22 semitones up to the top speed; full volume from a third of that on. */
static void rolling(u32 tick)
{
    for (u32 i = 0; i < 8u; i++) {
        u32 r = s_roll[i].racer;
        int key = ROLLS + (int)i, plays = sasr_fx_playing(key);
        float left, right, v = 0;
        int near = r && s_roll[i].tick && tick - s_roll[i].tick <= 2u;
        if (near) {
            v = hypotf((float)(s32)rd32(r + 0xA60u), (float)(s32)rd32(r + 0xA68u)) / 4096.0f / TOP_SPEED * 1408.0f;
            Falloff f = k_falloff[rd32(r + 0x834u) == 0 ? OWN : OTHERS];
            float quiet = v < 508.0f ? v / 508.0f : 1.0f;
            f.volume *= quiet; f.mid_volume *= quiet;
            near = heard((float)(s32)rd32(r + 4u) / 4096.0f, (float)(s32)rd32(r + 8u) / 4096.0f, (float)(s32)rd32(r + 12u) / 4096.0f, &f, &left, &right);
        }
        if (!near) { if (plays) sasr_fx_stop(key); continue; }
        float pitch = v / 64.0f > 30.0f ? 30.0f : v / 64.0f;
        if (plays && s_roll[i].playing == s_roll[i].clip) sasr_fx_move(key, left, right, pitch);
        else if (sasr_fx_start(key, (int)s_roll[i].clip, left, right, pitch)) s_roll[i].playing = s_roll[i].clip;
    }
}

void sasr_track_sounds(u32 tick)
{
    u32 steps = tick - s_tick;
    if (!steps) return;
    s_tick = tick;
    if (steps > 8u) steps = 1;
    if (!listen()) return;
    sasr_fx_tick();
    rolling(tick);
    float l, r, at[3];
    for (u32 i = 0; i < s_ncue; i++) {
        const Cue *c = &s_cue[i];
        int key = (int)i, rings = 0, falloff = (int)c->falloff;
        if (c->how == HIT) continue;
        if (c->how == AMBIENT) { ambient(i, c, steps, key, c->clip == 0x10A); continue; }
        for (u32 k = steps; k-- && !rings; ) {
            s32 step = c->how == LUNGE ? sasr_track_object_lunged(tick - k) : c->how == AFTER ? sasr_track_object_hit(c->object, tick - k)
                     : sasr_track_object_step(c->object, tick - k);
            rings = step >= 0 && (c->how == LUNGE || on(c, (u32)step));
        }
        int plays = sasr_fx_playing(key);
        if (!plays && !rings) continue;
        /* Once started, a sound goes with its object; one that has gone leaves it where it was. */
        if (sasr_track_object_place(c->object, tick, c->flags & FIXED, at)) { s_state[i].x = at[0]; s_state[i].y = at[1]; s_state[i].z = at[2]; }
        else if (c->how == LOOP) rings = 0;
        else if (rings && !plays) continue;
        float pitch = c->flags & DOPPLER ? doppler(i, s_state[i].x, s_state[i].z, tick) : 0;
        int near = heard(s_state[i].x, s_state[i].y, s_state[i].z, &k_falloff[falloff], &l, &r);
        if (c->how == LOOP) {
            if (!rings || !near) { if (plays) sasr_fx_stop(key); }
            else if (plays) sasr_fx_move(key, l, r, pitch);
            else sasr_fx_start(key, (int)c->clip, l, r, pitch);
        } else if (rings && near) sasr_fx_start(key, (int)c->clip, l, r, pitch);
        else if (plays) sasr_fx_move(key, near ? l : 0, near ? r : 0, pitch);
    }
    for (u32 i = 0; i < sizeof s_hit / sizeof s_hit[0]; i++) {
        if (!s_hit[i].key || !sasr_fx_playing(s_hit[i].key)) continue;
        int near = heard(s_hit[i].x, s_hit[i].y, s_hit[i].z, &k_falloff[s_hit[i].falloff], &l, &r);
        sasr_fx_move(s_hit[i].key, near ? l : 0, near ? r : 0, 0);
    }
}

/* A racer against an object (StartMapObjectKindSound): once a contact, from 2 units a step on. */
void sasr_track_sounds_touch(u32 object, u32 racer, u32 tick, int star)
{
    static int turn;
    u32 old = 0;
    if (!s_ncue) return;
    for (u32 i = 0; i < 32u; i++) {
        if (s_contact[i].racer == racer && s_contact[i].object == object && tick - s_contact[i].tick < 6u) { s_contact[i].tick = tick; return; }
        if (tick - s_contact[i].tick > tick - s_contact[old].tick) old = i;
    }
    s_contact[old].racer = racer; s_contact[old].object = object; s_contact[old].tick = tick;
    if (hypotf((float)(s32)rd32(racer + 0xA60u), (float)(s32)rd32(racer + 0xA68u)) < 2.0f * UNIT * 4096.0f || !listen()) return;
    u32 clip = star ? STAR : 0;
    for (u32 i = 0; i < s_ncue && !clip; i++) if (s_cue[i].how == HIT && s_cue[i].object == object) clip = s_cue[i].clip;
    if (!clip) return;
    turn = (turn + 1) % (int)(sizeof s_hit / sizeof s_hit[0]);
    s_hit[turn].key = HITS + turn;
    s_hit[turn].x = (float)(s32)rd32(racer + 4u) / 4096.0f;
    s_hit[turn].y = (float)(s32)rd32(racer + 8u) / 4096.0f;
    s_hit[turn].z = (float)(s32)rd32(racer + 12u) / 4096.0f;
    s_hit[turn].falloff = rd32(racer + 0x834u) == 0 ? OWN : OTHERS;
    float l, r;
    if (heard(s_hit[turn].x, s_hit[turn].y, s_hit[turn].z, &k_falloff[s_hit[turn].falloff], &l, &r)) sasr_fx_start(HITS + turn, (int)clip, l, r, 0);
}
