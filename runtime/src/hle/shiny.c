/* Shiny mode, game side (sasr/shiny.h). */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/romfs.h"
#include "sasr/hq_track.h"
#include "sasr/shiny.h"

/* Scene instances (hle/fidelity.c, hle/hq_track.c) and their models: LOD table -> model, +0x20 -> the
 * stdl / pNd data (docs/TRACK_IMPORT.md "Display lists"). */
#define INST_LODTAB  0x14u
#define INST_LOD     0x18u
#define INST_NLOD    0x1Cu
#define DSMDL_DATA   0x20u
#define DSMDL_MAGIC  0xD1000009u
#define MDL_SPHERE   0x1Cu          /* centre xyz, radius: fx32, world units (track chunks) */
#define MDL_BATCHES  0x2Cu          /* 16 bytes each: hash of the material name, ... */
#define MDL_NBATCH   0x42Cu
#define MDL_CARDS    0x434u         /* bit n: node n (= matrix stack slot n) is a picture turned to the camera */
#define MAX_BATCH    64
#define MDL_OBJECTS  0x41Cu         /* 'TOB' + version: a pack track's objects (hle/track_objects.c) */
#define MAX_MATERIALS 512

int g_sasr_shiny;

typedef struct { float sun[3], suncol[3], shadow[3], reflect, cast[SASR_SHINY_CASTS][5]; int ncast; } Params;
typedef struct { u32 hash; u8 cls; } Material;

static char s_dir[2][768], s_track[32];
static volatile int s_dirty = 1;
static Params s_p;
static Material s_mat[MAX_MATERIALS];
static int s_nmat, s_marked;

static void on_read(const char *path)
{
    if (strncmp(path, "/Tracks/", 8)) return;
    char d[32];
    size_t n = 0;
    for (const char *p = path + 8; *p && *p != '/'; p++) {
        if (n + 1 >= sizeof d) return;
        d[n++] = (char)tolower((unsigned char)*p);
    }
    d[n] = 0;
    if (!strcmp(d, "common") || !strcmp(d, s_track)) return;
    memcpy(s_track, d, n + 1);
    s_dirty = 1;
}

void sasr_shiny_init(const char *user_dir, const char *dir)
{
    snprintf(s_dir[0], sizeof s_dir[0], "%s", user_dir ? user_dir : "");
    snprintf(s_dir[1], sizeof s_dir[1], "%s", dir);
    sasr_romfs_add_listener(on_read);
}

void sasr_shiny_reload(void) { s_dirty = 1; }

static int cmp_mat(const void *a, const void *b)
{
    u32 x = ((const Material *)a)->hash, y = ((const Material *)b)->hash;
    return x < y ? -1 : x > y;
}

static int parse_material(char *p)
{
    static const char *const k_cls[SASR_SHINE_CLASSES] = { "", "paint", "chrome", "metal", "glass" };
    char *t = strtok(p, " \t\r\n");
    int cls = 0;
    for (int i = 1; t && i < SASR_SHINE_CLASSES; i++) if (!strcmp(t, k_cls[i])) cls = i;
    if (!cls) return 0;
    while ((t = strtok(NULL, " \t\r\n")) != NULL) {
        if (s_nmat >= MAX_MATERIALS) return 0;
        s_mat[s_nmat].hash = (u32)strtoul(t, NULL, 0);
        s_mat[s_nmat++].cls = (u8)cls;
    }
    return 1;
}

