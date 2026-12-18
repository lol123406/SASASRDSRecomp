/* Single-screen 16:9 layouts for the 3D-drawn UI screens (title, menus): per-element rules.
 *
 * The DS draws these screens as 3D polygon lists, one screen per frame (docs/UI_16x9.md). The
 * renderer keeps each screen's list and re-draws it into the output with a transform per polygon,
 * chosen by data rules: hide it, keep it on its screen, stretch it to the output width, anchor it
 * to an output corner, or move it onto the other screen. The scene (which rules apply) comes from
 * the UI screen file the game last read from the ROM.
 *
 * Rules are text (default set in ui_layout.c; ui_layout_load replaces it, e.g. from a mod file):
 *   scene NAME PATTERN          the last file read matching PATTERN selects scene NAME (first
 *                               matching line wins; NAME '-' = this file does not change the scene)
 *   layout NAME pair|single     pair: both screens side by side (bottom left, top right);
 *                               single: the top screen alone at full height
 *   background NAME none|gradient POS:RRGGBB ...   shared background behind both screens
 *   background NAME backdrop LEFT:MODE RIGHT:MODE X0 X1
 *                               the screens' own backgrounds (polygons with the 'backdrop'
 *                               action, e.g. the scrolling SEGA pattern and clouds) fill the
 *                               output: LEFT/RIGHT = top|bottom, MODE = tile (repeated at the
 *                               screen scale, aligned with that screen) | cover (fills the
 *                               height, keeps its aspect, anchored to its side); the left layer
 *                               fades out between X0 and X1 (fractions of the width). The
 *                               gradient, if given too, shows when a screen has no backdrop.
 *   set NAME KEY VALUE          pair_top, pair_width, margin (fractions of the output)
 *   rule NAME top|bottom|any [conditions] : ACTION
 *       conditions: in X0 Y0 X1 Y1 (bounding box inside, DS pixels), cover (bounding box covers
 *                   the whole screen), tex / notex (textured or not), w>=N / w<N (vertex w,
 *                   20.12: the UI draws its layers at w 4096, 4064, 4032, ...; 4096 = background),
 *                   wider N / narrower N (bounding box width)
 *       actions: keep | hide | stretch (to the output width) | fill (the whole output) |
 *                corner SCALE | bar SCALE | move top|bottom DX DY | backdrop
 *       bar: like corner, but stretched across the output width (between the margins).
 *       corner: touching polygons form groups; a group is anchored to the bottom-left, bottom
 *       centre or bottom-right output corner by its centre (thirds of the screen), at SCALE times
 *       the screen scale. The first matching rule wins; no match = keep.
 *
 * Native panels: UI parts the DS could not fit, drawn by the renderer (ui_panels.c) from the game's
 * own data, for screens where the game shows one of picture / stats / map at a time:
 *   panel stats|map FILEPATTERN X0 Y0 X1 Y1 [unless top|bottom|any CONDITIONS]
 *       shown while the current scene file (the last file that selected a scene) matches
 *       FILEPATTERN, in the output rectangle X0..X1, Y0..Y1 (fractions); 'unless': hidden while a
 *       polygon matches the conditions (as in 'rule'), i.e. while the game shows its own version.
 *       stats: the selected racer's vehicle stats (/Params/RacerParams.dat, Vehicles table);
 *       map: the selected course's minimap BG (a .pkg descriptor), spinning on a tilted plane.
 *   pick racer|course FILEPATTERN VALUE
 *       the game reading a file that matches FILEPATTERN selects VALUE (racer: the stats key, e.g.
 *       Sonic; course: the map's BG descriptor, e.g. /BG/SSH/MAP_BGMap_1.pkg; '-' = none). The game
 *       loads the highlighted racer's / course's picture on each cursor move. A new scene file
 *       clears the selections. */
#ifndef SASR_UI_LAYOUT_H
#define SASR_UI_LAYOUT_H

#include "sasr/cpu.h"

enum { UI_LAYOUT_NONE, UI_LAYOUT_PAIR, UI_LAYOUT_SINGLE };

typedef struct { float sx, ox, sy, oy; } UiXform;      /* DS screen pixel -> output pixel (top-left origin) */
typedef struct { float x0, y0, x1, y1; s32 w; int tex; } UiPoly; /* DS screen-pixel bounding box, vertex w, textured */
#define SASR_UI_MAX_POLYS 2048

void ui_layout_init(void);                  /* default rules; installs the ROM read hook */
int ui_layout_load(const char *text);       /* replace the rules; 0 on a parse error (old rules kept) */
void ui_layout_latch(void);                 /* take the game thread's scene state as this frame's (game stopped) */
int ui_layout_kind(void);                   /* layout of the current scene (UI_LAYOUT_*) */
int ui_layout_scene_index(void);            /* current scene's index (-1 = none), for staleness checks */
const char *ui_layout_scene(void);          /* current scene name ("" = none) */

/* Per composited frame, before the screens. */
void ui_layout_begin(int W, int H);
/* One screen's polygons (0 top, 1 bottom): a transform per polygon; vis[i] = 0 hidden, 1 drawn
 * into the output, 2 drawn into the screen's backdrop layer (untransformed). */
void ui_layout_screen(int screen, const UiPoly *p, int n, UiXform *xf, u8 *vis);
/* Background: number of gradient stops (0 = none), positions 0..1 and RGB. */
int ui_layout_background(const float **pos, const u32 **rgb);
/* Backdrop composition (see "background ... backdrop"): returns 0 when the scene has none.
 * scr = screen (0 top, 1 bottom), mode 0 tile / 1 cover; [0] left layer, [1] right layer. */
int ui_layout_backdrop(int scr[2], int mode[2], float *x0, float *x1);
/* Output rectangle of a screen's own area ({x, y, w, h}; w = 0 when the screen has none). */
void ui_layout_screen_rect(int screen, int r[4]);
/* Window point -> bottom-screen touch coordinates, through moved and anchored elements. */
int ui_layout_touch(float px, float py, int *tx, int *ty);

enum { UI_PANEL_STATS, UI_PANEL_MAP };
enum { UI_PICK_RACER, UI_PICK_COURSE, UI_PICK_COUNT };
typedef struct {
    int kind;                   /* UI_PANEL_* */
    float x0, y0, x1, y1;       /* output pixels (top-left origin) */
    const char *value;          /* the selection ("" = none) */
    u32 gen;                    /* changes with the selection */
    float scale;                /* the top screen's scale (output pixels per DS pixel) */
} UiPanelInfo;
/* Panels to draw this frame (after ui_layout_screen for both screens). */
int ui_layout_panels(UiPanelInfo *out, int max);

#endif
