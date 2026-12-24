/* Native NitroSDK ARM7 sound driver: what the stock ARM7 component does for the ARM9's SND library
 * (NNS_Snd sits on top of that on the ARM9 and is recompiled as part of the game).
 *
 * PXI tag 7 from the ARM9: a guest address = a linked list of SNDCommand {next, id, arg[4]};
 * 0 = wake-up. Each list advances SNDSharedWork.finishCommandTag, which the ARM9 polls to recycle
 * its command buffers. The driver thread itself wakes every 2728 OS ticks (EV_SND_FRAME) and runs
 * the same steps as the SDK's SndThread: apply channel changes to the hardware, step the sequence
 * players (SSEQ bytecode, 240-tick tempo base), update envelopes / LFO / sweep of the channels it
 * owns, publish player and channel status to the shared work area.
 *
 * Behaviour follows the SDK driver as documented by the pret decompilation of the ARM7 sound
 * library (pokediamond arm7/lib/src/SND_*.c), used as a reference only. Driver tables come from
 * this game's ARM7 binary (snd_tables.c); the BIOS pitch/volume tables are generated (snd_tables.c).
 * Player and track keep the driver's byte layout because SND_COMMAND_PLAYER_PARAM / TRACK_PARAM
 * write their fields by offset; guest pointers are stored as 32-bit guest addresses. */
#include <stdlib.h>
#include <string.h>
#include "snd_internal.h"

extern const u16 g_snd_pitch_table[768];   /* BIOS GetPitchTable */
extern const u8 g_snd_volume_table[724];   /* BIOS GetVolumeTable */

#define PLAYERS 16
#define TRACKS 32
#define TRACKS_PER_PLAYER 16
#define ALARMS 8
#define TIMER_RATE 240
#define VOL_DB_MIN (-723)

/* ------------------------------------------------------------------ structures */
typedef struct { u8 target, speed, depth, range; u16 delay; } LfoParam;
typedef struct { LfoParam param; u16 delayCounter, counter; } Lfo;
typedef struct { u8 format, loopEnabled; u16 samplerate, timer, loopStart; u32 loopLength; } WaveParam;

enum { PF_ACTIVE = 1, PF_PREPARED = 2, PF_PAUSED = 4 };
typedef struct {
    u8 flags, playerId, pad2[2];
    u8 prio, volume;
    s16 extFader;
    u8 tracks[TRACKS_PER_PLAYER];
    u16 tempo, tempoRatio, tempoCounter, pad1e;
    u32 bank;
} Player;

enum { TF_ACTIVE = 1, TF_NOTEWAIT = 2, TF_MUTED = 4, TF_TIE = 8, TF_FINISHWAIT = 16, TF_PORTA = 32, TF_CMP = 64, TF_CHMASK = 128 };
typedef struct {
    u8 flags, panRange;
    u16 program;
    u8 volume, expression;
    s8 pitchBend;
    u8 bendRange;
    s8 pan, extPan;
    s16 extFader, extPitch;
    u8 envAttack, envDecay, envSustain, envRelease, priority;
    s8 transpose;
    u8 portaKey, portaTime;
    s16 sweepPitch;
    LfoParam mod;
    u16 channelMask;
    s32 wait;
    u32 base, cur;
    u32 callStack[3];
    u8 loopCount[3], callDepth;
    u32 chHead;                             /* channel index + 1; 0 = none */
} Track;

_Static_assert(sizeof(Player) == 0x24, "SNDPlayer layout");
_Static_assert(sizeof(Track) == 0x40, "SNDTrack layout");
_Static_assert(offsetof(Track, mod) == 0x18 && offsetof(Track, wait) == 0x20 && offsetof(Track, chHead) == 0x3C, "SNDTrack layout");

enum { ENV_ATTACK, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE };
enum { CH_PCM, CH_PSG, CH_NOISE };
enum { SYNC_START = 1, SYNC_STOP = 2, SYNC_TIMER = 4, SYNC_VOLUME = 8, SYNC_PAN = 16 };
enum { LFO_PITCH, LFO_VOLUME, LFO_PAN };

typedef struct {
    u8 id, type, envStatus;
    u8 active, start, autoSweep, sync;
    u8 panRange, rootKey, midiKey, velocity;
    s8 initPan, userPan;
    s16 userDecay, userDecay2, userPitch;
    s32 envAtt, sweepCounter, sweepLength;
    u8 envAttack, envSustain;
    u16 envDecay, envRelease;
    u8 priority, pan;
    u16 volume, timer;
    Lfo lfo;
    s16 sweepPitch;
    s32 length;
    WaveParam wave;
    u32 data;                               /* PCM: sample address */
    s32 duty;                               /* PSG */
    s8 cbTrack;                             /* callback: the owning track's index, -1 = none */
    s8 next;                                /* next channel of the owning track, -1 = none */
} ExChan;

typedef struct { u8 enable, id; u32 tick, period; u64 when; } Alarm;

static ExChan s_ch[SND_ALL_CHANNELS];
static Player s_pl[PLAYERS];
static Track s_tr[TRACKS];
static s8 s_tr_owner[TRACKS];               /* player whose sequence allocated the track (-1 none) */
static Alarm s_alarm[ALARMS];
static u32 s_locked, s_weak_locked;
static u32 s_shared;                        /* guest SNDSharedWork, 0 until SHARED_WORK */
static u32 s_rand_state;
static int s_master_pan;
static u8 s_org_vol[SND_HW_CHANNELS], s_org_pan[SND_HW_CHANNELS];
static int s_surround;
static u32 s_fx_status;                     /* the game's channels 16..23 that play, as of the last update */
static u64 s_next_frame;

/* ------------------------------------------------------------------ utilities */
static u16 calc_random(void)
{
    s_rand_state = s_rand_state * 1664525u + 1013904223u;
    return (u16)(s_rand_state >> 16);
}

static u16 calc_timer(int timer, int pitch)
{
    int octave = 0, pn = -pitch;
    while (pn < 0) { octave--; pn += 768; }
    while (pn >= 768) { octave++; pn -= 768; }
    u64 r = ((u64)g_snd_pitch_table[pn] + 0x10000u) * (u64)(u32)timer;
    int shift = octave - 16;
    if (shift <= 0) r = -shift >= 64 ? 0 : r >> -shift;
    else if (shift < 32) {
        if (r & (~0ull << (32 - shift))) return 0xFFFF;
        r <<= shift;
    } else return 0xFFFF;
    if (r < 0x10) r = 0x10;
    else if (r > 0xFFFF) r = 0xFFFF;
    return (u16)r;
}

static u16 calc_channel_volume(int v)
{
    if (v < VOL_DB_MIN) v = VOL_DB_MIN;
    else if (v > 0) v = 0;
    int div = v < -240 ? 3 : v < -120 ? 2 : v < -60 ? 1 : 0;
    return (u16)(g_snd_volume_table[v - VOL_DB_MIN] | (div << 8));
}

static int sin_idx(int x)
{
    x &= 0x7F;
    if (x < 0x20) return g_snd_lfo_sin[x];
    if (x < 0x40) return g_snd_lfo_sin[0x40 - x];
    if (x < 0x60) return -g_snd_lfo_sin[x - 0x40];
    return -g_snd_lfo_sin[0x20 - (x - 0x60)];
}

static inline int db_sq(int i) { return g_snd_db_sq[i > 127 ? 127 : i]; }

/* Mixer channels of the channel numbers the game sends: 0..15 are the DS's, 16..23 the additional effect channels. */
static int hw_channel(u32 n) { return (int)(n >= 16u && n < 16u + SND_FX_CHANNELS ? n - 16u + SND_ALL_CHANNELS : n & 15u); }
static u64 hw_mask(u32 m) { return (m & 0xFFFFu) | (u64)(m >> 16 & ((1u << SND_FX_CHANNELS) - 1u)) << SND_ALL_CHANNELS; }
static int surrounds(int ch) { return s_surround > 0 && (ch >= SND_ALL_CHANNELS || (0xFFF5FFF5u >> ch & 1u)); }

/* ------------------------------------------------------------------ shared work (guest memory) */
static u32 var_addr(const Player *p, int var)
{
    if (!s_shared || var < 0 || var >= 32) return 0;
    if (var < 16) return s_shared + 0x20u + p->playerId * 0x24u + (u32)var * 2u;
    return s_shared + 0x260u + (u32)(var - 16) * 2u;
}

