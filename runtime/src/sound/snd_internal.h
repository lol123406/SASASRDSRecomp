/* Internal interface between the native sound driver (snd_driver.c) and the channel model and
 * mixer (snd_hw.c). The register-level functions mirror what the NitroSDK ARM7 driver writes to
 * SOUNDxCNT / SOUNDxTMR / SOUNDxPNT / SOUNDxLEN / SOUNDxSAD and SOUNDCNT. */
#ifndef SASR_SND_INTERNAL_H
#define SASR_SND_INTERNAL_H

#include "sasr/runtime.h"
#include "sasr/sound.h"

#define SND_CHANNELS 16                 /* the DS's, the only ones the game knows */
#define SND_ALL_CHANNELS 32             /* + 16 more for an imported song (sasr_sound_own_channels) */
#define SND_FX_CHANNELS 8               /* + 8 for the game's effects, its channels 16..23 (hle/sound_voices.c) */
#define SND_HW_CHANNELS (SND_ALL_CHANNELS + SND_FX_CHANNELS)

/* Driver interval: the ARM7 sound thread wakes every 2728 OS ticks (64 bus cycles each). */
#define SND_OSTICK_CYCLES 64u
#define SND_FRAME_CYCLES (2728u * SND_OSTICK_CYCLES)

/* SOUNDxCNT fields */
#define SND_CNT_START 0x80000000u
#define SND_CNT_HOLD 0x8000u

/* ---- hardware channels (snd_hw.c) ---- */
void snd_hw_reset(void);
void snd_hw_mix_to(u64 now);                    /* advance channels to `now` and mix output up to it */
void snd_hw_write_cnt(int ch, u32 cnt);         /* bit 31 edge = start / stop */
u32 snd_hw_cnt(int ch);
void snd_hw_set_regs(int ch, u32 sad, u16 tmr, u16 pnt, u32 len);
void snd_hw_set_tmr(int ch, u16 tmr);           /* register value: 0x10000 - period */
int snd_hw_active(int ch);
void snd_hw_set_master(u32 soundcnt);           /* SOUNDCNT: bits 0-6 volume, bit 15 enable */
u32 snd_hw_master(void);
void snd_hw_interval(void);                     /* once per driver interval: output rate control */
/* Capture units: not modelled yet (the game has not been seen using them). */
/* Channels left out of the mix (bit n = channel n) while their state advances as usual: the
 * channels of a sequence player whose music is replaced (snd_music.c). Output only. */
void snd_hw_set_mute(u64 mask);
u64 snd_hw_mute(void);
void snd_hw_set_own_level(float level);         /* loudness of channels 16-31 */

/* ---- replacement music (snd_music.c; sasr/hq.h class SASR_HQ_AUDIO) ---- */
void snd_music_reset(void);
void snd_music_prepare(int player, u32 seq, u32 off);  /* a sequence was prepared on a player */
void snd_music_stop(int player, int natural);           /* stopped (natural = played to its end) */
void snd_music_player(int player, int active, int paused, int db);  /* every interval; db: 1/10 dB */
int snd_music_own_channels(int player);                 /* its song plays on channels 16-31 */
int snd_music_replaces(int player);                     /* its channels are muted */
void snd_music_update(void);                            /* once per interval: follows the setting */
void snd_music_set_out_step(u64 out_step_32_32);        /* mixer output period (cycles, 32.32) */
void snd_music_mix(s32 *L, s32 *R);                     /* adds one output frame */
extern int g_snd_music_streams;

/* ---- clips of the port's own (snd_fx.c; sasr/sound.h) ---- */
void snd_fx_reset(void);
void snd_fx_set_out_step(u64 out_step_32_32);
void snd_fx_mix(s32 *L, s32 *R);                        /* adds one output frame */
extern int g_snd_fx_voices;
s32 snd_round_off(float v);                             /* to s16 range, peaks rounded off instead of cut */

/* ---- tables (snd_tables.c, from the game's ARM7 binary) ---- */
extern const s16 g_snd_db_sq[128];
extern const s8 g_snd_lfo_sin[33];
extern const u8 g_snd_alloc_order[16];
extern const u8 g_snd_attack_coeff[19];
extern const u8 g_snd_vol_shift[4];

#endif
