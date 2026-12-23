/* Map objects of pack tracks (scenery, water, moving hazards): one extra track chunk whose display list the port builds before each draw.
 *
 * The converter (scripts/trackpack/mkds_objects.py) writes the chunk like any tNd, so the game loads it, places its
 * textures and draws it as a scene instance. Its list starts with empty room; behind that lies every model once, then
 *   'TOB2', bytes of room, pieces, objects;
 *   piece  {offset of its first and last + 1 command word in the list};
 *   object {behaviour, piece, position (3 x fx32, world), axes (3 rows of fx32: model -> world), 6 parameters,
 *           offset of its motion in the table (0: none), phase, hit (shape | effect << 4 | fate << 8), size (3 x fx32),
 *           height of the hit shape's centre above the position, index of the object whose hits it shares};
 *   motion {steps, steps between keys, keys, 0; key {x, y, z (fx32, added to the position), yaw (cards: shift to the
 *           side, 1/64 units), pitch, roll (65536 a turn), width (0: hidden), height (fx12), texture}}.
 * Each frame the room gets, per object: MTX_PUSH, MTX_MULT_4x3 (axes, position), a copy of the piece, MTX_POP; the header's
 * list size is set to what was written. Movement is a function of the track's animation clock (60 Hz steps, stops
 * while paused), taken from Mario Kart DS's own code (github.com/SMarioMan/mkds). */
#include <math.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/track_registry.h"

#define TOBJ_MAGIC  0x32424F54u         /* 'TOB2'; packs with the first layout ('TOBJ') show no objects */
#define TOBJ_MARK   0x41Cu              /* tNd header: magic, offset of the table in the list */
#define LIST_SIZE   0x4B8u
#define LIST_START  0x4BCu
#define VIEW_MATRIX 0x027E00F0u         /* NNS G3D camera matrix, 4 rows of 3 */
#define OBJ_WORDS   28u
#define MOST        160u

enum { STILL, CARD, WATER, SWAY, FACE };
enum { SPHERE = 1, POST, BOX };
enum { SPIN = 1, SOLID, BUMP, CRUSH };
enum { KNOCKED = 1, FLAT, BROKEN, HEAD, GONE };

#define UNIT 1.6f                       /* world units per MKDS unit */
#define TURN (6.2831853f / 65536.0f)
#define RACER 9.0f                      /* a racer: a ball standing on its position */

#define HIT_AT 76u                      /* the step an object was hit (0: not), and the way the racer went, kept in its */
#define HIT_X  68u                      /* last parameters: loading the track clears them */
#define HIT_Z  72u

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


typedef struct { float x, y, z, yaw, pitch, roll, wide, high; u32 texture; } Pose;

static float s16_at(u32 a) { return (float)(s16)rd16(a); }

static float turn_to(u32 a, u32 b, float f)
{
    s16 from = (s16)rd16(a), way = (s16)(rd16(b) - rd16(a));
    return ((float)from + (float)way * f) * TURN;
}

/* The pose of an object at a step; 0 while it is hidden. */
static int pose_at(u32 table, u32 o, u32 tick, Pose *p)
{
    memset(p, 0, sizeof *p);
    p->wide = p->high = 1.0f;
    u32 track = rd32(o + 80u);
    if (!track) return 1;
    track += table;
    u32 steps = rd32(track), every = rd32(track + 4u), n = rd32(track + 8u);
    u32 t = (tick + rd32(o + 84u)) % steps, k = t / every, next = k + 1u < n ? k + 1u : 0;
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
    p->texture = rd16(a + 22u);
    return 1;
}