static int load_file(const char *name, int materials)
{
    char path[832], line[512];
    FILE *f = NULL;
    for (int i = 0; i < 2 && !f; i++) {
        if (!s_dir[i][0]) continue;
        snprintf(path, sizeof path, "%s/%s.txt", s_dir[i], name);
        f = fopen(path, "r");
    }
    if (!f) return 0;
    for (int no = 1; fgets(line, sizeof line, f); no++) {
        char *h = strchr(line, '#');
        if (h) *h = 0;
        char *p = line;
        while (isspace((unsigned char)*p)) p++;
        if (!*p) continue;
        if (sscanf(p, "sun %f %f %f", &s_p.sun[0], &s_p.sun[1], &s_p.sun[2]) == 3) continue;
        if (sscanf(p, "suncolor %f %f %f", &s_p.suncol[0], &s_p.suncol[1], &s_p.suncol[2]) == 3) continue;
        if (sscanf(p, "shadow %f %f %f", &s_p.shadow[0], &s_p.shadow[1], &s_p.shadow[2]) == 3) continue;
        if (sscanf(p, "reflect %f", &s_p.reflect) == 1) continue;
        float *c = s_p.cast[s_p.ncast < SASR_SHINY_CASTS ? s_p.ncast : 0], v[5];
        if (s_p.ncast < SASR_SHINY_CASTS && sscanf(p, "cast %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4]) == 5) {
            memcpy(c, v, sizeof v); s_p.ncast++;
            continue;
        }
        if (materials && !strncmp(p, "material", 8) && isspace((unsigned char)p[8]) && parse_material(p + 9)) continue;
        SLOG_W("shiny: %s:%d ignored", path, no);
    }
    fclose(f);
    return 1;
}

static void load(void)
{
    static const Params def = { { 0.35f, 1.0f, 0.25f }, { 1.0f, 1.0f, 0.95f }, { 0.55f, 0.55f, 0.62f }, 1.0f, { { 0 } }, 0 };
    char name[48];
    s_p = def;
    s_nmat = 0;
    if (!load_file("shiny", 1)) SLOG_W("shiny: no shiny.txt: no racer materials");
    qsort(s_mat, (size_t)s_nmat, sizeof s_mat[0], cmp_mat);
    snprintf(name, sizeof name, "shiny_%s", s_track);
    int own = s_track[0] && load_file(name, 0);
    float *s = s_p.sun, h = sqrtf(s[0] * s[0] + s[2] * s[2]);
    if (s[1] < 0.577f * h || s[1] <= 0.0f) s[1] = h > 0.0f ? 0.577f * h : 1.0f;
    float l = 1.0f / sqrtf(h * h + s[1] * s[1]);
    for (int i = 0; i < 3; i++) s[i] *= l;
    SLOG_I("shiny: track %s (%s), %d materials, %d landmarks", s_track, own ? "own settings" : "defaults", s_nmat, s_p.ncast);
}

void sasr_shiny_scene_begin(void)
{
    s_marked = 0;
    if (g_sasr_shiny && s_dirty) { s_dirty = 0; load(); }
}

static u8 material(u32 hash)
{
    int lo = 0, hi = s_nmat;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (s_mat[m].hash < hash) lo = m + 1; else hi = m;
    }
    return lo < s_nmat && s_mat[lo].hash == hash ? s_mat[lo].cls : 0;
}

/* The model data of an instance's LOD, 0 = none. */
static u32 model_data(u32 inst, u32 lod)
{
    u32 lt = rd32(inst + INST_LODTAB);
    if (!sasr_is_ram(lt) || lod >= rd32(inst + INST_NLOD)) return 0;
    u32 m = rd32(lt + 8u * lod), d = sasr_is_ram(m) ? rd32(m + DSMDL_DATA) : 0;
    return sasr_is_ram(d) && rd32(d) == DSMDL_MAGIC ? d : 0;
}

/* Material class of every batch; returns the number of batches, *any = one is in the list. */
static int classes(u32 d, u8 cls[MAX_BATCH], int *any)
{
    u32 n = rd32(d + MDL_NBATCH);
    if (n > MAX_BATCH) n = MAX_BATCH;
    *any = 0;
    for (u32 i = 0; i < n; i++) { cls[i] = material(rd32(d + MDL_BATCHES + 16u * i)); *any |= cls[i]; }
    return (int)n;
}

#define CAST_ABOVE 40.0f            /* world units a polygon must rise over the ground: leaves the road out */
static void to_view(const float M[16], const float w[3], float o[3])
{
    for (int c = 0; c < 3; c++) o[c] = w[0] * M[c] + w[1] * M[4 + c] + w[2] * M[8 + c] + M[12 + c];
}
/* Height y of the world as a view-space plane. */
static void height_plane(const float M[16], float y, float o[4])
{
    float w[3] = { 0.0f, y, 0.0f }, p[3];
    to_view(M, w, p);
    for (int c = 0; c < 3; c++) o[c] = 8.0f * M[4 + c];
    o[3] = o[0] * p[0] + o[1] * p[1] + o[2] * p[2];
}

