/* HQ racers, game side (sasr/hq_racer.h). */
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/gx.h"
#include "sasr/hq.h"
#include "sasr/apk.h"
#include "sasr/romfs.h"
#include "sasr/hq_racer.h"

void F_020032BC(Cpu *c);

/* Scene instance (hle/fidelity.c) and its draw 0x020395E0. */
#define INST_LODTAB  0x14u          /* {model, switch distance} per LOD */
#define INST_LOD     0x18u
#define INST_NLOD    0x1Cu
#define INST_POS     0x20u          /* pointers: fx32 translation, 3x3 rotation, scale */
#define INST_ROT     0x24u
#define INST_SCALE   0x28u
#define INST_ANIM    0x6Cu          /* playing animations: +4 weight */
#define INST_NANIM   0x74u
#define INST_CB      0x7Cu          /* per-joint callback and its argument */
#define INST_CBARG   0x80u
#define DSMDL_DATA   0x20u
#define DSMDL_SIZE   0x24u          /* up to the data pointer: flags, animation and frame posed last (+0x10, +0x14) */
/* Model data (docs/APK_FOREST_FORMAT.md "Racers"). */
#define DSMDL_MAGIC  0xD1000009u
#define MDL_SHIFT    0x04u          /* vertex units = world units / 2^shift */
#define MDL_NNODE    0x08u
#define MDL_SIG      0x10u
#define MDL_HASH     0x438u
#define MDL_DLSIZE   0x4B8u
#define MDL_DL       0x4BCu         /* starts with one block per node: MULT_4x3, SCALE, STORE i, RESTORE parent of i + 1 */
#define NODE_WORDS   18u
#define NODE_CMDS    0x14131B19u
#define NNS_GLB_CAM  0x027E00F0u    /* MtxFx43, view = (world / 8) * V */
#define STACK_SAVE   0x600u         /* bytes under sp that the pose function may write */
#define MAX_NODES    31u            /* matrix stack */
/* The racers' joint callback: turns wheels and steering, and at one joint (or at any, when the main
 * instance is not at LOD 0) places the boost flames and effects of the racer, its argument. */
#define RACER_CB     0x0202B8ADu
#define R_INST       0x40u          /* main instance */
#define R_FLAMEJOINT 0x75Cu         /* name of that joint */

/* The DS files (three header words and the display list size) and the APK trees with the same
 * skeleton. scale: APK size / DS size. Not here: racers the APK lacks (Alex Kidd, Amy, Big, Bonanza
 * Bros., Zobio, Opa-Opa, Jacky & Akira), and the All-Star forms of Billy, Samba and Tails, remade
 * with other joints. Ulala's two DS files are the same. */
static const struct { u32 sig[3], dl; const char *ds, *apk; u8 tree; float scale; } k_racer[] = {
    { { 0xff34dd46, 0x4538d3e1, 0x53dc39b8 }, 0x3ea0, "AIAI",         "aiai",          0, 1.0f },
    { { 0xfef8d150, 0x6209cedb, 0x648e6724 }, 0x3b74, "AIAI",         "aiai",          1, 1.0f },
    { { 0xffcaf0e3, 0x1e94e2fe, 0x402215ab }, 0x3cd0, "BEAT",         "beat",          0, 1.0f },
    { { 0x0000d0f7, 0x5e11efa0, 0x24fe760e }, 0x4260, "BEAT",         "beat",          1, 1.0f },
    { { 0xffb6d15c, 0x5d47cdbd, 0x5e974f60 }, 0x3d34, "BILLY_HATCHER", "billy_hatcher", 0, 0.9f },
    { { 0x05eac9a3, 0x6cb9c3db, 0x787c3614 }, 0x348c, "CHUCHUROCKET", "chuchurocket",  0, 1.0f },
    { { 0x0039ebd4, 0x2858d2f8, 0x46e351f9 }, 0x3df4, "CHUCHUROCKET", "chuchurocket",  1, 1.0f },
    { { 0xff81efa2, 0x25c5dda5, 0x4a9b191e }, 0x3f14, "CRAZY_TAXI",   "crazy_taxi",    0, 1.0f },
    { { 0xff56ce3e, 0x6384d205, 0x597f5337 }, 0x3914, "EGGMAN",       "eggman",        0, 1.0f },
    { { 0x1ad8d55c, 0x5548c95b, 0x58b63b82 }, 0x3eb8, "EGGMAN",       "eggman",        1, 1.0f },
    { { 0xfefecd50, 0x655fb761, 0x7d815cfe }, 0x3e08, "KNUCKLES",     "knuckles",      0, 1.0f },
    { { 0x007edfa9, 0x40adf03c, 0x1db42abe }, 0x4014, "KNUCKLES",     "knuckles",      1, 1.0f },
    { { 0xff78e218, 0x3bcfe322, 0x5aa33bc4 }, 0x4478, "RYO",          "ryo",           0, 1.0f },
    { { 0xff56df85, 0x40f5de1c, 0x7311509e }, 0x3660, "RYO",          "ryo",           1, 1.0f },
    { { 0xfeb9dd18, 0x458ac7ad, 0x64a43750 }, 0x41c4, "SAMBADEAMIGO", "sambadeamigo",  0, 1.0f },
    { { 0x009aedc9, 0x246dd4aa, 0x57182eae }, 0x3c40, "SHADOW",       "shadow",        0, 1.0f },
    { { 0xffc1cef7, 0x6229db53, 0x3a0d5863 }, 0x4950, "SHADOW",       "shadow",        1, 1.0f },
    { { 0xff56ee00, 0x234bdd51, 0x43071abc }, 0x3f0c, "SONIC",        "sonic",         0, 1.0f },
    { { 0xfff7d21b, 0x5bcad702, 0x415a6cb3 }, 0x3760, "SONIC",        "sonic",         1, 1.0f },
    { { 0xff89d617, 0x531ba9d6, 0x74ff48be }, 0x39d0, "TAILS",        "tails",         0, 1.0f },
    { { 0x00a7dc0b, 0x47e8de05, 0x49033576 }, 0x4060, "ULALA",        "ulala",         0, 1.08f },
};
#define NRACER ((int)(sizeof k_racer / sizeof k_racer[0]))
#define KEEP_SCENES 1800u           /* a model not drawn for this many scenes is dropped (30 s) */

