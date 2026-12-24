/* Map objects of pack tracks (scenery, water, moving hazards and platforms): one extra track chunk whose display list the port builds before each draw.
 *
 * The converter (scripts/trackpack/mkds_objects.py) writes the chunk like any tNd, so the game loads it, places its
 * textures and draws it as a scene instance. Its list starts with empty room; behind that lies every model once, then
 *   'TOB4', bytes of room, pieces, objects;
 *   piece  {offset of its first and last + 1 command word in the list};
 *   object {behaviour, piece, position (3 x fx32, world), axes (3 rows of fx32: model -> world), 6 parameters,
 *           offset of its motion in the table (0: none), phase, hit (shape | effect << 4 | fate << 8), size (3 x fx32),
 *           height of the hit shape's centre above the position, index of the object whose hits it shares, the centre's way
 *           along the object's x and z, carries (DISC ...) and its 3 sizes, first triangle and triangles of its floor in the
 *           track's collision (tc), offset of their corners in the table (3 x 3 fx20 each, the piece's space),
 *           what sets it off (NEAR ...), centre x and z and radius of that (fx32, world), facing (65536 a turn), cosine of the
 *           angle about it (fx12; LINK: share of the ball's way), flip-book (pictures | steps per picture << 8; CHOMP: reach)
 *           (DIVE: how far below the surface (fx32, world), its group, 1 + the WATER that sets the level (0: its own height),
 *           1: for the others' racers; SHOT: step of the sun's round, 0 or 1: every other round)};
 *   motion {steps, steps between keys, keys, 0; key {x, y, z (fx32, added to the position), yaw (cards: shift to the
 *           side, 1/64 units), pitch, roll (65536 a turn), width (0: hidden), height (fx12), texture | depth << 8 (1/32; 0: as wide)}}.
 * Each frame the room gets, per object: MTX_PUSH, MTX_LOAD_4x3 (axes and position, in the camera's space), a copy of the piece, MTX_POP; the header's
 * list size is set to what was written. Movement is a function of the track's animation clock (60 Hz steps, stops
 * while paused), taken from Mario Kart DS's own code (github.com/SMarioMan/mkds). */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/gx.h"
#include "sasr/track_registry.h"
#include "sasr/scene_light.h"

#define TOBJ_MAGIC  0x34424F54u         /* 'TOB4'; packs with an older layout show no objects */
#define TOBJ_MARK   0x41Cu              /* tNd header: magic, offset of the table in the list */
#define LIST_SIZE   0x4B8u
#define LIST_START  0x4BCu
#define VIEW_MATRIX 0x027E00F0u         /* NNS G3D camera matrix, 4 rows of 3 */
#define OBJ_WORDS   44u
#define MOST        160u

enum { STILL, CARD, WATER, SWAY, FACE, PART, TRAIL, DUST, BOXES };      /* PART hangs on the object whose hits it shares, TRAIL is left behind by it:
 * parameters life (steps), head start, rise (fx20 per step squared), size from, to (fx12), pictures over its life; DUST: what the wheels throw up: effect,
 * pictures, half of the life it is for (0: all); BOXES moves the item box that the game put at its first axis (fx32, world); its poses' height: how far
 * the ground is below, in units of BOX_DROP */
enum { SPHERE = 1, POST, BOX };
enum { SPIN = 1, SOLID, BUMP, CRUSH };
enum { DISC = 1, LOG, PLATE };
enum { NEAR = 1, HAUNT, CHOMP, LINK, DIVE, SUN, SHOT };  /* motion starts as the player comes near; follows the player; chases it; its
 * chain; starts where a racer falls into the water; waits for racers on its way (parameters: the steps at which); starts as the sun
 * reaches a step */
enum { KNOCKED = 1, FLAT, BROKEN, HEAD, GONE, WOBBLE };

#define UNIT 1.6f                       /* world units per MKDS unit */
#define TURN (6.2831853f / 65536.0f)
#define RACER 9.0f                      /* a racer: a ball standing on its position */

#define REACH 40.0f                     /* how far off a platform's surface a racer still counts as on it */
#define TRACK 0x02114718u               /* -> STTrack */

#define HIT_AT 76u                      /* the step an object was hit (0: not), and the way the racer went, kept in its */
#define HIT_X  68u                      /* last parameters: loading the track clears them */
#define HIT_Z  72u
#define BEGAN  64u                      /* NEAR: the step the motion started (0: waits); HAUNT: how far it has faded in */
#define WOBBLES 25u                     /* steps a bumper wobbles for */
#define SEEN   60u                      /* HAUNT: the camera's direction when it appeared */

/* The camera's right hand on the ground plane: cards turn about their vertical only (MKDS 0x020E6CBC). */
static void card_axes(float *rx, float *rz)
{
    float x = (float)(s32)rd32(VIEW_MATRIX), z = (float)(s32)rd32(VIEW_MATRIX + 24u), n = sqrtf(x * x + z * z);
    *rx = n > 1.0f ? x / n : 1.0f;
    *rz = n > 1.0f ? z / n : 0.0f;
}

/* UpdateWater: the sheet drifts on a circle once in 4 swings and rises and falls, held for a while at both ends. */
static void water(const s32 *p, u32 tick, s32 *m)
{
    u32 step = 0x10000u / (u32)p[3], quarter = 0x4000u / step + 1u, half = 0x8000u / step;
    float a = (float)((tick * (step >> 2)) - (u32)p[2]) * 6.2831853f / 65536.0f;
    a = fmodf(a, 6.2831853f);
    u32 t = (tick + quarter) % (2u * half + (u32)p[4] + (u32)p[5]);     /* from the lowest point */
    float level = t < half ? -cosf(3.1415927f * (float)t / (float)half)
                : (t -= half) < (u32)p[4] ? 1.0f
                : (t -= (u32)p[4]) < half ? cosf(3.1415927f * (float)t / (float)half) : -1.0f;
    m[9] += (s32)((float)p[0] * sinf(a));
    m[10] += (s32)((float)p[1] * level);
    m[11] += (s32)((float)p[0] * cosf(a));
}


typedef struct { float x, y, z, yaw, pitch, roll, wide, high, deep; u32 texture; } Pose;

static u32 s_player;                    /* the player's racer */

/* The Chain Chomp on its stake (UpdateWanwanState0-3), MKDS units: how far it is off its usual round. */
static struct { u32 state, frames, tick, began; float x, z, vx, vz, tx, tz, dx, dz, yaw; } s_chomp;

/* The desert's sun (UpdateSun): the step of its round, whole rounds, frame of its flames and how fast they run. */
static struct { u32 tick, at, from, round, frame; float speed; } s_sun;

/* The racers as they were a step ago. */
static struct { u32 racer, tick, going, nav, laps; float x, y, z; } s_run[16];

static float s16_at(u32 a) { return (float)(s16)rd16(a); }

static float turn_to(u32 a, u32 b, float f)
{
    s16 from = (s16)rd16(a), way = (s16)(rd16(b) - rd16(a));
    return ((float)from + (float)way * f) * TURN;
}

static int starts(u32 sets) { return sets == NEAR || sets == DIVE || sets == SHOT; }     /* its motion runs once, from BEGAN on */