/* The regions a track chunk reaches into. */
static int chunk_regions(u32 d, SasrGxMeshRegion *R)
{
    int n = 0;
    float s[4], M[16];
    for (u32 i = 0; i < 4; i++) s[i] = (float)(s32)rd32(d + MDL_SPHERE + 4u * i) / 4096.0f;
    for (int i = 0; i < s_p.ncast; i++) {
        const float *c = s_p.cast[i];
        float x = c[0] - s[0], y = c[1] - s[1], z = c[2] - s[2], r = c[3] + s[3];
        if (x * x + y * y + z * z > r * r) continue;
        if (!n) sasr_hqtrack_camera(M);
        SasrGxMeshRegion *G = &R[n++];
        to_view(M, c, G->c);
        G->r = c[3] / 8.0f;
        height_plane(M, c[4] + CAST_ABOVE, G->plane);
        G->id = i + 1;
    }
    return n;
}

/* Objects that cast into the shadow map, by the class of their owner (instance +0x20 = owner + 4): props, item boxes,
 * thrown items and hazards. Not: racers (own shadows), the distant scenery and the sky (the track's own). Radii in world units:
 * smaller ones are confetti and sparks, larger ones backdrops. */
#define INST_OWNER 0x20u
#define PROP_MIN   6.0f
#define PROP_MOST  1500.0f
static int casts(u32 inst, u32 d)
{
    u32 ow = rd32(inst + INST_OWNER) - 4u;
    if (!sasr_is_ram(ow)) return 0;
    u32 vt = rd32(ow);
    if (vt != 0x02104788u && vt != 0x02104010u && vt != 0x02106B3Cu && vt != 0x021042FCu) return 0;
    float r = (float)(s32)rd32(d + MDL_SPHERE + 12u) / 4096.0f;
    return r >= PROP_MIN && r <= PROP_MOST;
}
/* Two level-ish axes across the sun (world), the shadow map's. */
static void sun_axes(float a[3], float b[3])
{
    const float *S = s_p.sun;
    float h = sqrtf(S[0] * S[0] + S[2] * S[2]);
    a[0] = 1.0f; a[1] = a[2] = 0.0f;
    if (h > 0.01f) { a[0] = S[2] / h; a[2] = -S[0] / h; }
    b[0] = S[1] * a[2] - S[2] * a[1]; b[1] = S[2] * a[0] - S[0] * a[2]; b[2] = S[0] * a[1] - S[1] * a[0];
}
/* Can anything in a course chunk lie in the shadow map? */
static int in_map(u32 d)
{
    float s[4], M[16], ax[2][3], to[3], f[2];
    for (u32 i = 0; i < 4; i++) s[i] = (float)(s32)rd32(d + MDL_SPHERE + 4u * i) / 4096.0f;
    sasr_hqtrack_camera(M);
    f[0] = -M[2]; f[1] = -M[10];                                /* ahead on the level */
    float l = 8.0f * sqrtf(f[0] * f[0] + f[1] * f[1]);
    l = l > 0.05f ? 8.0f * SASR_SHINY_MAP_AHEAD / l : 0.0f;
    for (int r = 0; r < 3; r++)                                 /* from the map's middle; the camera = -translation x rotation */
        to[r] = s[r] + 64.0f * (M[12] * M[4 * r] + M[13] * M[4 * r + 1] + M[14] * M[4 * r + 2]);
    to[0] -= l * f[0]; to[2] -= l * f[1];
    sun_axes(ax[0], ax[1]);
    for (int k = 0; k < 2; k++)
        if (fabsf(ax[k][0] * to[0] + ax[k][1] * to[1] + ax[k][2] * to[2]) > SASR_SHINY_MAP_HALF + s[3] + 32.0f) return 0;
    return 1;
}
static const float *view_up(void)
{
    static float up[3];
    float M[16];
    sasr_hqtrack_camera(M);
    for (int c = 0; c < 3; c++) up[c] = M[4 + c];
    return up;
}

