/* SASR video: the two DS 2D engines, display capture, and the hand-off to the platform.
 *
 * Pixel formats used across the video code:
 *   - "C18": RGB666 in bits 0-17 (r 0-5, g 6-11, b 12-17); bits 18-22 carry a 5-bit alpha where
 *     it matters (the 3D layer). This is the DS's internal blend precision.
 *   - Output frames are RGBA8888 (little-endian bytes R,G,B,A), 256x192 per engine.
 *
 * The 2D engines are rendered one scanline at a time, at the start of each visible line, so
 * mid-frame register writes (raster effects) work. This is the reference path: the native
 * high-resolution path will composite 2D layers and the upscaled 3D layer on the GPU, using
 * the same layer decisions. */
#ifndef SASR_VIDEO_H
#define SASR_VIDEO_H

#include "sasr/cpu.h"

#define SASR_SCREEN_W 256
#define SASR_SCREEN_H 192

/* VRAM views the engines use (mem.c). NULL = no bank mapped there. */
u8 *sasr_vram_tex_ptr(u32 off);                 /* texture image, 0-0x7FFFF */
u8 *sasr_vram_texpal_ptr(u32 off);              /* texture palette, 0-0x17FFF */
u8 *sasr_vram_bgext_ptr(int engine, int slot);  /* 8 KB BG extended palette slot 0-3 */
u8 *sasr_vram_objext_ptr(int engine);           /* 8 KB OBJ extended palette */
extern u32 g_sasr_vram_map_gen;

void sasr_video_reset(void);
void sasr_video_line(int line);                 /* render visible line `line` (0-191) of both engines */
void sasr_video_frame_done(void);               /* end of the visible frame: capture bookkeeping */

/* The finished frame of an engine (valid during and after VBlank). */
const u32 *sasr_video_frame(int engine);
/* 0 if engine A is on the top screen (POWCNT bit 15 set), 1 if engine B is. */
int sasr_video_top_engine(void);

/* 3D layer source for engine A's BG0 when DISPCNT bit 3 is set. Returns 256 C18 pixels with
 * alpha (0 = no polygon) or NULL if the 3D renderer has nothing for this line. */
typedef const u32 *(*SasrLine3D)(int line);
extern SasrLine3D g_sasr_line3d;

#endif