static struct { SasrForestModel *m; u32 used; u8 failed; } s_mod[NRACER];
static u32 s_scene, s_apk_gen;
static int s_cur = -1;

static void drop(int i) { sasr_forest_release(s_mod[i].m); s_mod[i].m = NULL; }

static void check_apk(void)
{
    if (s_apk_gen == sasr_apk_generation()) return;
    s_apk_gen = sasr_apk_generation();
    for (int i = 0; i < NRACER; i++) { drop(i); s_mod[i].failed = 0; }
}

static SasrForestModel *get(int i)
{
    s_mod[i].used = s_scene;
    if (s_mod[i].m || s_mod[i].failed) return s_mod[i].m;
    char base[48];
    snprintf(base, sizeof base, "racers/%s", k_racer[i].apk);
    s_mod[i].m = sasr_forest_load_racer(base, k_racer[i].tree);
    s_mod[i].failed = !s_mod[i].m;
    if (s_mod[i].failed) SLOG_W("hq racers: %s tree %d: load failed, DS model", base, k_racer[i].tree);
    return s_mod[i].m;
}

/* "/Characters/SONIC/model.stdl" is read while the race loads: a good moment to load its APK model. */
static void on_read(const char *path)
{
    if (strncmp(path, "/Characters/", 12) || !sasr_hq_active(SASR_HQ_RACERS)) return;
    const char *dir = path + 12, *file = strchr(dir, '/');
    if (!file) return;
    int tree = !strncmp(file, "/model.", 7) ? 0 : !strncmp(file, "/model_as.", 10) ? 1 : -1;
    check_apk();
    for (int i = 0; i < NRACER; i++) {
        size_t n = strlen(k_racer[i].ds), k = 0;
        if (k_racer[i].tree != tree || (size_t)(file - dir) != n) continue;
        while (k < n && toupper((unsigned char)dir[k]) == k_racer[i].ds[k]) k++;
        if (k == n) get(i);
    }
}

void sasr_hqracer_init(void) { sasr_romfs_add_listener(on_read); }

void sasr_hqracer_scene_begin(void)
{
    s_scene++;
    if (s_scene % 600u) return;
    for (int i = 0; i < NRACER; i++) if (s_mod[i].m && s_scene - s_mod[i].used > KEEP_SCENES) drop(i);
}

/* Model of an instance's LOD (its struct, and the data in *d), 0 = none. */
static u32 lod_model(u32 inst, u32 lod, u32 *d)
{
    u32 lt = rd32(inst + INST_LODTAB);
    if (!sasr_is_ram(lt) || lod >= rd32(inst + INST_NLOD)) return 0;
    u32 m = rd32(lt + 8u * lod);
    *d = sasr_is_ram(m) ? rd32(m + DSMDL_DATA) : 0;
    return sasr_is_ram(*d) && rd32(*d) == DSMDL_MAGIC ? m : 0;
}

