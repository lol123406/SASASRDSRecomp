/* High fidelity mode for the game's 3D scene: see sasr/fidelity.h for what it does.
 *
 * Reverse engineered (CS3E, Ghidra; names from the Android port's symbols where they exist):
 *
 * Track (STTrack, one global: *0x02114718), loaded by FUN_02032468 from Tracks/<name>/Track.pkg:
 *   +0x054 [32]  "TrackN" chunk instances (tNd display lists), +8 = chunk index N-1
 *   +0x0D4 [32]  "lN" instances or 0: a low-detail stand-in for chunk N (+0x44 = 0x800, section -1)
 *   +0x154       number of sections (= chunks), from the `se` file
 *   +0x158       current section (-1 after load)
 *   +0x15C       u32 vis_mask[nsec] (`se`): bit i set = chunk i visible from section s
 *   props (`PropN`) are entities whose instance +8 = their section (`se` prop table)
 * STTrack::SetVisibleSection = FUN_02033168(track, section), called by the camera update
 * (FUN_02039c84) with the section of the collision triangle under the camera. For each chunk i:
 *   i == section        -> render bin 0, visible byte 1, stand-in hidden
 *   mask bit i set      -> bin 2, visible 1, stand-in hidden
 *   otherwise           -> bin 2, visible 0, stand-in shown (+4 = 1)
 * Visible bytes: scene + 0x2018 + section (32 of them); scene = *0x027E0188.
 *
 * Scene render loop, ITCM FUN_01fff010 (called from the frame tick): builds 5 frustum planes from
 * the projection x camera (FUN_020374d0 -> scene + 0x20A0 + 16*i; plane 0 = depth, 1-4 = sides,
 * normalised), then for each of the 4 bins (enabled bytes scene + 0x2014) and each instance in it:
 *   skip unless inst+4 (shown) and (inst+8 < 0 or visible byte[inst+8]);
 *   vtable slot 5 (FUN_01ffedd4, "bounds"): world centre, radius, draw-distance scale (+0x44,
 *     20.12, 0x1000 = 4000.0 in the >>3 units below); returns 0 when inst+0x2F (cull) is clear;
 *   culled if any plane: dot(plane, centre >> 3) + (radius >> 3) < 0;
 *   culled if depth (plane 0) > scale * 4000.0 (the far cut, `0xFA0000`, folded into code);
 *   vtable slot 2 (FUN_020395e0, "draw", distance = depth << 3).
 * Instances (0x88 bytes, vtable 0x02107408, the only class in the scene): +0x14 LOD table
 * {model, switch distance}[+0x1C], +0x18 current LOD, +0x2E pick LOD by distance (LOD i while the
 * distance < entry i+1's switch distance), +0x44 draw-distance scale; slot 2 also passes "far" to
 * the animation (FUN_020032bc: whole frames only, no interpolation) when distance > 350.0
 * (0x15E000) and +0x44 != 0x1000.
 *
 * Hooks (recomp/overrides.txt): the original code always runs; level 0 changes nothing. Above
 * level 0 only what is drawn changes: the game's logic sees the same state as at level 0 (checked
 * with fixed-RTC race dumps, levels 0 and 1 give the same race). */
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/gx.h"
#include "sasr/gx_interp.h"
#include "sasr/frame_tick.h"
#include "sasr/fidelity.h"
#include "sasr/cheats.h"
#include "sasr/track_registry.h"
#include "sasr/hq_track.h"
#include "sasr/hq_racer.h"
#include "sasr/scene_light.h"
#include "sasr/shiny.h"

#define TRACK_PTR    0x02114718u
#define SCENE_PTR    0x027E0188u
#define SCENE_VIS    0x2018u          /* u8 visible[32] per section */
#define SCENE_PLANES 0x20A0u          /* 5 x {nx, ny, nz, d} */
#define TRK_CHUNK    0x054u
#define TRK_LOW      0x0D4u
#define TRK_NSEC     0x154u
#define SCENE_BINS   0x0004u          /* 4 bins of BIN_MAX instance pointers */
#define SCENE_BINCNT 0x2004u          /* u32 count[4] */
#define SCENE_BINON  0x2014u          /* u8 enabled[4] */
#define BIN_MAX      512u
#define INST_SHOWN   0x04u
#define INST_SLOT    0x0Cu            /* s16 index in its bin */
#define INST_BIN     0x0Fu
#define INST_LODTAB  0x14u
#define INST_LOD     0x18u
#define INST_NLOD    0x1Cu
#define INST_LODPICK 0x2Eu
#define INST_DSCALE  0x44u

