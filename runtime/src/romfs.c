/* NitroFS file table (FNT + FAT from the ROM header) -> path lookup for card read offsets. */
#include "sasr/runtime.h"
#include "sasr/romfs.h"
#include "sasr/modzip.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>

typedef struct { u32 start, end, id; char *path; } RomFile;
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
                    f->start = s; f->end = e; f->id = id;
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

int sasr_romfs_count(void)
{
    if (!s_built) build();
    return s_nfiles;
}

const char *sasr_romfs_path_index(int i)
{
    if (!s_built) build();
    return i >= 0 && i < s_nfiles ? s_files[i].path : NULL;
}

static void (*s_listeners[8])(const char *path);
static int s_nlisteners;

void sasr_romfs_add_listener(void (*fn)(const char *path))
{
    for (int i = 0; i < s_nlisteners; i++) if (s_listeners[i] == fn) return;
    if (fn && s_nlisteners < 8) s_listeners[s_nlisteners++] = fn;
}

void sasr_romfs_note_read(u32 off)
{
    static int log_reads = -1;                          /* SASR_LOG_READS=1: log every file opened */
    if (log_reads < 0) { const char *e = getenv("SASR_LOG_READS"); log_reads = e && *e && *e != '0'; }
    if (!g_sasr_romfs_on_read && !log_reads && !s_nlisteners) return;
    const char *p = sasr_romfs_path_at(off);
    if (!p || p == s_last_path) return;
    s_last_path = p;
    if (log_reads) SLOG_I("read %s", p);
    if (g_sasr_romfs_on_read) g_sasr_romfs_on_read(p);
    for (int i = 0; i < s_nlisteners; i++) s_listeners[i](p);
}

/* ---- override folder ---- */

static void put32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

static void drop_table(void)
{
    for (int i = 0; i < s_nfiles; i++) free(s_files[i].path);
    free(s_files);
    s_files = NULL;
    s_nfiles = s_built = 0;
    s_last_path = NULL;
}

/* First occupied ROM offset after off: any NitroFS file, or a region the header points at (ARM9/ARM7
 * binaries, FNT, FAT, overlay tables, banner). A replacement may grow up to there in place. */
static u32 next_used(u32 off, u32 limit)
{
    static const u8 hdr_ptrs[] = { 0x20, 0x30, 0x40, 0x48, 0x50, 0x58, 0x68 };  /* ARM9 ARM7 FNT FAT OVT9 OVT7 banner */
    u32 best = limit;
    for (size_t i = 0; i < sizeof hdr_ptrs; i++) {
        u32 o = rom32(hdr_ptrs[i]);
        if (o > off && o < best) best = o;
    }
    for (int i = 0; i < s_nfiles; i++)
        if (s_files[i].start > off && s_files[i].start < best) best = s_files[i].start;
    return best;
}

/* ---- new files (paths the ROM does not have) ----
 * NitroFS gives the files of one directory consecutive ids (first id in the directory's main-table
 * entry), with the overlays first. A new file in a new directory gets that directory a fresh id
 * range after the last FAT entry; a new file in an existing directory moves the directory to a
 * fresh range: its files keep their order and data (the old FAT entries stay, unused) and the new
 * ones follow. The game resolves paths to ids at run time through this table, so nothing else
 * changes (overlay ids are untouched). The rebuilt FNT and FAT and the file data are appended to
 * the image and the header points at them (boot copies the header to 0x027FFE00, where the SDK's
 * FS layer reads it). */

typedef struct { char *path; int parent; u32 sub; u16 first; int grow; u16 nfiles, first2; } FsDir;
typedef struct { char *path, *name; int parent; u16 first; } NewDir;
typedef struct { char *rel; int dir; u16 id; u32 start, end; int zip; } NewFile;   /* dir: ROM index, or -(2 + new index); zip: 1 + index (modzip.h) */

static int path_ieq(const char *a, const char *b)
{
    while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b)) a++, b++;
    return !*a && !*b;
}

static int rom_has_file(const char *rel)
{
    for (int i = 0; i < s_nfiles; i++) if (path_ieq(s_files[i].path, rel)) return 1;
    return 0;
}

