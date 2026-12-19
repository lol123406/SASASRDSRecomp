/* Official Android APK reader (sasr/apk.h): zip central directory + the packres D0 pack index.
 *
 * Zip: the end-of-central-directory record gives the directory; each entry's data starts after
 * its local header (30 bytes + name + extra, read from the local header itself because the
 * extra field there differs from the central one, e.g. zipalign padding). No zip64: the APK is
 * 472 MB.
 * D0 pack (scripts/analysis/apk_packres.py): 'D0' + 6 header bytes, then entries
 * {name '\0', u32 size | 0x80000000, u32 size} until the names run out; data back to back in
 * directory order right after the directory. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/apk.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dirent.h>
#include <strings.h>
#include <sys/types.h>
#endif

typedef struct { char *name; u64 off; u32 size; u8 stored; } Entry;

static FILE *s_f;
static char s_path[1024];
static Entry *s_ent, *s_pack;
static int s_nent, s_npack;
static u32 s_gen;

static int seek_to(FILE *f, u64 off)
{
#ifdef _WIN32
    return _fseeki64(f, (long long)off, SEEK_SET);
#else
    return fseeko(f, (off_t)off, SEEK_SET);
#endif
}

static size_t read_at(FILE *f, u64 off, void *dst, size_t n)
{
    if (!f || seek_to(f, off)) return 0;
    return fread(dst, 1, n, f);
}

static u32 le16(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8; }
static u32 le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

static void free_list(Entry **e, int *n)
{
    for (int i = 0; i < *n; i++) free((*e)[i].name);
    free(*e);
    *e = NULL;
    *n = 0;
}

/* Reads the zip directory of f. Returns the entry count (0 = not a zip). */
static int read_zip(FILE *f, Entry **out)
{
    *out = NULL;
#ifdef _WIN32
    if (_fseeki64(f, 0, SEEK_END)) return 0;
    long long fsize = _ftelli64(f);
#else
    if (fseeko(f, 0, SEEK_END)) return 0;
    long long fsize = (long long)ftello(f);
#endif
    if (fsize < 22) return 0;
    size_t tail = fsize < 65557 ? (size_t)fsize : 65557u;   /* EOCD (22) + longest comment */
    u8 *buf = malloc(tail);
    if (!buf || read_at(f, (u64)fsize - tail, buf, tail) != tail) { free(buf); return 0; }
    long eocd = -1;
    for (long i = (long)tail - 22; i >= 0; i--)
        if (le32(buf + i) == 0x06054B50u) { eocd = i; break; }
    if (eocd < 0) { free(buf); return 0; }
    u32 count = le16(buf + eocd + 10), cd_size = le32(buf + eocd + 12), cd_off = le32(buf + eocd + 16);
    free(buf);
    if (!count || (u64)cd_off + cd_size > (u64)fsize) return 0;
    u8 *cd = malloc(cd_size);
    Entry *e = calloc(count, sizeof *e);
    if (!cd || !e || read_at(f, cd_off, cd, cd_size) != cd_size) { free(cd); free(e); return 0; }
    int n = 0;
    for (u32 p = 0, i = 0; i < count && p + 46 <= cd_size; i++) {
        if (le32(cd + p) != 0x02014B50u) break;
        u32 method = le16(cd + p + 10), csize = le32(cd + p + 20), usize = le32(cd + p + 24);
        u32 nlen = le16(cd + p + 28), xlen = le16(cd + p + 30), clen = le16(cd + p + 32), loff = le32(cd + p + 42);
        if (p + 46 + nlen > cd_size) break;
        u8 lh[30];
        if (read_at(f, loff, lh, 30) == 30 && le32(lh) == 0x04034B50u) {
            e[n].name = malloc(nlen + 1u);
            if (e[n].name) {
                memcpy(e[n].name, cd + p + 46, nlen);
                e[n].name[nlen] = 0;
                e[n].off = (u64)loff + 30u + le16(lh + 26) + le16(lh + 28);
                e[n].stored = method == 0 && csize == usize;
                e[n].size = e[n].stored ? usize : csize;
                n++;
            }
        }
        p += 46 + nlen + xlen + clen;
    }
    free(cd);
    *out = e;
    return n;
}

static const Entry *find(const Entry *e, int n, const char *name)
{
    for (int i = 0; i < n; i++) if (!strcmp(e[i].name, name)) return &e[i];
    return NULL;
}

