/* DS 3D texture decoding (all 7 formats), shared by the software reference rasterizer and the GPU
 * renderer's texture cache. Reads go through the texture / texture-palette VRAM slot views. */
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/video.h"

static inline u32 vtex8(u32 off) { const u8 *p = sasr_vram_tex_ptr(off & 0x7FFFFu); return p ? *p : 0; }
static inline u32 vtex16(u32 off) { const u8 *p = sasr_vram_tex_ptr(off & 0x7FFFEu); return p ? (u32)(p[0] | (p[1] << 8)) : 0; }
static inline u32 vpal16(u32 off) { const u8 *p = sasr_vram_texpal_ptr(off & 0x1FFFEu); return p ? (u32)(p[0] | (p[1] << 8)) : 0; }

static inline int wrap_coord(int c, int size, int repeat, int flip)
{
    if (!repeat) return c < 0 ? 0 : c >= size ? size - 1 : c;
    if (flip) {
        int period = size * 2;
        c = ((c % period) + period) % period;
        return c >= size ? period - 1 - c : c;
    }
    return c & (size - 1);
}

static inline u32 mix15(u32 a, u32 b, int wa, int wb, int div)
{
    u32 o = 0;
    for (int sh = 0; sh < 15; sh += 5) o |= ((((a >> sh) & 31u) * (u32)wa + ((b >> sh) & 31u) * (u32)wb) / (u32)div) << sh;
    return o;
}

/* Returns the texel as RGB15 and sets *alpha (0-31). */
u32 sasr_tex_texel(u32 tex, u32 pltt, int s, int t, u32 *alpha)
{
    u32 fmt = (tex >> 26) & 7u;
    int w = 8 << ((tex >> 20) & 7u), h = 8 << ((tex >> 23) & 7u);
    s = wrap_coord(s, w, (tex >> 16) & 1u, (tex >> 18) & 1u);
    t = wrap_coord(t, h, (tex >> 17) & 1u, (tex >> 19) & 1u);
    u32 addr = (tex & 0xFFFFu) * 8u;
    u32 pal = pltt * 16u;
    u32 i = (u32)t * (u32)w + (u32)s;
    int c0t = (tex >> 29) & 1u;
    *alpha = 31;
    switch (fmt) {
    case 1: { u32 b = vtex8(addr + i); u32 a3 = b >> 5; *alpha = a3 * 4u + a3 / 2u; return vpal16(pal + (b & 31u) * 2u); }
    case 2: {
        u32 idx = (vtex8(addr + (i >> 2)) >> ((i & 3u) * 2u)) & 3u;
        if (!idx && c0t) *alpha = 0;
        return vpal16(pltt * 8u + idx * 2u);
    }
    case 3: {
        u32 idx = (vtex8(addr + (i >> 1)) >> ((i & 1u) * 4u)) & 15u;
        if (!idx && c0t) *alpha = 0;
        return vpal16(pal + idx * 2u);
    }
    case 4: {
        u32 idx = vtex8(addr + i);
        if (!idx && c0t) *alpha = 0;
        return vpal16(pal + idx * 2u);
    }
    case 5: {
        u32 blk = ((u32)t >> 2) * ((u32)w >> 2) + ((u32)s >> 2);
        u32 bits = (vtex8(addr + blk * 4u + ((u32)t & 3u)) >> (((u32)s & 3u) * 2u)) & 3u;
        u32 slot1 = 0x20000u + ((addr & 0x1FFFFu) >> 1) + (addr >= 0x40000u ? 0x10000u : 0u);
        u32 info = vtex16(slot1 + blk * 2u);
        u32 pb = pal + (info & 0x3FFFu) * 4u, mode = info >> 14;
        u32 c0 = vpal16(pb), c1 = vpal16(pb + 2);
        switch (bits) {
        case 0: return c0;
        case 1: return c1;
        case 2:
            if (mode == 1) return mix15(c0, c1, 1, 1, 2);
            if (mode == 3) return mix15(c0, c1, 5, 3, 8);
            return vpal16(pb + 4);
        default:
            if (mode == 2) return vpal16(pb + 6);
            if (mode == 3) return mix15(c0, c1, 3, 5, 8);
            *alpha = 0;
            return 0;
        }
    }
    case 6: { u32 b = vtex8(addr + i); *alpha = b >> 3; return vpal16(pal + (b & 7u) * 2u); }
    case 7: { u32 c = vtex16(addr + i * 2u); *alpha = (c & 0x8000u) ? 31u : 0u; return c; }
    default: *alpha = 31; return 0x7FFF;
    }
}

