/* Readers for the game's own data files (from the ROM image via romfs), for native UI parts and
 * tools. Platform-independent: the GL renderer draws what these return, other ports can too.
 *
 *  - BG images: Nitro NSCR (screen) + NCGR (tiles) + NCLR (palette), text or affine screens,
 *    4 or 8 bpp, or the game's text descriptor .pkg naming the three ("ScreenInfo", "CharInfo",
 *    "Palette"), e.g. /BG/SSH/MAP_BGMap_1.pkg (a course's minimap).
 *  - SSRT tuning tables (/Params/<name>.dat): table -> record -> key, keyed by sumohash (Jenkins
 *    lookup2, seed 0x04C11DB7) of the names, e.g. Vehicles / Speed / Sonic = 6.
 *  - Sprite cells: Nitro NCER (cells) + NCGR + NCLR with 1D tile mapping, or the descriptor .pkg
 *    ("CellInfo", "CharInfo", "Palette"), e.g. /Sprites/MapIcons/Sonic.pkg (a minimap icon). */
#ifndef SASR_ASSETS_H
#define SASR_ASSETS_H

#include "sasr/cpu.h"

u32 sasr_sumohash(const char *s);

/* Decode a BG to RGBA8 (bytes R,G,B,A; palette index 0 = transparent) into out (maxw*maxh
 * pixels, row stride maxw). Returns 1 and the size in *w, *h; 0 if a file is missing or bad. */
int sasr_asset_bg(const char *nscr, const char *ncgr, const char *nclr, u8 *out, int maxw, int maxh, int *w, int *h);
int sasr_asset_bg_pkg(const char *pkg, u8 *out, int maxw, int maxh, int *w, int *h);

/* Decode one cell of a sprite bank to RGBA8 (as sasr_asset_bg) into out (maxw*maxh, stride maxw,
 * cleared first). *w, *h = the cell's bounds; *ox, *oy = where the top-left pixel lies relative to
 * the sprite's position (the cell's OBJ offsets). Paths in the pkg are taken as written. */
int sasr_asset_cell(const char *ncer, const char *ncgr, const char *nclr, int cell, u8 *out, int maxw, int maxh,
                    int *w, int *h, int *ox, int *oy);
int sasr_asset_cell_pkg(const char *pkg, int cell, u8 *out, int maxw, int maxh, int *w, int *h, int *ox, int *oy);

/* SSRT lookup of an int entry: 1 and *v if found. */
int sasr_ssrt_int(const char *file, const char *table, const char *record, const char *key, s32 *v);

#endif