static void update_shared_work(void)
{
    s_fx_status = 0;
    for (int i = 0; i < SND_FX_CHANNELS; i++) if (snd_hw_active(SND_ALL_CHANNELS + i)) s_fx_status |= 1u << i;
    if (!s_shared) return;
    u32 m = 0;
    for (int i = 0; i < SND_CHANNELS; i++) if (snd_hw_active(i)) m |= 1u << i;
    wr16(s_shared + 8u, m);
    wr16(s_shared + 0xAu, 0);               /* capture status: capture not modelled */
}

u32 sasr_snd_fx_status(void) { return s_fx_status; }

/* ------------------------------------------------------------------ hardware channel setup (SND_channel) */
static int surround_decay(int vol, int pan)
{
    if (pan < 24) return vol * (s_surround * (pan + 40) + ((0x7FFF - s_surround) << 6)) >> 21;
    if (pan <= 104) return vol;
    return vol * (-s_surround * (pan - 40) + ((s_surround + 0x7FFF) << 6)) >> 21;
}

static void hw_setup(int ch, u32 fmt_bits, int pan, int vol, int div)
{
    s_org_pan[ch] = (u8)pan;
    if (s_master_pan >= 0) pan = s_master_pan;
    s_org_vol[ch] = (u8)vol;
    if (surrounds(ch)) vol = surround_decay(vol, pan);
    snd_hw_write_cnt(ch, fmt_bits | ((u32)pan << 16) | ((u32)div << 8) | (u32)vol);
}

static void setup_channel_pcm(int ch, u32 data, int format, int loop, int loop_start, int loop_len, int vol,
                              int div, int timer, int pan)
{
    hw_setup(ch, ((u32)format << 29) | ((u32)loop << 27), pan, vol, div);
    snd_hw_set_regs(ch, data, (u16)(0x10000 - timer), (u16)loop_start, (u32)loop_len);
}

static void setup_channel_psg(int ch, int duty, int vol, int div, int timer, int pan)
{
    hw_setup(ch, 0x60000000u | ((u32)duty << 24), pan, vol, div);
    snd_hw_set_tmr(ch, (u16)(0x10000 - timer));
}

static void setup_channel_noise(int ch, int vol, int div, int timer, int pan)
{
    hw_setup(ch, 0x60000000u, pan, vol, div);
    snd_hw_set_tmr(ch, (u16)(0x10000 - timer));
}

static void stop_channel(int ch, int hold)
{
    u32 v = snd_hw_cnt(ch) & ~SND_CNT_START;
    if (hold & 1) v |= SND_CNT_HOLD;
    snd_hw_write_cnt(ch, v);
}

static void set_channel_volume(int ch, int vol, int div)
{
    s_org_vol[ch] = (u8)vol;
    if (surrounds(ch)) vol = surround_decay(vol, (int)((snd_hw_cnt(ch) >> 16) & 0x7Fu));
    snd_hw_write_cnt(ch, (snd_hw_cnt(ch) & 0xFFFF0000u) | (((u32)div << 8) | (u32)vol));
}

static void set_channel_timer(int ch, int timer) { snd_hw_set_tmr(ch, (u16)(0x10000 - timer)); }

static void set_channel_pan(int ch, int pan)
{
    s_org_pan[ch] = (u8)pan;
    if (s_master_pan >= 0) pan = s_master_pan;
    u32 c = (snd_hw_cnt(ch) & ~0x00FF0000u) | ((u32)(pan & 0xFF) << 16);
    if (surrounds(ch)) c = (c & ~0xFFu) | (u32)(surround_decay(s_org_vol[ch], pan) & 0xFF);
    snd_hw_write_cnt(ch, c);
}

static void set_master_pan(int pan)
{
    s_master_pan = pan;
    for (int i = 0; i < SND_HW_CHANNELS; i++) {
        u32 p = pan >= 0 ? (u32)pan : s_org_pan[i];
        snd_hw_write_cnt(i, (snd_hw_cnt(i) & ~0x00FF0000u) | ((p & 0xFFu) << 16));
    }
}

static void set_surround_decay(int decay)
{
    s_surround = decay;
    for (int i = 0; i < SND_HW_CHANNELS; i++) {
        if (i < SND_ALL_CHANNELS && !(0xFFF5FFF5u >> i & 1u)) continue;
        int pan = (int)((snd_hw_cnt(i) >> 16) & 0x7Fu);
        snd_hw_write_cnt(i, (snd_hw_cnt(i) & ~0xFFu) | (u32)(surround_decay(s_org_vol[i], pan) & 0xFF));
    }
}

/* ------------------------------------------------------------------ ex-channels (SND_exChannel) */
static void seq_channel_callback(ExChan *c, int status, Track *t);

static int ch_callback(ExChan *c, int status)
{
    if (c->cbTrack < 0) return 0;
    seq_channel_callback(c, status, &s_tr[c->cbTrack]);
    return 1;
}

static void free_ex(ExChan *c) { if (c) c->cbTrack = -1; }

static void update_ex_channels(void)
{
    for (int i = 0; i < SND_ALL_CHANNELS; i++) {
        ExChan *c = &s_ch[i];
        if (!c->sync) continue;
        if (c->sync & SYNC_STOP) stop_channel(i, 0);
        if (c->sync & SYNC_START) {
            switch (c->type) {
            case CH_PCM:
                setup_channel_pcm(i, c->data, c->wave.format, c->wave.loopEnabled ? 1 : 2, c->wave.loopStart,
                                  (int)c->wave.loopLength, c->volume & 0xFF, c->volume >> 8, c->timer, c->pan);
                break;
            case CH_PSG: setup_channel_psg(i, c->duty, c->volume & 0xFF, c->volume >> 8, c->timer, c->pan); break;
            case CH_NOISE: setup_channel_noise(i, c->volume & 0xFF, c->volume >> 8, c->timer, c->pan); break;
            }
        } else {
            if (c->sync & SYNC_TIMER) set_channel_timer(i, c->timer);
            if (c->sync & SYNC_VOLUME) set_channel_volume(i, c->volume & 0xFF, c->volume >> 8);
            if (c->sync & SYNC_PAN) set_channel_pan(i, c->pan);
        }
    }
    for (int i = 0; i < SND_ALL_CHANNELS; i++) {
        ExChan *c = &s_ch[i];
        if (!c->sync) continue;
        if (c->sync & SYNC_START) snd_hw_write_cnt(i, snd_hw_cnt(i) | SND_CNT_START);
        c->sync = 0;
    }
}

static int env_update(ExChan *c, int step)
{
    if (step) {
        switch (c->envStatus) {
        case ENV_ATTACK:
            c->envAtt = -((-c->envAtt * c->envAttack) >> 8);
            if (c->envAtt == 0) c->envStatus = ENV_DECAY;
            break;
        case ENV_DECAY: {
            s32 sustain = db_sq(c->envSustain) << 7;
            c->envAtt -= c->envDecay;
            if (c->envAtt <= sustain) { c->envAtt = sustain; c->envStatus = ENV_SUSTAIN; }
            break;
        }
        case ENV_SUSTAIN: break;
        case ENV_RELEASE: c->envAtt -= c->envRelease; break;
        }
    }
    return c->envAtt >> 7;
}

static void lfo_update(Lfo *l)
{
    if (l->delayCounter < l->param.delay) { l->delayCounter++; return; }
    u32 t = ((u32)l->counter + ((u32)l->param.speed << 6)) >> 8;
    while (t >= 0x80) t -= 0x80;
    l->counter = (u16)((((u32)l->counter + ((u32)l->param.speed << 6)) & 0xFFu) | (t << 8));
}

static int lfo_value(const Lfo *l)
{
    if (l->param.depth == 0 || l->delayCounter < l->param.delay) return 0;
    return sin_idx(l->counter >> 8) * l->param.depth * l->param.range;
}

static int ex_sweep_update(ExChan *c, int step)
{
    if (c->sweepPitch == 0 || c->sweepCounter >= c->sweepLength) return 0;
    s64 r = (s64)c->sweepPitch * (c->sweepLength - c->sweepCounter) / c->sweepLength;
    if (step && c->autoSweep) c->sweepCounter++;
    return (int)r;
}

