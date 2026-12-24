/* HQ tracks, game side (sasr/hq_track.h).
 *
 * Track structure (see hle/fidelity.c): STTrack at *0x02114718, chunk instances +0x54[32] (tNd
 * display lists), low-detail stand-ins +0xD4[32], section count +0x154. Camera: NNS G3D global
 * state (NNS_G3dGlb at 0x027E009C: +8 projection, +0x54 camera matrix MtxFx43), which maps world
 * positions >> 3 (the game's GX units: the scene loop culls in them too) to view space. */
#include <string.h>
#include <math.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif
#include <stdio.h>
#include "sasr/runtime.h"
#include "sasr/gx.h"
#include "sasr/hq.h"
#include "sasr/apk.h"
#include "sasr/romfs.h"
#include "sasr/hq_track.h"

#define TRACK_PTR   0x02114718u
#define TRK_CHUNK   0x054u
#define TRK_LOW     0x0D4u
#define TRK_NSEC    0x154u
#define STEP_COUNT  0x021141E8u      /* logic steps run (frame tick 0x02016788: [0x021141D4 + 0x14]++) */
#define RACE_PTR    0x027E006Cu      /* race object: +0x78C != 0 = paused (or a hint box up) */
#define RACE_PAUSED 0x78Cu
#define RACE_SKY    8u               /* the owner of the sky dome's instance is the race object + this */
#define NNS_GLB_CAM 0x027E00F0u      /* NNS_G3dGlb camera matrix (MtxFx43, glb + 0x54; checked: unit rows,
                                       camera ~300 units behind the start line in BH_easy) */

/* DS track folder -> APK model (docs/APK_FOREST_FORMAT.md; matched by nav points + geometry).
 * HOTD_hard takes the APK's own _low model: Sumo reshaped the full model's course (its road, nav line
 * and collision climb an 86 unit hill between the start line and the stairs, flat on the DS), so the
 * DS cars drive under it. The _low model keeps the DS layout. HOTD_Medium likewise (road up to 40
 * units off the DS one), and SDA_easy (its piano road buries the car). */
static const struct { const char *ds, *apk; } k_map[] = {
    { "BH_easy", "billyhatcher_iciclevalley" },       { "BH_Hard", "billyhatcher_lavalair" },
    { "CP_Hard", "casinopark_bingoparty" },           { "ff_easy", "finalfortress_turbineloop" },
    { "FF_hard", "finalfortress_thunderdeck" },       { "HOTD_Medium", "houseofthedead_sewerscrapes_low" },
    { "HOTD_hard", "houseofthedead_deadlyroute_low" }, { "JSRF_easy", "jetsetradio_shibuyadowntown" },
    { "JSRF_hard", "jetsetradio_highwayzero" },       { "SDA_easy", "samba_sunshinetour_low" },
    { "SDA_medium", "samba_jumpparade" },             { "SDA_hard", "samba_rockycoaster" },
    { "SSH_easy", "seasidehill_oceanruin" },          { "SSH_medium", "seasidehill_whalelagoon" },
    { "SMB_easy", "supermonkeyball_treetops" },       { "SMB_hard", "supermonkeyball_monkeytarget" },
    { "HOTD_arena", "arena_houseofthedead" },         { "SeasideHill_arena", "arena_seasidehill" },
    { "Monkey_Arena", "arena_supermonkeyball" },
};

static char s_dir[32];                  /* DS track folder last read */
static char s_loaded_dir[32];           /* folder s_model belongs to ("" = none tried) */
static SasrForestModel *s_model;        /* game thread owns this reference */
static volatile u32 s_model_gen;
static int s_marker_done;
static u32 s_scene;                     /* scenes drawn (prop retry spacing) */
static u32 s_apk_gen;
static int s_volume;                    /* visibility volume the camera was last in, -1 = none yet */
static u32 s_anim_ticks, s_last_step;   /* APK tree animation clock */

static int ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return *a == *b;
}

const char *sasr_hqtrack_apk_name(const char *ds_dir)
{
    for (size_t i = 0; i < sizeof k_map / sizeof k_map[0]; i++) if (ieq(ds_dir, k_map[i].ds)) return k_map[i].apk;
    return NULL;
}

/* Ocean Ruin's loop: Sumo's stands up to 167 units inside the DS one, with either model (the car drove through rock and
 * under a see-through road). Points of the APK's own racing line {x, y, z} and the way from there to the DS line {y, z}:
 * all that stands around the loop moves along, less the farther away. */
