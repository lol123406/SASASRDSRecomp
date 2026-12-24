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
#define SASR_GX_MAX_BUDGET 9            /* largest g_sasr_gx_budget (list capacity; BSS, pages
                                           are only committed as far as a list actually fills) */
#define SASR_GX_XP_BUDGET 9             /* track expansions: an M&M track is drawn whole, as M&M
                                           does (city needs ~17k polygons in view, forest ~10k) */
#define SASR_GX_MAX_POLYS (SASR_GX_HW_POLYS * SASR_GX_MAX_BUDGET)   /* list capacity */
#define SASR_GX_MAX_VERTS (SASR_GX_HW_VERTS * SASR_GX_MAX_BUDGET)
#define SASR_GX_MAX_CLIPPED_VERTS 10    /* a quad clipped by 6 planes */
#define SASR_GX_VTX_POOL (SASR_GX_MAX_POLYS * 6)
#define SASR_GX_MAX_QUADS 8192          /* quads kept unclipped per frame (SasrGxPoly.quad) */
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
    GXP_REPLACED = 16,      /* tag: geometry a native draw (SasrGxNative) replaces, e.g. the track's
                               chunks when the APK track model is drawn (hle/hq_track.c). Still
                               processed like the hardware (game-visible state unchanged); renderers
                               that honour the native draw leave these polygons out */
    GXP_REPLACED_PROP = 32, /* tag: a DS prop (scenery object) the native draw's model already
                               contains (hle/hq_track.c measures it); left out like GXP_REPLACED */
    GXP_GLOW = 64,          /* tag: gives light itself (boost flames, hle/scene_light.c): the scene
                               lighting leaves its colours alone */
    GXP_CASTER = 128,       /* stands upright and casts into the shadow map (SASR_MESH_PROP ...): takes no
                               shadow from it */
};
/* Tags (GXP_DROP_SHADOW, ...) OR'ed into the flags of the polygons emitted while set: HLE hooks set
 * it around the game routines whose output a renderer may treat specially. */
extern u8 g_sasr_gx_tag;
/* Vertex capture for HLE analysis: while active, every vertex sent is also stored in view space
 * (position matrix applied, before projection; floats, fx32 / 4096). Returns the number stored
 * (at most cap); *total counts every vertex sent, *cutout those sent with see-through texels or
 * polygon alpha (A3I5/A5I3, palette colour 0 transparent, alpha 1-30). */
void sasr_gx_capture_begin(float *xyz, int cap);
int sasr_gx_capture_end(int *total, int *cutout);
/* Polygons in the list being built, and OR'ing a tag into those from 'first' on (not into
 * screen-space ones): tags a draw after the fact. */
u32 sasr_gx_poly_count(void);
void sasr_gx_retag(u32 first, u8 tag);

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
    u8 rep;                 /* 1 + the native draw (index into SasrGxFrame.native) that draws this one's
                               object, 0 = none. A renderer that cannot draw it shows the polygon */
    u16 quad;               /* quads whose colour or texture is not one linear function over them (or
                               that are not flat): 1 + index into SasrGxFrame.quad, else 0. The DS
                               interpolates along the edges and then across, so clipping such a
                               quad does not change its inside. Triangles cut from the clipped
                               outline would: they change with every edge the clipping adds */
} SasrGxPoly;
const SasrGxPoly *sasr_gx_build_poly(u32 i);   /* polygon i of the list being built */

/* A native draw: something the renderer draws itself at this point of the list, with the game's
 * camera at that moment (e.g. the APK track model). Polygons it replaces are tagged GXP_REPLACED. */
enum { SASR_GXN_TRACK = 1,
       SASR_GXN_CAMERA = 2,    /* draws nothing: the scene camera, for lighting (sasr/scene_light.h) */
       SASR_GXN_SHINY = 3,     /* draws nothing: the scene camera, for the shiny mode (sasr/shiny.h) */
       SASR_GXN_RACER = 4 };   /* an APK racer model posed like the DS one (sasr/hq_racer.h) */