void O_02039C84(Cpu *c);
void O_01FFEDD4(Cpu *c);
void O_020395E0(Cpu *c);
void O_01FFF010(Cpu *c);

SasrFidelity g_sasr_fidelity = { 0, 0, 4096, 4096, 1 };
int g_sasr_fidelity_log;
static int s_level;

int sasr_fidelity_set(int level)
{
    static const SasrFidelity presets[2] = {
        { 0, 0, 4096, 4096, 1 },
        /* High fidelity: whole track, LOD 0, spheres +25%, draw distances x16, geometry budget x3.
         * Measured (Turbine Loop GP, -fidlog): track chunks have scale 1.0 (cut = the projection's
         * far plane, 4000 in >>3 units) and are only hidden by sections; item boxes, boost pads and
         * props 0.05-0.12 (cut 1600-3800 world units, popping in several times a frame) while the
         * track is drawn out to ~9300; x16 puts every object class past
         * the farthest track piece (up to 16000; x4 still cut item boxes and props at 9000-9600). Racers switch
         * LOD at 90 and 290 world units. Peak lists at this level (DS: 1600-1900 polygons):
         * Icicle Valley 2461, Shibuya 2595, Treetops 3532 polygons / 9406 vertices -> x3 leaves
         * room for the tracks not measured (unused capacity costs no memory: BSS). */
        { 1, 1, 5120, 65536, 3 },
    };
    if (level < 0) level = 0;
    if (level > 1) level = 1;
    g_sasr_fidelity = presets[level];
    if (level != s_level) SLOG_I("fidelity: level %d", level);
    s_level = level;
    return level;
}

int sasr_fidelity_level(void) { return s_level; }

/* ------------------------------------------------------------------ track sections */
/* Every section is shown only while the scene is drawn: the camera update inside the render loop
 * sets the DS section state (SetVisibleSection), then all sections are made visible and the
 * stand-ins hidden (and the draw order fixed), and after the loop the DS state is put back. Game logic outside the render
 * loop keeps seeing the DS state: props in hidden sections hold their animation there
 * (FUN_0201f654), and that must not change with the fidelity level (it would change the race). */
static int s_in_render, s_saved;
static u8 s_vis_save[32], s_low_save[32];
static u32 s_save_trk, s_save_scene;
static s32 s_save_n;

static void sections_show_all(void)
{
    u32 trk = rd32(TRACK_PTR), scene = rd32(SCENE_PTR);
    if (!trk || !scene) return;
    s32 n = (s32)rd32(trk + TRK_NSEC);
    if (n <= 0) return;
    if (n > 32) n = 32;
    if (!s_saved) {
        for (s32 i = 0; i < n; i++) {
            u32 low = rd32(trk + TRK_LOW + 4u * (u32)i);
            s_vis_save[i] = (u8)rd8(scene + SCENE_VIS + (u32)i);
            s_low_save[i] = low ? (u8)rd8(low + INST_SHOWN) : 0;
        }
        s_saved = 1; s_save_trk = trk; s_save_scene = scene; s_save_n = n;
    }
    for (s32 i = 0; i < n; i++) {
        u32 low = rd32(trk + TRK_LOW + 4u * (u32)i);
        wr8(scene + SCENE_VIS + (u32)i, 1);
        if (low) wr8(low + INST_SHOWN, 0);
    }
}

/* Draw order. The DS draws the camera section's chunk first (bin 0), then the racers, the props
 * (bin 1), and the other chunks last (bin 2, in an order its swap-removes keep changing). That is
 * harmless there: only sections made to be seen together are drawn. With all of them shown,
 * neighbouring chunks hold the same wall twice with different baked shading, and the first one drawn
 * wins, so walls changed tint at section changes (user report 2026-12-22, Treetops). So every chunk
 * is drawn first, in index order, whatever the section: they move to the end of bin 0 (the loop
 * walks a bin from its end). Everything else keeps its place: props and mist need theirs, and
 * attached parts (boost flames) use their racer's pose from the same frame. The game's lists are put
 * back afterwards. */
static u32 s_ord_old[2][BIN_MAX], s_ord_n[2], s_ord_scene, s_ord_new_n[2];

