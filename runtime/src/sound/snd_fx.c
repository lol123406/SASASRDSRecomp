/* Extra sound effects: clips of the port's own, mixed beside the 16 DS channels, which the game keeps to itself.
 * Used for the map objects of pack tracks (hle/track_sounds.c). The game cannot tell: output only.
 *
 * Clips come from /Audio/mk_objects.snd (scripts/trackpack/mkds_sounds.py): 'MKSO', clips, then per clip {number, first
 * sample, samples, first sample of the loop (-1: plays once), samples a second, level (f32)}, then s16 samples.
 * Everything runs on the game thread; sasr_fx_tick tells that the race goes on, without it the voices are held. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "snd_internal.h"
#include "sasr/romfs.h"

#define VOICES 24
#define CLIPS 128
#define HEAD 24u
#define HOLD 0.1f                       /* seconds without a tick: paused */
#define LEVEL 1.4f                      /* Mario Kart DS is mixed quieter than this game */

typedef struct { u32 number, first, size; s32 loop; u32 rate; float level; } Clip;
typedef struct {
    int on, stopping, key;
    const Clip *clip;
    float left, right, to_left, to_right;       /* gains now and wanted */
    float fade;
    double at, step;
    float pitch;
} Voice;

static Clip s_clip[CLIPS];
static const u8 *s_data;                /* first sample */
static int s_nclip = -1;
static Voice s_voice[VOICES];
static double s_rate = 48000.0;
static float s_quiet, s_hold;           /* seconds since the last tick; share of the sound while held */
int g_snd_fx_voices;

static void load(void)
{
    u32 size = 0, n;
    s_nclip = 0;
    const u8 *d = sasr_romfs_file("/Audio/mk_objects.snd", &size);
    if (!d) return;
    if (size < 8 || memcmp(d, "MKSO", 4)) { SLOG_W("sound: /Audio/mk_objects.snd: not a clip file"); return; }
    memcpy(&n, d + 4, 4);
    if (n > CLIPS || size < 8u + n * HEAD) { SLOG_W("sound: /Audio/mk_objects.snd: bad size"); return; }
    memcpy(s_clip, d + 8, n * HEAD);
    s_data = d + 8 + n * HEAD;
    u32 samples = (size - 8u - n * HEAD) / 2u;
    for (u32 i = 0; i < n; i++) {
        Clip *c = &s_clip[i];
        if (c->first > samples || c->size > samples - c->first || !c->rate || c->loop >= (s32)c->size) c->size = 0;
    }
    s_nclip = (int)n;
    SLOG_I("sound: %d clips for map objects", s_nclip);
}

static Voice *voice_of(int key)
{
    for (int i = 0; i < VOICES; i++) if (s_voice[i].on && !s_voice[i].stopping && s_voice[i].key == key) return &s_voice[i];
    return NULL;
}

static void count(void)
{
    int n = 0;
    for (int i = 0; i < VOICES; i++) n += s_voice[i].on;
    g_snd_fx_voices = n;
}

int sasr_fx_playing(int key) { return voice_of(key) != NULL; }

int sasr_fx_start(int key, int number, float left, float right, float pitch)
{
    if (s_nclip < 0) load();
    const Clip *c = NULL;
    for (int i = 0; i < s_nclip; i++) if (s_clip[i].number == (u32)number && s_clip[i].size) c = &s_clip[i];
    if (!c) return 0;
    sasr_fx_stop(key);
    Voice *v = &s_voice[0];
    for (int i = 0; i < VOICES; i++) {          /* a free one, else the quietest */
        Voice *q = &s_voice[i];
        if (!q->on) { v = q; break; }
        if (q->to_left + q->to_right < v->to_left + v->to_right) v = q;
    }
    if (v->on && v->to_left + v->to_right > left + right) return 0;
    memset(v, 0, sizeof *v);
    v->on = 1;
    v->key = key;
    v->clip = c;
    v->fade = 1.0f;
    v->left = left * LEVEL * c->level;          /* no ramp: keeps the attack */
    v->right = right * LEVEL * c->level;
    sasr_fx_move(key, left, right, pitch);
    count();
    if (getenv("SASR_LOG_SOUNDS")) SLOG_I("sound: clip %x for %d, %.3f %.3f", number, key, left, right);
    return 1;
}

void sasr_fx_move(int key, float left, float right, float pitch)
{
    Voice *v = voice_of(key);
    if (!v) return;
    v->to_left = left * LEVEL * v->clip->level;
    v->to_right = right * LEVEL * v->clip->level;
    if (v->pitch != pitch || !v->step) { v->pitch = pitch; v->step = v->clip->rate / s_rate * (double)powf(2.0f, pitch / 12.0f); }
}

void sasr_fx_stop(int key)
{
    Voice *v = voice_of(key);
    if (v) v->stopping = 1;
}

void sasr_fx_stop_all(void) { for (int i = 0; i < VOICES; i++) s_voice[i].stopping = 1; }

void sasr_fx_tick(void) { s_quiet = 0; }

void snd_fx_reset(void)
{
    memset(s_voice, 0, sizeof s_voice);
    g_snd_fx_voices = 0;
    s_nclip = -1;
}

void snd_fx_set_out_step(u64 out_step_32_32) { s_rate = 33513982.0 / ((double)out_step_32_32 / 4294967296.0); }

static inline float sample(const Clip *c, u32 i)
{
    s16 v;
    memcpy(&v, s_data + 2u * (c->first + i), 2);
    return (float)v;
}

/* One output frame, before the master volume. */
void snd_fx_mix(s32 *L, s32 *R)
{
    const float dt = 1.0f / (float)s_rate;
    float l = 0, r = 0;
    s_quiet += dt;
    if (s_quiet > HOLD) {               /* paused, or the race is over */
        s_hold -= dt * 50.0f;
        if (s_hold <= 0) {
            s_hold = 0;
            if (s_quiet > 0.5f) for (int i = 0; i < VOICES; i++) if (s_voice[i].on && s_voice[i].stopping) { s_voice[i].on = 0; count(); }
            return;
        }
    } else if (s_hold < 1.0f) s_hold = fminf(s_hold + dt * 50.0f, 1.0f);
    for (int i = 0; i < VOICES; i++) {
        Voice *v = &s_voice[i];
        if (!v->on) continue;
        const Clip *c = v->clip;
        if (v->stopping && (v->fade -= dt * 25.0f) <= 0) { v->on = 0; count(); continue; }
        if (v->at >= (double)c->size) {
            if (c->loop < 0) { v->on = 0; count(); continue; }
            v->at = c->loop + fmod(v->at - c->loop, (double)c->size - c->loop);
        }
        u32 k = (u32)v->at;
        float a = sample(c, k), b = k + 1u < c->size ? sample(c, k + 1u) : c->loop >= 0 ? sample(c, (u32)c->loop) : 0.0f;
        a = (a + (b - a) * (float)(v->at - k)) * v->fade;
        v->left += (v->to_left - v->left) * 0.002f;             /* ~10 ms */
        v->right += (v->to_right - v->right) * 0.002f;
        l += a * v->left;
        r += a * v->right;
        v->at += v->step;
    }
    *L += snd_round_off(l * s_hold);
    *R += snd_round_off(r * s_hold);
}