static const float k_loop[][5] = {
    { 1915, -1359, 7085, 0, -0 }, { 1891, -1304, 6905, 3, 1 }, { 1870, -1216, 6737, -3, -3 }, { 1848, -1116, 6577, -15, -12 },
    { 1823, -995, 6432, -24, -26 }, { 1802, -847, 6314, -33, -48 }, { 1784, -684, 6217, -40, -78 }, { 1760, -511, 6141, -33, -108 },
    { 1743, -325, 6104, -17, -137 }, { 1726, -136, 6095, -1, -163 }, { 1715, 54, 6103, 19, -165 }, { 1703, 241, 6138, 40, -145 },
    { 1662, 415, 6204, 61, -130 }, { 1639, 583, 6290, 69, -105 }, { 1618, 733, 6405, 63, -71 }, { 1598, 870, 6535, 30, -25 },
    { 1577, 984, 6686, -3, 4 }, { 1560, 1068, 6856, -27, 13 }, { 1544, 1130, 7035, -47, 15 }, { 1525, 1172, 7220, -63, 10 },
    { 1513, 1178, 7410, -65, -2 }, { 1518, 1161, 7600, -65, -10 }, { 1481, 1122, 7782, -59, -17 }, { 1466, 1046, 7956, -30, -14 },
    { 1448, 954, 8122, -8, -5 }, { 1450, 838, 8273, -1, -1 }, { 1446, 701, 8405, -0, -0 },
};
#define LOOP_N    ((int)(sizeof k_loop / sizeof k_loop[0]))
#define LOOP_NEAR 500.0f                /* moves all the way; */
#define LOOP_FAR  1100.0f               /* not at all */
#define LOOP_BIG  21000.0f              /* sea, sky and ground (radius) stay */

static void bend_loop(SasrForestModel *m)
{
    for (int i = 0; i < m->nprim; i++) {
        SasrFoPrim *P = &m->prim[i];
        if (P->node >= 0 || P->radius > LOOP_BIG) continue;
        float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f }, r = 0.0f;
        int moved = 0;
        for (u32 v = P->vfirst; v < P->vfirst + P->nvtx; v++) {
            float *p = &m->vtx[v].x, best = LOOP_FAR * LOOP_FAR, dy = 0.0f, dz = 0.0f;
            for (int s = 0; s + 1 < LOOP_N; s++) {
                const float *a = k_loop[s], *b = k_loop[s + 1];
                float u[3], w[3], uu = 0.0f, wu = 0.0f, d2 = 0.0f;
                for (int k = 0; k < 3; k++) { u[k] = b[k] - a[k]; w[k] = p[k] - a[k]; uu += u[k] * u[k]; wu += w[k] * u[k]; }
                float f = fmaxf(0.0f, fminf(1.0f, wu / uu));
                for (int k = 0; k < 3; k++) d2 += (w[k] - f * u[k]) * (w[k] - f * u[k]);
                if (d2 >= best) continue;
                best = d2; dy = a[3] + f * (b[3] - a[3]); dz = a[4] + f * (b[4] - a[4]);
            }
            float k = fmaxf(0.0f, fminf(1.0f, (LOOP_FAR - sqrtf(best)) / (LOOP_FAR - LOOP_NEAR)));
            k = k * k * (3.0f - 2.0f * k);
            if (k > 0.0f) { p[1] += k * dy; p[2] += k * dz; moved = 1; }
            for (int c = 0; c < 3; c++) { lo[c] = fminf(lo[c], p[c]); hi[c] = fmaxf(hi[c], p[c]); }
        }
        if (!moved) continue;
        for (int c = 0; c < 3; c++) { P->centre[c] = 0.5f * (lo[c] + hi[c]); r += 0.25f * (hi[c] - lo[c]) * (hi[c] - lo[c]); }
        P->radius = sqrtf(r);
    }
}

static int s_sky;                       /* the model has a sky of its own (Highway Zero has none) */

static int has_sky(const SasrForestModel *m)
{
    for (int i = 0; i < m->nprim; i++) {
        const SasrFoPrim *P = &m->prim[i];
        float lo = 1e30f, hi = -1e30f;
        if (P->radius < 10000.0f || P->mode >= SASR_FO_MULTIPLY) continue;
        for (u32 v = P->vfirst; v < P->vfirst + P->nvtx; v++) { lo = fminf(lo, m->vtx[v].y); hi = fmaxf(hi, m->vtx[v].y); }
        if (hi > 4000.0f && hi - lo > 0.2f * P->radius) return 1;
    }
    return 0;
}

static void set_model(SasrForestModel *m)
{
    s_sky = m && has_sky(m);
    SasrForestModel *old = s_model;
    __atomic_store_n(&s_model, m, __ATOMIC_RELEASE);
    __atomic_store_n(&s_model_gen, m ? m->gen : 0, __ATOMIC_RELEASE);
    sasr_forest_release(old);
    s_volume = -1;
    s_anim_ticks = 0;                   /* the APK starts the track animators at load (VisManager::CreateInstances) */
    s_last_step = rd32(STEP_COUNT);
}