static int ex_lfo_update(ExChan *c, int step)
{
    s64 r = lfo_value(&c->lfo);
    if (r) {
        switch (c->lfo.param.target) {
        case LFO_VOLUME: r *= 60; break;
        case LFO_PITCH: case LFO_PAN: r <<= 6; break;
        }
        r >>= 14;
    }
    if (step) lfo_update(&c->lfo);
    return (int)r;
}

static void ex_channel_main(int step)
{
    for (int i = 0; i < SND_ALL_CHANNELS; i++) {
        ExChan *c = &s_ch[i];
        if (!c->active) continue;
        if (c->start) {
            c->sync |= SYNC_START;
            c->start = 0;
        } else if (!snd_hw_active(i)) {
            if (!ch_callback(c, 1)) c->priority = 0;
            c->volume = 0;
            c->active = 0;
            continue;
        }
        int vol = db_sq(c->velocity);
        int pitch = ((int)c->midiKey - (int)c->rootKey) * 0x40;
        int pan = 0;
        vol += env_update(c, step);
        pitch += ex_sweep_update(c, step);
        vol += c->userDecay;
        vol += c->userDecay2;
        pitch += c->userPitch;
        int lfo = ex_lfo_update(c, step);
        switch (c->lfo.param.target) {
        case LFO_VOLUME: if (vol > -0x8000) vol += lfo; break;
        case LFO_PAN: pan += lfo; break;
        case LFO_PITCH: pitch += lfo; break;
        }
        pan += c->initPan;
        if (c->panRange != 127) pan = (pan * c->panRange + 0x40) >> 7;
        pan += c->userPan;
        if (c->envStatus == ENV_RELEASE && vol <= VOL_DB_MIN) {
            c->sync = SYNC_STOP;
            if (!ch_callback(c, 1)) c->priority = 0;
            c->volume = 0;
            c->active = 0;
        } else {
            u16 v = calc_channel_volume(vol);
            u16 t = calc_timer(c->wave.timer, pitch);
            if (c->type == CH_PSG) t &= 0xFFFC;
            pan += 0x40;
            if (pan < 0) pan = 0;
            else if (pan > 127) pan = 127;
            if (v != c->volume) { c->volume = v; c->sync |= SYNC_VOLUME; }
            if (t != c->timer) { c->timer = t; c->sync |= SYNC_TIMER; }
            if (pan != c->pan) { c->pan = (u8)pan; c->sync |= SYNC_PAN; }
        }
    }
}

static void set_attack(ExChan *c, int a) { c->envAttack = a < 109 ? (u8)(255 - a) : g_snd_attack_coeff[127 - (a > 127 ? 127 : a)]; }
static u16 decay_coeff(int v)
{
    if (v == 127) return 0xFFFF;
    if (v == 126) return 0x3C00;
    if (v < 50) return (u16)(v * 2 + 1);
    return (u16)(0x1E00 / (126 - v));
}
static void set_decay(ExChan *c, int v) { c->envDecay = decay_coeff(v); }
static void set_sustain(ExChan *c, int v) { c->envSustain = (u8)v; }
static void set_release(ExChan *c, int v) { c->envRelease = decay_coeff(v); }

static void init_lfo_param(LfoParam *p) { p->target = LFO_PITCH; p->depth = 0; p->range = 1; p->speed = 16; p->delay = 0; }

static void ex_setup(ExChan *c, int cbTrack, int priority)
{
    c->next = -1;
    c->cbTrack = (s8)cbTrack;
    c->length = 0;
    c->priority = (u8)priority;
    c->volume = 127;
    c->start = 0;
    c->autoSweep = 1;
    c->midiKey = 60;
    c->rootKey = 60;
    c->velocity = 127;
    c->initPan = 0;
    c->userDecay = c->userDecay2 = c->userPitch = 0;
    c->userPan = 0;
    c->panRange = 127;
    c->sweepPitch = 0;
    c->sweepLength = c->sweepCounter = 0;
    set_attack(c, 127);
    set_decay(c, 127);
    set_sustain(c, 127);
    set_release(c, 127);
    init_lfo_param(&c->lfo.param);
}

static void ex_start(ExChan *c, int length)
{
    c->envAtt = -92544;
    c->envStatus = ENV_ATTACK;
    c->length = length;
    c->lfo.counter = 0;
    c->lfo.delayCounter = 0;
    c->start = 1;
    c->active = 1;
}

static int ex_volume_cmp(const ExChan *a, const ExChan *b)
{
    int va = ((a->volume & 0xFF) << 4) >> g_snd_vol_shift[(a->volume >> 8) & 3];
    int vb = ((b->volume & 0xFF) << 4) >> g_snd_vol_shift[(b->volume >> 8) & 3];
    if (va != vb) return va < vb ? 1 : -1;
    return 0;
}

static u32 s_notes, s_lost, s_cut;           /* logged when a song stops */

static ExChan *alloc_ex(u32 mask, int priority, int strong, int cbTrack)
{
    mask &= ~s_locked;
    if (!strong) mask &= ~s_weak_locked;
    ExChan *best = NULL;
    for (int i = 0; i < SND_ALL_CHANNELS; i++) {
        int cand = g_snd_alloc_order[i & 15] + (i & 16);
        if (!(mask & (1u << cand))) continue;
        ExChan *c = &s_ch[cand];
        if (!best) { best = c; continue; }
        if (c->priority > best->priority) continue;
        if (c->priority != best->priority || ex_volume_cmp(best, c) < 0) best = c;
    }
    if (!best || priority < best->priority) return NULL;
    if (best->active && best->envStatus != ENV_RELEASE) s_cut++;
    ch_callback(best, 0);
    best->sync = SYNC_STOP;
    best->active = 0;
    ex_setup(best, cbTrack, priority);
    return best;
}

static void stop_unlocked_channel(u32 mask)
{
    for (int i = 0; i < SND_CHANNELS && mask; i++, mask >>= 1) {
        if (!(mask & 1u) || (s_locked & (1u << i))) continue;
        ExChan *c = &s_ch[i];
        ch_callback(c, 0);
        stop_channel(i, 0);
        c->priority = 0;
        free_ex(c);
        c->sync = 0;
        c->active = 0;
    }
}

static void lock_channel(u32 mask, u32 weak)
{
    stop_unlocked_channel(mask);
    if (weak & 1u) s_weak_locked |= mask;
    else s_locked |= mask;
}

static void unlock_channel(u32 mask, u32 weak)
{
    if (weak & 1u) s_weak_locked &= ~mask;
    else s_locked &= ~mask;
}

static void invalidate_wave(u32 start, u32 end)
{
    for (int i = 0; i < SND_ALL_CHANNELS; i++) {
        ExChan *c = &s_ch[i];
        if (c->active && c->type == CH_PCM && start <= c->data && c->data <= end) {
            c->start = 0;
            stop_channel(i, 0);
        }
    }
}

/* ------------------------------------------------------------------ banks (SND_bank) */
typedef struct { u8 type; u16 wave[2]; u8 rootKey, attack, decay, sustain, release, pan; } Inst;

static void read_inst_param(u32 p, Inst *in)
{
    in->wave[0] = (u16)(rd8(p) | (rd8(p + 1) << 8));
    in->wave[1] = (u16)(rd8(p + 2) | (rd8(p + 3) << 8));
    in->rootKey = (u8)rd8(p + 4);
    in->attack = (u8)rd8(p + 5);
    in->decay = (u8)rd8(p + 6);
    in->sustain = (u8)rd8(p + 7);
    in->release = (u8)rd8(p + 8);
    in->pan = (u8)rd8(p + 9);
}

