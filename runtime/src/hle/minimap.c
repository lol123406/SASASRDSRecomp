/* Race minimap state for a native renderer (see sasr/minimap.h).
 *
 * Reverse engineered (CS3E, Ghidra):
 *  - FUN_0200ccec = minimap HUD element constructor (this, course folder name, ...). It reads the
 *    course's MAP_INFO .pkg -> MAPItemTransforms .info (5 ints: scaleX, scaleY, offX, offY,
 *    angle in 20.12 degrees) into this+8..+0x18, creates the BG2 view (FUN_02006a2c, which loads
 *    "BG/<folder>/MAP_BGMap_<i>", i = the current track record's +0x1C) at this+0x30, and the
 *    marker entry (type 7) at this+0x38. Flag byte this+7 = whole-map view.
 *  - FUN_0200d004 = its per-frame update: scrolls the BG to the player and calls FUN_0200c870 to
 *    place every icon sprite. Vtable 0x02103318: [0] 0x0200CEA4 / [1] 0x0200CF10 destructors
 *    (the object is live from the constructor to one of them; while the game is paused it is not
 *    updated but still shown).
 *  - Icon list (global, *0x02113E40): +0 player entry, +4/+8 scale, +0xC/+0x10 offset (20.12),
 *    +0x14 angle, +0x1C count, +0x24 entry pointer array. Entry: +0 active byte, +4 type,
 *    +8 name, +0xC world object (x +4, z +0xC; type 6: via the pointer at +0x20), +0x10 sprite
 *    (+0x10/+0x14 position, +0x20 spin angle, 16 bits per turn).
 * Map position (FUN_0200c870, follow view): rotate (x, z) by the angle, divide by the scale (20.12
 * map pixels), then u = r.x - offX + 130, v = r.y + offY + 96 (the whole-map view puts the same
 * points 2 pixels further up-left: the DS view's own offsets). */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/minimap.h"

#define MM_LIST_PTR   0x02113E40u
#define TRACK_GLOBALS 0x027E0094u

#define MM_VTABLE     0x02103318u

void O_0200CCEC(Cpu *c);
void O_0200D004(Cpu *c);
void O_0200CEA4(Cpu *c);
void O_0200CF10(Cpu *c);

static char s_map_pkg[64];
static u32 s_this;          /* live minimap object (constructed, not destroyed) */
static u32 s_updates;       /* update calls (debug log cadence) */

static void rd_str(u32 a, char *out, size_t cap)
{
    size_t i = 0;
    if (a >= 0x02000000u && a < 0x02400000u)
        for (; i + 1 < cap; i++) { char ch = (char)rd8(a + (u32)i); if (!ch) break; out[i] = ch; }
    out[i] = 0;
}

void hle_minimap_ctor(Cpu *c)
{
    char folder[32];
    rd_str(c->r[1], folder, sizeof folder);
    u32 g = rd32(TRACK_GLOBALS);
    u32 idx = rd32(rd32(g + 0xCu) + rd32(g) * 0x28u + 0x1Cu);
    snprintf(s_map_pkg, sizeof s_map_pkg, "/BG/%s/MAP_BGMap_%u.pkg", folder, idx);
    SLOG_I("minimap: %s", s_map_pkg);
    u32 self = c->r[0];
    O_0200CCEC(c);
    s_this = self;
}

static void destroyed(u32 self) { if (self == s_this) { s_this = 0; SLOG_I("minimap: destroyed"); } }
void hle_minimap_dtor(Cpu *c) { destroyed(c->r[0]); O_0200CEA4(c); }
void hle_minimap_dtor_delete(Cpu *c) { destroyed(c->r[0]); O_0200CF10(c); }

static void dump(u32 self);

void hle_minimap_update(Cpu *c)
{
    u32 self = c->r[0];
    O_0200D004(c);
    s_updates++;
    if (g_sasr_minimap_log == 1 ? s_updates % 600u == 1u : g_sasr_minimap_log < 0) dump(self);
}

static int world_of(u32 e, s32 *x, s32 *z)
{
    u32 obj = rd32(e + 0xCu);
    if (obj < 0x02000000u || obj >= 0x02400000u) return 0;
    if (rd32(e + 4u) == 6u) {
        u32 p = rd32(obj + 0x20u);
        if (p < 0x02000000u || p >= 0x02400000u) return 0;
        *x = (s32)rd32(p); *z = (s32)rd32(p + 8u);
    } else {
        *x = (s32)rd32(obj + 4u); *z = (s32)rd32(obj + 0xCu);
    }
    return 1;
}