/* Loads (or drops) the model for the folder last read, when the class is in use. */
static void sync_model(void)
{
    if (sasr_apk_generation() != s_apk_gen) { s_apk_gen = sasr_apk_generation(); s_loaded_dir[0] = 0; set_model(NULL); }
    if (!sasr_hq_active(SASR_HQ_TRACKS) || !s_dir[0]) return;
    if (!strcmp(s_dir, s_loaded_dir)) return;
    snprintf(s_loaded_dir, sizeof s_loaded_dir, "%s", s_dir);
    const char *name = sasr_hqtrack_apk_name(s_dir);
    SasrForestModel *m = NULL;
    if (name) {
        char base[96];
        snprintf(base, sizeof base, "tracks/%s", name);
        m = sasr_forest_load_apk(base);
        if (m && ieq(s_dir, "SSH_easy")) bend_loop(m);
    }
    SLOG_I("hq tracks: %s -> %s%s", s_dir, name ? name : "(no APK model: DS track)", name && !m ? " (load failed: DS track)" : "");
    set_model(m);
}

static void on_read(const char *path)
{
    if (strncmp(path, "/Tracks/", 8)) return;
    const char *dir = path + 8, *slash = strchr(dir, '/');
    if (!slash || (size_t)(slash - dir) >= sizeof s_dir) return;
    char d[32];
    memcpy(d, dir, (size_t)(slash - dir));
    d[slash - dir] = 0;
    if (ieq(d, "Common")) return;
    if (strcmp(d, s_dir)) {
        snprintf(s_dir, sizeof s_dir, "%s", d);
        sync_model();
    }
}

void sasr_hqtrack_init(void)
{
    sasr_romfs_add_listener(on_read);
}

void sasr_hqtrack_scene_begin(void)
{
    s_marker_done = 0;
    s_scene++;
    /* Tree animations advance one frame per logic step run while the race is not paused, as the
     * APK passes the unpaused update count to STTrack::PreRenderTrack -> VisManager::UpdateInstances. */
    u32 step = rd32(STEP_COUNT), d = step - s_last_step, race = rd32(RACE_PTR);
    s_last_step = step;
    if (d <= 8 && !(race && rd8(race + RACE_PAUSED))) s_anim_ticks += d;
}

/* ------------------------------------------------------------------ instance classes */
/* Instance +0x20 points 4 bytes into its owner object (the owner's transform), so the owner's
 * class tells what an instance is: STTrack owns the chunks, stand-ins and the distant scenery;
 * props (PropN, sectioned by the `se` prop table) are owned by objects of vtable 0x02104788.
 * Gameplay objects (boost pads 0x021035e0, pickups 0x0210592c, traps, ...) are never replaced:
 * the APK draws those as entities of their own. */
#define INST_OWNER  0x20u
#define INST_LODTAB 0x14u
#define VT_PROP     0x02104788u

enum { K_OTHER, K_CHUNK, K_PROP };

static int inst_kind(u32 inst, u32 *owner)
{
    u32 trk = rd32(TRACK_PTR);
    if (!trk || !inst) return K_OTHER;
    s32 n = (s32)rd32(trk + TRK_NSEC);
    if (n > 32) n = 32;
    for (s32 i = 0; i < n; i++)
        if (rd32(trk + TRK_CHUNK + 4u * (u32)i) == inst || rd32(trk + TRK_LOW + 4u * (u32)i) == inst) return K_CHUNK;
    u32 ow = rd32(inst + INST_OWNER) - 4u;
    *owner = ow;
    if (!sasr_is_ram(ow)) return K_OTHER;
    if (ow == trk || rd32(ow) == VT_PROP) return K_PROP;
    return K_OTHER;
}

/* ------------------------------------------------------------------ prop coverage */
/* A prop is replaced when the APK model contains it. The APK course is the DS layout remade at a
 * higher detail (same world units), so a prop it contains sits where the DS one does; one it
 * lacks, or draws as a separate entity, has nothing there. Measured once per prop, at its first
 * draw, from its vertices in world space:
 *  - solid props (meshes): most vertices within COVER_TOL of the APK surfaces;
 *  - cutout props (see-through texels: billboards, crossed-quad trees, banners): the DS turns
 *    billboards to the camera and the remake moved some by a few dozen units, so these match the
 *    APK's blended/alpha-tested geometry by height and distance from the prop's centre (any yaw),
 *    within a quarter of the prop's size;
 *  - DS props named like an APK branch (the DS hashes its model node names with STHash; the APK
 *    kept many props under the same name: SNOWY1-4, DS_BALL1-10, ring1-20, chand1-6, ...);
 *  - animated props the remake modelled anew (Turbine Loop's robot arms and Eggman hologram, Lava
 *    Lair's jaw): on the APK's static surfaces or inside the boxes its animated objects sweep
 *    (SasrFoObject.slo/shi, from the tree animations);
 *  - the track's distant scenery, and props bigger than a course (sky): replaced when the APK
 *    model has a backdrop of its own (a primitive at least a quarter of their size: sky dome,
 *    mountain ring).
 * Checked on Icicle Valley: the snowmen (SNOWY1-4 in both), trees, start banner, waterfall spray
 * and the far mountains are in the APK model. */
