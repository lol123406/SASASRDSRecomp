/* Map objects of pack tracks (scenery, water): one extra track chunk whose display list the port builds before each draw.
 *
 * The converter (scripts/trackpack/mkds_objects.py) writes the chunk like any tNd, so the game loads it, places its
 * textures and draws it as a scene instance. Its list starts with empty room; behind that lies every model once, then
 *   'TOBJ', bytes of room, pieces, objects;
 *   piece  {offset of its first and last + 1 command word in the list};
 *   object {behaviour, piece, position (3 x fx32, world), axes (3 rows of fx32: model -> world), 6 parameters}.
 * Each frame the room gets, per object: MTX_PUSH, MTX_MULT_4x3 (axes, position), a copy of the piece, MTX_POP; the header's
 * list size is set to what was written. Movement is a function of the track's animation clock (60 Hz steps, stops
 * while paused), taken from Mario Kart DS's own code (github.com/SMarioMan/mkds). */
#include <math.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/track_registry.h"

#define TOBJ_MAGIC  0x4A424F54u
#define TOBJ_MARK   0x41Cu              /* tNd header: magic, offset of the table in the list */
#define LIST_SIZE   0x4B8u
#define LIST_START  0x4BCu
#define VIEW_MATRIX 0x027E00F0u         /* NNS G3D camera matrix, 4 rows of 3 */
#define OBJ_WORDS   20u

enum { STILL, CARD, WATER, SWAY };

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

void sasr_track_objects(u32 file, u32 tick)
{
    if (rd32(file + TOBJ_MARK) != TOBJ_MAGIC) return;
    u32 list = file + LIST_START, t = list + rd32(file + TOBJ_MARK + 4u);
    if (!sasr_is_ram(t) || rd32(t) != TOBJ_MAGIC) return;
    u32 room = rd32(t + 4u), npiece = rd32(t + 8u), nobj = rd32(t + 12u), pieces = t + 16u, o = pieces + 8u * npiece, at = 0;
    float rx, rz;
    card_axes(&rx, &rz);
    for (; nobj--; o += 4u * OBJ_WORDS) {
        u32 kind = rd32(o), piece = rd32(o + 4u);
        if (piece >= npiece) continue;
        u32 from = rd32(pieces + 8u * piece), size = rd32(pieces + 8u * piece + 4u) - from;
        u8 *dst = sasr_ram_ptr(list + at), *src = sasr_ram_ptr(list + from);
        if (!dst || !src || at + size + 60u > room) break;
        s32 m[12], p[6];                /* rows x, y, z, then the position */
        for (u32 i = 0; i < 9; i++) m[i] = (s32)rd32(o + 20u + 4u * i);
        for (u32 i = 0; i < 3; i++) m[9 + i] = (s32)rd32(o + 8u + 4u * i);
        for (u32 i = 0; i < 6; i++) p[i] = (s32)rd32(o + 56u + 4u * i);
        if (kind == WATER) water(p, tick, m);
        else if (kind == CARD || kind == SWAY) {
            float sx = (float)m[0], sy = (float)m[4], sz = (float)m[8], lean = 0;
            if (kind == SWAY) {         /* UpdateTownMonte: hops of 27 steps, leaning left and right in turn */
                u32 h = (tick + (u32)p[0]) % 54u;
                float f = (float)(s32)(h % 27u) / 13.5f - 1.0f;
                float up = 0.0889f * (1.0f - f * f);
                lean = h < 27u ? up : -up;
                m[4] = (s32)(sy * (1.0f + up));
            }
            m[0] = (s32)(sx * rx);        m[1] = 0;  m[2] = (s32)(sx * rz);
            m[3] = (s32)(sy * lean * rx);            m[5] = (s32)(sy * lean * rz);
            m[6] = (s32)(-sz * rz);       m[7] = 0;  m[8] = (s32)(sz * rx);
        }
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
