/* The game's sound effect channels: 16 instead of 8, and the volume they start with.
 *
 * Reverse engineered (CS3E, Ghidra; class names from the .so):
 *  - The audio manager (iSAL1_AudioManager, base ctor 0x02057180) has a table of channel objects at +0x30, entries used
 *    +0x34, size +0x38. The base class makes 24 entries, the DS class (ctor 0x020599A4) replaces them with 8, for the
 *    hardware channels 8..15 it locks. The start-up code (0x0205E512) still makes 16 channel objects, for channels 8..23:
 *    8 of them find no room in the table (0x02057C20) and are never used.
 *  - 0x02057CD0 hands out a free channel. With none free the sound is dropped without a word. In a race the player's
 *    engine (4 loops, cross-faded), the surface, drift, boost and the AI karts' engines take most of the 8: measured 5 to 50
 *    refusals in 45 s, among them one half of the engine's cross-fade, the item pickup and the boost.
 *  Here the DS class keeps the table of the base class, so all 16 objects are in use. Channels 16..23 do not exist on the
 *  DS: the sound driver gives them mixer channels of their own (snd_internal.h, SND_FX_CHANNELS).
 *  - Channel start (0x0205A374) computes volume and divider (+0x98: volume | shift << 8), then passes the volume to
 *    SND_SetupChannelPcm with a divider of 1: quiet sounds started 2 to 16 times too loud, a third of all starts in a
 *    race, until the next change of volume (a frame later for the engine: a click at each cross-fade). */
#include "sasr/runtime.h"
#include "sasr/sound.h"

void O_02057180(Cpu *c);
void O_020599A4(Cpu *c);
void O_020D91A0(Cpu *c);
void O_020D97FC(Cpu *c);

#define TABLE 0x30u
#define TABLE_SIZE 0x38u
#define CHANNEL_VOLUME 0x98u
#define START_RETURN 0x0205A3F3u        /* the call in the channel start */

static u32 s_table, s_table_size;

void hle_audio_base_ctor(Cpu *c)
{
    u32 self = c->r[0];
    O_02057180(c);
    s_table = rd32(self + TABLE);
    s_table_size = rd32(self + TABLE_SIZE);
}

void hle_audio_ds_ctor(Cpu *c)
{
    u32 self = c->r[0];
    s_table = 0;
    O_020599A4(c);
    if (!s_table || s_table_size < 16u) return;
    wr32(self + TABLE, s_table);        /* still empty */
    wr32(self + TABLE_SIZE, s_table_size);
}

/* SND_SetupChannelPcm(channel, format, data, loop, loop start, length, volume, shift, timer, pan) */
void hle_snd_setup_pcm(Cpu *c)
{
    if (c->ret == START_RETURN) wr32(c->r[13] + 0xCu, (rd16(c->r[5] + CHANNEL_VOLUME) >> 8) & 3u);
    O_020D91A0(c);
}

/* SND_GetChannelStatus: a bit per playing channel; its one caller is the audio manager. */
void hle_snd_channel_status(Cpu *c)
{
    O_020D97FC(c);
    c->r[0] |= sasr_snd_fx_status() << 16;
}
