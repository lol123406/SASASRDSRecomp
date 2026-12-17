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
#define SASR_VRAM_PAGES 41                      /* g_vram (656 KB) in 16 KB pages */
void sasr_vram_touch(u32 vram_off);             /* note a write to g_vram + vram_off */
/* Change detectors for texture data / texture palette ranges: the value differs whenever the
 * bytes may have changed (writes or bank remaps). */
u32 sasr_vram_tex_gen(u32 off, u32 len);
u32 sasr_vram_texpal_gen(u32 off, u32 len);

/* ------------------------------------------------------------------ textures (texture.c) */
/* One texel of a DS texture as RGB15 with *alpha 0-31 (shared by every renderer). */
u32 sasr_tex_texel(u32 teximage, u32 pltt, int s, int t, u32 *alpha);
/* Decode a whole texture to RGBA8888 (w*h pixels, w/h from teximage). Alpha is 5-bit expanded. */
void sasr_tex_decode_rgba(u32 teximage, u32 pltt, u32 *out);
/* Byte ranges the texture reads, for change detection. */
void sasr_tex_ranges(u32 teximage, u32 pltt, u32 *tex_off, u32 *tex_len, u32 *pal_off, u32 *pal_len);

void sasr_video_reset(void);
void sasr_video_line(int line);                 /* render visible line `line` (0-191) of both engines */
void sasr_video_frame_done(void);               /* end of the visible frame: capture bookkeeping */

/* The finished frame of an engine (valid during and after VBlank). */
const u32 *sasr_video_frame(int engine);
/* 0 if engine A is on the top screen (POWCNT bit 15 set), 1 if engine B is. */
int sasr_video_top_engine(void);

/* GPU 3D: set by a platform whose GPU renderer draws the 3D layer at native resolution. Engine A
 * then renders frames with 3D on BG0 in "split" form: `front` (2D above the 3D: RGBA8, alpha =
 * coverage or blend weight, also used for fades of the 3D layer) and `back` (2D seen where the 3D
 * is transparent). Final = mix(mix(back, 3D, 3D.a), front.rgb, front.a), then master brightness.
 * Frames that are not split (no 3D BG, VRAM display, capture) are complete in sasr_video_frame. */
extern int g_sasr_video_gpu3d;
typedef struct { const u32 *front, *back; int split; u32 bright; } SasrSplitFrame;
int sasr_video_split(SasrSplitFrame *out);      /* engine A; returns out->split */

/* 3D layer source for engine A's BG0 when DISPCNT bit 3 is set. Returns 256 C18 pixels with
 * alpha (0 = no polygon) or NULL if the 3D renderer has nothing for this line. */
typedef const u32 *(*SasrLine3D)(int line);
extern SasrLine3D g_sasr_line3d;

#endif