/* The pose of an object at a step; 0 while it is hidden. */
static int pose_at(u32 table, u32 o, u32 tick, Pose *p)
{
    memset(p, 0, sizeof *p);
    p->wide = p->high = p->deep = 1.0f;
    u32 track = rd32(o + 80u), sets = rd32(o + 148u);
    if (!track) return 1;
    track += table;
    u32 steps = rd32(track), every = rd32(track + 4u), n = rd32(track + 8u);
    u32 t = (tick + rd32(o + 84u)) % steps;
    if (sets == SUN) t = rd32(o) == PART ? s_sun.frame % steps : s_sun.at % steps;
    if (starts(sets)) {
        s32 since = (s32)(tick - rd32(o + BEGAN));
        t = rd32(o + BEGAN) && since > 0 && (u32)since < steps ? (u32)since : 0;
    }
    u32 k = t / every, next = k + 1u < n ? k + 1u : 0;
    float f = (float)(t - k * every) / (float)(next ? every : steps - k * every);
    u32 a = track + 16u + 24u * k, b = track + 16u + 24u * next;
    if (!rd16(a + 18u) || !rd16(b + 18u)) return 0;
    float v[3];
    for (u32 i = 0; i < 3; i++) {
        float from = (float)(s32)rd32(a + 4u * i), to = (float)(s32)rd32(b + 4u * i);
        v[i] = (from + (to - from) * f) / 4096.0f;
    }
    p->x = v[0]; p->y = v[1]; p->z = v[2];
    p->yaw = turn_to(a + 12u, b + 12u, f);
    p->pitch = turn_to(a + 14u, b + 14u, f);
    p->roll = turn_to(a + 16u, b + 16u, f);
    float w = s16_at(a + 18u), to = s16_at(b + 18u);
    p->wide = ((w < 0) == (to < 0) ? w + (to - w) * f : w) / 4096.0f;      /* mirrored from one key to the next */
    p->high = (s16_at(a + 20u) + (s16_at(b + 20u) - s16_at(a + 20u)) * f) / 4096.0f;
    p->texture = rd16(a + 22u) & 255u;
    float d = (float)(rd16(a + 22u) >> 8), e = (float)(rd16(b + 22u) >> 8);
    p->deep = d > 0 && e > 0 ? (d + (e - d) * f) / 32.0f : p->wide;
    if (sets >= CHOMP && s_chomp.state) {
        float share = sets == CHOMP ? 1.0f : (float)(s32)rd32(o + 168u) / 4096.0f;
        p->x += s_chomp.dx * share * UNIT;
        p->z += s_chomp.dz * share * UNIT;
        if (sets == CHOMP) p->yaw = s_chomp.yaw;
    }
    return 1;
}

/* What is left of an object that was hit k steps ago (InitPushedMotion, UpdateKuriboState2-5, UpdateSman); 0: nothing. */
static int after_hit(u32 o, u32 who, u32 tick, Pose *p)
{
    u32 at = rd32(who + HIT_AT), fate = rd32(o + 88u) >> 8, back = rd32(o + 56u), k = tick - at;
    if (!at || !fate || (back && k >= back + 64u)) return 1;
    if (fate == WOBBLE) {               /* CollideKartWithBound */
        float a = k < WOBBLES ? (0.25f - 0.01f * (float)k) * sinf((float)k * 0.3926991f) : 0;
        p->wide *= 1.0f - a;
        p->high *= 1.0f + a;
        return 1;
    }
    float f = (float)k, whole = back && k >= back ? (float)(k - back) / 64.0f : 1.0f;
    if (fate == HEAD) {
        float low = (float)(s32)rd32(o + 60u) / 4096.0f, fall = 0.125f * UNIT * f * f;
        p->y -= whole < 1.0f ? low * (1.0f - whole) : fall < low ? fall : low;
        return back || fall < low;
    }
    if (whole < 1.0f) {                 /* grows back */
        p->wide *= whole;
        p->deep *= whole;
        p->high *= whole;
        return whole > 0.02f;
    }
    if (fate == KNOCKED) {
        p->x += (float)(s32)rd32(who + HIT_X) / 4096.0f * 1.5f * UNIT * f;
        p->z += (float)(s32)rd32(who + HIT_Z) / 4096.0f * 1.5f * UNIT * f;
        p->y += (4.0f - 0.125f * f) * UNIT * f;
        p->roll += 0x800 * TURN * f;
        return k < 48u;
    }
    if (fate == FLAT) {
        p->high *= k < 4u ? 1.0f + 0.125f * f : 1.5f * powf(0.85f, f - 3.0f);
        return k < 14u;
    }
    return 0;
}

/* rows = scale, pitch, roll, yaw of the pose, then the placed axes */
static void turned(const Pose *p, s32 *m)
{
    float cx = cosf(p->pitch), sx = sinf(p->pitch), cy = cosf(p->yaw), sy = sinf(p->yaw), cz = cosf(p->roll), sz = sinf(p->roll);
    float w = p->wide, h = p->high, d = p->deep, in[9];
    float l[9] = {                      /* roll about z, pitch about x, yaw about y */
        w * (cz * cy + sz * sx * sy), w * sz * cx, w * (-cz * sy + sz * sx * cy),
        h * (-sz * cy + cz * sx * sy), h * cz * cx, h * (sz * sy + cz * sx * cy),
        d * cx * sy, -d * sx, d * cx * cy };
    for (int i = 0; i < 9; i++) in[i] = (float)m[i];
    for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++)
        m[3 * r + c] = (s32)(l[3 * r] * in[c] + l[3 * r + 1] * in[3 + c] + l[3 * r + 2] * in[6 + c]);
}

/* Flat pictures in the camera's plane: v = right, up and back, world. */
static void facing(const Pose *p, const float *v, s32 *m)
{
    float c = cosf(p->roll), s = sinf(p->roll), sx = (float)m[0] * p->wide, sy = (float)m[4] * p->high, sz = (float)m[8];
    float side = p->yaw / TURN * 64.0f;
    for (int i = 0; i < 3; i++) {
        m[i] = (s32)(sx * (c * v[i] + s * v[3 + i]));
        m[3 + i] = (s32)(sy * (c * v[3 + i] - s * v[i]));
        m[6 + i] = (s32)(sz * v[6 + i]);
        m[9 + i] += (s32)(side * v[i]);
    }
}

/* Objects that do something to racers, as they stand at step s_hot_tick. */
typedef struct { u32 o; float x, y, z, size[3], ax[2], az[2], up[3], rise[2]; u32 shape, does; int down, tilted; } Hot;
static Hot s_hot[MOST];
static u32 s_nhot, s_hot_tick, s_file, s_seen, s_table, s_first, s_objects;      /* the chunk, its table, its first object */

/* Platforms that take racers along: the unit axes and the place a step ago and now, world units. */
typedef struct { float ax[9], at[3]; } Frame;
typedef struct { Frame was, is; float size[3]; u32 kind; } Ride;
static Ride s_ride[32];
static u32 s_nride;

/* rows of the object's matrix (its axes, turned by its motion) and its place at a step; 0 while it is hidden */
static int placed_at(u32 t, u32 o, u32 tick, s32 *m)
{
    Pose p;
    if (!pose_at(t, o, tick, &p)) return 0;
    for (u32 i = 0; i < 9; i++) m[i] = (s32)rd32(o + 20u + 4u * i);
    turned(&p, m);
    m[9] = (s32)rd32(o + 8u) + (s32)(p.x * 4096.0f);
    m[10] = (s32)rd32(o + 12u) + (s32)(p.y * 4096.0f);
    m[11] = (s32)rd32(o + 16u) + (s32)(p.z * 4096.0f);
    return 1;
}

static int frame_at(u32 t, u32 o, u32 tick, Frame *f)
{
    s32 m[12];
    if (!placed_at(t, o, tick, m)) return 0;
    for (u32 r = 0; r < 3; r++) {
        float x = (float)m[3 * r], y = (float)m[3 * r + 1], z = (float)m[3 * r + 2], n = sqrtf(x * x + y * y + z * z);
        if (n < 1.0f) return 0;
        f->ax[3 * r] = x / n; f->ax[3 * r + 1] = y / n; f->ax[3 * r + 2] = z / n;
        f->at[r] = (float)m[9 + r] / 4096.0f;
    }
    return 1;
}

/* Floors of moving platforms are triangles of the track's own collision (STTrack +0x238; 3 indices into the vectors at
 * +0x234: a corner and two edges, fx32 >> 3; normal): put them where the platform is, and every test of the game sees them. */
