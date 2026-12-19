/* The DS 3D geometry engine's output: one frame's polygon list, backend neutral.
 *
 * gx.c decodes the command stream (FIFO / ports / DMA) exactly like the hardware geometry engine:
 * matrix stacks, lighting, texture-coordinate generation, polygon assembly, frustum clipping and
 * face culling all happen there, in the hardware's fixed point, because the game reads some of
 * those results back (clip matrix, POS/BOX/VEC tests, RAM counts).
 *
 * What it hands to a renderer is resolution independent: clipped polygons with clip-space vertex
 * positions (w > 0) plus the hardware viewport. A renderer projects them at whatever resolution
 * it likes. Two renderers consume this list:
 *   - raster3d.c: software reference at 256x192 (ground truth, headless tests, display capture);
 *   - the GPU renderer (GLES2 / GLES3 / Vulkan) at native resolution.
 */
#ifndef SASR_GX_H
#define SASR_GX_H

#include "sasr/cpu.h"

#define SASR_GX_HW_POLYS 2048           /* hardware polygon RAM */
#define SASR_GX_HW_VERTS 6144           /* hardware vertex RAM (stored polygons; strips share) */
#define SASR_GX_MAX_BUDGET 3            /* largest g_sasr_gx_budget */
#define SASR_GX_MAX_POLYS (SASR_GX_HW_POLYS * SASR_GX_MAX_BUDGET)   /* list capacity */
#define SASR_GX_MAX_VERTS (SASR_GX_HW_VERTS * SASR_GX_MAX_BUDGET)
#define SASR_GX_MAX_CLIPPED_VERTS 10    /* a quad clipped by 6 planes */
#define SASR_GX_VTX_POOL (SASR_GX_MAX_POLYS * 6)
#define SASR_GX_MAX_PROJ 8              /* projection matrices kept per frame for tagged polygons */

typedef struct {
    s32 x, y, z, w;         /* clip space, 20.12 fixed */
    s32 s, t;               /* texel coordinates, 12.4 fixed (after the texture matrix) */
    u8 r, g, b, pad;        /* vertex colour, 5 bits per channel (0-31) */
} SasrGxVertex;

enum {
    GXP_TRANSLUCENT = 1,    /* poly alpha 1-30, or A3I5 / A5I3 texture */
    GXP_FRONT = 2,          /* front facing */
    GXP_SCREEN = 4,         /* drawn with a non-perspective projection (w row constant, m[15] != 0):
                               the game's screen-space 2D (letterbox bars, results text) */
    GXP_DROP_SHADOW = 8,    /* tag: emitted by the game's racer drop-shadow routine (hle/shadow.c), a
                               flat textured quad laid on the ground under a racer */
};
/* Tags (GXP_DROP_SHADOW, ...) OR'ed into the flags of the polygons emitted while set: HLE hooks set
 * it around the game routines whose output a renderer may treat specially. */
extern u8 g_sasr_gx_tag;

typedef struct {
    u32 first;              /* index into SasrGxFrame.vtx */
    u8 count;               /* 3..10 */
    u8 flags;               /* GXP_* */
    u8 vp[4];               /* viewport x1, y1, x2, y2 (y measured from the bottom) */
    u16 ytop, ybot;         /* screen-space extent at 256x192, for the hardware sort order */
    u8 proj;                /* tagged polygons: index into SasrGxFrame.proj, else 0xFF */
    u32 attr;               /* POLYGON_ATTR */
    u32 tex;                /* TEXIMAGE_PARAM */
    u32 pltt;               /* PLTT_BASE */
} SasrGxPoly;

typedef struct {
    u32 npoly, nvtx;
    u32 swap_param;         /* SWAP_BUFFERS parameter: bit0 manual translucent sort, bit1 w-buffer */
    u32 frame_no;
    s32 xscale;             /* 20.12 horizontal widening applied to this frame's perspective
                               projections (4096 = none): clip x spans xscale/4096 x the 4:3 view */
    u32 nproj;
    s32 proj[SASR_GX_MAX_PROJ][16];   /* projection matrices of tagged polygons, as used (widening
                                         included): row-major 20.12, row vectors (clip = view * P) */
    SasrGxPoly poly[SASR_GX_MAX_POLYS];
    SasrGxVertex vtx[SASR_GX_VTX_POOL];
} SasrGxFrame;

/* Widescreen: set by a renderer that shows the top screen's 3D wider than 4:3 (e.g. 16:9 -> 4096
 * * (16/9) / (4/3)). Perspective projection loads are narrowed by this factor in x, so the game's
 * own camera shows the wider view (and hardware BOX/POS tests see the same frustum). Only applied
 * while engine A shows the 3D layer directly (not captured menus); 4096 = off. */
extern s32 g_sasr_gx_wide;
/* Widening at the source (runtime/src/hle/camera.c): the game's stored race projection is built
 * with the wide aspect, so its software culling matches. The matrix built there is recorded and
 * passes the GX-level widening unchanged (it already is wide). g_sasr_wide_src 0 = off. */
extern int g_sasr_wide_src;
extern s32 g_sasr_gx_src_mtx[16];
extern s32 g_sasr_gx_src_x;

/* Geometry budget: polygon / vertex RAM = the hardware's x this (1..SASR_GX_MAX_BUDGET). 1 = DS
 * (polygons that do not fit are dropped like on the hardware); more for the high fidelity mode
 * (sasr/fidelity.h), which draws more of the scene than the DS could hold. The RAM_COUNT register
 * the game reads stays capped at the hardware values. */
extern int g_sasr_gx_budget;
extern u32 g_sasr_gx_peak[2];    /* debug: largest list (polygons, vertex RAM) since the user reset it */

/* The list the renderers draw: the one most recently swapped in (at VBlank after SWAP_BUFFERS). */
const SasrGxFrame *sasr_gx_render_frame(void);

/* Called at VBlank when a swap took effect; the renderer may draw the new list. */
typedef void (*SasrGxSwapHook)(const SasrGxFrame *f);
extern SasrGxSwapHook g_sasr_gx_on_swap;

/* Software reference rasterizer (raster3d.c). */
void sasr_raster3d_init(void);
void sasr_raster3d_draw(const SasrGxFrame *f);
const u32 *sasr_raster3d_line(int y);   /* C18 + alpha<<18, as SasrLine3D */

#endif