void sasr_tex_decode_rgba(u32 tex, u32 pltt, u32 *out)
{
    int w = 8 << ((tex >> 20) & 7u), h = 8 << ((tex >> 23) & 7u);
    tex &= ~0x000F0000u;                    /* no wrap/flip while decoding: coordinates are in range */
    for (int t = 0; t < h; t++)
        for (int s = 0; s < w; s++) {
            u32 a, c = sasr_tex_texel(tex, pltt, s, t, &a);
            u32 r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
            r = (r << 3) | (r >> 2); g = (g << 3) | (g >> 2); b = (b << 3) | (b >> 2);
            a = (a << 3) | (a >> 2);
            *out++ = r | (g << 8) | (b << 16) | (a << 24);
        }
}

void sasr_tex_ranges(u32 tex, u32 pltt, u32 *tex_off, u32 *tex_len, u32 *pal_off, u32 *pal_len)
{
    static const u8 k_bpp[8] = { 0, 8, 2, 4, 8, 2, 8, 16 };
    static const u16 k_pal[8] = { 0, 64, 8, 32, 512, 0, 16, 0 };
    u32 fmt = (tex >> 26) & 7u;
    u32 w = 8u << ((tex >> 20) & 7u), h = 8u << ((tex >> 23) & 7u);
    *tex_off = (tex & 0xFFFFu) * 8u;
    *tex_len = w * h * k_bpp[fmt] / 8u;
    *pal_off = fmt == 2 ? pltt * 8u : pltt * 16u;
    *pal_len = k_pal[fmt];
    if (fmt == 5) { *pal_off = 0; *pal_len = 0x18000u; }   /* 4x4 blocks index anywhere above the base */
}

/* Content hash of everything a texture reads (image, 4x4 index data, palette), page by page through
 * the current bank mapping. Renderers use it after a VRAM write generation changed, to tell real
 * changes from rewrites of the same bytes (the menus re-upload their textures every frame). */
static u64 hash_bytes(u64 h, u8 *(*ptr)(u32), u32 off, u32 len, u32 size)
{
    while (len) {
        off %= size;
        u32 n = 0x4000u - (off & 0x3FFFu);
        if (n > len) n = len;
        if (off + n > size) n = size - off;
        const u8 *p = ptr(off);
        if (p) {
            u32 i = 0;
            for (; i + 4u <= n; i += 4u) { u32 w; memcpy(&w, p + i, 4); h = (h ^ w) * 0x100000001B3ull; }
            for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
        } else {
            h = (h ^ 0xFFFFFFFFu) * 0x100000001B3ull;
        }
        off += n;
        len -= n;
    }
    return h;
}

u64 sasr_tex_hash(u32 tex, u32 pltt)
{
    u32 to, tl, po, pl;
    sasr_tex_ranges(tex, pltt, &to, &tl, &po, &pl);
    u64 h = 0xCBF29CE484222325ull ^ (tex & 0x3FF0FFFFu);
    h = hash_bytes(h, sasr_vram_tex_ptr, to, tl, 0x80000u);
    if (((tex >> 26) & 7u) == 5u) {     /* 4x4: index data in slot 1 */
        u32 s1 = 0x20000u + ((to & 0x1FFFFu) >> 1) + (to >= 0x40000u ? 0x10000u : 0u);
        h = hash_bytes(h, sasr_vram_tex_ptr, s1, tl / 2u, 0x80000u);
    }
    if (pl) h = hash_bytes(h, sasr_vram_texpal_ptr, po, pl, 0x18000u);
    return h;
}
