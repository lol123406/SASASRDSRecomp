/* Slow-path memory: everything that is not main RAM / ITCM / DTCM. */
#include <string.h>
#include "sasr/runtime.h"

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
static u32 s_page[1024];

static void map_pages(u32 base, int bank, u32 area_lo, u32 area_size, u32 mirror_span)
{
    /* Map the bank at `base` inside [area_lo, area_lo + mirror_span), repeating every area_size. */
    for (u32 off = 0; off < k_bank_size[bank]; off += 0x4000) {
        u32 a = base + off;
        u32 rel = (a - area_lo) % area_size;
        for (u32 m = rel; m < mirror_span; m += area_size) {
            u32 page = ((area_lo + m) >> 14) & 1023u;
            if (!s_page[page]) s_page[page] = k_bank_off[bank] + off + 1u;
        }
    }
}

void sasr_vram_remap(void)
{
    memset(s_page, 0, sizeof s_page);
    static const u32 cnt_reg[9] = { 0x240, 0x241, 0x242, 0x243, 0x244, 0x245, 0x246, 0x248, 0x249 };
    for (int b = 0; b < 9; b++) {
        u8 cnt = g_io[cnt_reg[b]];
        if (!(cnt & 0x80u)) continue;
        u32 mst = cnt & 7u, ofs = (cnt >> 3) & 3u;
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
    u32 p = s_page[(addr >> 14) & 1023u];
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