static int read_inst(u32 bank, int program, int key, Inst *in)
{
    if (!bank || program < 0 || (u32)program >= rd32(bank + 0x38u)) return 0;
    u32 off = rd32(bank + 0x3Cu + (u32)program * 4u);
    u32 p = bank + (off >> 8);
    in->type = (u8)off;
    switch (in->type) {
    case 1: case 2: case 3: case 4: case 5:
        read_inst_param(p, in);
        return 1;
    case 16: {                                          /* drum set: min, max, entries of 12 bytes */
        int lo = (int)rd8(p), hi = (int)rd8(p + 1);
        if (key < lo || key > hi) return 0;
        u32 e = p + 2u + (u32)(key - lo) * 12u;
        in->type = (u8)rd8(e);
        read_inst_param(e + 2u, in);
        return 1;
    }
    case 17: {                                          /* key split: 8 keys, then entries */
        int i = 0;
        while (key > (int)rd8(p + (u32)i)) if (++i >= 8) return 0;
        u32 e = p + 8u + (u32)i * 12u;
        in->type = (u8)rd8(e);
        read_inst_param(e + 2u, in);
        return 1;
    }
    default: return 0;
    }
}

static u32 wave_data(u32 bank, int arc, int wave)
{
    if (arc < 0 || arc >= 4) return 0;
    u32 a = rd32(bank + 0x18u + (u32)arc * 8u);
    if (!a || (u32)wave >= rd32(a + 0x38u)) return 0;
    u32 w = rd32(a + 0x3Cu + (u32)wave * 4u);
    if (!w) return 0;
    return w < 0x02000000u ? a + w : w;
}

static int start_ex_pcm(ExChan *c, u32 wd, int length)
{
    c->type = CH_PCM;
    c->wave.format = (u8)rd8(wd);
    c->wave.loopEnabled = (u8)rd8(wd + 1);
    c->wave.samplerate = (u16)rd16(wd + 2);
    c->wave.timer = (u16)rd16(wd + 4);
    c->wave.loopStart = (u16)rd16(wd + 6);
    c->wave.loopLength = rd32(wd + 8);
    c->data = wd + 0xCu;
    ex_start(c, length);
    return 1;
}

static int note_on(ExChan *c, int key, int velocity, int length, u32 bank, const Inst *in)
{
    int release = in->release, ok = 0;
    if (release == 0xFF) { length = -1; release = 0; }
    switch (in->type) {
    case 1: case 4: {
        u32 wd = in->type == 1 ? wave_data(bank, in->wave[1], in->wave[0]) : ((u32)in->wave[1] << 16) | in->wave[0];
        ok = wd ? start_ex_pcm(c, wd, length) : 0;
        break;
    }
    case 2:
        if ((c->id & 15) >= 8 && (c->id & 15) <= 13) { c->type = CH_PSG; c->duty = in->wave[0]; c->wave.timer = 8006; ex_start(c, length); ok = 1; }
        break;
    case 3:
        if ((c->id & 15) >= 14) { c->type = CH_NOISE; c->wave.timer = 8006; ex_start(c, length); ok = 1; }
        break;
    default: break;
    }
    if (!ok) return 0;
    c->midiKey = (u8)key;
    c->rootKey = in->rootKey;
    c->velocity = (u8)velocity;
    set_attack(c, in->attack);
    set_decay(c, in->decay);
    set_sustain(c, in->sustain);
    set_release(c, release);
    c->initPan = (s8)(in->pan - 0x40);
    return 1;
}

/* ------------------------------------------------------------------ sequencer (SND_seq) */
static inline ExChan *ch_of(int idx_plus1) { return idx_plus1 ? &s_ch[idx_plus1 - 1] : NULL; }
static inline ExChan *ch_next(const ExChan *c) { return c->next >= 0 ? &s_ch[(int)c->next] : NULL; }

static Track *player_track(Player *p, int t)
{
    if (t < 0 || t >= TRACKS_PER_PLAYER || p->tracks[t] == 0xFF || p->tracks[t] >= TRACKS) return NULL;
    return &s_tr[p->tracks[t]];
}

static void seq_channel_callback(ExChan *c, int status, Track *t)
{
    if (status == 1) { c->priority = 0; free_ex(c); }
    ExChan *head = ch_of((int)t->chHead);
    if (head == c) { t->chHead = c->next >= 0 ? (u32)c->next + 1u : 0u; return; }
    for (ExChan *cur = head; cur; cur = ch_next(cur)) {
        if (cur->next == (s8)c->id) { cur->next = c->next; return; }
    }
}

static void track_update_channel(Track *t, Player *p, int release)
{
    int vol = db_sq(t->volume) + db_sq(t->expression) + db_sq(p->volume);
    int fader = t->extFader + p->extFader;
    int pitch = ((int)t->pitchBend * (t->bendRange << 6)) >> 7;
    pitch += t->extPitch;
    int pan = t->pan;
    if (t->panRange != 127) pan = (pan * t->panRange + 0x40) >> 7;
    pan += t->extPan;
    if (vol < -0x8000) vol = -0x8000;
    if (fader < -0x8000) fader = -0x8000;
    if (pan < -128) pan = -128;
    else if (pan > 127) pan = 127;
    for (ExChan *c = ch_of((int)t->chHead); c; c = ch_next(c)) {
        c->userDecay2 = (s16)fader;
        if (c->envStatus == ENV_RELEASE) continue;
        c->userDecay = (s16)vol;
        c->userPitch = (s16)pitch;
        c->userPan = (s8)pan;
        c->panRange = t->panRange;
        c->lfo.param = t->mod;
        if (c->length == 0 && release) { c->priority = 1; c->envStatus = ENV_RELEASE; }
    }
}

static void track_release_channels(Track *t, Player *p, int release)
{
    track_update_channel(t, p, 0);
    for (ExChan *c = ch_of((int)t->chHead); c; c = ch_next(c)) {
        if (!c->active) continue;
        if (release >= 0) set_release(c, release & 0xFF);
        c->priority = 1;
        c->envStatus = ENV_RELEASE;
    }
}

static void track_free_channels(Track *t)
{
    for (ExChan *c = ch_of((int)t->chHead); c; c = ch_next(c)) free_ex(c);
    t->chHead = 0;
}

static void track_init(Track *t)
{
    u8 active = t->flags & TF_ACTIVE;
    t->base = t->cur = 0;
    t->flags = (u8)(active | TF_NOTEWAIT | TF_CMP);
    t->callDepth = 0;
    t->program = 0;
    t->priority = 64;
    t->volume = 127;
    t->expression = 127;
    t->extFader = 0;
    t->pan = 0;
    t->extPan = 0;
    t->pitchBend = 0;
    t->extPitch = 0;
    t->envAttack = t->envDecay = t->envSustain = t->envRelease = 255;
    t->panRange = 127;
    t->bendRange = 2;
    t->portaKey = 60;
    t->portaTime = 0;
    t->sweepPitch = 0;
    t->transpose = 0;
    t->channelMask = 0xFFFF;
    init_lfo_param(&t->mod);
    t->wait = 0;
    t->chHead = 0;
}

static void track_start(Track *t, u32 seq, u32 off) { t->base = seq; t->cur = seq + off; }

static void track_stop(Track *t, Player *p) { track_release_channels(t, p, -1); track_free_channels(t); }

static void player_stop_track(Player *p, int i)
{
    Track *t = player_track(p, i);
    if (!t) return;
    track_stop(t, p);
    t->flags &= (u8)~TF_ACTIVE;
    p->tracks[i] = 0xFF;
}

static void player_stop(Player *p)
{
    if (s_notes) {
        SLOG_I("SND: song over: %u notes, %u found no channel, %u cut by another", s_notes, s_lost, s_cut);
        s_notes = s_lost = s_cut = 0;
    }
    for (int i = 0; i < TRACKS_PER_PLAYER; i++) player_stop_track(p, i);
    p->flags &= (u8)~PF_ACTIVE;
}

static void player_init(Player *p, u32 bank)
{
    p->flags &= (u8)~PF_PAUSED;
    p->bank = bank;
    p->tempo = 120;
    p->tempoRatio = 256;
    p->tempoCounter = TIMER_RATE;
    p->volume = 0x7F;
    p->extFader = 0;
    p->prio = 64;
    memset(p->tracks, 0xFF, sizeof p->tracks);
    if (s_shared) {
        u32 a = s_shared + 0x20u + p->playerId * 0x24u;
        wr32(a + 0x20u, 0);
        for (int i = 0; i < 16; i++) wr16(a + (u32)i * 2u, 0xFFFFu);
    }
}

static int alloc_track(void)
{
    for (int i = 0; i < TRACKS; i++)
        if (!(s_tr[i].flags & TF_ACTIVE)) { s_tr[i].flags |= TF_ACTIVE; return i; }
    return -1;
}

