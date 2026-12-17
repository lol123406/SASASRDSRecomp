/* Slow-path memory: everything that is not main RAM / ITCM / DTCM. */
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/video.h"

u8 g_palette[0x800];
u8 g_oam[0x800];
u8 g_vram[0xA4000];
u8 g_wram[0x8000];

/* ------------------------------------------------------------------ VRAM banks */
static const u32 k_bank_off[9] = { 0x00000, 0x20000, 0x40000, 0x60000, 0x80000, 0x90000, 0x94000, 0x98000, 0xA0000 };
static const u32 k_bank_size[9] = { 0x20000, 0x20000, 0x20000, 0x20000, 0x10000, 0x4000, 0x4000, 0x8000, 0x4000 };
static const u32 k_bank_lcdc[9] = { 0x06800000, 0x06820000, 0x06840000, 0x06860000, 0x06880000,
                                    0x06890000, 0x06894000, 0x06898000, 0x068A0000 };
/* 16 KB pages over 0x06000000-0x06FFFFFF -> offset into g_vram + 1 (0 = unmapped). */
u32 g_sasr_vram_page[1024];       /* see sasr/video.h */

static void map_pages(u32 base, int bank, u32 area_lo, u32 area_size, u32 mirror_span)
{
    /* Map the bank at `base` inside [area_lo, area_lo + mirror_span), repeating every area_size. */
    for (u32 off = 0; off < k_bank_size[bank]; off += 0x4000) {
        u32 a = base + off;
        u32 rel = (a - area_lo) % area_size;
        for (u32 m = rel; m < mirror_span; m += area_size) {
            u32 page = ((area_lo + m) >> 14) & 1023u;
            if (!g_sasr_vram_page[page]) g_sasr_vram_page[page] = k_bank_off[bank] + off + 1u;
        }
    }
}

/* Engine-private views the CPU cannot see: 3D texture image (4 x 128 KB slots), texture palette
 * (6 x 16 KB), BG/OBJ extended palettes. Offsets into g_vram + 1, 0 = unmapped, per 16 KB page
 * (texture) / 16 KB page (texpal) / 8 KB slot pair (BG ext pal) / whole (OBJ ext pal). */
static u32 s_tex_page[32];       /* 512 KB / 16 KB */
static u32 s_texpal_page[6];     /* 96 KB / 16 KB */
static u32 s_bgext[2][2];        /* [engine][16 KB half: slots 0-1, 2-3] */
static u32 s_objext[2];          /* [engine] 8 KB */

static void map_engine_private(int b, u32 mst, u32 ofs)
{
    u32 base = k_bank_off[b];
    switch (b) {
    case 0: case 1: case 2: case 3:
        if (mst == 3) for (u32 p = 0; p < 8; p++) if (!s_tex_page[ofs * 8 + p]) s_tex_page[ofs * 8 + p] = base + p * 0x4000 + 1;
        break;
    case 4:
        if (mst == 3) for (u32 p = 0; p < 4; p++) { if (!s_texpal_page[p]) s_texpal_page[p] = base + p * 0x4000 + 1; }
        else if (mst == 4) { s_bgext[0][0] = base + 1; s_bgext[0][1] = base + 0x4000 + 1; }
        else if (mst == 5) s_objext[0] = base + 1;
        break;
    case 5: case 6:
        if (mst == 3) { u32 p = (ofs & 1) + (ofs >> 1) * 4; if (p < 6 && !s_texpal_page[p]) s_texpal_page[p] = base + 1; }
        else if (mst == 4) s_bgext[0][ofs & 1] = base + 1;
        else if (mst == 5) s_objext[0] = base + 1;
        break;
    case 7:
        if (mst == 2) { s_bgext[1][0] = base + 1; s_bgext[1][1] = base + 0x4000 + 1; }
        break;
    case 8:
        if (mst == 3) s_objext[1] = base + 1;
        break;
    }
}

u8 *sasr_vram_tex_ptr(u32 off)
{
    u32 p = s_tex_page[(off >> 14) & 31u];
    return p ? g_vram + (p - 1u) + (off & 0x3FFFu) : NULL;
}

