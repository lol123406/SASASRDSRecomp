/* Game data file readers (Nitro BG images, SSRT tables). See sasr/assets.h. */
#include "sasr/assets.h"
#include "sasr/romfs.h"
#include "sasr/runtime.h"

#include <stdio.h>
#include <string.h>

static u32 le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u32 le16(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8; }

/* ------------------------------------------------------------------ sumohash (lookup2) */
#define MIX(a, b, c)                                                                             \
    do {                                                                                         \
        a -= b; a -= c; a ^= c >> 13; b -= c; b -= a; b ^= a << 8;  c -= a; c -= b; c ^= b >> 13; \
        a -= b; a -= c; a ^= c >> 12; b -= c; b -= a; b ^= a << 16; c -= a; c -= b; c ^= b >> 5;  \
        a -= b; a -= c; a ^= c >> 3;  b -= c; b -= a; b ^= a << 10; c -= a; c -= b; c ^= b >> 15; \
    } while (0)

u32 sasr_sumohash(const char *s)
{
    const u8 *k = (const u8 *)s;
    u32 n = (u32)strlen(s), len = n;
    u32 a = 0x9E3779B9u, b = 0x9E3779B9u, c = 0x04C11DB7u;
    while (len >= 12) {
        a += le32(k); b += le32(k + 4); c += le32(k + 8);
        MIX(a, b, c);
        k += 12; len -= 12;
    }
    u8 t[12] = {0};
    memcpy(t, k, len);
    c += n;
    a += le32(t); b += le32(t + 4); c += (le32(t + 8) & 0x00FFFFFFu) << 8;
    MIX(a, b, c);
    return c;
}

/* ------------------------------------------------------------------ Nitro files */
/* Payload of chunk magic (as stored, e.g. "NRCS") in a Nitro file, or NULL. */
static const u8 *chunk(const u8 *f, u32 size, const char *magic, u32 *len)
{
    if (!f || size < 16) return NULL;
    u32 o = le16(f + 12), n = le16(f + 14);
    for (u32 i = 0; i < n && o + 8 <= size; i++) {
        u32 cs = le32(f + o + 4);
        if (cs < 8 || o + cs > size) return NULL;
        if (!memcmp(f + o, magic, 4)) { *len = cs - 8; return f + o + 8; }
        o += cs;
    }
    return NULL;
}

int sasr_asset_bg(const char *nscr, const char *ncgr, const char *nclr, u8 *out, int maxw, int maxh, int *w, int *h)
{
    u32 ss, cs, ps, sl, cl, pl;
    const u8 *sf = sasr_romfs_file(nscr, &ss), *cf = sasr_romfs_file(ncgr, &cs), *pf = sasr_romfs_file(nclr, &ps);
    const u8 *scr = chunk(sf, ss, "NRCS", &sl), *chr = chunk(cf, cs, "RAHC", &cl), *pal = chunk(pf, ps, "TTLP", &pl);
    if (!scr || !chr || !pal || sl < 12 || cl < 0x18 || pl < 0x10) {
        SLOG_W("assets: BG %s / %s / %s not readable", nscr, ncgr, nclr);
        return 0;
    }
    int W = (int)le16(scr), H = (int)le16(scr + 2), fmt = (int)le16(scr + 6);
    u32 mapsize = le32(scr + 8);
    const u8 *map = scr + 12;
    int bpp8 = le32(chr + 4) == 4;
    u32 tsize = le32(chr + 0x10), toff = le32(chr + 0x14);
    u32 poff = le32(pal + 0x0C), pcount = (pl - poff) / 2u;
    if (W <= 0 || H <= 0 || W > maxw || H > maxh || 12 + mapsize > sl || toff + tsize > cl || poff > pl) return 0;
    const u8 *tiles = chr + toff, *cols = pal + poff;
    int tw = W / 8, th = H / 8, esz = fmt == 1 ? 1 : 2;
    u32 tbytes = bpp8 ? 64u : 32u;
    if ((u32)(tw * th * esz) > mapsize) return 0;
    for (int ty = 0; ty < th; ty++)
        for (int tx = 0; tx < tw; tx++) {
            u32 e = esz == 1 ? map[ty * tw + tx] : le16(map + (ty * tw + tx) * 2);
            u32 tile = esz == 1 ? e : e & 0x3FFu, pb = esz == 1 ? 0 : (e >> 12) * 16u;
            int hf = esz == 2 && (e & 0x400u), vf = esz == 2 && (e & 0x800u);
            for (int y = 0; y < 8; y++)
                for (int x = 0; x < 8; x++) {
                    int sx = hf ? 7 - x : x, sy = vf ? 7 - y : y;
                    u32 o = tile * tbytes + (bpp8 ? (u32)(sy * 8 + sx) : (u32)(sy * 4 + sx / 2));
                    u32 idx = 0;
                    if (o < tsize) idx = bpp8 ? tiles[o] : (sx & 1 ? tiles[o] >> 4 : tiles[o] & 15u);
                    u8 *px = out + ((size_t)(ty * 8 + y) * (size_t)maxw + (size_t)(tx * 8 + x)) * 4u;
                    if (!idx) { px[0] = px[1] = px[2] = px[3] = 0; continue; }
                    idx += bpp8 ? 0 : pb;
                    u32 c = idx < pcount ? le16(cols + idx * 2u) : 0;
                    px[0] = (u8)((c & 31u) * 255u / 31u);
                    px[1] = (u8)((c >> 5 & 31u) * 255u / 31u);
                    px[2] = (u8)((c >> 10 & 31u) * 255u / 31u);
                    px[3] = 255;
                }
        }
    *w = W; *h = H;
    return 1;
}

