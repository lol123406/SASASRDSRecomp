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
/* CPU view of VRAM: 16 KB pages over 0x06000000-0x06FFFFFF -> offset into g_vram + 1 (0 = unmapped).
 * Inline lookup for the per-pixel paths (same result as sasr_vram_ptr). */
extern u32 g_sasr_vram_page[1024];
static inline u8 *sasr_vram_ptr_fast(u32 addr)
{
    u32 p = g_sasr_vram_page[(addr >> 14) & 1023u];
    return p ? g_vram + (p - 1u) + (addr & 0x3FFFu) : (u8 *)0;
}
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
/* Hash of all bytes the texture reads (see texture.c); compare after a write generation change. */
u64 sasr_tex_hash(u32 teximage, u32 pltt);
/* Extended texture pages (port feature, texture.c): host texture memory beyond the DS's 512 KB,
 * selected by PLTT_BASE bits 17+ (18+ for 4-colour textures). Page 0 = VRAM. */
#define SASR_XTEX_PAGES 8
u32 sasr_xtex_new_page(void);                   /* 1..SASR_XTEX_PAGES (ring), 0 = no memory */
u8 *sasr_xtex_img(u32 page);                    /* 512 KB texture image */
u8 *sasr_xtex_pal(u32 page);                    /* 128 KB texture palette */
u32 sasr_xtex_gen(u32 teximage, u32 pltt);      /* nonzero for an extended-page texture: its generation */

void sasr_video_reset(void);
void sasr_video_line(int line);                 /* render visible line `line` (0-191) of both engines */
void sasr_video_frame_done(void);               /* end of the visible frame: capture bookkeeping */

/* The finished frame of an engine (valid during and after VBlank). */
const u32 *sasr_video_frame(int engine);
/* 0 if engine A is on the top screen (POWCNT bit 15 set), 1 if engine B is. */
int sasr_video_top_engine(void);
/* MASTER_BRIGHT of an engine's last visible line (split or not). */
u32 sasr_video_bright(int engine);

/* GPU 3D: set by a platform whose GPU renderer draws the 3D layer at native resolution. Engine A
 * then renders frames with 3D on BG0 in "split" form, all RGBA8 at 256x192:
 *   back      2D seen where the 3D is transparent (stretchable: backdrop/BG behind the 3D). Its alpha
 *             is the blend rule of the 3D over it: 255 = this layer is a BLDCNT 2nd target, so the
 *             3D blends by its alpha; 0 = it is not, so any 3D alpha > 0 shows opaque;
 *   fx        colour effects applied to the 3D layer itself (BLDY fades), stretchable;
 *   scr       screen effects over the 3D (OBJ groups covering most of the screen, e.g. the rainbow
 *             blind; only with anchor_objs), alpha = blend weight, stretchable like fx;
 *   front[a]  2D above the 3D (alpha = coverage or blend weight), one layer per anchor. Without
 *             anchoring everything is in front[SASR_ANCHOR_CENTER].
 * Final (3D.a after the rule above) = mix(mix(mix(mix(back, 3D, 3D.a), fx, fx.a), scr, scr.a), front.., front.a), then master
 * brightness. With a screen effect on, sasr_video_frame of split lines leaves the effect out.
 * Frames that are not split (no 3D BG, VRAM display, capture) are complete in sasr_video_frame. */
extern int g_sasr_video_gpu3d;

/* Native layout support. Layouts that move parts of a DS screen elsewhere (widescreen HUD, the
 * minimap as an overlay) set these per engine; they take effect from the next scanline. */
