/* SASR GPU renderer (GLES2 feature level): draws the geometry engine's polygon list at native
 * resolution and composites it with the 2D engines' output. Platform-neutral: the platform makes
 * a context current, loads functions with sasr_gl_load, then drives these calls from its VBlank. */
#ifndef SASR_GL_RENDERER_H
#define SASR_GL_RENDERER_H

#include "sasr/cpu.h"

typedef struct {
    int gles;           /* 1: OpenGL ES 2.0+ context, 0: desktop GL 2.1+ */
    int scale;          /* 3D internal resolution = 256*scale x 192*scale ... */
    int lines;          /* ... unless lines > 0: 3D targets lines high (4:3 base width), e.g. the
                           output height, so the race's widened 3D maps 1:1 onto the window */
    int depth24;        /* 24-bit depth available (desktop, or GL_OES_depth24) */
} SasrGlConfig;

int sasr_glr_init(const SasrGlConfig *cfg);
/* Once per emulated frame, at VBlank: composite the frame just scanned out (2D + the 3D rendered
 * from the previous list) into the present target of out_w x out_h, then render the newly swapped
 * 3D list for the next frame. In two halves: sasr_glr_latch reads all guest state it needs (3D
 * list, registers, texture VRAM, copies of the 2D layers it will upload) and sets the runtime
 * layout controls for the next frame: call it while the game thread is stopped. sasr_glr_issue
 * does the GL work from the latched state and may run while the game emulates the next frame.
 * sasr_glr_frame = both. */
void sasr_glr_latch(int out_w, int out_h);
void sasr_glr_issue(int out_w, int out_h);
void sasr_glr_frame(int out_w, int out_h);
/* 120 fps in races (sasr/gx_interp.h): one to three pictures per game frame, for the moments that
 * g_sasr_interp_plan asks for. sasr_glr_issue draws the first one; while sasr_glr_second() says there
 * is another, sasr_glr_issue_second draws it, to be presented one display refresh later.
 * On while the player wants it (want120, VIDEO SETTINGS) and the display is fast enough. */
extern int g_sasr_glr_want120;
/* 30 fps in races, logic and input still 60 Hz (sasr/frame_tick.h): the wish; the renderer sets g_sasr_half_rate. */
extern int g_sasr_glr_want30;
/* Races: samples per pixel of the 3D picture (0 = off, 2, 4) and the most texture samples along a slanted
 * surface (0 = off, 2..16). Wishes: the renderer takes what the GPU can do, from the next list on. */
extern int g_sasr_glr_msaa, g_sasr_glr_aniso;
/* 3D picture size: 1 full (SasrGlConfig lines / scale), 2 half, 4 quarter; never below the DS 192 lines.
 * A wish: the renderer takes it at the next latch and remakes the 3D targets before the next list is drawn. */
extern int g_sasr_glr_res3d;
extern int g_sasr_glr_late;     /* atomic: the game is behind its clock: no pictures in between until it has caught up */
extern float g_sasr_glr_display_hz;         /* set by the platform; 0 = unknown */
int sasr_glr_interp_on(void);               /* wanted and possible (also outside races) */
int sasr_glr_second(void);
void sasr_glr_issue_second(int out_w, int out_h);
/* Then, with the game running again: draw the present target to framebuffer 0 (the platform swaps
 * afterwards). Touches no guest state. */
void sasr_glr_present(int out_w, int out_h);
/* Optional, after the swap: start the next frame's present target (no guest state), so the
 * driver's frame throttle (Tegra) is waited out while the game runs. sasr_glr_frame does it
 * itself when it was not called. */
void sasr_glr_begin(int out_w, int out_h);
/* Read the last composited frame (bottom-up rows flipped to top-down), RGBA8. */
void sasr_glr_read(u32 *rgba, int w, int h);
/* Screen rectangles of the last layout, in window pixels, top-left origin: [0] top, [1] bottom
 * (w = 0: the screen has no area of its own in this layout). */
