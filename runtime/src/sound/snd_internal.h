/* Internal interface between the native sound driver (snd_driver.c) and the channel model and
 * mixer (snd_hw.c). The register-level functions mirror what the NitroSDK ARM7 driver writes to
 * SOUNDxCNT / SOUNDxTMR / SOUNDxPNT / SOUNDxLEN / SOUNDxSAD and SOUNDCNT. */
#ifndef SASR_SND_INTERNAL_H
#define SASR_SND_INTERNAL_H

#include "sasr/runtime.h"
#include "sasr/sound.h"

#define SND_CHANNELS 16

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

/* ---- tables (snd_tables.c, from the game's ARM7 binary) ---- */
extern const s16 g_snd_db_sq[128];
extern const s8 g_snd_lfo_sin[33];
extern const u8 g_snd_alloc_order[16];
extern const u8 g_snd_attack_coeff[19];
extern const u8 g_snd_vol_shift[4];

#endif