#define SASR_GX_MAX_POSE 12     /* racers in one list */
#define SASR_GX_MAX_NATIVE (4 + SASR_GX_MAX_POSE)
#define SASR_GX_POSE_BONES 31
typedef struct {
    u32 kind;               /* SASR_GXN_* */
    u32 at_poly;            /* number of list polygons before it */
    u32 arg;                /* kind-specific (TRACK, RACER: model generation) */
    u32 anim_ticks;         /* TRACK: animation time, 60 Hz logic ticks since the model loaded (pauses not counted) */
    u32 volume;             /* TRACK: 1 + the model's visibility volume (sasr/forest.h), 0 = draw everything */
    float anim_frac;        /* TRACK: + this part of a tick (0.5 in interpolated lists) */
    u8 vp[4];               /* hardware viewport, as SasrGxPoly.vp */
    float world_to_view[16];/* row vectors (v' = v * M), from world units (fx32 / 4096) */
    float proj[16];         /* the projection as used for this list's polygons (widening included) */
    u32 pose, nbone;        /* RACER: nbone is given, its SasrGxFrame.pose is filled in from the first
                               nbone entries of the matrix stack (a DS model stores its nodes there) */
} SasrGxNative;
typedef struct {
    float bone[SASR_GX_POSE_BONES][12];     /* 3x4, column vectors: DS vertex units of the node -> view space (world / 8) */
    float lvec[4][3], lcol[4][3];           /* the DS lights: direction of the light in view space, colour 0..1 (0 = off) */
} SasrGxPose;

/* Whole meshes (shiny mode, sasr/shiny.h): between sasr_gx_mesh_begin and _end every polygon sent is
 * also kept as it was before clipping and culling, with view-space positions and normals: what
 * shadow volumes and reflections need. Nothing the game can see changes. */
enum { SASR_MESH_RACER = 1, SASR_MESH_TRACK /* scenery, through a filter */, SASR_MESH_GROUND /* a racer's drop shadow quad: the ground under it */,
       SASR_MESH_PROP /* an object: casts into the shadow map */, SASR_MESH_PROPS /* many objects in one list, likewise */ };
#define SASR_MESH_CUTOUT 255
#define SASR_MESH_ID(inst) (((inst) >> 2) << 12)    /* added: which instance it is, from list to list (SasrGxMeshObj.id) */
/* In the parameter of the MTX_POP that ends an object of PROPS (the hardware reads the low 6 bits only): since the last
 * MTX_PUSH it was such a picture. */
#define SASR_GX_POP_CARD 0x100u
#define SASR_GX_MESH_OBJS 128
#define SASR_GX_MESH_POLYS 8192
#define SASR_GX_MESH_VERTS (SASR_GX_MESH_POLYS * 4)
typedef struct {
    s32 x, y, w;            /* clip space, 20.12, as SasrGxVertex */
    s32 v[3];               /* view space, 20.12 (world / 8) */
    s16 o[4];               /* model space, as sent */
    s32 s, t;               /* as SasrGxVertex */
    s8 n[4];                /* view-space normal x 127; 0 0 0 = none sent */
} SasrGxMeshVertex;
typedef struct {
    u32 first;              /* index into SasrGxFrame.mvtx */
    u8 count;               /* 3 or 4 */
    u8 cls;                 /* RACER: material class given to sasr_gx_mesh_end (sasr/shiny.h), 0 = none;
                               TRACK: number of the region it lies in, SASR_MESH_CUTOUT = none, but it has holes */
    u8 sides;               /* bit 1 front side drawn, bit 0 back side drawn */
    u8 trans;               /* translucent: 1 only by its texture, 2 polygon alpha */
    u8 card;                /* PROP, PROPS: a picture turned to the camera, about the upright axis through pivot */
    s32 pivot[3];           /* view space, 20.12; only for a card */
    u32 tex, pltt;
} SasrGxMeshPoly;
typedef struct { u32 first, count; u32 kind, rep, id; } SasrGxMeshObj; /* polygons; rep as SasrGxPoly.rep; id 0 = not known */
/* Where an object that casts (PROP) is, drawn or not: model -> world / 8, row vectors (v * r + t); model = which one it is. */
typedef struct { u32 id, model; float r[9], t[3]; } SasrGxMeshPlace;
#define SASR_GX_MESH_PLACES 256