static void move_floor(u32 t, u32 o, u32 tick)
{
    u32 n = rd32(o + 140u), from = rd32(o + 144u), track = rd32(TRACK);
    s32 m[12];
    if (!n || !sasr_is_ram(track) || !placed_at(t, o, tick, m)) return;
    u32 tris = rd32(track + 0x238u) + 16u * rd32(o + 136u), pool = rd32(track + 0x234u);
    if (!sasr_is_ram(tris) || !sasr_is_ram(pool)) return;
    for (u32 c = t + from; n--; tris += 16u, c += 36u) {
        float p[3][3];
        for (u32 i = 0; i < 3; i++) {
            float v[3];
            for (u32 k = 0; k < 3; k++) v[k] = (float)(s32)rd32(c + 12u * i + 4u * k) / 1048576.0f;
            for (u32 k = 0; k < 3; k++) p[i][k] = v[0] * (float)m[k] + v[1] * (float)m[3 + k] + v[2] * (float)m[6 + k];
        }
        float e[2][3];
        for (u32 k = 0; k < 3; k++) { e[0][k] = p[1][k] - p[0][k]; e[1][k] = p[2][k] - p[0][k]; }
        for (u32 k = 0; k < 3; k++) {
            wr32(pool + 12u * rd16(tris) + 4u * k, (u32)(((s32)p[0][k] + m[9 + k]) >> 3));
            wr32(pool + 12u * rd16(tris + 2u) + 4u * k, (u32)(s32)(e[0][k] / 8.0f));
            wr32(pool + 12u * rd16(tris + 4u) + 4u * k, (u32)(s32)(e[1][k] / 8.0f));
        }
        float x = e[0][1] * e[1][2] - e[0][2] * e[1][1], y = e[0][2] * e[1][0] - e[0][0] * e[1][2], z = e[0][0] * e[1][1] - e[0][1] * e[1][0];
        float one = 4096.0f / sqrtf(x * x + y * y + z * z);
        if (y < 0) one = -one;
        wr16(tris + 6u, (u16)(s16)(x * one)); wr16(tris + 8u, (u16)(s16)(y * one)); wr16(tris + 10u, (u16)(s16)(z * one));
    }
}

static void heat(u32 tick);

static int ready(u32 tick)
{
    if (!s_file || tick - s_seen > 8u || rd32(s_file + TOBJ_MARK) != TOBJ_MAGIC) return 0;
    if (s_hot_tick != tick) heat(tick);
    return 1;
}

/* The way a platform takes a racer on it this step, and how far it turns it (func_020e0680); 0: on none. */
int sasr_track_objects_carry(u32 r, u32 tick, float *way, float *turn)
{
    *turn = 0;
    if (!ready(tick)) return 0;
    float p[3], v[3];
    for (u32 k = 0; k < 3; k++) p[k] = (float)(s32)rd32(r + 4u + 4u * k) / 4096.0f;
    for (const Ride *q = s_ride; q < s_ride + s_nride; q++) {
        for (u32 i = 0; i < 3; i++) {
            v[i] = 0;
            for (u32 k = 0; k < 3; k++) v[i] += (p[k] - q->was.at[k]) * q->was.ax[3 * i + k];
        }
        float d = hypotf(v[0], v[2]);
        if (q->kind == DISC ? fabsf(v[1]) > REACH || d > q->size[0]
            : q->kind == LOG ? d > q->size[0] + REACH || v[1] < q->size[1] || v[1] > q->size[2]
                             : fabsf(v[1]) > REACH || fabsf(v[0]) > q->size[0] || v[2] < q->size[1] || v[2] > q->size[2]) continue;
        for (u32 k = 0; k < 3; k++) way[k] = q->is.at[k] + v[0] * q->is.ax[k] + v[1] * q->is.ax[3 + k] + v[2] * q->is.ax[6 + k] - p[k];
        if (q->kind != PLATE) way[1] = 0;       /* these keep their shape under the racer */
        if (q->kind == DISC) {
            const float *a = q->was.ax + 6, *b = q->is.ax + 6;
            *turn = atan2f(a[2] * b[0] - a[0] * b[2], a[0] * b[0] + a[2] * b[2]);
        }
        return 1;
    }
    return 0;
}

static void heat(u32 tick)
{
    s_nhot = s_nride = 0;
    s_hot_tick = tick;
    u32 t = s_file + LIST_START + rd32(s_file + TOBJ_MARK + 4u), n = rd32(t + 12u), o = t + 16u + 8u * rd32(t + 8u);
    for (; n-- && s_nhot < MOST; o += 4u * OBJ_WORDS) {
        if (rd32(o) == PART || rd32(o) == BOXES) continue;
        u32 hit = rd32(o + 88u), at = rd32(o + HIT_AT), back = rd32(o + 56u);
        move_floor(t, o, tick);
        if (rd32(o + 120u) && s_nride < 32u) {
            Ride *q = &s_ride[s_nride];
            q->kind = rd32(o + 120u);
            for (u32 i = 0; i < 3; i++) q->size[i] = (float)(s32)rd32(o + 124u + 4u * i) / 4096.0f;
            s_nride += (u32)(frame_at(t, o, tick - 1u, &q->was) && frame_at(t, o, tick, &q->is));
        }
        if (!(hit & 15u) || (at && hit >> 8 && hit >> 8 != WOBBLE && (!back || tick - at < back + 64u))) continue;
        Pose p, q;
        if (!pose_at(t, o, tick, &p)) continue;
        Hot *h = &s_hot[s_nhot++];
        h->o = o;
        h->shape = hit & 15u;
        h->does = hit >> 4 & 15u;
        h->x = (float)(s32)rd32(o + 8u) / 4096.0f + p.x;
        h->y = (float)(s32)rd32(o + 12u) / 4096.0f + p.y + (float)(s32)rd32(o + 104u) / 4096.0f * p.high;
        h->z = (float)(s32)rd32(o + 16u) / 4096.0f + p.z;
        float w = fabsf(p.wide);
        for (u32 i = 0; i < 3; i++) h->size[i] = (float)(s32)rd32(o + 92u + 4u * i) / 4096.0f * (i == 1 ? p.high : w);
        if (!pose_at(t, o, tick - 1u, &q)) q = p;
        h->down = p.y < q.y - 1.0f;
        h->tilted = 0;
        if (h->shape == BOX) {
            s32 m[9];
            for (u32 i = 0; i < 9; i++) m[i] = (s32)rd32(o + 20u + 4u * i);
            if (rd32(o) != STILL) { m[0] = m[4] = m[8] = 4096; m[1] = m[2] = m[3] = m[5] = m[6] = m[7] = 0; }
            else turned(&p, m);
            float a = hypotf((float)m[0], (float)m[2]), b = hypotf((float)m[6], (float)m[8]);
            h->ax[0] = a > 0 ? (float)m[0] / a : 1; h->ax[1] = a > 0 ? (float)m[2] / a : 0;
            h->az[0] = b > 0 ? (float)m[6] / b : 0; h->az[1] = b > 0 ? (float)m[8] / b : 1;
            float aside = (float)(s32)rd32(o + 112u) / 4096.0f, ahead = (float)(s32)rd32(o + 116u) / 4096.0f;
            Frame f;
            if (p.pitch != 0 && rd32(o) == STILL && frame_at(t, o, tick, &f)) {      /* a raised drawbridge: its own axes in space */
                float lift = (float)(s32)rd32(o + 104u) / 4096.0f;
                h->tilted = 1;
                h->ax[0] = f.ax[0]; h->ax[1] = f.ax[2]; h->az[0] = f.ax[6]; h->az[1] = f.ax[8];
                h->rise[0] = f.ax[1]; h->rise[1] = f.ax[7];
                for (u32 i = 0; i < 3; i++) h->up[i] = f.ax[3 + i];
                h->x = f.at[0] + lift * f.ax[3]; h->z = f.at[2] + lift * f.ax[5];
                h->y = f.at[1] + lift * f.ax[4] + aside * f.ax[1] + ahead * f.ax[7];
            }
            h->x += aside * h->ax[0] + ahead * h->az[0];
            h->z += aside * h->ax[1] + ahead * h->az[1];
            if (h->does == BUMP && q.yaw == p.yaw) h->does = SOLID;      /* a flipper at rest */
        }
    }
}

/* How deep the ball (dx, dy, dz from the object's centre, radius r) is in it, and the way out on the ground. */
static float depth(const Hot *h, float dx, float dy, float dz, float r, float *nx, float *nz)
{
    float d = hypotf(dx, dz), in;
    *nx = d > 0.01f ? dx / d : 1; *nz = d > 0.01f ? dz / d : 0;
    if (h->shape == SPHERE) return h->size[0] + r - sqrtf(d * d + dy * dy);
    if (fabsf(h->tilted ? dx * h->up[0] + dy * h->up[1] + dz * h->up[2] : dy) > h->size[1] + r) return -1;
    if (h->shape == POST) return h->size[0] + r - d;
    float u = dx * h->ax[0] + dz * h->ax[1], v = dx * h->az[0] + dz * h->az[1];
    if (h->tilted) { u += dy * h->rise[0]; v += dy * h->rise[1]; }
    float iu = h->size[0] + r - fabsf(u), iv = h->size[2] + r - fabsf(v);
    int side = iu < iv;
    in = side ? iu : iv;
    float s = (side ? u : v) < 0 ? -1.0f : 1.0f;
    *nx = s * (side ? h->ax[0] : h->az[0]); *nz = s * (side ? h->ax[1] : h->az[1]);
    return in;
}