/* What is left of an object that was hit k steps ago (InitPushedMotion, UpdateKuriboState2-5, UpdateSman); 0: nothing. */
static int after_hit(u32 o, u32 who, u32 tick, Pose *p)
{
    u32 at = rd32(who + HIT_AT), fate = rd32(o + 88u) >> 8, back = rd32(o + 56u), k = tick - at;
    if (!at || !fate || (back && k >= back + 64u)) return 1;
    float f = (float)k, whole = back && k >= back ? (float)(k - back) / 64.0f : 1.0f;
    if (fate == HEAD) {
        float low = (float)(s32)rd32(o + 60u) / 4096.0f, fall = 0.125f * UNIT * f * f;
        p->y -= whole < 1.0f ? low * (1.0f - whole) : fall < low ? fall : low;
        return back || fall < low;
    }
    if (whole < 1.0f) {                 /* grows back */
        p->wide *= whole;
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
    float w = p->wide, h = p->high, in[9];
    float l[9] = {                      /* roll about z, pitch about x, yaw about y */
        w * (cz * cy + sz * sx * sy), w * sz * cx, w * (-cz * sy + sz * sx * cy),
        h * (-sz * cy + cz * sx * sy), h * cz * cx, h * (sz * sy + cz * sx * cy),
        w * cx * sy, -w * sx, w * cx * cy };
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
typedef struct { u32 o; float x, y, z, size[3], ax[2], az[2]; u32 shape, does; int down; } Hot;
static Hot s_hot[MOST];
static u32 s_nhot, s_hot_tick, s_file, s_seen;

static void heat(u32 tick)
{
    s_nhot = 0;
    s_hot_tick = tick;
    u32 t = s_file + LIST_START + rd32(s_file + TOBJ_MARK + 4u), n = rd32(t + 12u), o = t + 16u + 8u * rd32(t + 8u);
    for (; n-- && s_nhot < MOST; o += 4u * OBJ_WORDS) {
        u32 hit = rd32(o + 88u), at = rd32(o + HIT_AT), back = rd32(o + 56u);
        if (!(hit & 15u) || (at && hit >> 8 && (!back || tick - at < back + 64u))) continue;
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
        h->down = pose_at(t, o, tick - 1u, &q) && p.y < q.y - 1.0f;
        if (h->shape == BOX) {
            s32 m[9];
            for (u32 i = 0; i < 9; i++) m[i] = (s32)rd32(o + 20u + 4u * i);
            if (rd32(o) != STILL) { m[0] = m[4] = m[8] = 4096; m[1] = m[2] = m[3] = m[5] = m[6] = m[7] = 0; }
            else turned(&p, m);
            float a = hypotf((float)m[0], (float)m[2]), b = hypotf((float)m[6], (float)m[8]);
            h->ax[0] = a > 0 ? (float)m[0] / a : 1; h->ax[1] = a > 0 ? (float)m[2] / a : 0;
            h->az[0] = b > 0 ? (float)m[6] / b : 0; h->az[1] = b > 0 ? (float)m[8] / b : 1;
        }
    }
}

/* How deep the ball (dx, dy, dz from the object's centre, radius r) is in it, and the way out on the ground. */
static float depth(const Hot *h, float dx, float dy, float dz, float r, float *nx, float *nz)
{
    float d = hypotf(dx, dz), in;
    *nx = d > 0.01f ? dx / d : 1; *nz = d > 0.01f ? dz / d : 0;
    if (h->shape == SPHERE) return h->size[0] + r - sqrtf(d * d + dy * dy);
    if (fabsf(dy) > h->size[1] + r) return -1;
    if (h->shape == POST) return h->size[0] + r - d;
    float u = dx * h->ax[0] + dz * h->ax[1], v = dx * h->az[0] + dz * h->az[1];
    float iu = h->size[0] + r - fabsf(u), iv = h->size[2] + r - fabsf(v);
    int side = iu < iv;
    in = side ? iu : iv;
    float s = (side ? u : v) < 0 ? -1.0f : 1.0f;
    *nx = s * (side ? h->ax[0] : h->az[0]); *nz = s * (side ? h->ax[1] : h->az[1]);
    return in;
}

int sasr_track_objects_touch(u32 r, u32 tick, int proof, float *nx, float *nz)
{
    if (!s_file || tick - s_seen > 8u || rd32(s_file + TOBJ_MARK) != TOBJ_MAGIC) return SASR_TOUCH_NONE;
    if (s_hot_tick != tick) heat(tick);
    float x = (float)(s32)rd32(r + 4u) / 4096.0f, y = (float)(s32)rd32(r + 8u) / 4096.0f + RACER, z = (float)(s32)rd32(r + 12u) / 4096.0f;
    float vx = (float)(s32)rd32(r + 0xA60u), vz = (float)(s32)rd32(r + 0xA68u), v = hypotf(vx, vz);
    for (u32 i = 0; i < s_nhot; i++) {
        Hot *h = &s_hot[i];
        float dx = x - h->x, dy = y - h->y, dz = z - h->z;
        if (depth(h, dx, dy, dz, RACER, nx, nz) <= 0) continue;
        u32 does = h->does;
        if (does == CRUSH) does = h->down && dy < 0 && 5 * (dx * dx + dz * dz) < 4 * dy * dy ? SPIN : SOLID;
        if (rd32(h->o + 88u) >> 8 && (does != SOLID || v > 3 * UNIT * 4096.0f || proof)) {      /* gives way */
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

void sasr_track_objects(u32 file, u32 tick)
{
    if (rd32(file + TOBJ_MARK) != TOBJ_MAGIC) return;
    u32 list = file + LIST_START, t = list + rd32(file + TOBJ_MARK + 4u);
    if (!sasr_is_ram(t) || rd32(t) != TOBJ_MAGIC) return;
    if (s_file != file) { s_file = file; s_hot_tick = tick - 1u; }
    s_seen = tick;
    u32 room = rd32(t + 4u), npiece = rd32(t + 8u), nobj = rd32(t + 12u), pieces = t + 16u, first = pieces + 8u * npiece, at = 0;
    float rx, rz, card[9] = { 0 }, face[9];
    card_axes(&rx, &rz);
    card[0] = rx; card[2] = rz; card[4] = 1; card[6] = -rz; card[8] = rx;
    for (u32 i = 0; i < 9; i++) face[i] = (float)(s32)rd32(VIEW_MATRIX + 12u * (i % 3u) + 4u * (i / 3u)) / 4096.0f;
    for (u32 n = 0, o = first; n < nobj; n++, o += 4u * OBJ_WORDS) {
        u32 kind = rd32(o), piece = rd32(o + 4u);
        s32 m[12], p[6];                /* rows x, y, z, then the position */
        for (u32 i = 0; i < 9; i++) m[i] = (s32)rd32(o + 20u + 4u * i);
        for (u32 i = 0; i < 3; i++) m[9 + i] = (s32)rd32(o + 8u + 4u * i);
        for (u32 i = 0; i < 6; i++) p[i] = (s32)rd32(o + 56u + 4u * i);
        if (kind == WATER) water(p, tick, m);
        else if (kind == SWAY) {
            float sx = (float)m[0], sy = (float)m[4], sz = (float)m[8];
            u32 h = (tick + (u32)p[0]) % 54u;       /* UpdateTownMonte: hops of 27 steps, leaning left and right in turn */
            float f = (float)(s32)(h % 27u) / 13.5f - 1.0f;
            float up = 0.0889f * (1.0f - f * f), lean = h < 27u ? up : -up;
            m[0] = (s32)(sx * rx);        m[1] = 0;                       m[2] = (s32)(sx * rz);
            m[3] = (s32)(sy * lean * rx); m[4] = (s32)(sy * (1.0f + up)); m[5] = (s32)(sy * lean * rz);
            m[6] = (s32)(-sz * rz);       m[7] = 0;                       m[8] = (s32)(sz * rx);
        } else {
            Pose q;
            if (!pose_at(t, o, tick, &q) || !after_hit(o, first + 4u * OBJ_WORDS * rd32(o + 108u), tick, &q)) continue;
            m[9] += (s32)(q.x * 4096.0f); m[10] += (s32)(q.y * 4096.0f); m[11] += (s32)(q.z * 4096.0f);
            piece += q.texture;
            if (kind == STILL) { if (rd32(o + 80u) | rd32(o + 88u)) turned(&q, m); }
            else facing(&q, kind == CARD ? card : face, m);
        }
        if (piece >= npiece) continue;
        u32 from = rd32(pieces + 8u * piece), size = rd32(pieces + 8u * piece + 4u) - from;
        u8 *dst = sasr_ram_ptr(list + at), *src = sasr_ram_ptr(list + from);
        if (!dst || !src || at + size + 60u > room) break;
        const u32 open = 0x1911u, close[2] = { 0x12u, 1u };
        memcpy(dst, &open, 4);
        memcpy(dst + 4, m, 48);
        memcpy(dst + 52, src, size);
        memcpy(dst + 52 + size, close, 8);
        at += size + 60u;
    }
    if (!at) { wr32(list, 0); at = 4u; }
    wr32(file + LIST_SIZE, at);
}