int sasr_shiny_inst_begin(u32 inst)
{
    static SasrGxMeshRegion reg[SASR_SHINY_CASTS];
    if (!g_sasr_shiny || !s_nmat) return 0;
    u32 d = model_data(inst, 0);
    if (!d) return 0;
    u8 cls[MAX_BATCH];
    int any;
    classes(d, cls, &any);
    if (any) {
        if (!(g_sasr_shiny & (SASR_SHINY_RACERS | SASR_SHINY_SHINE))) return 0;
        sasr_gx_mesh_begin(SASR_MESH_RACER, 0);
        return 1;
    }
    if (!(g_sasr_shiny & SASR_SHINY_TRACK)) return 0;
    if (!sasr_hqtrack_is_chunk(inst)) {
        if (!casts(inst, d)) return 0;
        sasr_gx_mesh_begin(SASR_MESH_PROP | SASR_MESH_ID(inst), rd32(d + MDL_CARDS));
    } else if ((rd32(d + MDL_OBJECTS) & 0xFFFFFFu) == 0x424F54u) sasr_gx_mesh_begin(SASR_MESH_PROPS | SASR_MESH_ID(inst), 0);
    else {
        int n = s_p.ncast ? chunk_regions(d, reg) : 0;
        if (!in_map(d)) {
            if (!n) return 0;
            sasr_gx_mesh_begin(SASR_MESH_TRACK, 0);
            sasr_gx_mesh_filter(reg, n);
            return 1;
        }
        sasr_gx_mesh_begin(SASR_MESH_TRACK | SASR_MESH_ID(inst), 0);
        sasr_gx_mesh_filter(reg, n);
    }
    sasr_gx_mesh_casts(view_up());
    return 1;
}

void sasr_shiny_mesh_end(u32 inst)
{
    /* The LOD is picked inside the draw, so the batches are known only now. */
    u8 cls[MAX_BATCH];
    int any, n = 0;
    u32 d = model_data(inst, rd32(inst + INST_LOD));
    if (d) n = classes(d, cls, &any);
    sasr_gx_mesh_end(cls, n);
}

void sasr_shiny_inst_end(u32 inst)
{
    /* After a track chunk's draw, which loaded the scene projection and viewport. */
    if (!g_sasr_shiny || s_marked || !sasr_hqtrack_is_chunk(inst)) return;
    SasrGxNative n;
    memset(&n, 0, sizeof n);
    n.kind = SASR_GXN_SHINY;
    sasr_hqtrack_camera(n.world_to_view);
    s_marked = sasr_gx_add_native(&n);
}

/* Where the objects that cast are, those too that the scene left out because they are not in the picture: their shadows may
 * be. From the scene's lists (hle/fidelity.c), only read: drawing them would change the race. */
