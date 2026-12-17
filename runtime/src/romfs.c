/* NitroFS file table (FNT + FAT from the ROM header) -> path lookup for card read offsets. */
#include "sasr/runtime.h"
#include "sasr/romfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

typedef struct { u32 start, end; char *path; } RomFile;
static RomFile *s_files;
static int s_nfiles, s_built;
void (*g_sasr_romfs_on_read)(const char *path);
static const char *s_last_path;

static u32 rom32(u32 o) { return o + 4 <= g_rom_size ? (u32)g_rom[o] | (u32)g_rom[o + 1] << 8 | (u32)g_rom[o + 2] << 16 | (u32)g_rom[o + 3] << 24 : 0; }
static u32 rom16(u32 o) { return o + 2 <= g_rom_size ? (u32)g_rom[o] | (u32)g_rom[o + 1] << 8 : 0; }

static int cmp_start(const void *a, const void *b)
{
    const RomFile *x = a, *y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

/* Walk directory dir (id 0xF000 + n) of the FNT, appending its files under prefix. */
static void walk(u32 fnt, u32 fnt_size, u32 fat, u32 nfat, u32 dir, const char *prefix, int depth)
{
    if (depth > 16) return;
    u32 ent = fnt + (dir & 0xFFFu) * 8u;
    if (ent + 8 > fnt + fnt_size) return;
    u32 sub = fnt + rom32(ent), id = rom16(ent + 4);
    char path[512];
    while (sub < fnt + fnt_size && sub < g_rom_size) {
        u32 len = g_rom[sub++];
        if (!len) break;
        int is_dir = (len & 0x80u) != 0;
        len &= 0x7Fu;
        if (sub + len > g_rom_size) break;
        snprintf(path, sizeof path, "%s/%.*s", prefix, (int)len, (const char *)&g_rom[sub]);
        sub += len;
        if (is_dir) {
            u32 child = rom16(sub);
            sub += 2;
            walk(fnt, fnt_size, fat, nfat, child, path, depth + 1);
        } else {
            if (id < nfat) {
                u32 s = rom32(fat + id * 8u), e = rom32(fat + id * 8u + 4u);
                if (e > s) {
                    RomFile *f = &s_files[s_nfiles++];
                    f->start = s; f->end = e;
                    f->path = strdup(path);
                }
            }
            id++;
        }
    }
}

static void build(void)
{
    s_built = 1;
    if (!g_rom || g_rom_size < 0x200) return;
    u32 fnt = rom32(0x40), fnt_size = rom32(0x44), fat = rom32(0x48), fat_size = rom32(0x4C);
    u32 nfat = fat_size / 8u;
    if (!nfat || fat + fat_size > g_rom_size || fnt + fnt_size > g_rom_size) return;
    s_files = calloc(nfat, sizeof *s_files);
    if (!s_files) return;
    walk(fnt, fnt_size, fat, nfat, 0xF000u, "", 0);
    qsort(s_files, (size_t)s_nfiles, sizeof *s_files, cmp_start);
    SLOG_I("romfs: %d files", s_nfiles);
}

const char *sasr_romfs_path_at(u32 off)
{
    if (!s_built) build();
    int lo = 0, hi = s_nfiles - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (off < s_files[mid].start) hi = mid - 1;
        else if (off >= s_files[mid].end) lo = mid + 1;
        else return s_files[mid].path;
    }
    return NULL;
}

const u8 *sasr_romfs_file(const char *path, u32 *size)
{
    if (!s_built) build();
    if (!path) return NULL;
    if (*path != '/') {                                 /* the game's .pkg descriptors omit it */
        char tmp[512];
        snprintf(tmp, sizeof tmp, "/%s", path);
        return sasr_romfs_file(tmp, size);
    }
    for (int i = 0; i < s_nfiles; i++) {
        const char *a = s_files[i].path, *b = path;
        while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b)) a++, b++;
        if (*a || *b) continue;
        if (size) *size = s_files[i].end - s_files[i].start;
        return &g_rom[s_files[i].start];
    }
    return NULL;
}

void sasr_romfs_note_read(u32 off)
{
    if (!g_sasr_romfs_on_read) return;
    const char *p = sasr_romfs_path_at(off);
    if (!p || p == s_last_path) return;
    s_last_path = p;
    g_sasr_romfs_on_read(p);
}

int sasr_romfs_match(const char *pat, const char *s)
{
    for (; *pat; pat++, s++) {
        if (*pat == '*') {
            while (pat[1] == '*') pat++;
            if (!pat[1]) return 1;
            for (; *s; s++) if (sasr_romfs_match(pat + 1, s)) return 1;
            return 0;
        }
        if (!*s) return 0;
        if (*pat != '?' && tolower((unsigned char)*pat) != tolower((unsigned char)*s)) return 0;
    }
    return !*s;
}