/* Mean reflection of the DS materials (DIF_AMB), by the vertices drawn with them: the APK racers
 * take the DS lights the same way. Untextured parts are left out: there it is the paint's colour. */
static void materials(SasrForestModel *M, u32 d)
{
    u32 p = d + MDL_DL, end = p + rd32(d + MDL_DLSIZE), mat = 0, tex = 0;
    double amb = 0, dif = 0, n = 0;
    while (p + 4u <= end) {
        u32 w = rd32(p);
        p += 4;
        for (int k = 0; k < 4; k++, w >>= 8) {
            u32 cmd = w & 255u, v = p < end ? rd32(p) : 0;
            if (cmd == 0x30) mat = v;
            else if (cmd == 0x2A) tex = v;
            else if (cmd >= 0x23 && cmd <= 0x28 && ((tex >> 26) & 7u)) {
                u32 a = 0, b = 0;
                for (int c = 0; c < 3; c++) {
                    u32 x = (mat >> (5 * c)) & 31u, y = (mat >> (16 + 5 * c)) & 31u;
                    if (x > a) a = x;
                    if (y > b) b = y;
                }
                dif += a; amb += b; n++;
            }
            p += 4u * sasr_gx_param_count(cmd);
        }
    }
    M->dif = n > 0 ? (float)(dif / n / 31.0) : 0.6f;
    M->amb = n > 0 ? (float)(amb / n / 31.0) : 0.7f;
}

static int bind(int i, SasrForestModel *M, u32 d)
{
    u32 n = rd32(d + MDL_NNODE), hash[MAX_NODES];
    if (n > MAX_NODES || n * NODE_WORDS * 4u > rd32(d + MDL_DLSIZE)) return 0;
    for (u32 k = 0; k < n; k++) {
        hash[k] = rd32(d + MDL_HASH + 4u * k);
        if (rd32(d + MDL_DL + 4u * NODE_WORDS * k) != NODE_CMDS && k + 1 < n) return 0;
    }
    int found = sasr_forest_bind(M, hash, (int)n, 1.0f / (k_racer[i].scale * (float)(1u << (rd32(d + MDL_SHIFT) & 15u))));
    materials(M, d);
    SLOG_I("hq racers: %s tree %d: %d of %u DS nodes, %u vertices, %d parts, DS material %.2f + %.2f", M->name, k_racer[i].tree,
           found, n, M->nvtx, M->nprim, (double)M->amb, (double)M->dif);
    return found > 0;
}

int sasr_hqracer_inst_begin(u32 inst)
{
    s_cur = -1;
    if (!sasr_hq_active(SASR_HQ_RACERS)) return 0;
    u32 d;
    if (!lod_model(inst, 0, &d)) return 0;
    int i = 0;
    while (i < NRACER && (rd32(d + MDL_SIG) != k_racer[i].sig[0] || rd32(d + MDL_SIG + 4u) != k_racer[i].sig[1] ||
                          rd32(d + MDL_SIG + 8u) != k_racer[i].sig[2] || rd32(d + MDL_DLSIZE) != k_racer[i].dl)) i++;
    if (i == NRACER) return 0;
    check_apk();
    SasrForestModel *M = get(i);
    if (M && !M->nbone && !bind(i, M, d)) { drop(i); s_mod[i].failed = 1; M = NULL; }
    if (!M || !sasr_gx_replace_begin()) return 0;
    s_cur = i;
    return 1;
}

/* The game poses only the LOD it draws, and the farther ones have a single joint. This runs its pose
 * code (the loop in 0x020395E0) for LOD 0. Everything written is put back by the caller. */
static void pose_lod0(Cpu *c, u32 inst)
{
    u32 n = rd32(inst + INST_NANIM);
    if (!n || n > 2) return;
    Cpu save = *c;
    int only = -1;
    if (n == 2) for (int k = 1; k >= 0; k--) if (rd32(rd32(inst + INST_ANIM + 4u * (u32)k) + 4u) == 0x1000u) only = k;
    /* The flames were placed by the game's own pass: this one only turns the joints. */
    u32 racer = rd32(inst + INST_CB) == RACER_CB ? rd32(inst + INST_CBARG) : 0, joint = 0, mi = 0, ml = 0;
    if (racer) {
        joint = rd32(racer + R_FLAMEJOINT); mi = rd32(racer + R_INST);
        wr32(racer + R_FLAMEJOINT, 0xFFFFFFFEu);
        if (mi) { ml = rd32(mi + INST_LOD); wr32(mi + INST_LOD, 0); }
    }
    u32 sp = c->r[13] - 0x20u;
    /* No emulated time, polls included: the game measures its frames. */
    s32 poll = g_sasr_poll;
    g_sasr_poll = 0x7FFFFFFF;
    g_sasr_time_frozen++;
    for (u32 k = 0; k < n; k++) {
        if (only >= 0 && (int)k != only) continue;
        u32 a = rd32(inst + INST_ANIM + 4u * k);
        c->r[13] = sp;
        wr32(sp, only >= 0 || k == 0); wr32(sp + 4u, rd32(a + 4u)); wr32(sp + 8u, 0);
        c->r[0] = a; c->r[1] = inst; c->r[2] = rd32(inst + INST_CB); c->r[3] = rd32(inst + INST_CBARG);
        c->r[14] = c->ret = 0x02039733u;
        F_020032BC(c);
    }
    g_sasr_time_frozen--;
    g_sasr_poll = poll;
    if (racer) { wr32(racer + R_FLAMEJOINT, joint); if (mi) wr32(mi + INST_LOD, ml); }
    *c = save;
}