/* World (20.12) -> map pixel, as FUN_0200c870 (follow view). */
static void to_map(u32 self, s32 x, s32 z, float *u, float *v)
{
    double sx = (s32)rd32(self + 8u) / 4096.0, sy = (s32)rd32(self + 0xCu) / 4096.0;
    double a = (s32)rd32(self + 0x18u) / 4096.0 * 3.14159265358979 / 180.0;
    double wx = x / 4096.0, wz = z / 4096.0, s = sin(a), co = cos(a);
    double rx = (wx * co + wz * s) / (sx != 0.0 ? sx : 1.0);
    double ry = (-wx * s + wz * co) / (sy != 0.0 ? sy : 1.0);
    *u = (float)(rx - (s32)rd32(self + 0x10u) + 130.0);
    *v = (float)(ry + (s32)rd32(self + 0x14u) + 96.0);
}

static int icon_of(u32 self, u32 e, int player, SasrMinimapIcon *ic)
{
    if (e < 0x02000000u || e >= 0x02400000u || !rd8(e)) return 0;
    s32 x, z;
    if (!world_of(e, &x, &z)) return 0;
    to_map(self, x, z, &ic->u, &ic->v);
    u32 spr = rd32(e + 0x10u);
    ic->spin = (spr >= 0x02000000u && spr < 0x02400000u) ? (float)(rd32(spr + 0x20u) & 0xFFFFu) / 65536.0f : 0.0f;
    ic->type = (int)rd32(e + 4u);
    ic->player = player;
    rd_str(rd32(e + 8u), ic->name, sizeof ic->name);
    return 1;
}

int g_sasr_minimap_log;

int sasr_minimap_read(SasrMinimap *out)
{
    u32 self = s_this, list = rd32(MM_LIST_PTR);
    if (!self || rd32(self) != MM_VTABLE || list < 0x02000000u || list >= 0x02400000u || !s_map_pkg[0]) return 0;
    memset(out, 0, sizeof *out);
    memcpy(out->map_pkg, s_map_pkg, sizeof out->map_pkg);
    out->full_view = rd8(self + 7u) != 0;
    u32 bg = rd32(self + 0x30u);
    s32 zoom = bg ? (s32)rd32(bg + 8u) : 4096;
    out->zoom = zoom > 0 ? (float)zoom / 4096.0f : 1.0f;
    u32 n = rd32(list + 0x1Cu), arr = rd32(list + 0x24u);
    if (n > 64u) n = 64u;
    for (u32 i = 0; i < n && out->n < SASR_MINIMAP_ICONS - 1; i++)     /* active entries only */
        if (icon_of(self, rd32(arr + 4u * i), 0, &out->icon[out->n])) out->n++;
    SasrMinimapIcon *pl = &out->icon[out->n];
    if (icon_of(self, rd32(list), 1, pl)) { out->view_u = pl->u; out->view_v = pl->v; out->n++; }
    return 1;
}

static void dump(u32 self)
{
    u32 list = rd32(MM_LIST_PTR);
    SLOG_I("minimap: this %08X list %08X info %d %d %d %d %d view7 %u bg %08X zoom %d", self, list,
           (s32)rd32(self + 8u), (s32)rd32(self + 0xCu), (s32)rd32(self + 0x10u), (s32)rd32(self + 0x14u),
           (s32)rd32(self + 0x18u), rd8(self + 7u), rd32(self + 0x30u), self ? (s32)rd32(rd32(self + 0x30u) + 8u) : 0);
    SLOG_I("minimap: BG2 ref %.2f %.2f pa %04X pd %04X", (s32)(IO32(0x1028) << 4) / 4096.0, (s32)(IO32(0x102C) << 4) / 4096.0,
           IO16(0x1020), IO16(0x1026));
    u32 n = rd32(list + 0x1Cu), arr = rd32(list + 0x24u);
    for (u32 i = 0; i <= n && i < 20; i++) {
        u32 e = i < n ? rd32(arr + 4u * i) : rd32(list);
        char name[32];
        rd_str(rd32(e + 8u), name, sizeof name);
        s32 x = 0, z = 0;
        float u = 0, v = 0;
        if (world_of(e, &x, &z)) to_map(self, x, z, &u, &v);
        u32 spr = rd32(e + 0x10u);
        SLOG_I("minimap: %s %2u active %u type %u %-12s world %9.2f %9.2f map %7.2f %7.2f sprite %7.2f %7.2f spin %04X",
               i < n ? "icon" : "PLAY", i, rd8(e), rd32(e + 4u), name, x / 4096.0, z / 4096.0, u, v,
               spr ? (s32)rd32(spr + 0x10u) / 4096.0 : 0.0, spr ? (s32)rd32(spr + 0x14u) / 4096.0 : 0.0,
               spr ? rd32(spr + 0x20u) & 0xFFFFu : 0u);
    }
}