static int read_pack(void)
{
    const Entry *m = find(s_ent, s_nent, "assets/packres.png");
    if (!m || !m->stored) return 0;
    size_t want = m->size < 0x40000u ? m->size : 0x40000u;
    u8 *d = malloc(want);
    if (!d || read_at(s_f, m->off, d, want) != want || d[0] != 'D' || d[1] != '0') { free(d); return 0; }
    int cap = 256, n = 0;
    Entry *e = calloc((size_t)cap, sizeof *e);
    size_t i = 8;
    while (e && i < want) {
        size_t z = i;
        while (z < want && d[z]) z++;
        if (z == i || z + 9 > want) break;
        int ok = 1;
        for (size_t k = i; k < z; k++) if (d[k] < 0x20 || d[k] > 0x7E) { ok = 0; break; }
        if (!ok) break;
        if (n == cap) {
            Entry *ne = realloc(e, (size_t)(cap *= 2) * sizeof *e);
            if (!ne) break;
            e = ne;
        }
        e[n].name = malloc(z - i + 1);
        if (!e[n].name) break;
        memcpy(e[n].name, d + i, z - i + 1);
        e[n].size = le32(d + z + 1) & 0x7FFFFFFFu;
        e[n].stored = 1;
        n++;
        i = z + 9;
    }
    free(d);
    u64 off = m->off + i;                          /* data starts where the names run out */
    for (int k = 0; k < n; k++) { e[k].off = off; off += e[k].size; }
    if (off > m->off + m->size) {
        SLOG_W("apk: packres directory runs past the member (%d entries); ignored", n);
        free_list(&e, &n);
    }
    s_pack = e;
    s_npack = n;
    return n;
}

/* An official APK has the game's native library and the asset pack. */
static int try_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    Entry *e;
    int n = read_zip(f, &e);
    if (!n || !find(e, n, "lib/armeabi/libssasrsa.so") || !find(e, n, "assets/packres.png")) {
        free_list(&e, &n);
        fclose(f);
        return 0;
    }
    sasr_apk_close();
    s_gen++;
    s_f = f;
    s_ent = e;
    s_nent = n;
    snprintf(s_path, sizeof s_path, "%s", path);
    read_pack();
    SLOG_I("apk: official Android release %s (%d members, %d pack files)", path, s_nent, s_npack);
    return 1;
}

static int has_apk_ext(const char *name)
{
    size_t n = strlen(name);
#ifdef _WIN32
    return n > 4 && !_stricmp(name + n - 4, ".apk");
#else
    return n > 4 && !strcasecmp(name + n - 4, ".apk");
#endif
}

int sasr_apk_open(const char *path)
{
    if (!path || !path[0]) return 0;
    if (has_apk_ext(path)) return try_file(path);
    char full[1024];
#ifdef _WIN32
    char pat[1024];
    snprintf(pat, sizeof pat, "%s\\*.apk", path);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ok = 0;
    do {
        snprintf(full, sizeof full, "%s\\%s", path, fd.cFileName);
        ok = try_file(full);
    } while (!ok && FindNextFileA(h, &fd));
    FindClose(h);
    return ok;
#else
    DIR *d = opendir(path);
    if (!d) return 0;
    struct dirent *de;
    int ok = 0;
    while (!ok && (de = readdir(d))) {
        if (!has_apk_ext(de->d_name)) continue;
        snprintf(full, sizeof full, "%s/%s", path, de->d_name);
        ok = try_file(full);
    }
    closedir(d);
    return ok;
#endif
}

void sasr_apk_close(void)
{
    if (s_f) { fclose(s_f); s_gen++; }
    s_f = NULL;
    s_path[0] = 0;
    free_list(&s_ent, &s_nent);
    free_list(&s_pack, &s_npack);
}

int sasr_apk_present(void) { return s_f != NULL; }
u32 sasr_apk_generation(void) { return s_gen; }
const char *sasr_apk_path(void) { return s_f ? s_path : NULL; }

int sasr_apk_find(const char *member, u64 *off, u32 *size)
{
    const Entry *e = find(s_ent, s_nent, member);
    if (!e || !e->stored) return 0;
    if (off) *off = e->off;
    if (size) *size = e->size;
    return 1;
}

int sasr_apk_pack_find(const char *name, u64 *off, u32 *size)
{
    const Entry *e = find(s_pack, s_npack, name);
    if (!e) return 0;
    if (off) *off = e->off;
    if (size) *size = e->size;
    return 1;
}

int sasr_apk_pack_count(void) { return s_npack; }
const char *sasr_apk_pack_name(int i) { return i >= 0 && i < s_npack ? s_pack[i].name : NULL; }

size_t sasr_apk_read(u64 off, void *dst, size_t n) { return read_at(s_f, off, dst, n); }
