/* The 16 DS sound channels (and more like them, SND_HW_CHANNELS) and the mixer (GBATEK "DS Sound").
 *
 * Channel state advances in emulated bus cycles: a channel's timer register gives the sample
 * period ((0x10000 - TMR) * 2 cycles), so where a channel is, and when a one-shot sound ends, is a
 * pure function of emulated time and identical on every platform. The output is sampled from that
 * state at the output rate (32.32 fixed-point cycle times), optionally with linear interpolation
 * between consecutive samples. Dynamic rate control only moves the output sample times, never the
 * channel state.
 *
 * Formats: PCM8, PCM16, IMA-ADPCM (DS variant, loop-start state saved on the first pass),
 * PSG square (channels 8-13), noise (channels 14-15). Volume: 0-127 with divider 1/2/4/16, pan
 * 0-127, master volume 0-127. Sample data is read from main RAM at mix time; the driver calls
 * snd_hw_mix_to(now) before anything that changes channel registers or lets the ARM9 refill a
 * stream buffer (alarms), so data is consumed in the order the hardware would consume it. */
#include <math.h>
#include <string.h>
#include "snd_internal.h"

#define BUS_HZ 33513982.0

typedef struct {
    u32 cnt, sad, len;
    u16 tmr, pnt;
    u8 on, fmt;
    u32 period;             /* bus cycles per sample (PSG/noise: per waveform step) */
    u32 acc;                /* cycles into the current sample */
    s32 pos;                /* index of the current sample; -1 before the first */
    s32 end, loop;          /* PCM/ADPCM: total samples and loop start sample */
    s32 cur, prev;          /* current and previous sample (s16 range) */
    s32 ad_val, ad_idx, ad_lval, ad_lidx;
    u8 ad_saved;
    u32 lfsr;
} HwChan;

static HwChan s_ch[SND_HW_CHANNELS];
static u32 s_soundcnt;
static u64 s_mute;                      /* channels left out of the mix (replacement music) */
static float s_own_level = 1.0f;        /* of channels 16-31 */
static u64 s_mix_time;                  /* channels are advanced up to this cycle */
static u64 s_out_next;                  /* next output sample time: whole cycles ... */
static u32 s_out_frac;                  /* ... plus a 32-bit fraction */
static u64 s_out_step;                  /* cycles per output sample, 32.32 fixed point */
int g_sasr_audio_interp = 1;
static volatile u64 s_dbg_now;           /* debug (sasr_snd_debug_dump) */

/* ------------------------------------------------------------------ output ring (SPSC) */
#define RING_FRAMES 16384u              /* power of two */
static u32 s_ring[RING_FRAMES];         /* packed L | R << 16 */
static u32 s_ring_w, s_ring_r;          /* free-running; accessed with __atomic */
static int s_rate = 48000, s_target;    /* s_target: live consumer fill target (0 = offline) */
static double s_fill_avg;
volatile u32 g_sasr_audio_underrun, g_sasr_audio_dropped;
int g_sasr_audio_pace_ppm;

static void set_out_step(double ratio)
{
    double cyc = BUS_HZ / ((double)s_rate * ratio);
    s_out_step = (u64)(cyc * 4294967296.0);
    snd_music_set_out_step(s_out_step);
    snd_fx_set_out_step(s_out_step);
}

void sasr_audio_config(int rate, int live_target_frames)
{
    if (rate < 8000) rate = 8000;
    if (rate > 192000) rate = 192000;
    s_rate = rate;
    s_target = live_target_frames > (int)RING_FRAMES / 2 ? (int)RING_FRAMES / 2 : live_target_frames;
    s_fill_avg = s_target;
    set_out_step(1.0);
}

int sasr_audio_queued(void)
{
    return (int)(__atomic_load_n(&s_ring_w, __ATOMIC_ACQUIRE) - __atomic_load_n(&s_ring_r, __ATOMIC_ACQUIRE));
}

int sasr_audio_read(s16 *dst, int frames)
{
    u32 r = __atomic_load_n(&s_ring_r, __ATOMIC_RELAXED);
    u32 w = __atomic_load_n(&s_ring_w, __ATOMIC_ACQUIRE);
    u32 avail = w - r;
    /* Far too much queued (the consumer stalled, e.g. the app was paused): skip to the target. */
    if (s_target > 0 && avail > (u32)s_target * 3u) {
        g_sasr_audio_dropped += avail - (u32)s_target;
        r = w - (u32)s_target;
        avail = (u32)s_target;
    }
    u32 n = avail < (u32)frames ? avail : (u32)frames;
    for (u32 i = 0; i < n; i++) {
        u32 v = s_ring[(r + i) & (RING_FRAMES - 1)];
        dst[2 * i] = (s16)(v & 0xFFFFu);
        dst[2 * i + 1] = (s16)(v >> 16);
    }
    if (n < (u32)frames) {
        memset(dst + 2 * n, 0, (size_t)(frames - (int)n) * 4u);
        g_sasr_audio_underrun += (u32)frames - n;
    }
    __atomic_store_n(&s_ring_r, r + n, __ATOMIC_RELEASE);
    return (int)n;
}

