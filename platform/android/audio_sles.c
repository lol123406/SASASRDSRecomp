/* Android audio output: OpenSL ES buffer queue (API 9+, so it covers the Shield's Android 4.4 as
 * well as 13/15). The OpenSL callback thread drains the runtime's sound ring (sasr_audio_read);
 * the game thread fills it in emulated time with dynamic rate control (runtime/src/sound/).
 * AudioFlinger frees track names asynchronously, so player creation is retried briefly
 * (docs/ANDROID_PLATFORM_NOTES.md). */
#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "sasr/runtime.h"
#include "sasr/sound.h"
#include "audio_sles.h"

#define NBUF 2
static SLObjectItf s_engine_obj, s_mix_obj, s_player_obj;
static SLEngineItf s_engine;
static SLPlayItf s_play;
static SLAndroidSimpleBufferQueueItf s_queue;
static s16 *s_buf[NBUF];
static int s_frames_per_buf, s_next_buf;

static void on_buffer_done(SLAndroidSimpleBufferQueueItf q, void *ctx)
{
    (void)ctx;
    s16 *b = s_buf[s_next_buf];
    s_next_buf = (s_next_buf + 1) % NBUF;
    sasr_audio_read(b, s_frames_per_buf);
    (*q)->Enqueue(q, b, (SLuint32)s_frames_per_buf * 4u);
}

static int create_player(int rate)
{
    SLDataLocator_AndroidSimpleBufferQueue loc = { SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, NBUF };
    SLDataFormat_PCM fmt = { SL_DATAFORMAT_PCM, 2, (SLuint32)rate * 1000u, SL_PCMSAMPLEFORMAT_FIXED_16,
                             SL_PCMSAMPLEFORMAT_FIXED_16, SL_SPEAKER_FRONT_LEFT | SL_SPEAKER_FRONT_RIGHT,
                             SL_BYTEORDER_LITTLEENDIAN };
    SLDataSource src = { &loc, &fmt };
    SLDataLocator_OutputMix out = { SL_DATALOCATOR_OUTPUTMIX, s_mix_obj };
    SLDataSink sink = { &out, NULL };
    const SLInterfaceID ids[] = { SL_IID_ANDROIDSIMPLEBUFFERQUEUE };
    const SLboolean req[] = { SL_BOOLEAN_TRUE };
    for (int attempt = 0; attempt < 10; attempt++) {
        if ((*s_engine)->CreateAudioPlayer(s_engine, &s_player_obj, &src, &sink, 1, ids, req) == SL_RESULT_SUCCESS &&
            (*s_player_obj)->Realize(s_player_obj, SL_BOOLEAN_FALSE) == SL_RESULT_SUCCESS)
            return 1;
        if (s_player_obj) { (*s_player_obj)->Destroy(s_player_obj); s_player_obj = NULL; }
        usleep(20000);
    }
    return 0;
}

int sasr_android_audio_start(int rate, int frames_per_buf)
{
    if (s_player_obj) return 1;
    if (slCreateEngine(&s_engine_obj, 0, NULL, 0, NULL, NULL) != SL_RESULT_SUCCESS ||
        (*s_engine_obj)->Realize(s_engine_obj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS ||
        (*s_engine_obj)->GetInterface(s_engine_obj, SL_IID_ENGINE, &s_engine) != SL_RESULT_SUCCESS ||
        (*s_engine)->CreateOutputMix(s_engine, &s_mix_obj, 0, NULL, NULL) != SL_RESULT_SUCCESS ||
        (*s_mix_obj)->Realize(s_mix_obj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS) {
        SLOG_W("audio: OpenSL ES engine setup failed, no sound");
        return 0;
    }
    if (!create_player(rate)) { SLOG_W("audio: OpenSL ES player creation failed, no sound"); return 0; }
    (*s_player_obj)->GetInterface(s_player_obj, SL_IID_PLAY, &s_play);
    (*s_player_obj)->GetInterface(s_player_obj, SL_IID_ANDROIDSIMPLEBUFFERQUEUE, &s_queue);
    s_frames_per_buf = frames_per_buf;
    for (int i = 0; i < NBUF; i++) s_buf[i] = (s16 *)calloc((size_t)frames_per_buf, 4u);
    (*s_queue)->RegisterCallback(s_queue, on_buffer_done, NULL);
    for (int i = 0; i < NBUF; i++) (*s_queue)->Enqueue(s_queue, s_buf[i], (SLuint32)frames_per_buf * 4u);
    (*s_play)->SetPlayState(s_play, SL_PLAYSTATE_PLAYING);
    SLOG_I("audio: OpenSL ES %d Hz, %d-frame buffers x %d", rate, frames_per_buf, NBUF);
    return 1;
}

void sasr_android_audio_pause(int paused)
{
    if (s_play) (*s_play)->SetPlayState(s_play, paused ? SL_PLAYSTATE_PAUSED : SL_PLAYSTATE_PLAYING);
}