#define PROP_MAX     256
#define CAP_VERTS    2048
#define COVER_PTS    160
#define COVER_TOL    4.0f       /* world units: DS low-poly vertices vs the APK surface */
#define COVER_REL    0.25f      /* cutout props: tolerance, fraction of the prop's size, */
#define COVER_REL_MAX 96.0f     /* at most this (world units) */
#define COVER_NEED   0.45f      /* fraction of vertices matched (wrong-model tests: at most 8%) */
#define MOVING_PAD   16.0f      /* world units around an animated APK object's swept box */
#define MOVING_NEED  0.60f      /* points on the APK surface or in such a box (true duplicates 0.62-0.99, wrong-model tests at most 0.20) */
#define MOVING_MIN   0.25f      /* of which at least this many in the boxes */
#define OBJECT_NEED  0.35f      /* animated props: box overlap with the APK objects there (wrong-model tests: at most 0.30) */
#define BACKDROP_SIZE 20000.0f  /* world units: DS courses span 9000-15000 */

/* state: 1 kept, 2 replaced. A kept prop is measured again a few times (animated props: another
 * pose may match), at least PROP_RETRY scenes apart. */
#define PROP_TRIES   4
#define PROP_RETRY   45
typedef struct { u32 inst, owner, model; u8 state, tries; u32 next; } PropState;
static PropState s_props[PROP_MAX];
static int s_nprops;
static u32 s_props_gen;
static float s_cap[CAP_VERTS * 3];
static float s_pts[COVER_PTS][3];
static u8 s_hit[COVER_PTS];             /* cover_surface: points on the APK surface */
static int s_cur_kind;
static PropState s_cur;
static u32 s_cur_poly;
static int s_cur_idx;                   /* s_props entry being measured again, -1 = new */

static PropState *prop_find(u32 inst, u32 owner, u32 model)
{
    for (int i = 0; i < s_nprops; i++)
        if (s_props[i].inst == inst && s_props[i].owner == owner && s_props[i].model == model) return &s_props[i];
    return NULL;
}

static void inv3(const float m[9], float r[9])
{
    float a = m[0], b = m[1], c = m[2], d = m[3], e = m[4], f = m[5], g = m[6], h = m[7], k = m[8];
    float A = e * k - f * h, B = -(d * k - f * g), C = d * h - e * g;
    float det = a * A + b * B + c * C;
    float id = det != 0.0f ? 1.0f / det : 0.0f;
    r[0] = A * id; r[1] = -(b * k - c * h) * id; r[2] = (b * f - c * e) * id;
    r[3] = B * id; r[4] = (a * k - c * g) * id;  r[5] = -(a * f - c * d) * id;
    r[6] = C * id; r[7] = -(a * h - b * g) * id; r[8] = (a * e - b * d) * id;
}

/* Squared distance from p to triangle abc (closest point, Ericson 5.1.5). */
static float tri_dist2(const float p[3], const float a[3], const float b[3], const float c[3])
{
    float ab[3], ac[3], ap[3], q[3];
    for (int i = 0; i < 3; i++) { ab[i] = b[i] - a[i]; ac[i] = c[i] - a[i]; ap[i] = p[i] - a[i]; }
    float d1 = ab[0] * ap[0] + ab[1] * ap[1] + ab[2] * ap[2], d2 = ac[0] * ap[0] + ac[1] * ap[1] + ac[2] * ap[2];
    if (d1 <= 0 && d2 <= 0) { for (int i = 0; i < 3; i++) q[i] = a[i]; goto done; }
    float bp[3] = { p[0] - b[0], p[1] - b[1], p[2] - b[2] };
    float d3 = ab[0] * bp[0] + ab[1] * bp[1] + ab[2] * bp[2];
    float d4 = ac[0] * bp[0] + ac[1] * bp[1] + ac[2] * bp[2];
    if (d3 >= 0 && d4 <= d3) { for (int i = 0; i < 3; i++) q[i] = b[i]; goto done; }
    float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) { float v = d1 / (d1 - d3); for (int i = 0; i < 3; i++) q[i] = a[i] + v * ab[i]; goto done; }
    float cp[3] = { p[0] - c[0], p[1] - c[1], p[2] - c[2] };
    float d5 = ab[0] * cp[0] + ab[1] * cp[1] + ab[2] * cp[2], d6 = ac[0] * cp[0] + ac[1] * cp[1] + ac[2] * cp[2];
    if (d6 >= 0 && d5 <= d6) { for (int i = 0; i < 3; i++) q[i] = c[i]; goto done; }
    float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) { float w = d2 / (d2 - d6); for (int i = 0; i < 3; i++) q[i] = a[i] + w * ac[i]; goto done; }
    float va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) {
        float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        for (int i = 0; i < 3; i++) q[i] = b[i] + w * (c[i] - b[i]);
        goto done;
    }
    {
        float den = 1.0f / (va + vb + vc), v = vb * den, w = vc * den;
        for (int i = 0; i < 3; i++) q[i] = a[i] + ab[i] * v + ac[i] * w;
    }