void sasr_glr_screen_rect(int which, int *x, int *y, int *w, int *h);
/* Display cutouts (camera holes, notches): n rectangles x0, y0, x1, y1 as fractions of the window
 * (top-left origin). Race HUD elements on the left / right edges that would overlap one move
 * inward; n = 0: none. Call on the GL thread (or before frames are drawn). */
void sasr_glr_set_cutouts(const float *rects, int n);
/* Scene lighting authoring: points to log world positions for (gl_renderer.c light_pick). */
extern const char *g_sasr_glr_pick;
/* Scene lighting benchmark (host -lightbench, Android debug.sasr.lightbench=1, 2 = without HIGH): the first N lit
 * lists are each drawn off / low / high with glFinish around every pass (GPU time of the same scene
 * at the same clocks); after them it cycles off / low / high every 300 lists and late frames are counted. */
extern int g_sasr_light_div;        /* scene lighting LOW: size divisor of the light buffer (0 = default) */
extern int g_sasr_light_bench;
/* Window point (top-left origin) -> touch-screen coordinates for the last layout (through moved
 * and anchored UI elements). Returns 0 when the point is not on the touch screen. */
int sasr_glr_touch(float px, float py, int *tx, int *ty);

/* Single-screen layouts. RACE: engine A shows 3D directly on the top screen (races); the 3D fills
 * the output, widened to its aspect, with the HUD anchored to the edges and the bottom screen as a
 * transparent overlay. MOVIE: the intro movie alone, cropped to the output aspect. UI: title and
 * menus (both screens are captured 3D): each screen's polygon list re-drawn into the output with
 * per-element rules (ui_layout.h). BLANK: instead of DUAL while both screens are one colour each
 * (scene transitions fade through white/black): the output is the top screen's colour. DUAL:
 * anything else; both DS screens side by side, bottom screen left. */
enum { SASR_LAYOUT_DUAL, SASR_LAYOUT_RACE, SASR_LAYOUT_MOVIE, SASR_LAYOUT_UI, SASR_LAYOUT_BLANK };
typedef struct {
    float map_h;        /* race: bottom-screen overlay height, fraction of the output height */
    float map_margin;   /* race: overlay distance from the left/bottom edges, fraction of height */
    u32 map_hide;       /* race: engine B layers left out of the overlay (bit n = BGn, 4 = OBJ);
                           default BG1 (checkered background) */
    int wide3d;         /* race: widen the 3D view to the output aspect */
    int anchor_hud;     /* race: anchor engine A OBJ groups to the screen edges */
    int movie_single;   /* show the intro movie alone (its other screen is a static logo) */
    int timer_rows;     /* race: bottom-screen rows from the top that hold the TIME / BEST strip; they
                           are drawn at the top centre of the output (at the overlay's scale) instead
                           of above the minimap. 0 = keep them on the overlay */
    u32 map_cut;        /* race: engine B cut-out layers (bits as map_hide): they still cover the
                           layers behind them but draw nothing. Default BG0, the frame around the
                           map and behind the timer, which on the DS hides the track line (BG2)
                           wherever it scrolls under the timer or outside the map window */
    int map_native;     /* race: draw the minimap natively from the game's minimap state (course
                           map + racer icons at output resolution, race_minimap.c) instead of the
                           DS bottom screen's map rows */
    int map_follow;     /* race, native minimap: 0 = the whole course fitted into the overlay,
                           1 = the DS view (follows the player) */
    float map_icon;     /* race, native minimap: icon size (1 = the DS icon to map proportion) */
} SasrLayoutParams;
extern SasrLayoutParams g_sasr_layout;      /* defaults set here; platforms and mods may change */
/* Copies the player's video settings (sasr/portcfg.h) into g_sasr_layout (video_settings.c);
 * platforms register it as g_sasr_video_apply. */
void sasr_glr_apply_settings(void);
int sasr_glr_layout(void);                  /* layout of the last composited frame */
extern int g_sasr_bloom;            /* bloom_draw.h: strength of the glow in races in percent, 0 = off */
extern int g_sasr_glr_exp;                  /* debug experiments (see gl_renderer.c) */
extern int g_sasr_glr_probe;                /* debug: log composite/3D pixel probes every 600 frames */

#endif
