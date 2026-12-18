#ifndef SASR_AUDIO_SLES_H
#define SASR_AUDIO_SLES_H
int sasr_android_audio_start(int rate, int frames_per_buf);   /* 0 = no sound (logged) */
void sasr_android_audio_pause(int paused);                    /* lifecycle: pause / resume output */
#endif