done:
    { float dx = p[0] - q[0], dy = p[1] - q[1], dz = p[2] - q[2]; return dx * dx + dy * dy + dz * dz; }
}

typedef struct { int n; float lo[3], hi[3], c[3], extent; } PtSet;

/* Up to COVER_PTS of the captured vertices (view space) -> world space, with bounds and centroid. */
static void world_points(const float *cap, int n, PtSet *S)
{
    /* view = world * R + T (camera, world / 8 folded into R) -> world = (view - T) * R^-1 */
    float R[9], Ri[9], T[3];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) R[r * 3 + c] = (float)(s32)rd32(NNS_GLB_CAM + 4u * (u32)(r * 3 + c)) / 4096.0f / 8.0f;
    for (int c = 0; c < 3; c++) T[c] = (float)(s32)rd32(NNS_GLB_CAM + 4u * (u32)(9 + c)) / 4096.0f;
    inv3(R, Ri);
    int m = n < COVER_PTS ? n : COVER_PTS;
    memset(S, 0, sizeof *S);
    for (int c = 0; c < 3; c++) { S->lo[c] = 1e30f; S->hi[c] = -1e30f; }
    for (int k = 0; k < m; k++) {
        const float *v = cap + 3 * (int)((s64)k * n / m);
        float d[3] = { v[0] - T[0], v[1] - T[1], v[2] - T[2] };
        for (int c = 0; c < 3; c++) {
            float w = d[0] * Ri[c] + d[1] * Ri[3 + c] + d[2] * Ri[6 + c];
            s_pts[k][c] = w;
            S->c[c] += w;
            if (w < S->lo[c]) S->lo[c] = w;
            if (w > S->hi[c]) S->hi[c] = w;
        }
    }
    S->n = m;
    for (int c = 0; c < 3; c++) {
        S->c[c] /= (float)(m ? m : 1);
        if (S->hi[c] - S->lo[c] > S->extent) S->extent = S->hi[c] - S->lo[c];
    }
}

static int prim_skip(const SasrFoPrim *P, const float lo[3], const float hi[3], float pad)
{
    if (P->lod >= 0 && P->lod_entry != 0) return 1;      /* nearest detail only */
    for (int c = 0; c < 3; c++)
        if (P->centre[c] + P->radius < lo[c] - pad || P->centre[c] - P->radius > hi[c] + pad) return 1;
    return 0;
}

/* Solid: fraction of the points within COVER_TOL of the model's triangles. */
static float cover_surface(const SasrForestModel *m, const PtSet *S)
{
    const float tol = COVER_TOL, tol2 = tol * tol;
    u8 *hit = s_hit;
    memset(hit, 0, sizeof s_hit);
    int nhit = 0;
    for (int pi = 0; pi < m->nprim && nhit < S->n; pi++) {
        const SasrFoPrim *P = &m->prim[pi];
        if (prim_skip(P, S->lo, S->hi, tol)) continue;
        const SasrFoVtx *V = m->vtx + P->vfirst;
        const u16 *ix = m->idx + P->ifirst;
        for (u32 t = 0; t + 2 < P->nidx && nhit < S->n; t += 3) {
            const float *a = &V[ix[t]].x, *b = &V[ix[t + 1]].x, *c = &V[ix[t + 2]].x;
            float tl[3], th[3];
            int out = 0;
            for (int q = 0; q < 3; q++) {
                tl[q] = fminf(a[q], fminf(b[q], c[q])) - tol;
                th[q] = fmaxf(a[q], fmaxf(b[q], c[q])) + tol;
                if (th[q] < S->lo[q] || tl[q] > S->hi[q]) out = 1;
            }
            if (out) continue;
            for (int k = 0; k < S->n; k++) {
                const float *p = s_pts[k];
                if (hit[k] || p[0] < tl[0] || p[0] > th[0] || p[1] < tl[1] || p[1] > th[1] || p[2] < tl[2] || p[2] > th[2]) continue;
                if (tri_dist2(p, a, b, c) <= tol2) { hit[k] = 1; nhit++; }
            }
        }
    }
    return S->n ? (float)nhit / (float)S->n : 0.0f;
}

/* Cutout: the points and the model's see-through vertices around them match each other by height
 * and horizontal distance from the prop's centre (yaw-free), within COVER_REL x size (at most
 * COVER_REL_MAX). Both ways: most points have a model vertex, and most model vertices in the
 * prop's cylinder have a point; and the matched vertices are centred on the prop. (Checked against
 * wrong models: Treetops' foliage around an Icicle Valley snowman matched 67% one way, 181 units
 * off-centre; true matches are 1-78 units off.) Returns the smaller fraction. */