#define SCENE_PTR     0x027E0188u
#define SCENE_BINS    0x0004u
#define SCENE_BINCNT  0x2004u
#define SCENE_BINON   0x2014u
#define BIN_MAX       512u
#define INST_SHOWN    0x04u
#define INST_ROT      0x24u
#define INST_SCALE    0x28u
#define PLACE_FAR     (SASR_SHINY_MAP_AHEAD + 2.0f * SASR_SHINY_MAP_HALF)     /* from the camera, world units */
void sasr_shiny_scene_end(void)
{
    static SasrGxMeshPlace at[SASR_GX_MESH_PLACES];
    u32 scene = rd32(SCENE_PTR), n = 0;
    if (!(g_sasr_shiny & SASR_SHINY_TRACK) || !s_marked || !sasr_is_ram(scene)) return;
    float M[16], cam[3];
    sasr_hqtrack_camera(M);
    for (int r = 0; r < 3; r++) cam[r] = -64.0f * (M[12] * M[4 * r] + M[13] * M[4 * r + 1] + M[14] * M[4 * r + 2]);
    for (u32 b = 0; b < 4; b++) {
        u32 cnt = rd8(scene + SCENE_BINON + b) ? rd32(scene + SCENE_BINCNT + 4u * b) : 0;
        for (u32 i = 0; i < cnt && i < BIN_MAX && n < SASR_GX_MESH_PLACES; i++) {
            u32 inst = rd32(scene + SCENE_BINS + 4u * (b * BIN_MAX + i));
            if (!sasr_is_ram(inst) || !rd8(inst + INST_SHOWN)) continue;
            u32 pos = rd32(inst + INST_OWNER), rot = rd32(inst + INST_ROT), scl = rd32(inst + INST_SCALE), d;
            if (!sasr_is_ram(pos) || !sasr_is_ram(rot) || !sasr_is_ram(scl)) continue;
            float w[3];
            for (u32 k = 0; k < 3; k++) w[k] = (float)(s32)rd32(pos + 4u * k) / 4096.0f;
            if (hypotf(w[0] - cam[0], w[2] - cam[2]) > PLACE_FAR || !(d = model_data(inst, 0)) || sasr_hqtrack_is_chunk(inst) || !casts(inst, d)) continue;
            SasrGxMeshPlace *A = &at[n++];
            A->id = SASR_MESH_ID(inst) >> 12; A->model = d;
            for (u32 k = 0; k < 9; k++) A->r[k] = (float)(s32)rd32(rot + 4u * k) / 4096.0f * ((float)(s32)rd32(scl + 4u * (k / 3u)) / 4096.0f);
            for (u32 k = 0; k < 3; k++) A->t[k] = w[k] / 8.0f;
        }
    }
    sasr_gx_mesh_places(at, n);
}

int sasr_shiny_latch(const SasrGxNative *cam, SasrShinyFrame *out)
{
    out->parts = g_sasr_shiny;
    if (!out->parts) return 0;
    const float *M = cam->world_to_view;            /* rotation rows / 8 */
    for (int c = 0; c < 3; c++) {
        out->sun[c] = 8.0f * (s_p.sun[0] * M[c] + s_p.sun[1] * M[4 + c] + s_p.sun[2] * M[8 + c]);
        out->up[c] = 8.0f * M[4 + c];
    }
    /* Two axes across the sun, the first level: as functions of the view-space position. With the camera matrix's true
     * inverse, not its transpose: its rows are only 12 bits, which far from the world's origin is most of a texel of the
     * shadow map, another part in every frame the camera turns (shadows of things standing still flickered). */
    float a[2][3], *ax[2] = { out->side, out->fore };
    double I[3][3], det = 0.0;
    sun_axes(a[0], a[1]);
    memcpy(out->axes, a, sizeof a); memcpy(out->axes[2], s_p.sun, sizeof out->axes[2]);
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) {
        int r = 4 * ((j + 1) % 3), q = 4 * ((j + 2) % 3), c = (i + 1) % 3, d = (i + 2) % 3;
        I[i][j] = (double)M[r + c] * M[q + d] - (double)M[r + d] * M[q + c];
    }
    for (int i = 0; i < 3; i++) det += M[i] * I[i][0];
    if (det == 0.0) return 0;
    for (int k = 0; k < 2; k++) {
        double at = 0.0;
        for (int c = 0; c < 3; c++) {
            double v = (I[c][0] * a[k][0] + I[c][1] * a[k][1] + I[c][2] * a[k][2]) / (8.0 * det);
            ax[k][c] = (float)v; at += v * M[12 + c];
        }
        out->at[k] = (float)at;
    }
    out->at[2] = out->sun[0] * M[12] + out->sun[1] * M[13] + out->sun[2] * M[14];
    memcpy(out->suncol, s_p.suncol, sizeof out->suncol);
    memcpy(out->shadow, s_p.shadow, sizeof out->shadow);
    out->reflect = s_p.reflect;
    out->ncast = s_p.ncast;
    for (int i = 0; i < s_p.ncast; i++) height_plane(M, s_p.cast[i][4], out->ground[i + 1]);
    return 1;
}