static void bin_write(u32 scene, u32 bin, const u32 *v, u32 n)
{
    for (u32 i = 0; i < n; i++) {
        wr32(scene + SCENE_BINS + bin * 4u * BIN_MAX + 4u * i, v[i]);
        wr16(v[i] + INST_SLOT, (u16)i);
        wr8(v[i] + INST_BIN, (u8)bin);
    }
    wr32(scene + SCENE_BINCNT + 4u * bin, n);
}

static void order_fix(void)
{
    u32 trk = rd32(TRACK_PTR), scene = rd32(SCENE_PTR);
    if (!trk || !scene || s_ord_scene || !rd8(scene + SCENE_BINON) || !rd8(scene + SCENE_BINON + 2)) return;
    s32 nsec = (s32)rd32(trk + TRK_NSEC);
    if (nsec <= 0 || nsec > 32) return;
    static u32 keep[2][BIN_MAX];
    u32 chunk[32], nk[2] = { 0, 0 }, found[32] = { 0 };
    for (s32 k = 0; k < nsec; k++) chunk[k] = rd32(trk + TRK_CHUNK + 4u * (u32)k);
    for (u32 b = 0; b < 2; b++) {
        u32 n = s_ord_n[b] = rd32(scene + SCENE_BINCNT + 8u * b);
        if (n > BIN_MAX) return;
        for (u32 i = 0; i < n; i++) {
            u32 inst = s_ord_old[b][i] = rd32(scene + SCENE_BINS + b * 8u * BIN_MAX + 4u * i);
            s32 k = 0;
            while (k < nsec && chunk[k] != inst) k++;
            if (k < nsec) found[k] = 1;
            else keep[b][nk[b]++] = inst;
        }
    }
    if (nk[0] + (u32)nsec > BIN_MAX) return;
    for (s32 k = nsec - 1; k >= 0; k--) if (found[k]) keep[0][nk[0]++] = chunk[k];
    for (u32 b = 0; b < 2; b++) bin_write(scene, 2u * b, keep[b], s_ord_new_n[b] = nk[b]);
    s_ord_scene = scene;
}

static void order_restore(void)
{
    u32 scene = s_ord_scene;
    s_ord_scene = 0;
    if (!scene || rd32(SCENE_PTR) != scene) return;
    /* An instance added or removed while drawing (not seen to happen): the lists as they are now
     * are valid too, so they stay. */
    for (u32 b = 0; b < 2; b++) if (rd32(scene + SCENE_BINCNT + 8u * b) != s_ord_new_n[b]) return;
    for (u32 b = 0; b < 2; b++) bin_write(scene, 2u * b, s_ord_old[b], s_ord_n[b]);
}

static void sections_restore(void)
{
    if (!s_saved) return;
    s_saved = 0;
    if (rd32(TRACK_PTR) != s_save_trk || rd32(SCENE_PTR) != s_save_scene) return;   /* track went away */
    for (s32 i = 0; i < s_save_n; i++) {
        u32 low = rd32(s_save_trk + TRK_LOW + 4u * (u32)i);
        wr8(s_save_scene + SCENE_VIS + (u32)i, s_vis_save[i]);
        if (low) wr8(low + INST_SHOWN, s_low_save[i]);
    }
}

/* Camera update (FUN_02039c84, called by the render loop before it draws): ends with
 * SetVisibleSection for the camera's section. */
void hle_camera_update(Cpu *c)
{
    if (s_in_render) sasr_cheats_camera(c, 0);
    O_02039C84(c);
    if (s_in_render) sasr_cheats_camera(c, 1);
    if (s_in_render && g_sasr_fidelity.all_sections) { sections_show_all(); order_fix(); }
}

/* ------------------------------------------------------------------ culling statistics (debug) */
typedef struct {
    s32 scale; u8 nlod, pick, has_sec, used;
    u32 n, frus, dist;
    s32 rmin, rmax, dmax;
    s32 lodd[3];
} Cls;
static Cls s_cls[32];
static u32 s_frames, s_inst_frame, s_inst_max;

static s32 plane_dot(u32 p, s32 x, s32 y, s32 z)
{
    s64 v = (s64)(s32)rd32(p) * x + (s64)(s32)rd32(p + 4) * y + (s64)(s32)rd32(p + 8) * z;
    return (s32)(v >> 12) + (s32)rd32(p + 12);
}