static int add_new(const char *rel, int zip, NewFile **out, int *n, int *cap)
{
    if (*n == *cap) {
        int nc = *cap ? *cap * 2 : 16;
        NewFile *g = realloc(*out, (size_t)nc * sizeof *g);
        if (!g) return 0;
        *out = g; *cap = nc;
    }
    memset(&(*out)[*n], 0, sizeof **out);
    (*out)[*n].zip = zip;
    (*out)[(*n)++].rel = strdup(rel);
    return 1;
}

/* A mod file's bytes (free them): the loose file, else the one in a zip. NULL: neither (*len = 0) or unreadable (*len = -1). */
static u8 *read_mod(const char *root, const char *rel, long *len)
{
    char path[1024];
    snprintf(path, sizeof path, "%s%s", root, rel);
    FILE *f = fopen(path, "rb");
    *len = 0;
    if (!f) {
        int k = sasr_modzip_find(rel);
        return k >= 0 ? sasr_modzip_read(k, len) : NULL;
    }
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
    fseek(f, 0, SEEK_SET);
    u8 *data = *len >= 0 ? malloc(*len ? (size_t)*len : 1) : NULL;
    if (!data || fread(data, 1, (size_t)*len, f) != (size_t)*len) { free(data); data = NULL; *len = -1; }
    fclose(f);
    return data;
}