static float cover_cutout(const SasrForestModel *m, const PtSet *S)
{
    float tol = fminf(COVER_REL_MAX, fmaxf(8.0f, S->extent * COVER_REL));
    float h[COVER_PTS], hmax = 0;
    for (int k = 0; k < S->n; k++) {
        float dx = s_pts[k][0] - S->c[0], dz = s_pts[k][2] - S->c[2];
        h[k] = sqrtf(dx * dx + dz * dz);
        if (h[k] > hmax) hmax = h[k];
    }
    float reach = hmax + tol, ylo = S->lo[1] - tol, yhi = S->hi[1] + tol;
    float lo[3] = { S->c[0] - reach, ylo, S->c[2] - reach }, hi[3] = { S->c[0] + reach, yhi, S->c[2] + reach };
    u8 hit[COVER_PTS];
    memset(hit, 0, sizeof hit);
    int nhit = 0, nmv = 0, nmv_hit = 0;
    float mcx = 0, mcz = 0;
    for (int pi = 0; pi < m->nprim; pi++) {
        const SasrFoPrim *P = &m->prim[pi];
        if (P->mode == SASR_FO_OPAQUE || prim_skip(P, lo, hi, 0)) continue;
        const SasrFoVtx *V = m->vtx + P->vfirst;
        for (u32 v = 0; v < P->nvtx; v++) {
            float dx = V[v].x - S->c[0], dz = V[v].z - S->c[2];
            if (fabsf(dx) > reach || fabsf(dz) > reach || V[v].y < ylo || V[v].y > yhi) continue;
            float hv = sqrtf(dx * dx + dz * dz);
            if (hv > reach) continue;
            int any = 0;
            for (int k = 0; k < S->n; k++)
                if (fabsf(hv - h[k]) <= tol && fabsf(V[v].y - s_pts[k][1]) <= tol) {
                    any = 1;
                    if (!hit[k]) { hit[k] = 1; nhit++; }
                }
            nmv++;
            nmv_hit += any;
            if (any) { mcx += V[v].x; mcz += V[v].z; }
        }
    }
    if (!S->n || !nmv) return 0.0f;
    float fwd = (float)nhit / (float)S->n, back = (float)nmv_hit / (float)nmv;
    /* ... and what matched is centred on the prop (a ring of unrelated foliage matches too, off-centre) */
    mcx /= (float)(nmv_hit ? nmv_hit : 1); mcz /= (float)(nmv_hit ? nmv_hit : 1);
    if (!nmv_hit || (mcx - S->c[0]) * (mcx - S->c[0]) + (mcz - S->c[2]) * (mcz - S->c[2]) > tol * tol) return 0.0f;
    return fminf(fwd, back);
}

/* The DS model's node names (pNd: 0xD1000009, +8 node count, +0x438 STHash per node; the
 * instance's LOD 0 model keeps its data pointer at +0x20) against the model's branch names. */
#define DSMDL_DATA  0x20u
#define DSMDL_MAGIC 0xD1000009u
static int named_in_model(const SasrForestModel *m, u32 dsmodel)
{
    u32 d = sasr_is_ram(dsmodel) ? rd32(dsmodel + DSMDL_DATA) : 0;
    if (!sasr_is_ram(d) || rd32(d) != DSMDL_MAGIC) return 0;
    u32 nn = rd32(d + 8);
    if (nn > 32) nn = 32;
    for (u32 i = 0; i < nn; i++) {
        u32 h = rd32(d + 0x438 + 4 * i);
        if (!h || h == 0xFFFFFFFFu) continue;
        for (int k = 0; k < m->nnames; k++) if (m->names[k] == h) return 1;
    }
    return 0;
}

/* Animated props whose DS model differs from the remake's (Turbine Loop's robot arms, Eggman
 * hologram): the APK draws them as animated objects, so the DS points either lie on its static
 * surfaces (cover_surface's hits) or inside the boxes its animated objects sweep. Returns the
 * fraction explained either way; *in_moving = the fraction inside the boxes. */
static float cover_moving(const SasrForestModel *m, const PtSet *S, float *in_moving)
{
    int n_in = 0, n_any = 0;
    for (int k = 0; k < S->n; k++) {
        const float *p = s_pts[k];
        int in = 0;
        for (int i = 0; i < m->nobj && !in; i++) {
            const SasrFoObject *O = &m->obj[i];
            if (!O->moving) continue;
            in = 1;
            for (int c = 0; c < 3 && in; c++) in = p[c] >= O->slo[c] - MOVING_PAD && p[c] <= O->shi[c] + MOVING_PAD;
        }
        n_in += in;
        n_any += in || s_hit[k];
    }
    *in_moving = S->n ? (float)n_in / (float)S->n : 0.0f;
    return S->n ? (float)n_any / (float)S->n : 0.0f;
}