static void joints(u32 inst, u32 d, u32 n)
{
    u32 p[16], two = 2, sh = rd32(d + MDL_SHIFT) & 15u;
    u32 pos = rd32(inst + INST_POS), rot = rd32(inst + INST_ROT), scl = rd32(inst + INST_SCALE);
    sasr_gx_side_command(0x10, &two);
    for (u32 i = 0; i < 12; i++) p[i] = rd32(NNS_GLB_CAM + 4u * i);
    sasr_gx_side_command(0x17, p);
    for (u32 i = 0; i < 9; i++) p[i] = rd32(rot + 4u * i);
    for (u32 i = 0; i < 3; i++) p[9 + i] = (u32)((s32)rd32(pos + 4u * i) >> 3);
    sasr_gx_side_command(0x19, p);
    for (u32 i = 0; i < 3; i++) p[i] = (u32)((s32)(rd32(scl + 4u * i) << sh) >> 3);
    sasr_gx_side_command(0x1B, p);
    for (u32 k = 0; k < n; k++) {
        u32 b = d + MDL_DL + 4u * NODE_WORDS * k + 4u;
        for (u32 i = 0; i < 16; i++) p[i] = rd32(b + 4u * i);
        sasr_gx_side_command(0x19, p);
        sasr_gx_side_command(0x1B, p + 12);
        sasr_gx_side_command(0x13, p + 15);
        p[0] = rd32(b + 64u);
        if (k + 1 < n) sasr_gx_side_command(0x14, p);
    }
}

void sasr_hqracer_inst_end(Cpu *c, u32 inst)
{
    static u8 dl[MAX_NODES * NODE_WORDS * 4u], stack[STACK_SAVE], model[DSMDL_SIZE];
    sasr_gx_replace_end();
    SasrForestModel *M = s_mod[s_cur].m;
    u32 d, m = lod_model(inst, 0, &d), n = (u32)M->nbone, lod = rd32(inst + INST_LOD), sp = c->r[13];
    int other = lod != 0;
#define COPY(buf, at, size, save) do { for (u32 i_ = 0; i_ < (size); i_ += 4u) { \
        if (save) { u32 v_ = rd32((at) + i_); memcpy((buf) + i_, &v_, 4); } else { u32 v_; memcpy(&v_, (buf) + i_, 4); wr32((at) + i_, v_); } } } while (0)
    if (other) {
        COPY(dl, d + MDL_DL, n * NODE_WORDS * 4u, 1);
        COPY(model, m, DSMDL_SIZE, 1);
        COPY(stack, sp - STACK_SAVE, STACK_SAVE, 1);
        wr32(inst + INST_LOD, 0);
        pose_lod0(c, inst);
        wr32(inst + INST_LOD, lod);
    }
    sasr_gx_side_begin();
    joints(inst, d, n);
    SasrGxNative N;
    memset(&N, 0, sizeof N);
    N.kind = SASR_GXN_RACER;
    N.arg = M->gen;
    N.nbone = n;
    sasr_gx_add_native(&N);
    sasr_gx_side_end();
    if (other) {
        COPY(dl, d + MDL_DL, n * NODE_WORDS * 4u, 0);
        COPY(model, m, DSMDL_SIZE, 0);
        COPY(stack, sp - STACK_SAVE, STACK_SAVE, 0);
    }
#undef COPY
    s_cur = -1;
}

SasrForestModel *sasr_hqracer_acquire(u32 gen)
{
    for (int i = 0; i < NRACER; i++)
        if (s_mod[i].m && s_mod[i].m->gen == gen) { sasr_forest_ref(s_mod[i].m); return s_mod[i].m; }
    return NULL;
}