/* The game's descriptor: lines "Key<TAB(s)>path". */
static int pkg_value(const u8 *f, u32 size, const char *key, char *out, size_t cap)
{
    size_t kl = strlen(key);
    for (u32 o = 0; o < size;) {
        u32 e = o;
        while (e < size && f[e] != '\n') e++;
        if (e - o > kl && !memcmp(f + o, key, kl) && (f[o + kl] == '\t' || f[o + kl] == ' ')) {
            u32 v = o + (u32)kl;
            while (v < e && (f[v] == '\t' || f[v] == ' ')) v++;
            u32 ve = e;
            while (ve > v && (f[ve - 1] == '\r' || f[ve - 1] == ' ' || f[ve - 1] == '\t')) ve--;
            if (ve - v >= cap) return 0;
            memcpy(out, f + v, ve - v); out[ve - v] = 0;
            return 1;
        }
        o = e + 1;
    }
    return 0;
}

int sasr_asset_bg_pkg(const char *pkg, u8 *out, int maxw, int maxh, int *w, int *h)
{
    u32 size;
    const u8 *f = sasr_romfs_file(pkg, &size);
    char s[256], c[256], p[256];
    if (!f || !pkg_value(f, size, "ScreenInfo", s, sizeof s) || !pkg_value(f, size, "CharInfo", c, sizeof c) ||
        !pkg_value(f, size, "Palette", p, sizeof p)) {
        SLOG_W("assets: %s is not a BG descriptor", pkg);
        return 0;
    }
    return sasr_asset_bg(s, c, p, out, maxw, maxh, w, h);
}

static void put_rgba(u8 *px, u32 c)
{
    px[0] = (u8)((c & 31u) * 255u / 31u);
    px[1] = (u8)((c >> 5 & 31u) * 255u / 31u);
    px[2] = (u8)((c >> 10 & 31u) * 255u / 31u);
    px[3] = 255;
}