/* The surface at a step: its place says how high, or the sheet of water that rises and falls. */
static float level_of(u32 o, u32 tick)
{
    u32 sheet = rd32(o + 160u);
    if (!sheet) return (float)(s32)rd32(o + 12u) / 4096.0f;
    s32 p[6], m[12] = { 0 };
    sheet = s_first + 4u * OBJ_WORDS * (sheet - 1u);
    for (u32 i = 0; i < 6; i++) p[i] = (s32)rd32(sheet + 56u + 4u * i);
    m[10] = (s32)rd32(sheet + 12u);
    water(p, tick, m);
    return (float)m[10] / 4096.0f;
}

/* The view from where the player went into the water, until it is put back on the road (MKDS: mEntryUpdateHold). */
static struct { u32 since; int kept; s32 eye[3], target[3]; float level; } s_view;

int sasr_track_camera_held(s32 *eye, s32 *target)
{
    if (!s_view.since) return 0;
    if (!s_view.kept) {
        memcpy(s_view.eye, eye, sizeof s_view.eye);
        memcpy(s_view.target, target, sizeof s_view.target);
        s_view.kept = 1;
    }
    memcpy(eye, s_view.eye, sizeof s_view.eye);
    memcpy(target, s_view.target, sizeof s_view.target);
    return 1;
}

/* Starts the splash of a racer that just fell through the surface (ApplyKartWaterDepth): the player's own, or the one of the
 * others that has been still for longest. */
static void dive(u32 r, u32 tick, float was, float x, float y, float z)
{
    u32 others = rd32(r + 0x834u) != 0, best = 0, group, end = s_first + 4u * OBJ_WORDS * s_objects, o;
    float level = 0;
    for (o = s_first; o < end; o += 4u * OBJ_WORDS) {
        if (rd32(o + 148u) != DIVE || rd32(o + 164u) != others) continue;
        if (!best) {
            level = level_of(o, tick);
            float at = level - (float)(s32)rd32(o + 152u) / 4096.0f;
            if (was <= at || y > at) return;
        }
        if (!best || rd32(o + BEGAN) < rd32(best + BEGAN)) best = o;
    }
    if (!best) return;
    if (!others) { s_view.since = tick ? tick : 1u; s_view.kept = 0; s_view.level = level; }
    group = rd32(best + 156u);
    for (o = s_first; o < end; o += 4u * OBJ_WORDS) {
        if (rd32(o + 148u) != DIVE || rd32(o + 156u) != group) continue;
        wr32(o + 8u, (u32)(s32)(x * 4096.0f));
        wr32(o + 12u, (u32)(s32)(level * 4096.0f));
        wr32(o + 16u, (u32)(s32)(z * 4096.0f));
        wr32(o + BEGAN, tick ? tick : 1u);
    }
    if (getenv("SASR_LOG_HITS")) SLOG_I("objects: racer %08X into the water at %.0f %.0f %.0f", r, x, level, z);
}

/* Once a step for every racer: what it did since the last one. */
static void follow(u32 r, u32 tick, float x, float y, float z)
{
    u32 a = 0, nav = rd32(r + 0xB50u);
    while (a < 15u && s_run[a].racer && s_run[a].racer != r) a++;
    u32 gone = tick - s_run[a].tick;
    if (s_view.since && rd32(r + 0x834u) == 0 && (gone > 60u || y > s_view.level + 5.0f || tick - s_view.since > 240u)) s_view.since = 0;
    if (s_run[a].racer != r || gone > 600u) {        /* another race */
        s_run[a].racer = r; s_run[a].going = 0; s_run[a].laps = 0;
    } else if (gone == 1u) {
        float vy = (float)(s32)rd32(r + 0xA64u) / 4096.0f;
        if (vy < -2.0f * UNIT && s_run[a].y - y < 60.0f) dive(r, tick, s_run[a].y, x, y, z);
        if (s_run[a].nav > 20u && nav < s_run[a].nav / 4u && s_run[a].going > 600u) s_run[a].laps++;       /* not over the line at the start */
        s_run[a].going += hypotf(x - s_run[a].x, z - s_run[a].z) > 1.0f;
    }
    s_run[a].tick = tick; s_run[a].nav = nav;
    s_run[a].x = x; s_run[a].y = y; s_run[a].z = z;
}

int sasr_track_objects_touch(u32 r, u32 tick, int proof, float *nx, float *nz)
{
    if (rd32(r + 0x834u) == 0) s_player = r;
    if (!ready(tick)) return SASR_TOUCH_NONE;
    follow(r, tick, (float)(s32)rd32(r + 4u) / 4096.0f, (float)(s32)rd32(r + 8u) / 4096.0f, (float)(s32)rd32(r + 12u) / 4096.0f);
    float x = (float)(s32)rd32(r + 4u) / 4096.0f, y = (float)(s32)rd32(r + 8u) / 4096.0f + RACER, z = (float)(s32)rd32(r + 12u) / 4096.0f;
    float vx = (float)(s32)rd32(r + 0xA60u), vz = (float)(s32)rd32(r + 0xA68u), v = hypotf(vx, vz);
    for (u32 i = 0; i < s_nhot; i++) {
        Hot *h = &s_hot[i];
        float dx = x - h->x, dy = y - h->y, dz = z - h->z;
        if (depth(h, dx, dy, dz, RACER, nx, nz) <= 0) continue;
        if (proof != 1) sasr_track_sounds_touch((h->o - s_first) / (4u * OBJ_WORDS), r, tick, proof == 2);
        u32 does = h->does;
        if (does == CRUSH) does = h->down && dy < 0 && 5 * (dx * dx + dz * dz) < 4 * dy * dy ? SPIN : SOLID;
        if (rd32(h->o + 88u) >> 8 == WOBBLE) {
            u32 at = rd32(h->o + HIT_AT);
            if (!at || tick - at >= WOBBLES) wr32(h->o + HIT_AT, tick ? tick : 1u);
        } else if (rd32(h->o + 88u) >> 8 && (does != SOLID || v > 3 * UNIT * 4096.0f || proof)) {      /* gives way */
            wr32(h->o + HIT_AT, tick ? tick : 1u);
            wr32(h->o + HIT_X, v > 0 ? (u32)(s32)(vx / v * 4096.0f) : 0);
            wr32(h->o + HIT_Z, v > 0 ? (u32)(s32)(vz / v * 4096.0f) : 0);
            *h = s_hot[--s_nhot];
        }
        if (proof && does == SPIN) return SASR_TOUCH_NONE;
        return does == SPIN ? SASR_TOUCH_SPIN : does == BUMP ? SASR_TOUCH_BUMP : SASR_TOUCH_SOLID;
    }
    return SASR_TOUCH_NONE;
}

static float player(u32 k) { return (float)(s32)rd32(s_player + 4u + 4u * k) / 4096.0f; }

/* Has the player come where this object minds it? */
static int minds(u32 o)
{
    if (!s_player) return 0;
    float x = player(0) - (float)(s32)rd32(o + 152u) / 4096.0f, z = player(2) - (float)(s32)rd32(o + 156u) / 4096.0f;
    float far = hypotf(x, z), a = (float)rd32(o + 164u) * TURN;
    return far < (float)(s32)rd32(o + 160u) / 4096.0f && x * sinf(a) + z * cosf(a) >= far * (float)(s32)rd32(o + 168u) / 4096.0f;
}