static void track_mute(Track *t, Player *p, int mode)
{
    switch (mode) {
    case 0: t->flags &= (u8)~TF_MUTED; break;
    case 1: t->flags |= TF_MUTED; break;
    case 2: t->flags |= TF_MUTED; track_release_channels(t, p, -1); break;
    case 3: t->flags |= TF_MUTED; track_release_channels(t, p, 127); track_free_channels(t); break;
    }
}

static inline u32 tr_u8(Track *t) { return rd8(t->cur++); }
static u32 tr_u16(Track *t) { u32 v = tr_u8(t); return v | (tr_u8(t) << 8); }
static u32 tr_u24(Track *t) { u32 v = tr_u8(t); v |= tr_u8(t) << 8; return v | (tr_u8(t) << 16); }
static int tr_vlv(Track *t)
{
    int v = 0, b;
    do { b = (int)tr_u8(t); v = (v << 7) | (b & 0x7F); } while (b & 0x80);
    return v;
}

enum { VAL_U8, VAL_U16, VAL_VLV, VAL_RAN, VAL_VAR };

static int tr_value(Track *t, Player *p, int type)
{
    switch (type) {
    case VAL_U8: return (int)tr_u8(t);
    case VAL_U16: return (int)tr_u16(t);
    case VAL_VLV: return tr_vlv(t);
    case VAL_VAR: { u32 a = var_addr(p, (int)tr_u8(t)); return a ? (s16)rd16(a) : 0; }
    case VAL_RAN: {
        int lo = (s16)tr_u16(t), hi = (s16)tr_u16(t);
        int ran = calc_random();
        return ((ran * (hi - lo + 1)) >> 16) + lo;
    }
    }
    return 0;
}

static void track_play_note(Track *t, Player *p, int key, int velocity, int length)
{
    ExChan *c = NULL;
    if (t->flags & TF_TIE) {
        c = ch_of((int)t->chHead);
        if (c) { c->midiKey = (u8)key; c->velocity = (u8)velocity; }
    }
    if (!c) {
        Inst in;
        if (!read_inst(p->bank, t->program, key, &in)) return;
        u32 allowed;
        switch (in.type) {
        case 1: case 4: allowed = 0xFFFF; break;
        case 2: allowed = 0x3F00; break;
        case 3: allowed = 0xC000; break;
        default: return;
        }
        if (snd_music_own_channels(p->playerId)) allowed <<= 16;
        else allowed &= t->channelMask;
        c = alloc_ex(allowed, p->prio + t->priority, (t->flags & TF_CHMASK) != 0, (int)(t - s_tr));
        s_notes++;
        if (!c) { s_lost++; return; }
        if (!note_on(c, key, velocity, (t->flags & TF_TIE) ? -1 : length, p->bank, &in)) {
            c->priority = 0;
            free_ex(c);
            return;
        }
        c->next = t->chHead ? (s8)(t->chHead - 1u) : -1;
        t->chHead = (u32)c->id + 1u;
    }
    if (t->envAttack != 0xFF) set_attack(c, t->envAttack);
    if (t->envDecay != 0xFF) set_decay(c, t->envDecay);
    if (t->envSustain != 0xFF) set_sustain(c, t->envSustain);
    if (t->envRelease != 0xFF) set_release(c, t->envRelease);
    c->sweepPitch = t->sweepPitch;
    if (t->flags & TF_PORTA) c->sweepPitch = (s16)(c->sweepPitch + (((int)t->portaKey - key) << 6));
    if (t->portaTime == 0) {
        c->sweepLength = length;
        c->autoSweep = 0;
    } else {
        int swp = t->portaTime * t->portaTime;
        swp *= c->sweepPitch < 0 ? -c->sweepPitch : c->sweepPitch;
        c->sweepLength = swp >> 11;
    }
    c->sweepCounter = 0;
}

static void set_cmp(Track *t, int v) { if (v) t->flags |= TF_CMP; else t->flags &= (u8)~TF_CMP; }

/* One tick of one track. Returns -1 at the end of the track (0xFF). */
static int track_step(Track *t, Player *p, int play)
{
    for (ExChan *c = ch_of((int)t->chHead); c; c = ch_next(c)) {
        if (c->length > 0) c->length--;
        if (!c->autoSweep && c->sweepCounter < c->sweepLength) c->sweepCounter++;
    }
    if (t->flags & TF_FINISHWAIT) {
        if (t->chHead) return 0;
        t->flags &= (u8)~TF_FINISHWAIT;
    }
    if (t->wait > 0 && --t->wait > 0) return 0;

    for (int guard = 0; t->wait == 0 && !(t->flags & TF_FINISHWAIT); guard++) {
        if (guard > 100000) { sasr_log_once(0x5D5E0000u, "SND: sequence at %08X runs away (no wait); track stopped", t->cur); return -1; }
        int special = 0, vtype = VAL_U8, run = 1;
        u32 cmd = tr_u8(t);
        if (cmd == 0xA2) { cmd = tr_u8(t); run = (t->flags & TF_CMP) != 0; }
        if (cmd == 0xA0) { cmd = tr_u8(t); vtype = VAL_RAN; special = 1; }
        if (cmd == 0xA1) { cmd = tr_u8(t); vtype = VAL_VAR; special = 1; }

        if (!(cmd & 0x80)) {                            /* note: key, velocity, length */
            int vel = (int)tr_u8(t);
            int len = tr_value(t, p, special ? vtype : VAL_VLV);
            int key = (int)cmd + t->transpose;
            if (!run) continue;
            if (key < 0) key = 0;
            else if (key > 127) key = 127;
            if (!(t->flags & TF_MUTED) && play) track_play_note(t, p, key, vel, len > 0 ? len : -1);
            t->portaKey = (u8)key;
            if (t->flags & TF_NOTEWAIT) {
                t->wait = len;
                if (len == 0) t->flags |= TF_FINISHWAIT;
            }
            continue;
        }
        switch (cmd & 0xF0u) {
        case 0x80: {
            int par = tr_value(t, p, special ? vtype : VAL_VLV);
            if (!run) break;
            if (cmd == 0x80) t->wait = par;
            else if (cmd == 0x81 && par < 0x10000) t->program = (u16)par;
            break;
        }
        case 0x90:
            if (cmd == 0x93) {                          /* open track */
                int n = (int)tr_u8(t);
                u32 off = tr_u24(t);
                if (!run) break;
                Track *nt = player_track(p, n);
                if (nt && nt != t) { track_stop(nt, p); track_start(nt, t->base, off); }
            } else if (cmd == 0x94) {                   /* jump */
                u32 off = tr_u24(t);
                if (run) t->cur = t->base + off;
            } else if (cmd == 0x95) {                   /* call */
                u32 off = tr_u24(t);
                if (run && t->callDepth < 3) { t->callStack[t->callDepth++] = t->cur; t->cur = t->base + off; }
            }
            break;
        case 0xC0: case 0xD0: {
            u8 par = (u8)tr_value(t, p, special ? vtype : VAL_U8);
            if (!run) break;
            switch (cmd) {
            case 0xC0: t->pan = (s8)(par - 0x40); break;
            case 0xC1: t->volume = par; break;
            case 0xC2: p->volume = par; break;
            case 0xC3: t->transpose = (s8)par; break;
            case 0xC4: t->pitchBend = (s8)par; break;
            case 0xC5: t->bendRange = par; break;
            case 0xC6: t->priority = par; break;
            case 0xC7: if (par) t->flags |= TF_NOTEWAIT; else t->flags &= (u8)~TF_NOTEWAIT; break;
            case 0xC8:
                if (par) t->flags |= TF_TIE; else t->flags &= (u8)~TF_TIE;
                track_release_channels(t, p, -1);
                track_free_channels(t);
                break;
            case 0xC9: t->portaKey = (u8)(par + t->transpose); t->flags |= TF_PORTA; break;
            case 0xCA: t->mod.depth = par; break;
            case 0xCB: t->mod.speed = par; break;
            case 0xCC: t->mod.target = par; break;
            case 0xCD: t->mod.range = par; break;
            case 0xCE: if (par) t->flags |= TF_PORTA; else t->flags &= (u8)~TF_PORTA; break;
            case 0xCF: t->portaTime = par; break;
            case 0xD0: t->envAttack = par; break;
            case 0xD1: t->envDecay = par; break;
            case 0xD2: t->envSustain = par; break;
            case 0xD3: t->envRelease = par; break;
            case 0xD4:                                  /* loop start */
                if (t->callDepth < 3) { t->callStack[t->callDepth] = t->cur; t->loopCount[t->callDepth] = par; t->callDepth++; }
                break;
            case 0xD5: t->expression = par; break;
            case 0xD6: break;                           /* print variable (debug) */
            case 0xD7: track_mute(t, p, par); break;
            default: break;
            }
            break;
        }
        case 0xE0: {
            s16 par = (s16)tr_value(t, p, special ? vtype : VAL_U16);
            if (!run) break;
            if (cmd == 0xE3) t->sweepPitch = par;
            else if (cmd == 0xE1) p->tempo = (u16)par;
            else if (cmd == 0xE0) t->mod.delay = (u16)par;
            break;
        }
        case 0xB0: {
            int var = (int)tr_u8(t);
            s16 par = (s16)tr_value(t, p, special ? vtype : VAL_U16);
            u32 a = var_addr(p, var);
            if (!run || !a) break;
            s16 v = (s16)rd16(a);
            switch (cmd) {
            case 0xB0: v = par; break;
            case 0xB1: v = (s16)(v + par); break;
            case 0xB2: v = (s16)(v - par); break;
            case 0xB3: v = (s16)(v * par); break;
            case 0xB4: if (par) v = (s16)(v / par); break;
            case 0xB5: v = par >= 0 ? (s16)(v << par) : (s16)(v >> -par); break;
            case 0xB6: {
                int neg = par < 0;
                int m = neg ? -par : par;
                int r = (calc_random() * (m + 1)) >> 16;
                v = (s16)(neg ? -r : r);
                break;
            }
            case 0xB8: set_cmp(t, v == par); break;
            case 0xB9: set_cmp(t, v >= par); break;
            case 0xBA: set_cmp(t, v > par); break;
            case 0xBB: set_cmp(t, v <= par); break;
            case 0xBC: set_cmp(t, v < par); break;
            case 0xBD: set_cmp(t, v != par); break;
            default: break;
            }
            if (cmd <= 0xB6) wr16(a, (u16)v);
            break;
        }
        case 0xF0:
            if (!run) break;
            if (cmd == 0xFD) {                          /* return */
                if (t->callDepth) t->cur = t->callStack[--t->callDepth];
            } else if (cmd == 0xFC) {                   /* loop end */
                if (!t->callDepth) break;
                u8 n = t->loopCount[t->callDepth - 1];
                if (n) {
                    n--;
                    if (n == 0) { t->callDepth--; break; }
                }
                t->loopCount[t->callDepth - 1] = n;
                t->cur = t->callStack[t->callDepth - 1];
            } else if (cmd == 0xFF) return -1;          /* end of track; 0xFE (track mask) is skipped */
            break;
        default: break;
        }
    }
    return 0;
}