u8 *sasr_vram_texpal_ptr(u32 off)
{
    u32 i = off >> 14;
    if (i >= 6) return NULL;
    u32 p = s_texpal_page[i];
    return p ? g_vram + (p - 1u) + (off & 0x3FFFu) : NULL;
}

u8 *sasr_vram_bgext_ptr(int engine, int slot)
{
    u32 p = s_bgext[engine & 1][(slot >> 1) & 1];
    return p ? g_vram + (p - 1u) + (u32)(slot & 1) * 0x2000u : NULL;
}

u8 *sasr_vram_objext_ptr(int engine)
{
    u32 p = s_objext[engine & 1];
    return p ? g_vram + (p - 1u) : NULL;
}

/* Bumped on every remap so renderers can invalidate cached views. */
u32 g_sasr_vram_map_gen;

/* Write generations per 16 KB page of g_vram: a page's value is the global write counter at its
 * last write, so "max over the pages a texture covers" changes exactly when its bytes may have. */
u32 g_sasr_vram_page_gen[SASR_VRAM_PAGES];
static u32 s_vram_write_counter;
void sasr_vram_touch(u32 vram_off) { g_sasr_vram_page_gen[(vram_off >> 14) % SASR_VRAM_PAGES] = ++s_vram_write_counter; }

static u32 gen_of(u32 p) { return p ? g_sasr_vram_page_gen[((p - 1u) >> 14) % SASR_VRAM_PAGES] : 0; }

u32 sasr_vram_tex_gen(u32 off, u32 len)
{
    u32 g = g_sasr_vram_map_gen << 20, m = 0;
    for (u32 a = off & ~0x3FFFu; a < off + len; a += 0x4000) { u32 v = gen_of(s_tex_page[(a >> 14) & 31u]); if (v > m) m = v; }
    return g ^ m;
}

u32 sasr_vram_texpal_gen(u32 off, u32 len)
{
    u32 g = g_sasr_vram_map_gen << 20, m = 0;
    for (u32 a = off & ~0x3FFFu; a < off + len; a += 0x4000) { if ((a >> 14) < 6) { u32 v = gen_of(s_texpal_page[a >> 14]); if (v > m) m = v; } }
    return g ^ m;
}

void sasr_vram_remap(void)
{
    memset(g_sasr_vram_page, 0, sizeof g_sasr_vram_page);
    memset(s_tex_page, 0, sizeof s_tex_page);
    memset(s_texpal_page, 0, sizeof s_texpal_page);
    memset(s_bgext, 0, sizeof s_bgext);
    memset(s_objext, 0, sizeof s_objext);
    g_sasr_vram_map_gen++;
    static const u32 cnt_reg[9] = { 0x240, 0x241, 0x242, 0x243, 0x244, 0x245, 0x246, 0x248, 0x249 };
    for (int b = 0; b < 9; b++) {
        u8 cnt = g_io[cnt_reg[b]];
        if (!(cnt & 0x80u)) continue;
        u32 mst = cnt & 7u, ofs = (cnt >> 3) & 3u;
        map_engine_private(b, mst, ofs);
        if (mst == 0) { map_pages(k_bank_lcdc[b], b, 0x06800000, 0x100000, 0x100000); continue; }
        switch (b) {
        case 0: case 1: case 2: case 3:
            if (mst == 1) map_pages(0x06000000 + 0x20000 * ofs, b, 0x06000000, 0x80000, 0x200000);
            else if (mst == 2 && b < 2) map_pages(0x06400000 + 0x20000 * (ofs & 1), b, 0x06400000, 0x40000, 0x200000);
            else if (mst == 4 && b == 2) map_pages(0x06200000, b, 0x06200000, 0x20000, 0x200000);
            else if (mst == 4 && b == 3) map_pages(0x06600000, b, 0x06600000, 0x20000, 0x200000);
            break;  /* MST 3 = texture image slot / ARM7: not visible to the ARM9 */
        case 4:
            if (mst == 1) map_pages(0x06000000, b, 0x06000000, 0x80000, 0x200000);
            else if (mst == 2) map_pages(0x06400000, b, 0x06400000, 0x40000, 0x200000);
            break;
        case 5: case 6: {
            u32 o = 0x4000 * (ofs & 1) + 0x10000 * (ofs >> 1);
            if (mst == 1) map_pages(0x06000000 + o, b, 0x06000000, 0x80000, 0x200000);
            else if (mst == 2) map_pages(0x06400000 + o, b, 0x06400000, 0x40000, 0x200000);
            break;
        }
        case 7:
            if (mst == 1) map_pages(0x06200000, b, 0x06200000, 0x20000, 0x200000);
            break;
        case 8:
            if (mst == 1) map_pages(0x06208000, b, 0x06200000, 0x20000, 0x200000);
            else if (mst == 2) map_pages(0x06600000, b, 0x06600000, 0x20000, 0x200000);
            break;
        }
    }
}

