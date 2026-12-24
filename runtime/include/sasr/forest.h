/* Sumo Forest models (.sif structure + .sig GPU data) from the official Android release, flattened
 * into a backend-neutral static model: one vertex array (world space, default pose), one u16 index
 * array, primitives with their material state, and the LOD switches. Format: docs/APK_FOREST_FORMAT.md
 * (reference parser scripts/apkgfx/forest.py).
 *
 * A model is immutable once loaded and reference counted: the game thread loads it, a renderer
 * takes a reference while it uploads/draws, the last release frees it. Racers keep their skeleton
 * (sasr_forest_load_racer); skinned primitives in any other model are skipped (nskipped). */
#ifndef SASR_FOREST_H
#define SASR_FOREST_H

#include "sasr/cpu.h"

typedef struct { float x, y, z; u8 r, g, b, a; float u, v; } SasrFoVtx;   /* 24 bytes */

typedef struct { s8 n[4]; u8 b[4], w[4]; } SasrFoSkin;   /* racers: normal x 127, bones, weights (sum 255) */

typedef struct {
    char name[32];
    u16 w, h;
    u8 bpp;                 /* 32 = RGBA8, 24 = RGB8 (bytes in memory order) */
    u8 nmip;                /* levels stored after level 0, each half the size */
    const u8 *data;         /* level 0, inside the model's sig buffer */
} SasrFoTex;

enum { SASR_FO_OPAQUE, SASR_FO_ALPHATEST, SASR_FO_BLEND, SASR_FO_MULTIPLY, SASR_FO_ADDITIVE };

typedef struct {
    u32 vfirst, nvtx;       /* vertices in SasrForestModel.vtx */
    u32 ifirst, nidx;       /* indices in SasrForestModel.idx, relative to vfirst */
    s16 tex;                /* SasrForestModel.tex index, -1 = untextured */
    u8 mode;                /* SASR_FO_* (a stream with flag 0x100 turns OPAQUE into BLEND) */
    u8 two_sided, unlit;
    u8 wrap;                /* texture wrap: bits 0-1 S, 2-3 T (0 clamp, 1 repeat, 2 mirrored repeat) */
    u8 rgba[4];             /* material colour */
    float aref;             /* alpha test threshold (ALPHATEST: 0.5) */
    float centre[3], radius;  /* world bounding sphere */
    s16 lod;                /* SasrForestModel.lod index this primitive belongs to, -1 = always */
    u8 lod_entry;           /* drawn when that LOD switch picks this entry */
    u8 tree;
    const char *branch;     /* branch name (inside the sif buffer), "" when none */
    s16 object;             /* SasrForestModel.obj index, -1 = scene geometry */
    s16 node;               /* SasrForestModel.node moving it (its branch or one above animates), -1 = static;
                               nnode + i = SasrForestModel.face i */
    s16 uvx;                /* SasrForestModel.uvx transforming its texture coordinates, -1 = none */
    u16 br, mi;             /* branch in its tree, place in that branch's mesh (the visibility lists' names) */
} SasrFoPrim;

/* Animated branches. The APK plays each track tree's default animation (name hash 0xF7050A5B) in a
 * loop, one frame per 60 Hz logic tick (docs/APK_FOREST_FORMAT.md "Animation"). Every branch of
 * such a tree is a node; vertices stay baked in the default pose, and a moving node's primitives
 * are drawn through delta = animated world * default world^-1. */
typedef struct {
    s16 parent;             /* node index, -1 = tree root */
    u8 chan;                /* animated channels: bit 0 translation, 1 rotation, 2 scale */
    u8 dyn;                 /* this node or one above it animates */
    u16 anim;               /* SasrForestModel.anim index */
    float t[3], q[4], s[3]; /* default local pose (q = x y z w) */
    float w[12];            /* default world (3x4 row-major, column vectors) */
    float inv[12];          /* its inverse */
    u32 str[3], coef[3];    /* T R S: stream and coefficient offsets in SasrForestModel.sif */
} SasrFoNode;
typedef struct {
    u8 type;                /* 1 SuCubicAnimation16, 4 SuCubicAnimation16Reduced2 */
    u32 nframes;
    int node0, nnode;       /* its tree's nodes (nnode 0: it animates only texture transforms) */
} SasrFoAnim;
/* Texture transforms (SuTextureTransform; tree +0x1C count, +0x48 defaults): a primitive's
 * PrimitiveProperties byte 0 picks one of its tree's (0xFF = none), which becomes its GL texture
 * matrix (SuRenderTree::CalculateTextureTransforms). The tree's default animation can animate them:
 * UV scrolling (water, lava, screens) and stepped atlas flipbooks. Only transforms that are not the
 * identity or that animate are kept. */
typedef struct {
    float def[5];           /* u, v offset, angle (radians), u, v scale */
    u8 chan;                /* animated channels: bit 0 offset, 1 angle, 2 scale */
    u16 anim;               /* SasrForestModel.anim index when chan */
    u32 str[3], coef[3];    /* stream and coefficient offsets in SasrForestModel.sif */
} SasrFoUvx;
/* A named object: a branch with its own name below the exporter's scene containers (g_*, lodGroup#,
 * lod#, group#), e.g. TURRET1, chand2, Anim_Tree_552, SNOWY3; its primitives' world bounds, in the
 * default pose and swept over its animation (= lo/hi when it does not move). */