/* One step of the lunge. reach: of the chain, size: the ball's radius; the centre is the stake. */
static void chase(u32 t, u32 o, u32 tick)
{
    float reach = (float)(s32)rd32(o + 172u) / 4096.0f, size = (float)(s32)rd32(o + 92u) / 4096.0f / UNIT;
    float cx = (float)(s32)rd32(o + 8u) / 4096.0f, cz = (float)(s32)rd32(o + 16u) / 4096.0f;
    u32 was = s_chomp.state;
    Pose p, q;
    s_chomp.state = 0;                  /* its place on the usual round */
    int there = pose_at(t, o, tick, &p) && pose_at(t, o, tick - 1u, &q);
    s_chomp.state = was;
    if (!there) return;
    s_chomp.frames++;
    if (!was) {
        if (!minds(o)) return;
        s_chomp.state = 1; s_chomp.frames = 0; s_chomp.began = tick;
        s_chomp.x = p.x / UNIT; s_chomp.z = p.z / UNIT;
        s_chomp.vx = (p.x - q.x) / UNIT; s_chomp.vz = (p.z - q.z) / UNIT;
        s_chomp.tx = (player(0) - cx) / UNIT; s_chomp.tz = (player(2) - cz) / UNIT;
        float far = hypotf(s_chomp.tx, s_chomp.tz), to = far > size ? far - size / 2 : far;
        if (to > reach) to = reach;
        if (far > 0) { s_chomp.tx *= to / far; s_chomp.tz *= to / far; }
        s_chomp.yaw = p.yaw;
    } else if (was == 1) {              /* at the player, as far as the chain goes */
        float ax = s_chomp.tx - s_chomp.x, az = s_chomp.tz - s_chomp.z, a = hypotf(ax, az);
        s_chomp.vx += ax / 128.0f; s_chomp.vz += az / 128.0f;
        if (hypotf(s_chomp.vx, s_chomp.vz) >= 8.0f) { s_chomp.vx *= 0.7f; s_chomp.vz *= 0.7f; }
        if (a < size / 2) { s_chomp.vx /= 2; s_chomp.vz /= 2; }
        else s_chomp.yaw = atan2f(ax, az);
        float side = s_chomp.vx * az - s_chomp.vz * ax;
        if (10 * a * a < side * side) { s_chomp.vx /= 2; s_chomp.vz /= 2; }
        s_chomp.x += s_chomp.vx; s_chomp.z += s_chomp.vz;
        float far = hypotf(s_chomp.x, s_chomp.z);
        if (far > reach) { s_chomp.x *= reach / far; s_chomp.z *= reach / far; }
        if (s_chomp.frames >= 180u) { s_chomp.state = 2; s_chomp.frames = 0; }
    } else if (was == 2) {              /* back towards the stake */
        if (hypotf(s_chomp.x, s_chomp.z) >= reach * 0.75f - 2 * size) {
            s_chomp.vx -= s_chomp.x / 1024.0f; s_chomp.vz -= s_chomp.z / 1024.0f;
            if (hypotf(s_chomp.vx, s_chomp.vz) >= 1.0f) { s_chomp.vx *= 0.9f; s_chomp.vz *= 0.9f; }
            s_chomp.x += s_chomp.vx; s_chomp.z += s_chomp.vz;
        }
        if (s_chomp.frames >= 180u) { s_chomp.state = 3; s_chomp.frames = 0; s_chomp.tx = s_chomp.x - p.x / UNIT; s_chomp.tz = s_chomp.z - p.z / UNIT; }
    } else {                            /* and onto its round again, which starts anew there in MKDS */
        float left = 1.0f - (float)s_chomp.frames / 90.0f;
        if (left <= 0) { s_chomp.state = 0; return; }
        s_chomp.x = p.x / UNIT + s_chomp.tx * left; s_chomp.z = p.z / UNIT + s_chomp.tz * left;
        s_chomp.yaw = p.yaw;
    }
    s_chomp.dx = s_chomp.x - p.x / UNIT;
    s_chomp.dz = s_chomp.z - p.z / UNIT;
}

/* A step of the sun: it sets out once somebody is in the second lap, and swings at each of its places as soon as a racer is
 * within 1200 units. */
static void shine(u32 t, u32 o, u32 tick)
{
    int go = s_sun.at || s_sun.round, hot = 0;
    Pose p;
    for (u32 i = 0; i < 16u && !go; i++) go = s_run[i].racer && tick - s_run[i].tick < 600u && s_run[i].laps;
    for (u32 i = 0; i < 6u; i++) {
        u32 stop = rd32(o + 56u + 4u * i);
        if (!stop) break;
        hot |= s_sun.at > stop && s_sun.at <= stop + 37u;
        if (s_sun.at != stop || !pose_at(t, o, tick, &p)) continue;
        go = 0;
        for (u32 k = 0; k < 16u; k++)
            go |= s_run[k].racer && tick - s_run[k].tick < 600u
                  && hypotf(s_run[k].x - (float)(s32)rd32(o + 8u) / 4096.0f - p.x, s_run[k].z - (float)(s32)rd32(o + 16u) / 4096.0f - p.z) < 1200.0f * UNIT;
    }
    s_sun.speed += hot ? 0.1f : -0.1f;
    s_sun.speed = s_sun.speed < 1 ? 1 : s_sun.speed > 8 ? 8 : s_sun.speed;
    s_sun.frame = (s_sun.frame + (u32)s_sun.speed) % 180u;
    if (go && ++s_sun.at >= rd32(t + rd32(o + 80u))) { s_sun.at = 0; s_sun.round++; }
}

/* Starts what waits for the player. */
static void set_off(u32 t, u32 o, u32 tick)
{
    u32 sets = rd32(o + 148u);
    if (starts(sets)) {
        u32 at = rd32(o + BEGAN), track = rd32(o + 80u);
        if (at && (tick < at || tick - at >= rd32(t + track))) wr32(o + BEGAN, at = 0);
        if (at || !track || sets == DIVE) return;
        if (sets == NEAR ? minds(o) : s_sun.from < rd32(o + 156u) && rd32(o + 156u) <= s_sun.at && (s_sun.round & 1u) == rd32(o + 160u)) {
            wr32(o + BEGAN, tick ? tick : 1u);
            if (sets == SHOT && getenv("SASR_LOG_HITS")) SLOG_I("objects: step %u: the sun drops a fireball (round %u, step %u)", tick, s_sun.round, s_sun.at);
        }
    } else if (sets == SUN) {
        if (rd32(o) == PART) return;
        if (tick < s_sun.tick) memset(&s_sun, 0, sizeof s_sun);
        s_sun.from = s_sun.at;
        for (u32 k = tick - s_sun.tick > 8u ? tick - 1u : s_sun.tick; k != tick; k++) shine(t, o, k + 1u);
        s_sun.tick = tick;
    } else if (sets == CHOMP) {
        if (tick - s_chomp.tick > 8u) memset(&s_chomp, 0, sizeof s_chomp);
        else for (u32 k = s_chomp.tick + 1u; k != tick + 1u; k++) chase(t, o, k);
        s_chomp.tick = tick;
    }
}

/* Ghosts about the player (UpdateTeresa): their place is relative to where the camera looked when they appeared. */
static int haunt(u32 o, Pose *p, s32 *m)
{
    u32 in = rd32(o + BEGAN), levels = rd32(o + 56u);
    if (minds(o)) in += in < 32u; else in -= in > 0;
    wr32(o + BEGAN, in);
    u32 level = p->texture % levels, most = in * levels / 32u;
    if (!in || !most || !s_player) return 0;
    if (!level || in < 3u) {                       /* just appearing: from now on it keeps to this side */
        float rx, rz;
        card_axes(&rx, &rz);
        wr32(o + SEEN, (u32)(s32)(atan2f(rz, -rx) / TURN));
    }
    if (level >= most) p->texture -= level - most + 1u;
    float a = (float)(s32)rd32(o + SEEN) * TURN, c = cosf(a), s = sinf(a);
    m[9] = (s32)((player(0) + p->x * c + p->z * s) * 4096.0f);
    m[11] = (s32)((player(2) - p->x * s + p->z * c) * 4096.0f);
    p->x = p->z = 0;
    return 1;
}

/* An object's matrix in the camera's space. The game scales the world by 1/8 before a chunk draws, which leaves its matrix 9 bits of
 * the camera's direction: multiplied onto that, an object far from the origin shook by several units as the camera turned. The
 * track's own pieces keep all 12 bits (their size is multiplied in first), and so does this. */
static void seen(const s32 *m, const s32 *cam, s32 *out)
{
    for (u32 r = 0; r < 4; r++) for (u32 c = 0; c < 3; c++) {
        s64 v = (s64)m[3 * r] * cam[c] + (s64)m[3 * r + 1] * cam[3 + c] + (s64)m[3 * r + 2] * cam[6 + c];
        out[3 * r + c] = (s32)(v >> 15) + (r == 3 ? cam[9 + c] : 0);
    }
}

