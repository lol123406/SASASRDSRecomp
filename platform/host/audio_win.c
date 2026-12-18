/* Host audio: live output through winmm waveOut (a feeder thread drains the runtime's ring), or a
 * 16-bit stereo WAV file written from the game thread (offline runs, deterministic). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/sound.h"
#include "audio_win.h"

/* ------------------------------------------------------------------ WAV */
static FILE *s_wav;
static u32 s_wav_frames;
static int s_wav_rate;

static void put32(unsigned char *p, u32 v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24); }

static void wav_header(void)
{
    unsigned char h[44] = { 'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0 };
    put32(h + 4, 36u + s_wav_frames * 4u);
    put32(h + 24, (u32)s_wav_rate);
    put32(h + 28, (u32)s_wav_rate * 4u);
    h[32] = 4; h[34] = 16;
    memcpy(h + 36, "data", 4);
    put32(h + 40, s_wav_frames * 4u);
    fseek(s_wav, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, s_wav);
    fseek(s_wav, 0, SEEK_END);
}

int sasr_host_wav_open(const char *path, int rate)
{
    s_wav = fopen(path, "wb");
    if (!s_wav) { SLOG_W("cannot write %s", path); return 0; }
    s_wav_rate = rate;
    wav_header();
    return 1;
}

void sasr_host_wav_pump(void)
{
    if (!s_wav) return;
    static s16 buf[2 * 4096];
    int n;
    while ((n = sasr_audio_queued()) > 0) {
        if (n > 4096) n = 4096;
        sasr_audio_read(buf, n);
        fwrite(buf, 4, (size_t)n, s_wav);
        s_wav_frames += (u32)n;
    }
}

void sasr_host_wav_close(void)
{
    if (!s_wav) return;
    sasr_host_wav_pump();
    wav_header();
    fclose(s_wav);
    s_wav = NULL;
    SLOG_I("audio: wrote %u frames (%.1f s) of WAV", s_wav_frames, (double)s_wav_frames / s_wav_rate);
}

/* ------------------------------------------------------------------ waveOut */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>

#define NBUF 4
static HWAVEOUT s_wo;
static WAVEHDR s_hdr[NBUF];
static s16 *s_buf[NBUF];
static int s_frames_per_buf;
static HANDLE s_event, s_thread;

static DWORD WINAPI feeder(LPVOID arg)
{
    (void)arg;
    for (;;) {
        WaitForSingleObject(s_event, 50);
        for (int i = 0; i < NBUF; i++) {
            if (!(s_hdr[i].dwFlags & WHDR_DONE)) continue;
            sasr_audio_read(s_buf[i], s_frames_per_buf);
            s_hdr[i].dwFlags &= ~(DWORD)WHDR_DONE;
            waveOutWrite(s_wo, &s_hdr[i], sizeof s_hdr[i]);
        }
    }
    return 0;
}

int sasr_host_audio_open(int rate)
{
    WAVEFORMATEX f = { WAVE_FORMAT_PCM, 2, (DWORD)rate, (DWORD)rate * 4u, 4, 16, 0 };
    s_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (waveOutOpen(&s_wo, WAVE_MAPPER, &f, (DWORD_PTR)s_event, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        SLOG_W("audio: waveOutOpen failed, no sound");
        return 0;
    }
    s_frames_per_buf = rate / 100;                  /* 10 ms buffers, 4 queued */
    for (int i = 0; i < NBUF; i++) {
        s_buf[i] = (s16 *)calloc((size_t)s_frames_per_buf, 4u);
        memset(&s_hdr[i], 0, sizeof s_hdr[i]);
        s_hdr[i].lpData = (LPSTR)s_buf[i];
        s_hdr[i].dwBufferLength = (DWORD)s_frames_per_buf * 4u;
        waveOutPrepareHeader(s_wo, &s_hdr[i], sizeof s_hdr[i]);
        s_hdr[i].dwFlags |= WHDR_DONE;
    }
    s_thread = CreateThread(NULL, 0, feeder, NULL, 0, NULL);
    SetThreadPriority(s_thread, THREAD_PRIORITY_TIME_CRITICAL);
    SetEvent(s_event);
    SLOG_I("audio: waveOut %d Hz", rate);
    return 1;
}
#else
int sasr_host_audio_open(int rate) { (void)rate; return 0; }
#endif
