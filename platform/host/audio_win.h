#ifndef SASR_HOST_AUDIO_H
#define SASR_HOST_AUDIO_H
int sasr_host_audio_open(int rate);         /* live waveOut playback; 0 = unavailable */
int sasr_host_wav_open(const char *path, int rate);
void sasr_host_wav_pump(void);              /* game thread: drain the ring into the WAV */
void sasr_host_wav_close(void);
#endif