typedef struct {
    u32 npoly, nvtx;
    u32 nnative;
    SasrGxNative native[SASR_GX_MAX_NATIVE];
    u32 npose;
    SasrGxPose pose[SASR_GX_MAX_POSE];
    u32 swap_param;         /* SWAP_BUFFERS parameter: bit0 manual translucent sort, bit1 w-buffer */
    u32 frame_no;
    s32 xscale;             /* 20.12 horizontal widening applied to this frame's perspective
                               projections (4096 = none): clip x spans xscale/4096 x the 4:3 view */
    u32 nproj;
    s32 proj[SASR_GX_MAX_PROJ][16];   /* projection matrices of tagged polygons, as used (widening
                                         included): row-major 20.12, row vectors (clip = view * P) */
    SasrGxPoly poly[SASR_GX_MAX_POLYS];
    SasrGxVertex vtx[SASR_GX_VTX_POOL];
    u32 nquad;
    SasrGxVertex quad[SASR_GX_MAX_QUADS][4];    /* as sent, before clipping */
    u32 nmobj, nmpoly, nmvtx;
    SasrGxMeshObj mobj[SASR_GX_MESH_OBJS];
    u32 nmplace;
    SasrGxMeshPlace mplace[SASR_GX_MESH_PLACES];
    SasrGxMeshPoly mpoly[SASR_GX_MESH_POLYS];
    SasrGxMeshVertex mvtx[SASR_GX_MESH_VERTS];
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
/* Applies a larger g_sasr_gx_budget to the list being built already, if it has dropped nothing yet
 * (so a list is never split); e.g. the first list of a race, begun before the budget was chosen. */
void sasr_gx_budget_raise(void);
extern u32 g_sasr_gx_peak[2];    /* debug: largest list (polygons, vertex RAM) since the user reset it */

/* Adds a native draw to the list being built (n->at_poly, vp and proj are filled in here).
 * Returns 0 when the list has no room. */
int sasr_gx_add_native(SasrGxNative *n);
/* Until _end, polygons and meshes are marked as drawn by the next native draw that is added (rep).
 * Returns 0, and marks nothing, when there is no room for a racer's. */
int sasr_gx_replace_begin(void);
void sasr_gx_replace_end(void);
/* Commands between _begin and _end that the game must not notice (e.g. matrices a native draw
 * wants): the state is put back afterwards. */
void sasr_gx_side_begin(void);
void sasr_gx_side_command(u32 cmd, const u32 *p);
void sasr_gx_side_end(void);
u32 sasr_gx_param_count(u32 cmd);       /* parameter words of a geometry command */

/* See SasrGxMeshObj. cls: material class per DIF_AMB command sent since the start (= the batches of
 * the game's display lists, in order); NULL = 0. cards: bit n = the part drawn with the matrix restored from slot n is a picture
 * the game turns to the camera. */
void sasr_gx_mesh_begin(u32 kind, u32 cards);
/* After a begin of kind TRACK: keep only polygons with their middle in one of n spheres (view space
 * centre, radius) and at least one vertex above that sphere's plane (view space normal, distance). Read
 * until the end. */
typedef struct { float c[3], r, plane[4]; int id; } SasrGxMeshRegion;
void sasr_gx_mesh_filter(const SasrGxMeshRegion *reg, int n);
/* After a begin of kind TRACK, PROP or PROPS: these cast into the shadow map. up = the world's up in view space, any
 * length. Their upright polygons get GXP_CASTER; TRACK also keeps upright polygons with see-through texels
 * (trees, fences built into the course). Read until the end. */
void sasr_gx_mesh_casts(const float up[3]);
void sasr_gx_mesh_end(const u8 *cls, int ncls);
/* The list's places, all at once. */
void sasr_gx_mesh_places(const SasrGxMeshPlace *p, u32 n);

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