int sasr_asset_cell(const char *ncer, const char *ncgr, const char *nclr, int cell, u8 *out, int maxw, int maxh,
                    int *w, int *h, int *ox, int *oy)
{
    u32 es, cs, ps, el, cl, pl;
    const u8 *ef = sasr_romfs_file(ncer, &es), *cf = sasr_romfs_file(ncgr, &cs), *pf = sasr_romfs_file(nclr, &ps);
    const u8 *bank = chunk(ef, es, "KBEC", &el), *chr = chunk(cf, cs, "RAHC", &cl), *pal = chunk(pf, ps, "TTLP", &pl);
    if (!bank || !chr || !pal || el < 12 || cl < 0x18 || pl < 0x10) {
        SLOG_W("assets: cell %s / %s / %s not readable", ncer, ncgr, nclr);
        return 0;
    }
    u32 ncells = le16(bank), esz = le16(bank + 2) == 1 ? 16u : 8u, coff = le32(bank + 4);
    u32 shift = le32(bank + 8) & 7u;                /* 1D mapping: tile index unit = 32 << shift bytes */
    int bpp8 = le32(chr + 4) == 4;
    u32 tsize = le32(chr + 0x10), toff = le32(chr + 0x14);
    u32 poff = le32(pal + 0x0C), pcount = (pl - poff) / 2u;
    if ((u32)cell >= ncells || coff + ncells * esz > el || toff + tsize > cl || poff > pl) return 0;
    const u8 *ce = bank + coff + (u32)cell * esz;
    u32 nobj = le16(ce), ooff = le32(ce + 4);
    const u8 *oam = bank + coff + ncells * esz + ooff;
    if (oam + nobj * 6u > bank + el) return 0;
    static const u8 k_w[3][4] = { { 8, 16, 32, 64 }, { 16, 32, 32, 64 }, { 8, 8, 16, 32 } };
    static const u8 k_h[3][4] = { { 8, 16, 32, 64 }, { 8, 8, 16, 32 }, { 16, 32, 32, 64 } };
    /* Bounds first: the cell's OBJs relative to the sprite position. */
    int x0 = 1 << 20, y0 = 1 << 20, x1 = -(1 << 20), y1 = -(1 << 20);
    for (u32 i = 0; i < nobj; i++) {
        u32 a0 = le16(oam + i * 6), a1 = le16(oam + i * 6 + 2), shp = a0 >> 14, sz = a1 >> 14;
        if (shp > 2) continue;
        int ox_ = (int)(a1 & 511u), oy_ = (int)(a0 & 255u);
        if (ox_ >= 256) ox_ -= 512;
        if (oy_ >= 128) oy_ -= 256;
        int ow = k_w[shp][sz] << ((a0 & 0x300u) == 0x300u), oh = k_h[shp][sz] << ((a0 & 0x300u) == 0x300u);
        if (ox_ < x0) x0 = ox_;
        if (oy_ < y0) y0 = oy_;
        if (ox_ + ow > x1) x1 = ox_ + ow;
        if (oy_ + oh > y1) y1 = oy_ + oh;
    }
    if (x1 <= x0 || x1 - x0 > maxw || y1 - y0 > maxh) return 0;
    memset(out, 0, (size_t)maxw * (size_t)maxh * 4u);
    const u8 *tiles = chr + toff, *cols = pal + poff;
    u32 tbytes = bpp8 ? 64u : 32u;
    /* Drawn back to front: the first OBJ has priority. */
    for (u32 i = nobj; i-- > 0;) {
        u32 a0 = le16(oam + i * 6), a1 = le16(oam + i * 6 + 2), a2 = le16(oam + i * 6 + 4), shp = a0 >> 14, sz = a1 >> 14;
        if (shp > 2 || (a0 & 0x300u) == 0x200u) continue;
        int ow = k_w[shp][sz], oh = k_h[shp][sz];
        int ox_ = (int)(a1 & 511u), oy_ = (int)(a0 & 255u);
        if (ox_ >= 256) ox_ -= 512;
        if (oy_ >= 128) oy_ -= 256;
        int hf = !(a0 & 0x100u) && (a1 & 0x1000u), vf = !(a0 & 0x100u) && (a1 & 0x2000u);
        u32 base = (a2 & 0x3FFu) * (32u << shift), pb = bpp8 ? 0u : (a2 >> 12) * 16u;
        for (int y = 0; y < oh; y++)
            for (int x = 0; x < ow; x++) {
                int sx = hf ? ow - 1 - x : x, sy = vf ? oh - 1 - y : y;
                u32 t = (u32)((sy / 8) * (ow / 8) + sx / 8), px_ = (u32)((sy & 7) * 8 + (sx & 7));
                u32 o = base + t * tbytes + (bpp8 ? px_ : px_ / 2u), idx;
                if (o >= tsize) continue;
                idx = bpp8 ? tiles[o] : (px_ & 1u ? tiles[o] >> 4 : tiles[o] & 15u);
                if (!idx) continue;
                idx += pb;
                put_rgba(out + ((size_t)(oy_ + y - y0) * (size_t)maxw + (size_t)(ox_ + x - x0)) * 4u,
                         idx < pcount ? le16(cols + idx * 2u) : 0u);
            }
    }
    *w = x1 - x0; *h = y1 - y0; *ox = x0; *oy = y0;
    return 1;
}

int sasr_asset_cell_pkg(const char *pkg, int cell, u8 *out, int maxw, int maxh, int *w, int *h, int *ox, int *oy)
{
    u32 size;
    const u8 *f = sasr_romfs_file(pkg, &size);
    char e[256], c[256], p[256];
    if (!f || !pkg_value(f, size, "CellInfo", e, sizeof e) || !pkg_value(f, size, "CharInfo", c, sizeof c) ||
        !pkg_value(f, size, "Palette", p, sizeof p)) {
        SLOG_W("assets: %s is not a sprite descriptor", pkg);
        return 0;
    }
    return sasr_asset_cell(e, c, p, cell, out, maxw, maxh, w, h, ox, oy);
}

/* ------------------------------------------------------------------ SSRT tables */
int sasr_ssrt_int(const char *file, const char *table, const char *record, const char *key, s32 *v)
{
    u32 size;
    const u8 *f = sasr_romfs_file(file, &size);
    if (!f || size < 8 || memcmp(f, "SSRT", 4)) return 0;
    u32 ht = sasr_sumohash(table), hr = sasr_sumohash(record), hk = sasr_sumohash(key);
    u32 nt = le32(f + 4);
    for (u32 i = 0; i < nt && 8 + i * 4 + 4 <= size; i++) {
        u32 t = le32(f + 8 + i * 4);
        if (t + 40 > size || le32(f + t) != ht) continue;
        u32 nr = le32(f + t + 36);
        for (u32 j = 0; j < nr && t + 40 + j * 4 + 4 <= size; j++) {
            u32 r = le32(f + t + 40 + j * 4);
            if (r + 40 > size || le32(f + r + 4) != hr) continue;
            u32 ne = le32(f + r);
            for (u32 k = 0; k < ne && r + 40 + k * 12 + 12 <= size; k++) {
                const u8 *e = f + r + 40 + k * 12;
                if (le32(e) == hk) { *v = (s32)le32(e + 8); return 1; }
            }
            return 0;
        }
    }
    return 0;
}