/* Animated props (turrets, wheels, chandeliers: the DS pose is not the APK's default pose): the
 * APK's named objects centred inside the prop's box, together, fill about the same box. Returns
 * the overlap (intersection / union of the two boxes, each at least a tenth of the prop's size
 * thick so flat parts count). */
static float cover_object(const SasrForestModel *m, const PtSet *S)
{
    float pad = S->extent * 0.1f, lo[3], hi[3];
    int any = 0;
    for (int c = 0; c < 3; c++) { lo[c] = 1e30f; hi[c] = -1e30f; }
    for (int i = 0; i < m->nobj; i++) {
        const SasrFoObject *O = &m->obj[i];
        int in = O->lo[0] <= O->hi[0];
        for (int c = 0; c < 3 && in; c++) {
            float mid = 0.5f * (O->lo[c] + O->hi[c]);
            if (mid < S->lo[c] - pad || mid > S->hi[c] + pad || O->hi[c] - O->lo[c] > 2.0f * S->extent) in = 0;
        }
        if (!in) continue;
        any = 1;
        for (int c = 0; c < 3; c++) { lo[c] = fminf(lo[c], O->lo[c]); hi[c] = fmaxf(hi[c], O->hi[c]); }
    }
    if (!any) return 0.0f;
    float vi = 1, va = 1, vb = 1, th = S->extent * 0.1f;
    for (int c = 0; c < 3; c++) {
        float a0 = S->lo[c], a1 = S->hi[c], b0 = lo[c], b1 = hi[c];
        if (a1 - a0 < th) { float m0 = 0.5f * (a0 + a1); a0 = m0 - th * 0.5f; a1 = m0 + th * 0.5f; }
        if (b1 - b0 < th) { float m0 = 0.5f * (b0 + b1); b0 = m0 - th * 0.5f; b1 = m0 + th * 0.5f; }
        float ov = fminf(a1, b1) - fmaxf(a0, b0);
        if (ov <= 0) return 0.0f;
        vi *= ov; va *= a1 - a0; vb *= b1 - b0;
    }
    return vi / (va + vb - vi);
}

/* Distant scenery: the model has a backdrop of comparable size. */
static float cover_backdrop(const SasrForestModel *m, const PtSet *S)
{
    for (int pi = 0; pi < m->nprim; pi++)
        if (m->prim[pi].radius * 2.0f >= S->extent * 0.25f) return 1.0f;
    return 0.0f;
}

static double now_ms(void)        /* the measurement's cost, for the log */
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#endif
}

/* ------------------------------------------------------------------ render loop hooks */
u8 sasr_hqtrack_inst_begin(u32 inst)
{
    s_cur_kind = K_OTHER;
    if (!sasr_hq_active(SASR_HQ_TRACKS)) return 0;
    u32 owner = 0;
    int kind = inst_kind(inst, &owner);
    /* The DS sky dome, a nearer one than the APK's: it covered parts of that. */
    int sky = kind == K_OTHER && owner == rd32(RACE_PTR) + RACE_SKY;
    if (kind == K_OTHER && !sky) return 0;
    if (strcmp(s_dir, s_loaded_dir)) sync_model();       /* switched on after the track was read */
    if (!s_model) return 0;
    if (sky) return s_sky ? GXP_REPLACED_PROP : 0;
    if (kind == K_CHUNK) { s_cur_kind = K_CHUNK; return GXP_REPLACED; }
    if (s_props_gen != s_model->gen) { s_props_gen = s_model->gen; s_nprops = 0; }
    u32 lt = rd32(inst + INST_LODTAB), model = sasr_is_ram(lt) ? rd32(lt) : 0;
    PropState *e = prop_find(inst, owner, model);
    if (e && (e->state == 2 || e->tries >= PROP_TRIES || s_scene < e->next)) return e->state == 2 ? GXP_REPLACED_PROP : 0;
    /* First draw, or a kept prop's retry: measure it (drawn as the DS meanwhile, retagged at the
     * end if replaced). */
    s_cur_kind = K_PROP;
    s_cur_idx = e ? (int)(e - s_props) : -1;
    if (e) s_cur = *e;
    else { s_cur.inst = inst; s_cur.owner = owner; s_cur.model = model; s_cur.state = 0; s_cur.tries = 0; }
    s_cur_poly = sasr_gx_poly_count();
    sasr_gx_capture_begin(s_cap, CAP_VERTS);
    return 0;
}

int sasr_hqtrack_on(void)
{
    return s_model && sasr_hq_active(SASR_HQ_TRACKS) && !strcmp(s_dir, s_loaded_dir);
}

int sasr_hqtrack_is_chunk(u32 inst)
{
    u32 owner = 0;
    return inst_kind(inst, &owner) == K_CHUNK;
}