static void scan_mods(const char *root, const char *rel, NewFile **out, int *n, int *cap, int depth)
{
    char full[1024];
    snprintf(full, sizeof full, "%s%s", root, rel);
    DIR *d = opendir(full);
    if (!d || depth > 16) { if (d) closedir(d); return; }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char r[512], f[1024];
        snprintf(r, sizeof r, "%s/%s", rel, e->d_name);
        snprintf(f, sizeof f, "%s%s", root, r);
        struct stat st;
        if (stat(f, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { scan_mods(root, r, out, n, cap, depth + 1); continue; }
        if (!depth && sasr_modzip_is_zip(e->d_name)) continue;
        if (!S_ISREG(st.st_mode) || rom_has_file(r)) continue;
        if (strlen(e->d_name) > 127) { SLOG_W("mods: name too long: %s", r); continue; }
        if (!add_new(r, 0, out, n, cap)) break;
    }
    closedir(d);
}

/* ROM directories with their paths and file counts (main table + subtable walk from the root). */
static FsDir *read_dirs(u32 fnt, u32 fnt_size, int *count)
{
    u32 ndirs = rom16(fnt + 6);
    if (!ndirs || ndirs > 4096 || ndirs * 8u > fnt_size) return NULL;
    FsDir *dirs = calloc(ndirs, sizeof *dirs);
    if (!dirs) return NULL;
    for (u32 i = 0; i < ndirs; i++) {
        dirs[i].sub = rom32(fnt + i * 8u);
        dirs[i].first = (u16)rom16(fnt + i * 8u + 4u);
        dirs[i].parent = -1;
    }
    dirs[0].path = strdup("");
    for (u32 i = 0; i < ndirs; i++) {                       /* parents precede children in id order */
        u32 o = fnt + dirs[i].sub;
        while (o < fnt + fnt_size) {
            u32 len = g_rom[o++];
            if (!len) break;
            u32 l = len & 0x7Fu;
            if (len & 0x80u) {
                u32 child = rom16(o + l) & 0xFFFu;
                if (dirs[i].path && child < ndirs && !dirs[child].path) {
                    char p[512];
                    snprintf(p, sizeof p, "%s/%.*s", dirs[i].path, (int)l, (const char *)&g_rom[o]);
                    dirs[child].path = strdup(p);
                    dirs[child].parent = (int)i;
                }
                o += l + 2;
            } else { o += l; dirs[i].nfiles++; }
        }
    }
    *count = (int)ndirs;
    return dirs;
}

/* Index of the ROM directory with this path, or -1. */
static int rom_dir(const FsDir *dirs, int ndirs, const char *path)
{
    for (int k = 0; k < ndirs; k++) if (dirs[k].path && path_ieq(dirs[k].path, path)) return k;
    return -1;
}

static void put16(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }

static int s_table_grown;    /* the mod folder added files: FNT/FAT rebuilt and larger */

/* NitroSDK FS_LoadTable(mem, size) at 0x020CC634 (CS3E): with mem == NULL it returns the FNT + FAT
 * size; the game's boot (0x020052C2) allocates that much from its main heap and calls it again to
 * cache the tables there. That heap has only a few hundred bytes to spare, so files added by the
 * mod folder (about 12 bytes of table each) overflow it and the allocator spins forever (0x0203809E).
 * The cache only saves card reads; here the card is the ROM image in host memory. When the table
 * grew, report size 0 so nothing is cached and the SDK reads FNT/FAT from the card on lookup.
 * The unmodded game keeps its cache (and its heap layout). */
void O_020CC634(Cpu *c);
void hle_fs_load_table(Cpu *c);
void hle_fs_load_table(Cpu *c)
{
    if (s_table_grown) { c->r[0] = 0; return; }
    O_020CC634(c);
}

int sasr_romfs_mods_added(void) { return s_table_grown; }

/* realloc of the ROM image with room to spare: a pack adds a thousand files one by one, and each
 * plain realloc may copy the whole image (4 s of startup for the Mario Kart pack). */
static u8 *grow_rom(u8 *rom, size_t need)
{
    static u8 *owned;
    static size_t cap;
    if (rom == owned && need <= cap) return rom;
    size_t want = need + (8u << 20);
    u8 *p = realloc(rom, want);
    if (!p) p = realloc(rom, want = need);
    if (p) { owned = p; cap = want; }
    return p;
}

static int add_new_files(u8 **rom, size_t *size, const char *root)
{
    NewFile *nf = NULL;
    int n = 0, cap = 0;
    scan_mods(root, "", &nf, &n, &cap, 0);
    int nzip = sasr_modzip_count();
    u8 *loose = nzip ? calloc((size_t)nzip, 1) : NULL;
    if (loose) {                                            /* what the zips add; a loose file goes before one in a zip */
        for (int i = 0; i < n; i++) { int k = sasr_modzip_find(nf[i].rel); if (k >= 0) loose[k] = 1; }
        for (int k = 0; k < nzip; k++)
            if (!loose[k] && !rom_has_file(sasr_modzip_path(k)) && !add_new(sasr_modzip_path(k), k + 1, &nf, &n, &cap)) break;
        free(loose);
    }
    if (!n) { free(nf); return 0; }

    u32 fnt = rom32(0x40), fnt_size = rom32(0x44), fat = rom32(0x48), nfat = rom32(0x4C) / 8u;
    int ndirs = 0;
    FsDir *dirs = read_dirs(fnt, fnt_size, &ndirs);
    if (!dirs) { SLOG_W("mods: cannot read the ROM directory table, new files ignored"); free(nf); return 0; }

    /* Directory of each new file: a ROM one grows, missing levels are created. */
    NewDir *nd = NULL;
    int nnd = 0, added = 0;
    for (int i = 0; i < n; i++) {
        char *slash = strrchr(nf[i].rel, '/');
        char dpath[512];
        snprintf(dpath, sizeof dpath, "%.*s", (int)(slash - nf[i].rel), nf[i].rel);
        int parent = 0, ok = 1;
        for (char *p = dpath;; p++) {                       /* every prefix ending at '/' or the end */
            if (*p && *p != '/') continue;
            if (p == dpath && *p) continue;                 /* the leading '/' */
            char seg[512];
            snprintf(seg, sizeof seg, "%.*s", (int)(p - dpath), dpath);
            int k = rom_dir(dirs, ndirs, seg);
            if (k >= 0) parent = k;
            else {
                int found = 0;
                for (int j = 0; j < nnd && !found; j++) if (path_ieq(nd[j].path, seg)) { parent = -(2 + j); found = 1; }
                if (!found) {
                    const char *name = strrchr(seg, '/') + 1;
                    NewDir *g = realloc(nd, (size_t)(nnd + 1) * sizeof *g);
                    if (!g || strlen(name) > 127) { ok = 0; break; }
                    nd = g;
                    nd[nnd] = (NewDir){ strdup(seg), strdup(name), parent, 0 };
                    parent = -(2 + nnd);
                    nnd++;
                }
            }
            if (!*p) break;
        }
        nf[i].dir = ok ? parent : -1;
        if (!ok) { SLOG_W("mods: cannot add %s", nf[i].rel); continue; }
        if (parent >= 0) dirs[parent].grow = 1;
        added++;
    }

    if (added) {
        u32 next = nfat;
        u32 nfat2 = nfat;
        /* Ids: grown ROM directories first (their own files, then the new ones), then new directories. */
        for (int d = 0; d < ndirs; d++) {
            if (!dirs[d].grow) continue;
            dirs[d].first2 = (u16)next;
            next += dirs[d].nfiles;
            for (int i = 0; i < n; i++) if (nf[i].dir == d) nf[i].id = (u16)next++;
        }
        for (int k = 0; k < nnd; k++) {
            nd[k].first = (u16)next;
            for (int i = 0; i < n; i++) if (nf[i].dir == -(2 + k)) nf[i].id = (u16)next++;
        }
        nfat2 = next;
        if (nfat2 > 0xF000u) { SLOG_W("mods: too many files (%u)", nfat2); added = 0; goto done; }

        /* File data, 512-aligned at the end of the image. */
        for (int i = 0; i < n; i++) {
            if (nf[i].dir == -1) continue;
            size_t at = (*size + 0x1FFu) & ~(size_t)0x1FF;
            long len;
            u8 *data = nf[i].zip ? sasr_modzip_read(nf[i].zip - 1, &len) : read_mod(root, nf[i].rel, &len);
            u8 *grown = data ? grow_rom(*rom, at + (size_t)len) : NULL;
            if (grown) {
                memset(grown + *size, 0xFF, at - *size);
                memcpy(grown + at, data, (size_t)len);
                *rom = grown; *size = at + (size_t)len;
                g_rom = grown; g_rom_size = *size;
            } else { SLOG_W("mods: cannot read %s (added empty)", nf[i].rel); at = *size; len = 0; }
            free(data);
            nf[i].start = (u32)at; nf[i].end = (u32)(at + (size_t)len);
            SLOG_I("mods: %s (%ld bytes, new, file id %u)", nf[i].rel, len, nf[i].id);
        }

        /* FNT: main table for all directories, then the subtables. */
        int total = ndirs + nnd;
        size_t cap2 = (size_t)total * 8u + fnt_size + (size_t)(nnd + n) * 132u + 16u;
        u8 *out = calloc(1, cap2);
        u8 *fat2 = calloc(nfat2, 8u);
        if (!out || !fat2) { free(out); free(fat2); SLOG_W("mods: out of memory for the new file table"); added = 0; goto done; }
        memcpy(fat2, &g_rom[fat], nfat * 8u);
        size_t o = (size_t)total * 8u;
        for (int d = 0; d < total; d++) {
            put32(out + d * 8u, (u32)o);
            u32 pid;
            if (d < ndirs) {
                u32 s = fnt + dirs[d].sub, e = s;
                while (e < fnt + fnt_size && g_rom[e]) { u32 l = g_rom[e] & 0x7Fu; e += 1 + l + ((g_rom[e] & 0x80u) ? 2 : 0); }
                memcpy(out + o, &g_rom[s], e - s);
                o += e - s;
                u16 first = dirs[d].grow ? dirs[d].first2 : dirs[d].first;
                if (dirs[d].grow)                                     /* the directory's files at their new ids */
                    memcpy(fat2 + first * 8u, &g_rom[fat + dirs[d].first * 8u], dirs[d].nfiles * 8u);
                put16(out + d * 8u + 4, first);
                pid = d ? (u32)dirs[d].parent : 0;
            } else {
                int k = d - ndirs;
                put16(out + d * 8u + 4, nd[k].first);
                pid = nd[k].parent >= 0 ? (u32)nd[k].parent : (u32)(ndirs + (-nd[k].parent - 2));
            }
            put16(out + d * 8u + 6, d ? 0xF000u | pid : (u32)total);
            int self = d < ndirs ? d : -(2 + (d - ndirs));
            for (int i = 0; i < n; i++) {                             /* new files, in id order */
                if (nf[i].dir != self) continue;
                const char *name = strrchr(nf[i].rel, '/') + 1;
                size_t l = strlen(name);
                out[o++] = (u8)l; memcpy(out + o, name, l); o += l;
                put32(fat2 + nf[i].id * 8u, nf[i].start);
                put32(fat2 + nf[i].id * 8u + 4u, nf[i].end);
            }
            for (int k = 0; k < nnd; k++) {                           /* new child directories */
                u32 kp = nd[k].parent >= 0 ? (u32)nd[k].parent : (u32)(ndirs + (-nd[k].parent - 2));
                if ((int)kp != d) continue;
                size_t l = strlen(nd[k].name);
                out[o++] = (u8)(0x80u | l); memcpy(out + o, nd[k].name, l); o += l;
                put16(out + o, 0xF000u | (u32)(ndirs + k)); o += 2;
            }
            out[o++] = 0;
        }
        size_t fnt_at = (*size + 0x1FFu) & ~(size_t)0x1FF;
        size_t fat_at = (fnt_at + o + 0x1FFu) & ~(size_t)0x1FF;
        size_t end = fat_at + nfat2 * 8u;
        u8 *grown = grow_rom(*rom, end);
        if (grown) {
            memset(grown + *size, 0xFF, end - *size);
            memcpy(grown + fnt_at, out, o);
            memcpy(grown + fat_at, fat2, nfat2 * 8u);
            put32(grown + 0x40, (u32)fnt_at); put32(grown + 0x44, (u32)o);
            put32(grown + 0x48, (u32)fat_at); put32(grown + 0x4C, nfat2 * 8u);
            *rom = grown; *size = end;
            g_rom = grown; g_rom_size = end;
            int ngrown = 0;
            for (int d = 0; d < ndirs; d++) ngrown += dirs[d].grow;
            SLOG_I("mods: %d new file(s): %d new folder(s), %d ROM folder(s) renumbered; FNT %d dirs, FAT %u files",
                   added, nnd, ngrown, total, nfat2);
        } else { SLOG_W("mods: out of memory for the new file table"); added = 0; }
        free(out); free(fat2);
    }
done:
    for (int k = 0; k < ndirs; k++) free(dirs[k].path);
    free(dirs);
    for (int k = 0; k < nnd; k++) { free(nd[k].path); free(nd[k].name); }
    free(nd);
    for (int i = 0; i < n; i++) free(nf[i].rel);
    free(nf);
    return added;
}

int sasr_romfs_apply_overrides(u8 **rom, size_t *size, const char *dir)
{
    if (!dir || !*dir || !rom || !*rom) return 0;
    const u8 *saved_rom = g_rom;
    size_t saved_size = g_rom_size;
    g_rom = *rom;
    g_rom_size = *size;
    drop_table();
    build();
    u32 fat = rom32(0x48);
    int n = 0;
    sasr_modzip_open(dir);
    for (int i = 0; i < s_nfiles; i++) {
        long len;
        u8 *data = read_mod(dir, s_files[i].path, &len);
        if (!data && !len) continue;
        if (!data || !len) {
            SLOG_W("mods: cannot read %s", s_files[i].path);
            free(data);
            continue;
        }
        u32 start = s_files[i].start, cap = next_used(start, (u32)g_rom_size) - start;
        const char *how = "in place";
        if ((u32)len > cap) {                                   /* append at the end, 512-aligned */
            size_t at = (g_rom_size + 0x1FFu) & ~(size_t)0x1FF;
            u8 *grown = grow_rom(*rom, at + (size_t)len);
            if (!grown) { SLOG_W("mods: out of memory for %s", s_files[i].path); free(data); continue; }
            memset(grown + g_rom_size, 0xFF, at - g_rom_size);
            *rom = grown; *size = at + (size_t)len;
            g_rom = grown; g_rom_size = *size;
            start = (u32)at;
            how = "appended";
        }
        memcpy(*rom + start, data, (size_t)len);
        put32(*rom + fat + s_files[i].id * 8u, start);
        put32(*rom + fat + s_files[i].id * 8u + 4u, start + (u32)len);
        s_files[i].start = start;
        s_files[i].end = start + (u32)len;
        SLOG_I("mods: %s (%ld bytes, %s)", s_files[i].path, len, how);
        free(data);
        n++;
    }
    int added = add_new_files(rom, size, dir);
    sasr_modzip_close();
    s_table_grown |= added > 0;
    n += added;
    drop_table();                                               /* rebuilt from the patched FAT on demand */
    g_rom = saved_rom;
    g_rom_size = saved_size;
    if (n) SLOG_I("mods: %d file(s) replaced from %s", n, dir);
    return n;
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
