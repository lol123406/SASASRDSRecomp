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
#define MAX_BATCH    64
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
        sasr_gx_mesh_begin(SASR_MESH_RACER);
        return 1;
    }
    int n = (g_sasr_shiny & SASR_SHINY_TRACK) && s_p.ncast && sasr_hqtrack_is_chunk(inst) ? chunk_regions(d, reg) : 0;
    if (!n) return 0;
    sasr_gx_mesh_begin(SASR_MESH_TRACK);
    sasr_gx_mesh_filter(reg, n);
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

int sasr_shiny_latch(const SasrGxNative *cam, SasrShinyFrame *out)
{
    out->parts = g_sasr_shiny;
    if (!out->parts) return 0;
    const float *M = cam->world_to_view;            /* rotation rows / 8 */
    for (int c = 0; c < 3; c++) {
        out->sun[c] = 8.0f * (s_p.sun[0] * M[c] + s_p.sun[1] * M[4 + c] + s_p.sun[2] * M[8 + c]);
        out->up[c] = 8.0f * M[4 + c];
    }
    memcpy(out->suncol, s_p.suncol, sizeof out->suncol);
    memcpy(out->shadow, s_p.shadow, sizeof out->shadow);
    out->reflect = s_p.reflect;
    out->ncast = s_p.ncast;
    for (int i = 0; i < s_p.ncast; i++) height_plane(M, s_p.cast[i][4], out->ground[i + 1]);
    return 1;
}