void sasr_hqtrack_camera(float M[16])
{
    /* view = (world / 8) * camera matrix: rows 0-2 rotation (20.12), row 3 translation. */
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 3; c++) {
            float v = (float)(s32)rd32(NNS_GLB_CAM + 4u * (u32)(r * 3 + c)) / 4096.0f;
            M[r * 4 + c] = r < 3 ? v / 8.0f : v;
        }
        M[r * 4 + 3] = r == 3 ? 1.0f : 0.0f;
    }
}

#define SCENE_PTR   0x027E0188u      /* race scene: camera eye +0x2060, target +0x206C (fx32 world units) */

/* The visibility volume, as STRacing::PreRender chooses it: the one the camera is in, else the one of
 * what it follows (there the player's racer, here the camera's target next to it), else the last. */
static u32 pick_volume(void)
{
    u32 sc = rd32(SCENE_PTR);
    if (!s_model->nvol || !sc) return 0;
    for (u32 at = sc + 0x2060u; at <= sc + 0x206Cu; at += 12) {
        float p[3];
        for (u32 k = 0; k < 3; k++) p[k] = (float)(s32)rd32(at + 4 * k) / 4096.0f;
        int v = sasr_forest_volume(s_model, p, s_volume);
        if (v >= 0) { s_volume = v; break; }
    }
    return (u32)(s_volume + 1);
}

static void add_marker(void)
{
    /* After the chunk's draw: it loaded the scene projection and viewport (the GX state before it
     * can be another pass's, e.g. the screen-space tutorial dialog). */
    if (s_marker_done || !s_model) return;
    SasrGxNative n;
    memset(&n, 0, sizeof n);
    n.kind = SASR_GXN_TRACK;
    n.arg = s_model->gen;
    n.anim_ticks = s_anim_ticks;
    n.volume = pick_volume();
    sasr_hqtrack_camera(n.world_to_view);
    if (sasr_gx_add_native(&n)) s_marker_done = 1;
}

void sasr_hqtrack_inst_end(void)
{
    int kind = s_cur_kind;
    s_cur_kind = K_OTHER;
    if (kind == K_CHUNK) { add_marker(); return; }
    if (kind != K_PROP) return;
    int total = 0, cut = 0, n = sasr_gx_capture_end(&total, &cut);
    if (!n || !s_model) return;                          /* nothing sent: decide at a later draw */
    double t0 = now_ms();
    PtSet S;
    world_points(s_cap, n, &S);
    /* The track's distant scenery, or a prop larger than any course (Turbine Loop's sky is a prop). */
    int scenery = s_cur.owner == rd32(TRACK_PTR) || S.extent >= BACKDROP_SIZE, cutout = cut * 2 > total;
    int named = !scenery && named_in_model(s_model, s_cur.model);
    float cov = named ? 1.0f : scenery ? cover_backdrop(s_model, &S) : cover_surface(s_model, &S);
    if (!named && !scenery && cutout && cov < COVER_NEED) cov = fmaxf(cov, cover_cutout(s_model, &S));
    int object = 0;
    if (!named && !scenery && cov < COVER_NEED) {
        float ob = cover_object(s_model, &S);
        if (ob >= OBJECT_NEED) { cov = ob; object = 1; }
    }
    int moving = 0;
    float mv = 0.0f, mv_in = 0.0f;
    if (!named && !scenery && !object && cov < COVER_NEED && s_model->nnode) {
        mv = cover_moving(s_model, &S, &mv_in);
        if (mv >= MOVING_NEED && mv_in >= MOVING_MIN) { cov = mv; moving = 1; }
    }
    s_cur.state = cov >= COVER_NEED || object || moving ? 2 : 1;
    s_cur.tries++;
    s_cur.next = s_scene + PROP_RETRY;
    if (s_cur.state == 2) sasr_gx_retag(s_cur_poly, GXP_REPLACED_PROP);
    if (s_cur_idx >= 0) s_props[s_cur_idx] = s_cur;
    else if (s_nprops < PROP_MAX) s_props[s_nprops++] = s_cur;
    if (s_cur_idx >= 0 && s_cur.state != 2) return;     /* log a retry only when it changes the decision */
    SLOG_I("hq tracks: %s at (%.0f %.0f %.0f), %d vertices, %.0f units: %.0f%% in the APK model -> %s (%.2f ms)",
           scenery ? "distant scenery" : named ? "prop (named)" : object ? "prop (APK object)" : moving ? "prop (animated APK object)" : cutout ? "cutout prop" : "prop", S.c[0], S.c[1], S.c[2], total, S.extent,
           cov * 100.0f, s_cur.state == 2 ? "hidden" : "kept", now_ms() - t0);
}

SasrForestModel *sasr_hqtrack_acquire(u32 gen)
{
    /* Called with the game stopped (renderer latch): s_model cannot change meanwhile. */
    SasrForestModel *m = __atomic_load_n(&s_model, __ATOMIC_ACQUIRE);
    if (!m || (gen && m->gen != gen)) return NULL;
    sasr_forest_ref(m);
    return m;
}