static void stat_instance(u32 inst, u32 pc, s32 r, s32 scale)
{
    s32 cx = (s32)rd32(pc) >> 3, cy = (s32)rd32(pc + 4) >> 3, cz = (s32)rd32(pc + 8) >> 3;
    u32 planes = rd32(SCENE_PTR) + SCENE_PLANES;
    int frus = 0;
    s32 depth = 0;
    for (int i = 4; i >= 0; i--) {
        s32 d = plane_dot(planes + 16u * (u32)i, cx, cy, cz);
        if (d + (r >> 3) < 0) { frus = 1; break; }
        depth = d;
    }
    s32 thr = (s32)(((s64)scale * 0xFA0000 + 0x800) >> 12);
    int dist = !frus && depth > thr;
    u8 nlod = (u8)rd32(inst + INST_NLOD), pick = (u8)rd8(inst + INST_LODPICK), sec = (s32)rd32(inst + 8) >= 0;
    Cls *k = NULL;
    for (int i = 0; i < 32; i++) {
        Cls *e = &s_cls[i];
        if (e->used && e->scale == scale && e->nlod == nlod && e->pick == pick && e->has_sec == sec) { k = e; break; }
        if (!e->used) {
            k = e; e->used = 1; e->scale = scale; e->nlod = nlod; e->pick = pick; e->has_sec = sec;
            e->rmin = 0x7FFFFFFF; e->rmax = 0;
            for (int j = 0; j < 3 && j < nlod; j++) e->lodd[j] = (s32)rd32(rd32(inst + INST_LODTAB) + 8u * (u32)j + 4u);
            break;
        }
    }
    if (!k) return;
    k->n++; k->frus += (u32)frus; k->dist += (u32)dist;
    if (r < k->rmin) k->rmin = r;
    if (r > k->rmax) k->rmax = r;
    if (!frus && !dist && depth > k->dmax) k->dmax = depth;
}

static void stat_report(void)
{
    u32 f = s_frames ? s_frames : 1;
    SLOG_I("fidelity: scene over %u frames (level %d): <= %u instances/frame; gx budget x%d, peak list %u polygons %u vertices",
           s_frames, s_level, s_inst_max, g_sasr_gx_budget, g_sasr_gx_peak[0], g_sasr_gx_peak[1]);
    g_sasr_gx_peak[0] = g_sasr_gx_peak[1] = 0;
    for (int i = 0; i < 32 && s_cls[i].used; i++) {
        const Cls *k = &s_cls[i];
        SLOG_I("  scale %5.3f (cut %7.0f) lods %u%s %s: %5.1f/frame, frustum-culled %5.1f, distance-culled %5.1f, "
               "radius %.1f..%.1f, max drawn depth %.0f, lod switch %.0f %.0f %.0f",
               k->scale / 4096.0, k->scale / 4096.0 * 4000.0 * 8.0, k->nlod, k->pick ? " (by distance)" : "",
               k->has_sec ? "sectioned" : "always", k->n / (double)f, k->frus / (double)f, k->dist / (double)f,
               k->rmin / 4096.0, k->rmax / 4096.0, k->dmax / 4096.0 * 8.0,
               k->lodd[0] / 4096.0, k->lodd[1] / 4096.0, k->lodd[2] / 4096.0);
    }
    memset(s_cls, 0, sizeof s_cls);
    s_frames = 0; s_inst_max = 0;
}

/* ------------------------------------------------------------------ scene render loop */
/* The geometry budget follows the mode (applied by gx at the next list). Track expansions get their
 * own at every level: their geometry was not made to fit the DS's 2048 polygons (an M&M track is
 * drawn whole, like M&M does), and dropped polygons are the scene's last ones. */
static void set_budget(void)
{
    g_sasr_gx_budget = sasr_track_expansion_selected() ? SASR_GX_XP_BUDGET : g_sasr_fidelity.geom_budget;
}