static int player_step_ticks(Player *p, int play)
{
    int playing = 0;
    for (int i = 0; i < TRACKS_PER_PLAYER; i++) {
        Track *t = player_track(p, i);
        if (!t || !t->cur) continue;
        if (track_step(t, p, play)) player_stop_track(p, i);
        else playing = 1;
    }
    return !playing;
}

static void add_tick_counter(Player *p, u32 n)
{
    if (!s_shared) return;
    u32 a = s_shared + 0x20u + p->playerId * 0x24u + 0x20u;
    wr32(a, rd32(a) + n);
}

static void player_seq_main(Player *p)
{
    int ticks = 0, i;
    while (p->tempoCounter >= TIMER_RATE) { p->tempoCounter -= TIMER_RATE; ticks++; }
    for (i = 0; i < ticks; i++) if (player_step_ticks(p, 1)) { player_stop(p); snd_music_stop(p->playerId, 1); break; }
    add_tick_counter(p, (u32)i);
    p->tempoCounter = (u16)(p->tempoCounter + ((p->tempo * p->tempoRatio) >> 8));
}

static void seq_main(int step)
{
    u32 status = 0;
    for (int i = 0; i < PLAYERS; i++) {
        Player *p = &s_pl[i];
        if (!(p->flags & PF_ACTIVE)) continue;
        if (p->flags & PF_PREPARED) {
            if (step && !(p->flags & PF_PAUSED)) player_seq_main(p);
            for (int t = 0; t < TRACKS_PER_PLAYER; t++) {
                Track *tr = player_track(p, t);
                if (tr) track_update_channel(tr, p, 1);
            }
        }
        if (p->flags & PF_ACTIVE) status |= 1u << i;
        if (snd_music_replaces(i)) {
            /* The MP3 takes the level a whole-sequence fade gives: player volume and fader (NNS
             * SetVolume / fades) plus the first track's fader (track-level NNS volume). */
            const Track *t0 = player_track(p, 0);
            int db = db_sq(p->volume) + p->extFader + (t0 ? t0->extFader : 0);
            /* Held while only prepared (PREPARE_SEQ during a load, START_PREPARED_SEQ later). */
            int held = !(p->flags & PF_PREPARED) || (p->flags & PF_PAUSED);
            snd_music_player(i, (p->flags & PF_ACTIVE) != 0, held, db);
        }
    }
    if (s_shared) wr32(s_shared + 4u, status);
}

static void prepare_seq(int pi, u32 seq, u32 off, u32 bank)
{
    Player *p = &s_pl[pi];
    if (p->flags & PF_ACTIVE) player_stop(p);
    player_init(p, bank);
    int ti = alloc_track();
    if (ti < 0) return;
    Track *t = &s_tr[ti];
    track_init(t);
    track_start(t, seq, off);
    p->tracks[0] = (u8)ti;
    s_tr_owner[ti] = (s8)pi;
    if (rd8(t->cur) == 0xFE) {                          /* allocate tracks: 16-bit mask */
        t->cur++;
        u32 mask = tr_u16(t) >> 1;
        for (int n = 1; mask; n++, mask >>= 1) {
            if (!(mask & 1u)) continue;
            int k = alloc_track();
            if (k < 0) break;
            track_init(&s_tr[k]);
            p->tracks[n] = (u8)k;
            s_tr_owner[k] = (s8)pi;
        }
    }
    p->flags = (u8)((p->flags | PF_ACTIVE) & ~PF_PREPARED);
    if (s_shared) wr32(s_shared + 4u, rd32(s_shared + 4u) | (1u << pi));
    snd_music_prepare(pi, seq, off);
}

static void stop_seq(int pi)
{
    Player *p = &s_pl[pi];
    if (!(p->flags & PF_ACTIVE)) return;
    player_stop(p);
    snd_music_stop(pi, 0);
    if (s_shared) wr32(s_shared + 4u, rd32(s_shared + 4u) & ~(1u << pi));
}

static void pause_seq(int pi, int pause)
{
    Player *p = &s_pl[pi];
    if (pause) p->flags |= PF_PAUSED; else p->flags &= (u8)~PF_PAUSED;
    if (!pause) return;
    for (int i = 0; i < TRACKS_PER_PLAYER; i++) {
        Track *t = player_track(p, i);
        if (t) { track_release_channels(t, p, 127); track_free_channels(t); }
    }
}

static void skip_seq(int pi, u32 ticks)
{
    Player *p = &s_pl[pi];
    for (int i = 0; i < TRACKS_PER_PLAYER; i++) {
        Track *t = player_track(p, i);
        if (t) { track_release_channels(t, p, 127); track_free_channels(t); }
    }
    u32 i;
    for (i = 0; i < ticks; i++) if (player_step_ticks(p, 0)) { player_stop(p); break; }
    add_tick_counter(p, i);
}

static void set_track_param(int pi, u32 mask, u32 off, u32 data, int size)
{
    Player *p = &s_pl[pi];
    if (off + (u32)size > sizeof(Track)) return;
    for (int i = 0; i < TRACKS_PER_PLAYER && mask; i++, mask >>= 1) {
        Track *t = (mask & 1u) ? player_track(p, i) : NULL;
        if (t && (size == 1 || size == 2 || size == 4)) memcpy((u8 *)t + off, &data, (size_t)size);
    }
}

