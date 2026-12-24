/* Shiny mode: stencil shadows, highlights and pixellated reflections (docs/SHINY_MODE.md). Off by
 * default, visual only, independent of the scene lighting (sasr/scene_light.h): either works alone.
 *
 * Game side (hle/shiny.c): while a race scene is drawn, the racers' whole meshes are kept
 * (sasr_gx_mesh_*), with a material class per display list batch; one SasrGxNative (SASR_GXN_SHINY) per list carries the camera. Nothing depends
 * on the track's own data, so expansion tracks and the APK's tracks work without a file.
 * Renderer side: platform/gl/shiny_draw.c.
 *
 * Data files, next to the lighting's (data/lights), '#' comments:
 *   shiny.txt            the materials, and the defaults for every track
 *   shiny_<track>.txt    optional, per track folder (lower case): any of the lines below but `material`
 *
 *   material CLASS HASH...  CLASS = paint, chrome, metal or glass; the hashes the game keeps per batch,
 *                        written by scripts/shiny_materials.py. A model with one of these is a racer
 *   sun X Y Z            towards the sun, world space (y up); kept at least 30 degrees high
 *   suncolor R G B       the highlight's colour, 0..1 (0 0 0 = none)
 *   shadow R G B         what shadowed ground is multiplied by (1 1 1 = no shadows)
 *   reflect K            times the reflections (default 1)
 *   cast X Y Z R GROUND  a landmark (gate, arch, column) casts a shadow too: the solid polygons with their
 *                        middle within R of X Y Z that rise above the height GROUND, where the shadow ends
 *                        (world units; scripts/shiny_casters.py finds them). Up to 32 */
#ifndef SASR_SHINY_H
#define SASR_SHINY_H

#include "sasr/cpu.h"
#include "sasr/gx.h"

enum { SASR_SHINE_NONE, SASR_SHINE_PAINT, SASR_SHINE_CHROME, SASR_SHINE_METAL, SASR_SHINE_GLASS, SASR_SHINE_CLASSES };

/* The parts, each with its own setting (VIDEO SETTINGS). */
enum { SASR_SHINY_RACERS = 1 /* racers' shadows */, SASR_SHINY_TRACK = 2 /* shadows of landmarks, trees, objects */,
       SASR_SHINY_SHINE = 4 /* highlights, reflections */, SASR_SHINY_FILTER = 8 /* these smooth, not in blocks */,
       SASR_SHINY_ALL = 15 };
extern int g_sasr_shiny;            /* parts that are on, 0 = off; may change at any time */

#define SASR_SHINY_CASTS 32
/* The shadow map covers this many world units each way, across the sun, around a point ahead of the camera. */
#define SASR_SHINY_MAP_HALF  1700.0f
#define SASR_SHINY_MAP_AHEAD (0.85f * SASR_SHINY_MAP_HALF)

typedef struct {
    int parts, ncast;
    float ground[SASR_SHINY_CASTS + 1][4];      /* per region id (from 1): the plane its shadow ends on */
    float sun[3], up[3];            /* view space, unit length */
    float side[3], fore[3], at[3];  /* the shadow map's axes across the sun (view space, unit length, fixed in the world), and where the
                                       world's origin lies along side, fore and sun: view units */
    float axes[3][3];               /* side, fore and sun in the world */
    float suncol[3], shadow[3], reflect;
} SasrShinyFrame;

/* Folders of the data files: the player's (NULL = none, looked in first) and the built-in ones. */
void sasr_shiny_init(const char *user_dir, const char *dir);
void sasr_shiny_reload(void);       /* re-read the files at the next scene */
/* Scene render loop hooks (hle/fidelity.c). inst_begin returns 1 when it began a mesh: call mesh_end
 * after the draw. */
void sasr_shiny_scene_begin(void);
void sasr_shiny_scene_end(void);
int sasr_shiny_inst_begin(u32 inst);
void sasr_shiny_mesh_end(u32 inst);
void sasr_shiny_inst_end(u32 inst);
/* Fills out for the list's camera; 0 = off for this list. Game stopped. */
int sasr_shiny_latch(const SasrGxNative *cam, SasrShinyFrame *out);

#endif