/* What wheels throw up on grass, sand, mud ... (effects of MKDS's RaceEffect.spa, as Nitro's SPL library moves them). Lengths and speeds
 * in the effects' unit, 16 of the track's; "own": for the player, else for the others. Emitters: one behind the kart or one per rear wheel. */
typedef struct {
    u8 wheels, follows, life, others_life, every, others_every, sizes, vary, in, out, random_angle, push_every;
    float up, radius, burst, along, carry;              /* emitter: height, size; speed away from its centre, along its axis; share of the kart's */
    float size, wide, from, mid, to, keep, pull;        /* size over the life: from until in, mid, to from out on (255ths); share of the speed kept */
    float spin_least, spin_most, push, push_up;         /* 65536 a turn */
} Effect;
static const Effect k_dust[9] = {
    [1] = { 0, 0, 12, 10, 3, 5, 51, 0, 0, 0, 0, 0,      -0.075f, 0.15f, 0.0049f, 0, 0.7f,       0.36f, 1.5f, 1, 0.654f, 1.8f, 0.906f, 0,            0, 0, 0, 0 },
    [2] = { 0, 0, 12, 10, 3, 5, 51, 0, 0, 0, 0, 0,      -0.075f, 0.15f, 0.0049f, 0, 0.7f,       0.36f, 1.5f, 1, 0.654f, 1.8f, 0.906f, 0,            0, 0, 0, 0 },
    [3] = { 1, 0, 16, 12, 4, 6, 70, 82, 0, 153, 1, 0,   0, 0.223f, 0.0449f, 0.1116f, 0,         0.15f, 0.6245f, 1, 1, 0, 0.984f, 0.00537f,         -3046, 3045, 0, 0 },
    [4] = { 1, 0, 14, 11, 7, 11, 76, 54, 0, 0, 1, 0,    0.0745f, 0.1f, 0.0098f, 0.0898f, 0,     0.18f, 1, 1, 1.1f, 1.9f, 0.994f, 0.00586f,         0, 0, 0, 0 },
    [5] = { 1, 1, 6, 6, 6, 6, 65, 0, 0, 0, 0, 0,        0.1f, 0.1f, 0.001f, 0.0649f, 0,         0.22f, 1.2f, 0.83f, 0.83f, 1.814f, 1.0195f, 0.00195f, 0, 0, 0, 0 },
    /* mud: MKDS also gives it 0.7 of the speed, which here would hide it in front of the wide cars */
    [6] = { 1, 0, 20, 20, 7, 7, 65, 0, 130, 130, 1, 4,  0.05f, 0.1f, 0.0198f, 0.0398f, 0,       0.175f, 1, 1.457f, 1, 0.2f, 0.982f, 0,             0, 0, 0.00977f, 0.00977f },
    [7] = { 1, 0, 12, 12, 6, 6, 65, 0, 0, 153, 0, 0,    0.05f, 0.2f, 0.0298f, 0.0698f, 0,       0.175f, 0.952f, 1, 0.476f, 0.208f, 0.984f, 0.00488f, 0, 0, 0, 0 },
    [8] = { 0, 0, 24, 24, 6, 6, 19, 31, 0, 0, 1, 12,    0, 0.3f, 0.0598f, 0.1348f, 0.9f,        0.12f, 1, 1, 1, 1, 0.926f, 0.00195f,               1827, 4019, 0.0298f, 0.00977f },
};
#define GRAIN (16.0f * UNIT)            /* world units per unit of an effect */
#define GRAINS 48u                      /* the converter leaves room for as many (DUST_MOST) */
#define WHEEL_SIDE 9.0f                 /* the rear wheels, world units from the racer's position */
#define WHEEL_BACK 9.0f
#define MIDDLE 8.0f                     /* what is thrown up behind the kart starts at its middle's height */
#define DUST_FAR 500.0f                 /* from the player: farther racers throw up nothing */
#define SLOW 1.76f                      /* and slower ones, world units a step */
typedef struct { u32 effect, age, life, look, racer; float x, y, z, vx, vy, vz, size, roll, spin; } Grain;
static Grain s_grain[GRAINS];
static struct { u32 racer, effect, tick, since; float x, y, z; } s_wheel[16];
static u32 s_dust_tick;

static float chance(void)               /* 0..1, not from the game's own dice */
{
    static u32 seed = 1;
    seed = seed * 1664525u + 1013904223u;
    return (float)(seed >> 8) / 16777216.0f;
}
static float either(float most) { return most * (2.0f * chance() - 1.0f); }

/* Racer r (every update) drives over ground that throws up dust. */
void sasr_track_dust(u32 r, u32 effect, u32 tick)
{
    u32 i = 0, old = 0;
    if (!effect || effect > 8u) return;
    for (; i < 16u && s_wheel[i].racer != r; i++) if (tick - s_wheel[i].tick > tick - s_wheel[old].tick) old = i;
    if (i == 16u) { i = old; s_wheel[i].racer = r; s_wheel[i].effect = 0; }
    if (s_wheel[i].effect != effect || tick - s_wheel[i].tick > 2u) s_wheel[i].since = 0;
    s_wheel[i].effect = effect;
    s_wheel[i].tick = tick;
}

static void throw_up(u32 r, u32 effect, const Effect *e, int own, int side)
{
    float at[3], v[3], ax[9], way[3], n, share;
    u32 k = 0;
    while (k < GRAINS && s_grain[k].effect) k++;
    if (k == GRAINS) return;
    for (u32 i = 0; i < 3; i++) { at[i] = (float)(s32)rd32(r + 4u + 4u * i) / 4096.0f; v[i] = (float)(s32)rd32(r + 0xA60u + 4u * i) / 4096.0f; }
    for (u32 i = 0; i < 9; i++) ax[i] = (float)(s32)rd32(r + 0xFCu + 4u * i) / 4096.0f;
    Grain *g = &s_grain[k];
    do { way[0] = either(1); way[1] = either(1); way[2] = either(1); n = sqrtf(way[0] * way[0] + way[1] * way[1] + way[2] * way[2]); } while (n > 1.0f || n < 0.01f);
    if (effect <= 3u) { way[1] = 0; n = hypotf(way[0], way[2]) + 0.001f; }       /* a disc */
    if (effect == 6u || effect == 8u) way[1] = fabsf(way[1]);                   /* half a ball */
    if (effect == 3u || effect == 8u) { way[0] /= n; way[1] /= n; way[2] /= n; n = 1; }   /* its edge */
    share = 1.0f + either((float)e->vary / 256.0f);
    float carry = e->carry, back = e->wheels ? WHEEL_BACK : 5.0f * UNIT;
    float *p = &g->x, *pv = &g->vx;
    for (u32 i = 0; i < 3; i++) {
        float axis = e->wheels ? 0.45f * (float)side * ax[i] + 0.8f * ax[3 + i] - 0.45f * ax[6 + i] : i == 1u ? 1.0f : 0.0f;
        p[i] = at[i] - back * ax[6 + i] + (e->wheels ? WHEEL_SIDE * (float)side * ax[i] : 0) + GRAIN * (e->radius * way[i] + (i == 1u ? e->up : 0))
             + (e->wheels || effect == 8u ? 0 : MIDDLE * ax[3 + i]);
        pv[i] = GRAIN * share * (e->burst * way[i] / n + e->along * axis) + carry * v[i];
    }
    g->effect = effect; g->age = 0; g->racer = r;
    g->life = own ? e->life : e->others_life;
    g->look = (u32)(chance() * 255.0f);
    g->size = e->size * (1.0f - chance() * (float)e->sizes / 256.0f);
    g->roll = e->random_angle ? chance() * 65536.0f * TURN : 0;
    g->spin = (e->spin_least + chance() * (e->spin_most - e->spin_least)) * TURN;
}