/* Called once per driver interval: steer the producer rate toward the fill target, +-0.5%
 * around the speed the platform runs the game at. */
static void rate_control(void)
{
    if (s_target <= 0) return;
    double fill = (double)sasr_audio_queued();
    s_fill_avg += (fill - s_fill_avg) * 0.05;          /* ~100 ms time constant */
    double e = (s_target - s_fill_avg) / (double)s_target;
    if (e > 1.0) e = 1.0;
    if (e < -1.0) e = -1.0;
    set_out_step(1.0 + __atomic_load_n(&g_sasr_audio_pace_ppm, __ATOMIC_RELAXED) * 1e-6 + 0.005 * e);
}

/* ------------------------------------------------------------------ channels */
/* Sample data may be in main RAM or in expansion RAM (the game heap with sasr_xram_enable). */
static inline u8 ram_u8(u32 a) { const u8 *p = sasr_ram_ptr(a); return p ? *p : 0; }
static inline s32 ram_s8(u32 a) { return (s8)ram_u8(a); }
static inline s32 ram_s16(u32 a)
{
    s16 v = 0;
    const u8 *p = sasr_ram_ptr(a & ~1u);
    if (p) memcpy(&v, p, 2);
    return v;
}

static const s16 k_adpcm_step[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88,
    97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
    724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660,
    4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818,
    18500, 20350, 22385, 24623, 27086, 29794, 32767
};
static const s8 k_adpcm_index[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

static void ch_layout(HwChan *c)
{
    c->fmt = (u8)((c->cnt >> 29) & 3u);
    s32 words = (s32)c->pnt + (s32)(c->len & 0x3FFFFFu);
    switch (c->fmt) {
    case 0: c->end = words * 4; c->loop = (s32)c->pnt * 4; break;
    case 1: c->end = words * 2; c->loop = (s32)c->pnt * 2; break;
    case 2:                                 /* the first word is the ADPCM header */
        c->end = (words * 4 - 4) * 2;
        c->loop = c->pnt ? ((s32)c->pnt * 4 - 4) * 2 : 0;
        if (c->end < 0) c->end = 0;
        break;
    default: c->end = c->loop = 0; break;
    }
}

static void ch_start(int i)
{
    HwChan *c = &s_ch[i];
    c->on = 1;
    c->period = (0x10000u - c->tmr) * 2u;
    c->acc = 0;
    c->pos = -1;
    c->cur = c->prev = 0;
    ch_layout(c);
    if (c->fmt == 2) {
        u32 h = (u32)ram_s16(c->sad) & 0xFFFFu;
        c->ad_val = (s16)h;
        c->ad_idx = ram_u8(c->sad + 2u);
        if (c->ad_idx > 88) c->ad_idx = 88;
        c->ad_saved = 0;
        c->cur = c->prev = c->ad_val;
    } else if (c->fmt == 3) {
        c->pos = 0;
        c->lfsr = 0x7FFFu;
    }
}

static void ch_stop(HwChan *c)
{
    c->on = 0;
    c->cnt &= ~SND_CNT_START;
}

static inline void adpcm_decode(HwChan *c, s32 j)
{
    u32 b = ram_u8(c->sad + 4u + (u32)(j >> 1));
    u32 nib = (j & 1) ? (b >> 4) : (b & 15u);
    s32 step = k_adpcm_step[c->ad_idx];
    s32 diff = step >> 3;
    if (nib & 1u) diff += step >> 2;
    if (nib & 2u) diff += step >> 1;
    if (nib & 4u) diff += step;
    if (nib & 8u) { c->ad_val -= diff; if (c->ad_val < -0x7FFF) c->ad_val = -0x7FFF; }
    else { c->ad_val += diff; if (c->ad_val > 0x7FFF) c->ad_val = 0x7FFF; }
    c->ad_idx += k_adpcm_index[nib & 7u];
    if (c->ad_idx < 0) c->ad_idx = 0;
    if (c->ad_idx > 88) c->ad_idx = 88;
}

/* PCM / ADPCM: move to the next sample. Returns 0 when the channel stopped. */
static int ch_step(HwChan *c)
{
    s32 j = c->pos + 1;
    if (j >= c->end) {
        u32 rep = (c->cnt >> 27) & 3u;
        if (rep == 2u || rep == 3u || c->end <= c->loop) { ch_stop(c); return 0; }
        j = c->loop;
        if (c->fmt == 2 && c->ad_saved) { c->ad_val = c->ad_lval; c->ad_idx = c->ad_lidx; }
    }
    s32 v;
    if (c->fmt == 0) v = ram_s8(c->sad + (u32)j) << 8;
    else if (c->fmt == 1) v = ram_s16(c->sad + (u32)j * 2u);
    else {
        if (j == c->loop && !c->ad_saved) { c->ad_lval = c->ad_val; c->ad_lidx = c->ad_idx; c->ad_saved = 1; }
        adpcm_decode(c, j);
        v = c->ad_val;
    }
    c->prev = c->cur;
    c->cur = v;
    c->pos = j;
    return 1;
}

static inline s32 psg_level(const HwChan *c)
{
    u32 duty = (c->cnt >> 24) & 7u;
    return duty != 7u && (u32)(c->pos & 7) <= duty ? 0x7FFF : -0x7FFF;
}

static void ch_advance(int i, u64 dt)
{
    HwChan *c = &s_ch[i];
    u64 acc = c->acc + dt;
    if (acc < c->period) { c->acc = (u32)acc; return; }
    /* 32-bit divisions wherever the value fits (always, but for a long pause): twice per channel and output sample,
     * and a 32-bit CPU has no 64-bit divide. */
    u64 n = acc >> 32 ? acc / c->period : (u32)acc / c->period;
    c->acc = (u32)(acc - n * c->period);
    if (c->fmt <= 1) {
        /* PCM: skip whole samples arithmetically, step the last two (prev/cur). */
        if (n > 2) {
            s64 j = (s64)c->pos + (s64)(n - 2);
            if (j >= c->end) {
                u32 rep = (c->cnt >> 27) & 3u;
                if (rep == 2u || rep == 3u || c->end <= c->loop) { ch_stop(c); return; }
                j = c->loop + (j - c->end) % (c->end - c->loop);
            }
            c->pos = (s32)j;
            n = 2;
        }
        while (n--) if (!ch_step(c)) return;
    } else if (c->fmt == 2) {
        while (n--) if (!ch_step(c)) return;
    } else if ((i & 15) >= 8 && (i & 15) < 14) {
        c->pos = (s32)((u32)c->pos + (u32)n);
        c->prev = c->cur = psg_level(c);
    } else if ((i & 15) >= 14) {
        u32 x = c->lfsr;
        s32 out = c->cur;
        while (n--) {
            if (x & 1u) { x = (x >> 1) ^ 0x6000u; out = -0x7FFF; }
            else { x >>= 1; out = 0x7FFF; }
        }
        c->lfsr = x;
        c->prev = c->cur = out;
    }
}

static inline s32 ch_sample(const HwChan *c)
{
    if (c->fmt <= 2 && g_sasr_audio_interp && c->pos >= 0) {
        s32 frac = (s32)(c->acc >> 20 ? ((u64)c->acc << 12) / c->period : (c->acc << 12) / c->period);
        return c->prev + (((c->cur - c->prev) * frac) >> 12);
    }
    return c->cur;
}

/* An imported song brought to the level of the game's own, its peaks rounded off instead of cut. */
s32 snd_round_off(float x)
{
    float a = fabsf(x);
    if (a > 22000.0f) a = 22000.0f + 10000.0f * (1.0f - expf((22000.0f - a) / 10000.0f));
    return (s32)(x < 0 ? -a : a);
}

void snd_hw_mix_to(u64 now)
{
    if (now < s_mix_time) return;
    s_dbg_now = now;
    u32 w = __atomic_load_n(&s_ring_w, __ATOMIC_RELAXED);
    u32 r = __atomic_load_n(&s_ring_r, __ATOMIC_ACQUIRE);
    u32 mvol = s_soundcnt & 0x7Fu, enabled = (s_soundcnt >> 15) & 1u;
    while (s_out_next <= now) {
        u64 t = s_out_next;
        s32 L = 0, R = 0, own_l = 0, own_r = 0;
        for (int i = 0; i < SND_HW_CHANNELS; i++) {
            HwChan *c = &s_ch[i];
            if (!c->on) continue;
            if (t > s_mix_time) ch_advance(i, t - s_mix_time);
            if (!c->on || (s_mute >> i & 1u)) continue;
            s32 v = ch_sample(c);
            v = (v * (s32)(c->cnt & 0x7Fu)) >> 7;
            v >>= g_snd_vol_shift[(c->cnt >> 8) & 3u];
            s32 pan = (s32)((c->cnt >> 16) & 0x7Fu);
            if (i >= SND_CHANNELS && i < SND_ALL_CHANNELS) { own_l += (v * (128 - pan)) >> 7; own_r += (v * pan) >> 7; continue; }
            L += (v * (128 - pan)) >> 7;
            R += (v * pan) >> 7;
        }
        if (own_l | own_r) { L += snd_round_off((float)own_l * s_own_level); R += snd_round_off((float)own_r * s_own_level); }
        s_mix_time = t;
        if (g_snd_music_streams) snd_music_mix(&L, &R);
        if (g_snd_fx_voices) snd_fx_mix(&L, &R);
        if (enabled) {
            L = (L * (s32)mvol) >> 7;
            R = (R * (s32)mvol) >> 7;
            if (L > 32767) L = 32767;
            if (L < -32768) L = -32768;
            if (R > 32767) R = 32767;
            if (R < -32768) R = -32768;
        } else L = R = 0;
        if (w - r < RING_FRAMES) s_ring[w++ & (RING_FRAMES - 1)] = ((u32)L & 0xFFFFu) | ((u32)R << 16);
        else { g_sasr_audio_dropped++; r = __atomic_load_n(&s_ring_r, __ATOMIC_ACQUIRE); }
        u64 f = (u64)s_out_frac + (s_out_step & 0xFFFFFFFFu);
        s_out_frac = (u32)f;
        s_out_next += (s_out_step >> 32) + (f >> 32);
    }
    __atomic_store_n(&s_ring_w, w, __ATOMIC_RELEASE);
    if (now > s_mix_time) {
        for (int i = 0; i < SND_HW_CHANNELS; i++) if (s_ch[i].on) ch_advance(i, now - s_mix_time);
        s_mix_time = now;
    }
}

/* ------------------------------------------------------------------ registers */
void snd_hw_reset(void)
{
    memset(s_ch, 0, sizeof s_ch);
    s_soundcnt = 0;
    s_mute = 0;
    s_mix_time = sasr_now();
    s_out_next = s_mix_time;
    s_out_frac = 0;
    if (!s_out_step) set_out_step(1.0);
}

void snd_hw_write_cnt(int ch, u32 cnt)
{
    HwChan *c = &s_ch[ch];
    u32 old = c->cnt;
    c->cnt = cnt;
    if ((cnt & SND_CNT_START) && !(old & SND_CNT_START)) ch_start(ch);
    else if (!(cnt & SND_CNT_START) && (old & SND_CNT_START)) c->on = 0;
    else if (c->on) ch_layout(c);
}

u32 snd_hw_cnt(int ch) { return s_ch[ch].cnt; }

void snd_hw_set_regs(int ch, u32 sad, u16 tmr, u16 pnt, u32 len)
{
    HwChan *c = &s_ch[ch];
    c->sad = sad & 0x0FFFFFFCu;           /* the DS has 27 bits; expansion RAM (0x0C000000) needs 28 */
    c->pnt = pnt;
    c->len = len & 0x3FFFFFu;
    snd_hw_set_tmr(ch, tmr);
    if (c->on) ch_layout(c);
}

void snd_hw_set_tmr(int ch, u16 tmr)
{
    HwChan *c = &s_ch[ch];
    c->tmr = tmr;
    c->period = (0x10000u - tmr) * 2u;
    if (c->acc >= c->period) c->acc = c->period - 1u;
}

int snd_hw_active(int ch) { return (s_ch[ch].cnt & SND_CNT_START) != 0; }
void snd_hw_set_mute(u64 mask) { s_mute = mask; }
u64 snd_hw_mute(void) { return s_mute; }
void snd_hw_set_own_level(float level) { s_own_level = level; }
void snd_hw_set_master(u32 soundcnt) { s_soundcnt = soundcnt; }
u32 snd_hw_master(void) { return s_soundcnt; }

/* Hook for the driver's interval: the rate controller runs at the same cadence. */
void snd_hw_interval(void) { rate_control(); }

/* Debug: mixer state (the host's hang watchdog calls this from another thread; racy by design). */

void sasr_snd_debug_dump(void)
{
    SLOG_E("snd: now %llu mix_time %llu out_next %llu.%08x step %llu.%08llx master %08X", (unsigned long long)s_dbg_now,
           (unsigned long long)s_mix_time, (unsigned long long)s_out_next, s_out_frac,
           (unsigned long long)(s_out_step >> 32), (unsigned long long)(s_out_step & 0xFFFFFFFFu), s_soundcnt);
    for (int i = 0; i < SND_HW_CHANNELS; i++) {
        const HwChan *c = &s_ch[i];
        if (c->on) SLOG_E("  ch %d cnt %08X sad %08X tmr %04X pnt %u len %u period %u acc %u pos %d end %d loop %d", i, c->cnt, c->sad,
                          c->tmr, c->pnt, c->len, c->period, c->acc, c->pos, c->end, c->loop);
    }
}