static void invalidate_seq(u32 start, u32 end)
{
    for (int i = 0; i < PLAYERS; i++) {
        Player *p = &s_pl[i];
        if (!(p->flags & PF_ACTIVE)) continue;
        for (int j = 0; j < TRACKS_PER_PLAYER; j++) {
            Track *t = player_track(p, j);
            if (t && start <= t->cur && t->cur <= end) { player_stop(p); snd_music_stop(i, 0); break; }
        }
    }
}

static void invalidate_bank(u32 start, u32 end)
{
    for (int i = 0; i < PLAYERS; i++) {
        Player *p = &s_pl[i];
        if ((p->flags & PF_ACTIVE) && start <= p->bank && p->bank <= end) { player_stop(p); snd_music_stop(i, 0); }
    }
}

/* ------------------------------------------------------------------ alarms */
static void alarm_resched(void)
{
    u64 m = ~(u64)0;
    for (int i = 0; i < ALARMS; i++) if (s_alarm[i].enable && s_alarm[i].when < m) m = s_alarm[i].when;
    if (m == ~(u64)0) sasr_unsched(EV_SND_ALARM); else sasr_sched(EV_SND_ALARM, m);
}

void sasr_snd_alarm_event(void)
{
    u64 now = sasr_now();
    snd_hw_mix_to(now);                     /* the ARM9 refills stream buffers behind the play position */
    for (int i = 0; i < ALARMS; i++) {
        Alarm *a = &s_alarm[i];
        if (!a->enable || a->when > now) continue;
        sasr_ipc_fifo_push_to_arm9(7u | (((u32)i | ((u32)a->id << 8)) << 6));
        if (a->period) a->when += (u64)a->period * SND_OSTICK_CYCLES;
        else a->enable = 0;
    }
    alarm_resched();
}

static void setup_alarm(u32 i, u32 tick, u32 period, u32 id)
{
    if (i >= ALARMS) return;
    s_alarm[i].enable = 0;
    s_alarm[i].tick = tick;
    s_alarm[i].period = period;
    s_alarm[i].id = (u8)id;
    alarm_resched();
}

static void start_alarm(int i)
{
    Alarm *a = &s_alarm[i];
    a->enable = 1;
    a->when = sasr_now() + (u64)(a->tick ? a->tick : 1u) * SND_OSTICK_CYCLES;
}

static void stop_alarm(int i)
{
    Alarm *a = &s_alarm[i];
    if (a->enable) { a->id++; a->enable = 0; }
}

/* ------------------------------------------------------------------ driver info (SND_COMMAND_READ_DRIVER_INFO)
 * SNDDriverInfo = SNDWork (channels 16 x 0x54, players 16 x 0x24, tracks 32 x 0x40, alarms 8 x 0x40),
 * channel controls, work pointer, locked mask. Pointers are encoded against a fake ARM7 work address. */
#define FAKE_WORK 0x03800000u
static void read_driver_info(u32 dst)
{
    sasr_log_once(0x5D1F0000u, "SND: driver info read into %08X", dst);
    for (int i = 0; i < SND_CHANNELS; i++) {
        const ExChan *c = &s_ch[i];
        u32 a = dst + (u32)i * 0x54u;
        for (u32 k = 0; k < 0x54u; k += 4) wr32(a + k, 0);
        wr8(a + 0x00, c->id); wr8(a + 0x01, c->type); wr8(a + 0x02, c->envStatus);
        wr8(a + 0x03, (u32)(c->active | (c->start << 1) | (c->autoSweep << 2) | (c->sync << 3)));
        wr8(a + 0x04, c->panRange); wr8(a + 0x05, c->rootKey); wr16(a + 0x06, (u16)c->userDecay2);
        wr8(a + 0x08, c->midiKey); wr8(a + 0x09, c->velocity); wr8(a + 0x0A, (u8)c->initPan); wr8(a + 0x0B, (u8)c->userPan);
        wr16(a + 0x0C, (u16)c->userDecay); wr16(a + 0x0E, (u16)c->userPitch);
        wr32(a + 0x10, (u32)c->envAtt); wr32(a + 0x14, (u32)c->sweepCounter); wr32(a + 0x18, (u32)c->sweepLength);
        wr8(a + 0x1C, c->envAttack); wr8(a + 0x1D, c->envSustain); wr16(a + 0x1E, c->envDecay); wr16(a + 0x20, c->envRelease);
        wr8(a + 0x22, c->priority); wr8(a + 0x23, c->pan); wr16(a + 0x24, c->volume); wr16(a + 0x26, c->timer);
        wr16(a + 0x32, (u16)c->sweepPitch); wr32(a + 0x34, (u32)c->length);
        wr32(a + 0x44, c->type == CH_PCM ? c->data : (u32)c->duty);
        wr32(a + 0x48, c->cbTrack >= 0 ? 1u : 0u);
        wr32(a + 0x50, c->next >= 0 ? FAKE_WORK + (u32)c->next * 0x54u : 0u);
    }
    for (int i = 0; i < PLAYERS; i++) {
        const u8 *src = (const u8 *)&s_pl[i];
        for (u32 k = 0; k < sizeof(Player); k++) wr8(dst + 0x540u + (u32)i * 0x24u + k, src[k]);
    }
    for (int i = 0; i < TRACKS; i++) {
        u32 a = dst + 0x780u + (u32)i * 0x40u;
        const u8 *src = (const u8 *)&s_tr[i];
        for (u32 k = 0; k < sizeof(Track); k++) wr8(a + k, src[k]);
        wr32(a + 0x3C, s_tr[i].chHead ? FAKE_WORK + (s_tr[i].chHead - 1u) * 0x54u : 0u);
    }
    for (int i = 0; i < ALARMS; i++) {
        u32 a = dst + 0xF80u + (u32)i * 0x40u;
        wr8(a, s_alarm[i].enable); wr8(a + 1, s_alarm[i].id);
        wr32(a + 4, s_alarm[i].tick); wr32(a + 8, 0); wr32(a + 0xC, s_alarm[i].period); wr32(a + 0x10, 0);
    }
    for (int i = 0; i < SND_CHANNELS; i++) wr32(dst + 0x1180u + (u32)i * 4u, snd_hw_cnt(i));
    wr32(dst + 0x11C0u, FAKE_WORK);
    wr32(dst + 0x11C4u, s_locked);
}

/* ------------------------------------------------------------------ commands */
static void start_timer(u32 chmask, u32 capmask, u32 almask)
{
    u64 channels = hw_mask(chmask);
    for (int i = 0; i < SND_HW_CHANNELS && channels; i++, channels >>= 1)
        if (channels & 1u) snd_hw_write_cnt(i, snd_hw_cnt(i) | SND_CNT_START);
    if (capmask) sasr_log_once(0x5DCA0000u, "SND: sound capture started (mask %X): not modelled", capmask);
    for (int i = 0; i < ALARMS && almask; i++, almask >>= 1) if (almask & 1u) start_alarm(i);
    alarm_resched();
    update_shared_work();
}

static void stop_timer(u32 chmask, u32 capmask, u32 almask, u32 hold)
{
    for (int i = 0; i < ALARMS && almask; i++, almask >>= 1) if (almask & 1u) stop_alarm(i);
    alarm_resched();
    u64 channels = hw_mask(chmask);
    for (int i = 0; i < SND_HW_CHANNELS && channels; i++, channels >>= 1) if (channels & 1u) stop_channel(i, (int)hold);
    (void)capmask;
    update_shared_work();
}