/* One step of all dust. */
static void dust_step(u32 tick)
{
    for (u32 i = 0; i < GRAINS; i++) {
        Grain *g = &s_grain[i];
        const Effect *e = &k_dust[g->effect];
        if (!g->effect) continue;
        if (++g->age >= g->life) { g->effect = 0; continue; }
        g->vx *= e->keep; g->vz *= e->keep; g->vy = g->vy * e->keep - GRAIN * e->pull;
        if (e->push_every && g->age % e->push_every == 0) { g->vx += either(GRAIN * e->push); g->vy += either(GRAIN * e->push_up); g->vz += either(GRAIN * e->push); }
        g->x += g->vx; g->y += g->vy; g->z += g->vz;
        g->roll += g->spin;
    }
    for (u32 i = 0; i < 16u; i++) {
        u32 r = s_wheel[i].racer, effect = s_wheel[i].effect;
        if (!r || !effect || tick - s_wheel[i].tick > 2u || !sasr_is_ram(r)) continue;
        const Effect *e = &k_dust[effect];
        float now[3];
        for (u32 k = 0; k < 3; k++) now[k] = (float)(s32)rd32(r + 4u + 4u * k) / 4096.0f;
        if (e->follows && s_wheel[i].since)
            for (Grain *g = s_grain; g < s_grain + GRAINS; g++)
                if (g->effect == effect && g->racer == r) { g->x += now[0] - s_wheel[i].x; g->y += now[1] - s_wheel[i].y; g->z += now[2] - s_wheel[i].z; }
        s_wheel[i].x = now[0]; s_wheel[i].y = now[1]; s_wheel[i].z = now[2];
        int own = rd32(r + 0x834u) == 0;
        u32 since = s_wheel[i].since++;
        if (since % (own ? e->every : e->others_every)) continue;
        if (s_player && hypotf(now[0] - player(0), now[2] - player(2)) > DUST_FAR) continue;
        if (hypotf((float)(s32)rd32(r + 0xA60u), (float)(s32)rd32(r + 0xA68u)) < SLOW * 4096.0f) continue;
        if (!e->wheels) throw_up(r, effect, e, own, 0);
        else { throw_up(r, effect, e, own, 1); throw_up(r, effect, e, own, -1); }
    }
}

/* A piece at a matrix (rows x, y, z, place; world) into the room of the list; 0: full. */
static int put(u32 file, u32 list, u32 pieces, u32 piece, u32 room, const s32 *m, const s32 *cam, int turns /* to the camera */, u32 *at)
{
    u32 from = rd32(pieces + 8u * piece), size = rd32(pieces + 8u * piece + 4u) - from;
    u8 *dst = sasr_ram_ptr(list + *at), *src = sasr_ram_ptr(list + from);
    s32 view[12];
    if (!dst || !src || *at + size + 60u > room) return 0;
    const u32 open = 0x1711u, close[2] = { 0x12u, 1u | (turns ? SASR_GX_POP_CARD : 0u) };
    memcpy(dst, &open, 4);
    seen(m, cam, view);
    memcpy(dst + 4, view, 48);
    memcpy(dst + 52, src, size);
    memcpy(dst + 52 + size, close, 8);
    *at += size + 60u;
    sasr_light_piece(file, piece, m);
    return 1;
}

/* The game's item boxes (setup 0x02018E30, update 0x02019090) that follow a path. */
#define BOX_BASE 0x74u                  /* where it is, without its bobbing: what a racer has to come near */
#define BOX_SPOT 0x4Cu                  /* scene instance of the mark on the ground below: place +0x10, axes +0x28 */
#define BOX_GONE 0x84u                  /* steps until it is back */
#define BOX_DROP (64.0f * UNIT)
static struct { u32 obj; s32 at[3]; } s_box[64];
static u32 s_nbox;

/* The game sets up a box: at = the place its track names, which it puts on the ground. */
void sasr_track_box_set(u32 obj, const s32 *at)
{
    u32 i = 0;
    while (i < s_nbox && s_box[i].obj != obj && memcmp(s_box[i].at, at, sizeof s_box[i].at)) i++;
    if (i == 64u) { memmove(s_box, s_box + 1, 63u * sizeof s_box[0]); i = 63u; }
    if (i == s_nbox) s_nbox++;
    s_box[i].obj = obj;
    memcpy(s_box[i].at, at, sizeof s_box[i].at);
}

/* Before a box's update. */
void sasr_track_box_move(u32 obj, u32 tick)
{
    if (!ready(tick)) return;
    u32 i = 0, o = s_first, end = s_first + 4u * OBJ_WORDS * s_objects;
    while (i < s_nbox && s_box[i].obj != obj) i++;
    if (i == s_nbox) return;
    for (; o < end; o += 4u * OBJ_WORDS) if (rd32(o) == BOXES && (s32)rd32(o + 20u) == s_box[i].at[0] && (s32)rd32(o + 24u) == s_box[i].at[1] && (s32)rd32(o + 28u) == s_box[i].at[2]) break;
    if (o == end) return;
    Pose p;
    s32 m[9] = { 4096, 0, 0, 0, 4096, 0, 0, 0, 4096 }, at[3];
    int there = pose_at(s_table, o, tick, &p);
    if (there) { at[0] = (s32)(p.x * 4096.0f); at[1] = (s32)(p.y * 4096.0f); at[2] = (s32)(p.z * 4096.0f); }
    else { at[0] = s_box[i].at[0]; at[1] = s_box[i].at[1] - (20000 << 12); at[2] = s_box[i].at[2]; }       /* out of reach and sight */
    s32 gone = (s32)rd32(obj + BOX_GONE);
    if (gone == 59 && getenv("SASR_LOG_HITS")) SLOG_I("objects: moving item box %u taken at %.0f %.0f %.0f", i, at[0] / 4096.0, at[1] / 4096.0, at[2] / 4096.0);
    for (u32 k = 0; k < 3; k++) {
        if (gone) wr32(obj + 4u + 4u * k, rd32(obj + 4u + 4u * k) + (u32)(at[k] - (s32)rd32(obj + BOX_BASE + 4u * k)));   /* it shows before it is back */
        wr32(obj + BOX_BASE + 4u * k, (u32)at[k]);
    }
    u32 spot = rd32(obj + BOX_SPOT);
    if (!sasr_is_ram(spot)) return;
    if (there) {
        at[1] -= (s32)(p.high * BOX_DROP * 4096.0f);
        p.wide = p.high = p.deep = 1.0f;
        turned(&p, m);
    }
    for (u32 k = 0; k < 3; k++) wr32(spot + 16u + 4u * k, (u32)at[k]);
    for (u32 k = 0; k < 9; k++) wr32(spot + 40u + 4u * k, (u32)m[k]);
}

