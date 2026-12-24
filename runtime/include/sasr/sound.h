/* Sound: a native NitroSDK ARM7 sound driver (SND command lists, alarms, the SSEQ sequencer and its
 * channel allocator) on top of a model of the 16 DS sound channels, mixed to interleaved stereo
 * s16 at the output rate.
 *
 * Everything that the game can observe (channel/player status, tick counters, alarms) runs in
 * emulated time on the game thread, so it is deterministic and identical on every device. Only the
 * spacing of output samples depends on the platform (rate and dynamic rate control). The mixed
 * PCM goes into a single-producer / single-consumer ring that the platform's audio thread drains
 * with sasr_audio_read (OpenSL ES on Android, waveOut or a WAV file on the host). */
#ifndef SASR_SOUND_H
#define SASR_SOUND_H

#include "sasr/cpu.h"

/* ---- runtime side (game thread) ---- */
void sasr_snd_reset(void);                  /* from sasr_arm7_reset (after the scheduler init) */
void sasr_snd_fifo(u32 data);               /* PXI tag 7 word (data bits) from the ARM9 */
void sasr_snd_frame_event(void);            /* EV_SND_FRAME: one driver interval (2728 OS ticks) */
void sasr_snd_alarm_event(void);            /* EV_SND_ALARM: SND_SetupAlarm alarms */

u32 sasr_snd_fx_status(void);               /* the additional effect channels that play, bit 0 = channel 16 (hle/sound_voices.c) */

/* ---- output configuration (before boot) ----
 * rate: output sample rate in Hz. live_target_frames: > 0 when a real-time consumer drains the
 * ring; the producer then adjusts its rate by up to +-0.5% to keep this many frames queued.
 * 0 = offline (no rate control; frames beyond the ring's capacity are dropped). */
void sasr_audio_config(int rate, int live_target_frames);
extern int g_sasr_audio_interp;             /* 1 (default): linear interpolation of PCM/ADPCM; 0: hold (DS) */

/* Number of a sequence of /Audio/ssr.sdat by name, -1 = none. */
int sasr_sound_find_seq(const char *name);
/* The sequence (-1 = none) written for all 16 DS channels (Mario Kart DS's songs have up to 15 parts). The game
 * keeps 8 for its effects, so this one plays on 16 channels of its own, `level` times as loud. */
void sasr_sound_own_channels(int seq, float level);

/* ---- clips of the port's own, beside the DS channels (snd_fx.c; game thread) ----
 * key: names a playing clip; number: of a clip in /Audio/mk_objects.snd; left, right: gains; pitch: semitones. */
int sasr_fx_start(int key, int number, float left, float right, float pitch);     /* 0: no such clip, or all voices busy */
void sasr_fx_move(int key, float left, float right, float pitch);
void sasr_fx_stop(int key);
void sasr_fx_stop_all(void);
int sasr_fx_playing(int key);
void sasr_fx_tick(void);                    /* every step of the race: the clips are held while this stays away */

/* ---- consumer side (any one thread) ----
 * Copies up to `frames` stereo frames (interleaved L/R) and zero-fills the rest. Returns the
 * number of real frames delivered. */
int sasr_audio_read(s16 *dst, int frames);
int sasr_audio_queued(void);                /* frames waiting in the ring */
extern int g_sasr_audio_pace_ppm;           /* atomic: how much longer than on the DS a frame takes in real
                                             * time (a game clock locked to the display), in millionths */
/* Counters for logging (consumer underruns in frames, producer drops in frames). */
extern volatile u32 g_sasr_audio_underrun, g_sasr_audio_dropped;
void sasr_snd_debug_dump(void);             /* debug: log the mixer clock and active channels */

#endif