u8 *sasr_vram_ptr(u32 addr)
{
    u32 p = g_sasr_vram_page[(addr >> 14) & 1023u];
    return p ? g_vram + (p - 1u) + (addr & 0x3FFFu) : NULL;
}

/* ------------------------------------------------------------------ slow path */
static u8 *region_ptr(u32 a, int write, int size)
{
    switch (a >> 24) {
    case 0x03: return g_wram + (a & 0x7FFFu);
    case 0x05: return (write && size == 1) ? NULL : g_palette + (a & 0x7FFu);
    case 0x06: return (write && size == 1) ? NULL : sasr_vram_ptr(a);
    case 0x07: return (write && size == 1) ? NULL : g_oam + (a & 0x7FFu);
    default: return NULL;
    }
}

static u32 slow_read(u32 a, int size)
{
    u32 top = a >> 24;
    if (top == 0x04) return sasr_io_read(a, size);
    u8 *p = region_ptr(a, 0, size);
    if (p) {
        if (size == 4) { u32 v; memcpy(&v, p, 4); return v; }
        if (size == 2) { u16 v; memcpy(&v, p, 2); return v; }
        return *p;
    }
    if (top >= 0x08 && top <= 0x0A) return size == 1 ? 0xFFu : size == 2 ? 0xFFFFu : 0xFFFFFFFFu;  /* empty GBA slot */
    sasr_log_once(a & ~0xFFFu, "read%d from unmapped %08X", size * 8, a);
    return 0;
}

static void slow_write(u32 a, u32 v, int size)
{
    if ((a >> 24) == 0x04) { sasr_io_write(a, v, size); return; }
    u8 *p = region_ptr(a, 1, size);
    if (p) {
        if ((a >> 24) == 0x06) sasr_vram_touch((u32)(p - g_vram));
        if (size == 4) memcpy(p, &v, 4);
        else if (size == 2) { u16 h = (u16)v; memcpy(p, &h, 2); }
        else *p = (u8)v;
        return;
    }
    if (size == 1 && (a >> 24) >= 0x05 && (a >> 24) <= 0x07) return;   /* 8-bit writes ignored by hardware */
    sasr_log_once(a & ~0xFFFu, "write%d %08X to unmapped %08X", size * 8, v, a);
}

u32 sasr_mem_slow_r32(u32 a) { return slow_read(a, 4); }
u32 sasr_mem_slow_r16(u32 a) { return slow_read(a, 2); }
u32 sasr_mem_slow_r8(u32 a) { return slow_read(a, 1); }
void sasr_mem_slow_w32(u32 a, u32 v) { slow_write(a, v, 4); }
void sasr_mem_slow_w16(u32 a, u32 v) { slow_write(a, v, 2); }
void sasr_mem_slow_w8(u32 a, u32 v) { slow_write(a, v, 1); }

u32 sasr_read32(u32 a) { return rd32a(a); }
u16 sasr_read16(u32 a) { return (u16)rd16(a); }
u8 sasr_read8(u32 a) { return (u8)rd8(a); }
void sasr_write32(u32 a, u32 v) { wr32(a, v); }
void sasr_write16(u32 a, u16 v) { wr16(a, v); }
void sasr_write8(u32 a, u8 v) { wr8(a, v); }