typedef struct { float lo[3], hi[3], slo[3], shi[3]; u8 moving; } SasrFoObject;

/* Camera volume of the track's visibility data (PVD4 chunk): a box with a list of what is drawn from
 * inside it. Course pieces exist twice (detailed, and coarse for far away): the lists pick which. */
typedef struct { float m[3][3], c[3], ext[3]; } SasrFoVol;  /* inside: |m[a] . (p - c)| <= ext[a] */

/* A branch that turns to the camera (SuBranch flags & 3 == 1, SuRenderInstance::DoCamFacing): it keeps its
 * place and scale and takes the camera's axes. Icicle Valley's SNOWY1-4, Sunshine Tour's PINATA. */
typedef struct {
    float pos[3], scale[3];
    float inv[12];          /* default world^-1 */
    u8 side;                /* the card lies across local X, not Z */
} SasrFoFace;

#define SASR_FO_MAX_LOD 8
typedef struct {
    float centre[3];        /* world centre of everything it switches */
    u8 n;
    float dist[SASR_FO_MAX_LOD];   /* entry i is used while camera distance < dist[i] */
} SasrFoLod;

typedef struct SasrForestModel {
    int refs;               /* atomic */
    u32 gen;                /* unique per load */
    char name[48];
    u8 *sif, *sig;          /* owned file buffers (inflated) */
    SasrFoTex *tex; int ntex;
    SasrFoVtx *vtx; u32 nvtx;
    u16 *idx; u32 nidx;
    SasrFoPrim *prim; int nprim;
    SasrFoLod *lod; int nlod;
    int nskipped;           /* primitives not flattened (skinned) */
    SasrFoObject *obj; int nobj;
    u32 *names; int nnames; /* sasr_sthash of every named branch with flattened primitives under it:
                               the DS game hashes its model node names the same way, so a DS prop
                               the APK kept under its name matches exactly (hle/hq_track.c) */
    float bmin[3], bmax[3];
    SasrFoNode *node; int nnode;
    SasrFoFace *face; int nface;
    SasrFoAnim *anim; int nanim;
    SasrFoUvx *uvx; int nuvx;
    int uvx_anim;           /* some uvx animates */
    SasrFoVol *vol; int nvol;   /* 0 = no visibility data: draw everything */
    u8 *vis;                /* nvol sets of (nprim + 7) / 8 bytes: bit i = primitive i is drawn */
    /* Racers only. skin runs parallel to vtx (both in the default pose); its bones are branches until
     * sasr_forest_bind turns them into nodes of the DS skeleton that drives the model. */
    SasrFoSkin *skin;
    int nbranch;
    u32 *br_hash; s16 *br_parent;   /* sasr_sthash of the branch name; -1 = root */
    float *br_world;        /* 12 per branch: default world (3x4 row-major, column vectors) */
    int nbone;              /* DS nodes, 0 = not bound yet */
    float *bone;            /* 12 per DS node: default pose -> the node's own space in DS vertex units */
    float amb, dif;         /* mean ambient / diffuse reflection of the DS materials (sasr_forest_bind) */
} SasrForestModel;

/* Parses a .sif/.sig pair already in memory; takes ownership of both malloc'ed buffers (also on
 * failure). Either may still be 'COMP'-wrapped (zlib). Returns a model with one reference, or NULL. */
SasrForestModel *sasr_forest_parse(u8 *sif, u32 sif_size, u8 *sig, u32 sig_size, const char *name);
/* Loads "<base>.sif" + "<base>.sig" from the APK's packres ("tracks/samba_jumpparade"). */
SasrForestModel *sasr_forest_load_apk(const char *base);

/* One tree of a racer ("racers/sonic"; 0 kart and driver, 1 All-Star form) with its skeleton. */
SasrForestModel *sasr_forest_load_racer(const char *base, int tree);
/* Lets the DS skeleton move a racer: the APK kept the DS node names and rest pose, so every bone
 * follows the DS node of its name, or that of the nearest branch above it that has one. hash: the DS
 * node names (STHash); unit: APK units -> DS vertex units. Before the model is shown to a renderer. */
int sasr_forest_bind(SasrForestModel *m, const u32 *hash, int n, float unit);

/* Pose at animation time ticks + frac (60 Hz logic ticks since the track was loaded, pauses not
 * counted): writes 12 floats per node (delta matrix, 3x4 row-major, column vectors), only for nodes
 * with dyn set. */
void sasr_forest_pose(const SasrForestModel *m, u32 ticks, float frac, float *delta);
/* The same for the branches that turn to the camera (12 floats per face). view: SasrGxNative.world_to_view. */
void sasr_forest_face(const SasrForestModel *m, const float view[16], float *delta);
/* Texture matrices at the same time: 6 floats per uvx, u' = o[0] u + o[1] v + o[2],
 * v' = o[3] u + o[4] v + o[5]. */
void sasr_forest_uv(const SasrForestModel *m, u32 ticks, float frac, float *mtx);

/* The volume a point is in (VisManager::VolumeVec_t::Find: outwards from volume `hint`), -1 = none. */
int sasr_forest_volume(const SasrForestModel *m, const float p[3], int hint);

void sasr_forest_ref(SasrForestModel *m);
/* The DS game's STHash (names of entities, model nodes, textures; scripts/analysis/track_en.py). */
u32 sasr_sthash(const char *s);
void sasr_forest_release(SasrForestModel *m);

#endif