enum { SASR_ANCHOR_CENTER, SASR_ANCHOR_LEFT, SASR_ANCHOR_RIGHT, SASR_ANCHORS };
typedef struct {
    u32 hide;               /* layers left out of composition: bit n = BGn, bit 4 = OBJ */
    u32 cut;                /* cut-out layers (same bits): still composited, so they cover what lies
                               behind them, but where one is the top layer the pixel counts as
                               backdrop (transparent with clear_backdrop) */
    int clear_backdrop;     /* sasr_video_frame pixels that show the backdrop get alpha 0 */
    int anchor_objs;        /* engine A split frames: OBJ groups go to the left/centre/right front
                               layer by their position (groups = OBJs touching each other) */
    int no_split_composite; /* the platform draws this engine's split lines from the split layers
                               only: sasr_video_frame is not written for them (saves a full RGBA
                               conversion per line; see g_sasr_video_keep_frames) */
    int rows;               /* > 0: only lines 0..rows-1 are rendered while every DISPCNT bit of
                               rows_when is set (the platform draws the rest natively; the race's
                               native minimap leaves only the TIME / BEST rows to ds2d). The other
                               lines of sasr_video_frame are left as they were. */
    u32 rows_when;
} SasrEngineLayout;
extern SasrEngineLayout g_sasr_video_layout[2];
/* Debug (host dumps): always write sasr_video_frame, whatever no_split_composite says. */
extern int g_sasr_video_keep_frames;
/* Debug (host -ds2dref): compose every line with the reference per-pixel loop (no fast paths), to
 * check fast paths bit-exact against it in one build. */
extern int g_sasr_video_ref;
/* Debug: set to 1 and the next OBJ grouping logs every visible OBJ of each engine (then clears). */
extern int g_sasr_video_oam_log;
/* Debug (host -anchorwatch): log every plain (not affine, not semi-transparent) OBJ of engine A
 * whose anchor changes from one grouping to the next while its tile and palette stay the same: a
 * HUD element jumping between left / centre / right; the GL renderer also logs every change of the
 * display-cutout shift of the left / right layers. g_sasr_video_anchor_frame = frame number. */
extern int g_sasr_video_anchor_watch;
extern long g_sasr_video_anchor_frame;

/* Split frames generalised to a "GPU layer" (V): the layer the GPU supplies at native resolution.
 *   - engine A, BG0 = 3D in normal display mode: V = the live 3D of this frame;
 *   - engine A in VRAM display mode showing a GPU-owned bank: V = the whole screen;
 *   - a direct-colour bitmap BG (identity affine, 256 wide) placed on a GPU-owned bank: V = that BG.
 * A bank is GPU-owned while it holds a display capture of 3D only (full size, no blending) that was
 * "taken" on the GPU instead of in VRAM: the renderer keeps that frame's hi-res 3D target as the
 * bank's content (dual-screen 3D: the menus and title capture each screen's 3D on alternate frames).
 * Ownership ends when anything else writes the bank. */
enum { SASR_VSRC_3D = -1 };     /* vsrc: live 3D; 0-3 = VRAM bank A-D */
enum { SASR_VALPHA_3D, SASR_VALPHA_BINARY, SASR_VALPHA_OPAQUE };
typedef struct {
    const u32 *back, *fx, *scr, *front[SASR_ANCHORS];
    u32 used;               /* layers with any visible pixel: bit a = front[a], bit 3 = fx, bit 4 = back,
                               bit 5 = scr */
    s16 anc_y0[SASR_ANCHORS], anc_y1[SASR_ANCHORS];   /* rows of front[a] with pixels (y0 >= y1: none) */
    int split;
    u32 bright;
    int vsrc;               /* SASR_VSRC_3D or the GPU-owned bank shown as V */
    int valpha;             /* SASR_VALPHA_*: 3D alpha as is, captured bitmap (alpha > 0 = opaque), opaque */
} SasrSplitFrame;
int sasr_video_split(int engine, SasrSplitFrame *out);     /* returns out->split */
/* Bank (0-3) that the 3D of the frame just finished was captured into on the GPU, or -1. Valid from
 * the end of the visible frame until the next frame starts (the platform's VBlank). */
int sasr_video_gpu_capture(void);

/* 3D layer source for engine A's BG0 when DISPCNT bit 3 is set. Returns 256 C18 pixels with
 * alpha (0 = no polygon) or NULL if the 3D renderer has nothing for this line. */
typedef const u32 *(*SasrLine3D)(int line);
extern SasrLine3D g_sasr_line3d;

#endif