void hle_scene_render(Cpu *c)
{
    /* Above level 0 the loop draws more than the DS would; it runs without costing emulated time,
     * else the game's frame-time measurement (frame tick 0x02016788: > 15000 us twice -> 2 logic
     * steps per frame) could see it, drop to 30 Hz logic and change the race. Level 0 keeps the
     * DS timing. */
    if (sasr_tick_skip_scene(c)) return;        /* 30 fps: this tick has no picture */
    c->r[1] += sasr_tick_owed_steps();
    const SasrFidelity *f = &g_sasr_fidelity;
    int extra = f->all_sections || f->max_lod || f->radius_grow != 4096 || f->draw_dist != 4096;
    s_inst_frame = 0;
    set_budget();
    sasr_gx_budget_raise();     /* this frame's list began at the last swap, before the budget was set */
    if (extra) g_sasr_time_frozen++;
    s_in_render = 1;
    sasr_hqtrack_scene_begin();
    sasr_hqracer_scene_begin();
    sasr_light_scene_begin();
    sasr_shiny_scene_begin();
    O_01FFF010(c);
    s_in_render = 0;
    sasr_light_scene_end();
    sasr_shiny_scene_end();
    order_restore();
    sections_restore();
    if (extra) g_sasr_time_frozen--;
    if (g_sasr_fidelity_log > 0) {
        if (s_inst_frame > s_inst_max) s_inst_max = s_inst_frame;
        if (++s_frames >= (u32)g_sasr_fidelity_log) stat_report();
    }
    set_budget();
}

/* Instance vtable slot 5: (inst, VecFx32 *centre, fx32 *radius, fx32 *dist_scale) -> cull test? */
void hle_inst_bounds(Cpu *c)
{
    u32 inst = c->r[0], pc = c->r[1], pr = c->r[2], ps = c->r[3];
    O_01FFEDD4(c);
    /* Only the render loop's calls: game logic calls this too (a grown radius there changed the
     * race in a fixed-RTC A/B). */
    if (!c->r[0] || !s_in_render) return;
    s32 rg = g_sasr_fidelity.radius_grow, dd = g_sasr_fidelity.draw_dist;
    if (rg != 4096) {
        s32 r = (s32)rd32(pr);
        wr32(pr, (u32)(s32)(((s64)r * rg) >> 12));
    }
    if (dd != 4096) {
        /* scale x 4000.0 is formed in 64 bits and compared as fx32: keep it below 2^31. */
        s64 s = ((s64)(s32)rd32(ps) * dd) >> 12;
        if (s > 0x8000) s = 0x8000;
        wr32(ps, (u32)(s32)s);
    }
    if (g_sasr_fidelity_log > 0) { s_inst_frame++; stat_instance(inst, pc, (s32)rd32(pr), (s32)rd32(ps)); }
}

/* Instance vtable slot 2: draw(inst, ?, distance, ?) */
static void inst_draw_tagged(Cpu *c)
{
    sasr_track_anim(c->r[0]);
    /* HQ tracks: the DS chunks and the props the APK model contains still draw (same GX state for
     * the game), tagged for the renderer. */
    if (!s_in_render) { O_020395E0(c); return; }
    u32 inst = c->r[0];
    u8 tag = (u8)(sasr_hqtrack_inst_begin(inst) | sasr_light_inst_begin(inst));
    u8 old = g_sasr_gx_tag;
    g_sasr_gx_tag = (u8)(old | tag);
    int racer = sasr_hqracer_inst_begin(inst), mesh = sasr_shiny_inst_begin(inst);
    O_020395E0(c);
    g_sasr_gx_tag = old;
    if (mesh) sasr_shiny_mesh_end(inst);
    if (racer) sasr_hqracer_inst_end(c, inst);
    sasr_hqtrack_inst_end();
    sasr_light_inst_end(inst);
    sasr_shiny_inst_end(inst);
}

void hle_inst_draw(Cpu *c)
{
    u32 inst = c->r[0];
    if (g_sasr_interp && s_in_render) { sasr_interp_camera(); sasr_interp_key(inst); }
    if (!g_sasr_fidelity.max_lod || !s_in_render) { inst_draw_tagged(c); if (g_sasr_interp) sasr_interp_key(0); return; }
    u32 pick = rd8(inst + INST_LODPICK), scale = rd32(inst + INST_DSCALE);
    if (pick) { wr32(inst + INST_LOD, 0); wr8(inst + INST_LODPICK, 0); }
    wr32(inst + INST_DSCALE, 0x1000u);   /* no "far" animation snapping */
    inst_draw_tagged(c);
    if (pick) wr8(inst + INST_LODPICK, pick);
    wr32(inst + INST_DSCALE, scale);
    if (g_sasr_interp) sasr_interp_key(0);
}