static void command(u32 id, u32 a0, u32 a1, u32 a2, u32 a3)
{
    SLOG_D("SND cmd %u %08X %08X %08X %08X", id, a0, a1, a2, a3);
    int pl = (int)(a0 & 15u);
    switch (id) {
    case 0: prepare_seq(pl, a1, a2, a3); s_pl[pl].flags |= PF_PREPARED; break;        /* START_SEQ */
    case 1: stop_seq(pl); break;
    case 2: prepare_seq(pl, a1, a2, a3); break;
    case 3: s_pl[pl].flags |= PF_PREPARED; break;
    case 4: pause_seq(pl, a1 != 0); break;
    case 5: skip_seq(pl, a1); break;
    case 6:                                                                             /* PLAYER_PARAM */
        if (a1 + a3 <= sizeof(Player) && (a3 == 1 || a3 == 2 || a3 == 4)) memcpy((u8 *)&s_pl[pl] + a1, &a2, a3);
        break;
    case 7: set_track_param((int)(a0 & 0xFFFFFFu) & 15, a1, a2, a3, (int)(a0 >> 24)); break;
    case 8: {                                                                           /* MUTE_TRACK */
        Player *p = &s_pl[pl];
        for (int i = 0; i < TRACKS_PER_PLAYER && a1; i++, a1 >>= 1) {
            Track *t = (a1 & 1u) ? player_track(p, i) : NULL;
            if (t) track_mute(t, p, (int)a2);
        }
        break;
    }
    case 9: {                                                                           /* ALLOCATABLE_CHANNEL */
        Player *p = &s_pl[pl];
        for (int i = 0; i < TRACKS_PER_PLAYER && a1; i++, a1 >>= 1) {
            Track *t = (a1 & 1u) ? player_track(p, i) : NULL;
            if (t) { t->channelMask = (u16)a2; t->flags |= TF_CHMASK; }
        }
        break;
    }
    case 10: { u32 a = var_addr(&s_pl[pl], (int)(a1 & 15u)); if (a) wr16(a, (u16)a2); break; }
    case 11: if (s_shared && a0 < 16) wr16(s_shared + 0x260u + a0 * 2u, (u16)a1); break;
    case 12: start_timer(a0, a1, a2); break;
    case 13: stop_timer(a0, a1, a2, a3); break;
    case 14:                                                                            /* SETUP_CHANNEL_PCM */
        snd_hw_set_mute(snd_hw_mute() & ~(1ull << hw_channel(a0 & 0xFFFFu)));             /* direct use */
        setup_channel_pcm(hw_channel(a0 & 0xFFFFu), a1 & 0x0FFFFFFFu, (int)(a3 >> 24) & 3, (int)(a3 >> 26) & 3, (int)(a3 & 0xFFFFu),
                          (int)(a2 & 0x3FFFFFu), (int)(a2 >> 24) & 0x7F, (int)(a2 >> 22) & 3, (int)(a0 >> 16) & 0xFFFF,
                          (int)(a3 >> 16) & 0x7F);
        break;
    case 15: snd_hw_set_mute(snd_hw_mute() & ~(1ull << (a0 & 15u)));
        setup_channel_psg((int)(a0 & 15u), (int)a3, (int)a1 & 0x7F, (int)(a1 >> 8) & 3, (int)(a2 >> 8) & 0xFFFF, (int)a2 & 0x7F); break;
    case 16: snd_hw_set_mute(snd_hw_mute() & ~(1ull << (a0 & 15u)));
        setup_channel_noise((int)(a0 & 15u), (int)a1 & 0x7F, (int)(a1 >> 8) & 3, (int)(a2 >> 8) & 0xFFFF, (int)a2 & 0x7F); break;
    case 17: sasr_log_once(0x5D110000u, "SND: SETUP_CAPTURE %08X %08X %08X: capture not modelled", a0, a1, a2); break;
    case 18: setup_alarm(a0, a1, a2, a3); break;
    case 19: for (int i = 0; i < SND_HW_CHANNELS; i++) if (hw_mask(a0) >> i & 1u) set_channel_timer(i, (int)a1); break;
    case 20: for (int i = 0; i < SND_HW_CHANNELS; i++) if (hw_mask(a0) >> i & 1u) set_channel_volume(i, (int)a1, (int)a2); break;
    case 21: for (int i = 0; i < SND_HW_CHANNELS; i++) if (hw_mask(a0) >> i & 1u) set_channel_pan(i, (int)a1); break;
    case 22: set_surround_decay((int)a0); break;
    case 23: snd_hw_set_master((snd_hw_master() & ~0x7Fu) | (a0 & 0x7Fu)); break;
    case 24: set_master_pan((int)a0); break;
    case 25: break;                                                                     /* OUTPUT_SELECTOR */
    case 26: lock_channel(a0, a1); break;
    case 27: unlock_channel(a0, a1); break;
    case 28: stop_unlocked_channel(a0); break;
    case 29: s_shared = (a0 >> 24) == 0x02 ? a0 : 0; SLOG_I("SND: shared work at %08X", a0); break;
    case 30: invalidate_seq(a0, a1); break;
    case 31: invalidate_bank(a0, a1); break;
    case 32: invalidate_wave(a0, a1); break;
    case 33: read_driver_info(a0); break;
    default: sasr_log_once(0x5D000000u | id, "SND: unknown command %u (%08X %08X %08X %08X)", id, a0, a1, a2, a3); break;
    }
}

/* ------------------------------------------------------------------ driver thread */
/* Mute the hardware channels whose music an MP3 replaces (snd_music.c). A channel freed by a
 * stopped track keeps its mute through the release tail, until something else sets it up. Runs
 * after the sequencer, so a note started this interval is muted before its channel starts (the
 * hardware start happens in the next interval's update_ex_channels). */
static void update_music_mute(void)
{
    static int solo = -1;               /* SASR_SND_SOLO=1: only an imported song is heard, for measuring */
    if (solo < 0) solo = getenv("SASR_SND_SOLO") != NULL;
    u64 m = snd_hw_mute();
    for (int i = 0; i < SND_ALL_CHANNELS; i++) {
        const ExChan *c = &s_ch[i];
        if (c->cbTrack >= 0) {
            int pl = s_tr_owner[(int)c->cbTrack];
            if (pl >= 0 && snd_music_replaces(pl)) m |= 1ull << i; else m &= ~(1ull << i);
        } else if (!snd_hw_active(i)) m &= ~(1ull << i);
        if (solo && i < SND_CHANNELS) m |= 1ull << i;
    }
    if (solo) m |= ~0ull << SND_ALL_CHANNELS;
    snd_hw_set_mute(m);
}

static void driver_iteration(int step)
{
    snd_hw_mix_to(sasr_now());
    snd_music_update();
    update_ex_channels();
    seq_main(step);
    ex_channel_main(step);
    update_music_mute();
    update_shared_work();
    calc_random();
}

void sasr_snd_frame_event(void)
{
    driver_iteration(1);
    snd_hw_interval();
    s_next_frame += SND_FRAME_CYCLES;
    sasr_sched(EV_SND_FRAME, s_next_frame);
}

void sasr_snd_fifo(u32 data)
{
    if (data >= 0x02000000u) {
        snd_hw_mix_to(sasr_now());
        u32 list = data;
        for (int guard = 0; list && guard < 4096; guard++) {
            u32 next = rd32(list), id = rd32(list + 4u);
            command(id, rd32(list + 8u), rd32(list + 12u), rd32(list + 16u), rd32(list + 20u));
            list = next;
        }
        if (s_shared) wr32(s_shared, rd32(s_shared) + 1u);
    } else if (data == 0) {
        driver_iteration(0);                /* wake-up: the SDK thread runs a non-stepping pass */
    }
}

void sasr_snd_reset(void)
{
    memset(s_ch, 0, sizeof s_ch);
    memset(s_pl, 0, sizeof s_pl);
    memset(s_tr, 0, sizeof s_tr);
    memset(s_tr_owner, -1, sizeof s_tr_owner);
    memset(s_alarm, 0, sizeof s_alarm);
    for (int i = 0; i < SND_ALL_CHANNELS; i++) { s_ch[i].id = (u8)i; s_ch[i].cbTrack = -1; s_ch[i].next = -1; }
    for (int i = 0; i < PLAYERS; i++) s_pl[i].playerId = (u8)i;
    s_locked = s_weak_locked = 0;
    s_shared = 0;
    s_rand_state = 0x12345678u;
    s_master_pan = -1;
    s_surround = 0;
    s_fx_status = 0;
    memset(s_org_vol, 0, sizeof s_org_vol);
    memset(s_org_pan, 0, sizeof s_org_pan);
    snd_hw_reset();
    snd_music_reset();
    snd_fx_reset();
    snd_hw_set_master(0x8000u | 0x7Fu);    /* SND_Enable + SND_SetMasterVolume(127) in the SDK thread */
    s_next_frame = sasr_now() + SND_FRAME_CYCLES;
    sasr_sched(EV_SND_FRAME, s_next_frame);
    sasr_unsched(EV_SND_ALARM);
}