void sasr_track_objects(u32 file, u32 tick)
{
    if (rd32(file + TOBJ_MARK) != TOBJ_MAGIC) return;
    u32 list = file + LIST_START, t = list + rd32(file + TOBJ_MARK + 4u);
    if (!sasr_is_ram(t) || rd32(t) != TOBJ_MAGIC) return;
    if (s_file != file) { s_file = file; s_hot_tick = tick - 1u; memset(&s_chomp, 0, sizeof s_chomp); memset(&s_sun, 0, sizeof s_sun); memset(s_run, 0, sizeof s_run); s_view.since = 0;
        memset(s_grain, 0, sizeof s_grain); memset(s_wheel, 0, sizeof s_wheel); s_dust_tick = tick; }
    s_seen = tick;
    if (tick - s_dust_tick > 8u) s_dust_tick = tick - 1u;
    while (s_dust_tick != tick) dust_step(++s_dust_tick);
    s_table = t; s_first = t + 16u + 8u * rd32(t + 8u); s_objects = rd32(t + 12u);
    u32 room = rd32(t + 4u), npiece = rd32(t + 8u), nobj = rd32(t + 12u), pieces = t + 16u, first = pieces + 8u * npiece, at = 0;
    float rx, rz, card[9] = { 0 }, face[9];
    s32 cam[12];
    for (u32 i = 0; i < 12; i++) cam[i] = (s32)rd32(VIEW_MATRIX + 4u * i);
    card_axes(&rx, &rz);
    card[0] = rx; card[2] = rz; card[4] = 1; card[6] = -rz; card[8] = rx;
    for (u32 i = 0; i < 9; i++) face[i] = (float)(s32)rd32(VIEW_MATRIX + 12u * (i % 3u) + 4u * (i / 3u)) / 4096.0f;
    for (u32 n = 0, o = first; n < nobj; n++, o += 4u * OBJ_WORDS) {
        u32 kind = rd32(o), piece = rd32(o + 4u);
        if (kind == BOXES) continue;
        s32 m[12], p[6];                /* rows x, y, z, then the position */
        for (u32 i = 0; i < 9; i++) m[i] = (s32)rd32(o + 20u + 4u * i);
        for (u32 i = 0; i < 3; i++) m[9 + i] = (s32)rd32(o + 8u + 4u * i);
        for (u32 i = 0; i < 6; i++) p[i] = (s32)rd32(o + 56u + 4u * i);
        if (rd32(o + 148u)) set_off(t, o, tick);
        if (kind == WATER) water(p, tick, m);
        else if (kind == SWAY) {
            float sx = (float)m[0], sy = (float)m[4], sz = (float)m[8];
            u32 h = (tick + (u32)p[0]) % 54u;       /* UpdateTownMonte: hops of 27 steps, leaning left and right in turn */
            float f = (float)(s32)(h % 27u) / 13.5f - 1.0f;
            float up = 0.0889f * (1.0f - f * f), lean = h < 27u ? up : -up;
            m[0] = (s32)(sx * rx);        m[1] = 0;                       m[2] = (s32)(sx * rz);
            m[3] = (s32)(sy * lean * rx); m[4] = (s32)(sy * (1.0f + up)); m[5] = (s32)(sy * lean * rz);
            m[6] = (s32)(-sz * rz);       m[7] = 0;                       m[8] = (s32)(sz * rx);
        } else if (kind == DUST) {
            for (Grain *g = s_grain; g < s_grain + GRAINS; g++) {
                if (g->effect != (u32)p[0]) continue;
                const Effect *e = &k_dust[g->effect];
                u32 count = (u32)p[1], half = (u32)p[2], look = g->age * count * (half ? 2u : 1u) / g->life;
                if (half) { if ((look >= count) != (half == 2u)) continue; look %= count; }
                if (g->effect == 8u) look = g->look % count;
                Pose q;
                s32 w[12];
                memset(&q, 0, sizeof q);
                float age = 255.0f * (float)g->age / (float)g->life, in = (float)e->in, out = (float)e->out;
                float big = age < in ? e->from + (e->mid - e->from) * age / in : age < out ? e->mid : e->mid + (e->to - e->mid) * (age - out) / (255.0f - out);
                q.high = g->size * big; q.wide = q.high * e->wide; q.deep = 1; q.roll = g->roll;
                memcpy(w, m, sizeof w);
                w[9] = (s32)(g->x * 4096.0f); w[10] = (s32)(g->y * 4096.0f); w[11] = (s32)(g->z * 4096.0f);
                facing(&q, face, w);
                if (piece + look >= npiece || !put(file, list, pieces, piece + look, room, w, cam, 1, &at)) break;
            }
            continue;
        } else if (kind == PART) {      /* its own pose in the space of the object it hangs on */
            Pose b, q;
            u32 on = first + 4u * OBJ_WORDS * rd32(o + 108u);
            s32 w[12];
            if (!pose_at(t, on, tick, &b) || !after_hit(on, on, tick, &b) || !pose_at(t, o, tick, &q)) continue;
            for (u32 i = 0; i < 9; i++) w[i] = (s32)rd32(on + 20u + 4u * i);
            for (u32 i = 0; i < 3; i++) w[9 + i] = (s32)rd32(on + 8u + 4u * i);
            w[9] += (s32)(b.x * 4096.0f); w[10] += (s32)(b.y * 4096.0f); w[11] += (s32)(b.z * 4096.0f);
            if (rd32(on) == STILL) turned(&b, w);
            else facing(&b, rd32(on) == CARD ? card : face, w);
            float unit, size;           /* of the other's axes per world unit, and this piece's */
            u32 bits[2] = { (u32)p[0], (u32)p[1] };
            memcpy(&size, &bits[0], 4);
            memcpy(&unit, &bits[1], 4);
            for (u32 i = 0; i < 3; i++) {
                m[9 + i] = w[9 + i] + (s32)(unit * (q.x * (float)w[i] + q.y * (float)w[3 + i] + q.z * (float)w[6 + i]));
                for (u32 k = 0; k < 3; k++) m[3 * k + i] = (s32)(size * (float)w[3 * k + i]);
            }
            turned(&q, m);
            piece += q.texture;
        } else if (kind == TRAIL) {     /* where the other was as many steps ago as this one is old */
            Pose q;
            u32 life = (u32)p[0], age = (tick + (u32)p[1]) % life;
            if (!pose_at(t, first + 4u * OBJ_WORDS * rd32(o + 108u), tick - age, &q)) continue;
            float size = ((float)p[3] + (float)(p[4] - p[3]) * (float)age / (float)life) / 4096.0f;
            m[9] += (s32)(q.x * 4096.0f); m[11] += (s32)(q.z * 4096.0f);
            m[10] += (s32)(q.y * 4096.0f + (float)p[2] / 256.0f * (float)(age * age));
            q.wide = q.high = size;
            q.yaw = 0;
            q.roll = (float)p[1] - 0.07f * (float)age;
            facing(&q, face, m);
            piece += age * (u32)p[5] / life;
        } else {
            Pose q;
            if (!pose_at(t, o, tick, &q) || (rd32(o + 148u) == HAUNT && !haunt(o, &q, m)) || !after_hit(o, first + 4u * OBJ_WORDS * rd32(o + 108u), tick, &q)) continue;
            m[9] += (s32)(q.x * 4096.0f); m[10] += (s32)(q.y * 4096.0f); m[11] += (s32)(q.z * 4096.0f);
            piece += q.texture;
            if (kind == STILL) { if (rd32(o + 80u) | rd32(o + 88u)) turned(&q, m); }
            else facing(&q, kind == CARD ? card : face, m);
        }
        u32 flip = rd32(o + 172u);
        if (flip && rd32(o + 148u) != CHOMP) piece += tick / (flip >> 8) % (flip & 255u);
        if (piece >= npiece) continue;
        u32 base = kind == PART ? rd32(first + 4u * OBJ_WORDS * rd32(o + 108u)) : kind;
        if (!put(file, list, pieces, piece, room, m, cam, base != STILL && base != WATER, &at)) break;
    }
    if (!at) { wr32(list, 0); at = 4u; }
    wr32(file + LIST_SIZE, at);
    sasr_track_sounds(tick);
}

/* For track_sounds.c, during and after sasr_track_objects. */
u32 sasr_track_objects_player(void) { return s_player; }

s32 sasr_track_object_step(u32 object, u32 tick)
{
    u32 o = s_first + 4u * OBJ_WORDS * object, track = object < s_objects ? rd32(o + 80u) : 0, at;
    if (object >= s_objects) return -1;
    if (!track) return 0;
    at = rd32(o + HIT_AT);
    if (rd32(o + 88u) >> 8 && at && (!rd32(o + 56u) || tick - at < rd32(o + 56u))) return -1;     /* hit, not back yet */
    u32 steps = rd32(s_table + track);
    if (!starts(rd32(o + 148u))) return (s32)((tick + rd32(o + 84u)) % steps);
    u32 since = tick - rd32(o + BEGAN);
    return rd32(o + BEGAN) && (s32)since > 0 && since < steps ? (s32)since : -1;
}

s32 sasr_track_object_hit(u32 object, u32 tick)
{
    u32 at = object < s_objects ? rd32(s_first + 4u * OBJ_WORDS * object + HIT_AT) : 0;
    return at && rd32(s_first + 4u * OBJ_WORDS * object + 88u) >> 8 && (s32)(tick - at) >= 0 ? (s32)(tick - at) : -1;
}

s32 sasr_track_object_lunged(u32 tick) { return s_chomp.state && s_chomp.began == tick ? 0 : -1; }

int sasr_track_object_place(u32 object, u32 tick, int fixed, float *at)
{
    u32 o = s_first + 4u * OBJ_WORDS * object;
    Pose p;
    memset(&p, 0, sizeof p);
    if (object >= s_objects || (!fixed && !pose_at(s_table, o, tick, &p))) return 0;
    at[0] = (float)(s32)rd32(o + 8u) / 4096.0f + p.x;
    at[1] = (float)(s32)rd32(o + 12u) / 4096.0f + p.y;
    at[2] = (float)(s32)rd32(o + 16u) / 4096.0f + p.z;
    return 1;
}
