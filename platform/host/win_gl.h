/* Host preview window (Win32 + WGL). */
#ifndef SASR_WIN_GL_H
#define SASR_WIN_GL_H

#include "sasr/cpu.h"
#include "sasr/video.h"

int sasr_win_open(int w, int h, int visible, int scale, int lines);   /* creates the window, context, renderer (lines > 0: 3D height, overrides scale) */
extern void (*g_sasr_win_first)(void);   /* 120 fps: called between a frame's two pictures */
int sasr_win_frame(int throttle, int show);                /* pump, render, present; 0 = window closed */
u32 sasr_win_keys(int *touch, int *tx, int *ty);           /* keypad bits (g_sasr_keys layout) + touch */
void sasr_win_size(int *w, int *h);

#endif
