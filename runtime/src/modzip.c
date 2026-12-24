/* Zip files in the mod folder (sasr/modzip.h). No zip64, no encryption. */
#include "sasr/runtime.h"
#include "sasr/modzip.h"
#include "sasr/inflate.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_ZIPS = 32 };

typedef struct { char *path; u32 at, packed, size, crc; u16 method; u8 zip; } Entry;     /* at: of the local header */

static FILE *s_zip[MAX_ZIPS];
static char *s_name[MAX_ZIPS];
static int s_nzip, s_n, s_cap;
static Entry *s_e;

static u32 le16(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8; }
static u32 le32(const u8 *p) { return le16(p) | le16(p + 2) << 16; }

static int icmp(const char *a, const char *b)
{
    while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b)) a++, b++;
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static int by_name(const void *a, const void *b) { return icmp(*(char *const *)a, *(char *const *)b); }

static int by_path(const void *a, const void *b)
{
    const Entry *x = a, *y = b;
    int c = icmp(x->path, y->path);
    return c ? c : x->zip - y->zip;
}

static u32 crc32_of(const u8 *p, size_t n)
{
    static u32 t[256];
    if (!t[1])
        for (u32 i = 0; i < 256u; i++) {
            u32 c = i;
            for (int k = 0; k < 8; k++) c = c & 1u ? c >> 1 ^ 0xEDB88320u : c >> 1;
            t[i] = c;
        }
    u32 c = ~0u;
    while (n--) c = t[(c ^ *p++) & 0xFFu] ^ c >> 8;
    return ~c;
}

int sasr_modzip_is_zip(const char *name)
{
    size_t n = strlen(name);
    return n > 4 && name[0] != '.' && !icmp(name + n - 4, ".zip");
}

static u8 *read_at(FILE *f, long at, size_t n)
{
    u8 *b = malloc(n ? n : 1);
    if (b && (fseek(f, at, SEEK_SET) || fread(b, 1, n, f) != n)) { free(b); b = NULL; }
    return b;
}

/* "/" + path, or NULL for what is not a mod file: folders, hidden files, names NitroFS cannot hold. */
static char *mod_path(const u8 *name, u32 len)
{
    if (!len || len > 500 || name[len - 1] == '/' || name[len - 1] == '\\' || memchr(name, 0, len)) return NULL;
    char *p = malloc(len + 2u);
    if (!p) return NULL;
    p[0] = '/';
    memcpy(p + 1, name, len);
    p[len + 1] = 0;
    int ok = strncmp(p, "/__MACOSX/", 10) != 0;
    size_t part = 0;
    for (char *q = p; *q; q++) {
        if (*q == '\\') *q = '/';
        if (*q != '/') { if (++part > 127) ok = 0; continue; }
        if (q[1] == '.' || q[1] == '/' || q[1] == '\\') ok = 0;
        part = 0;
    }
    if (!ok) { free(p); return NULL; }
    return p;
}

static int read_directory(FILE *f, int zip)
{
    if (fseek(f, 0, SEEK_END)) return -1;
    long size = ftell(f);
    if (size < 22) return -1;
    long tail = size < 65557 ? size : 65557;                    /* end record + longest comment */
    u8 *b = read_at(f, size - tail, (size_t)tail);
    if (!b) return -1;
    long at = tail - 22;
    while (at >= 0 && le32(b + at) != 0x06054B50u) at--;
    u32 count = at < 0 ? 0 : le16(b + at + 10), len = at < 0 ? 0 : le32(b + at + 12), off = at < 0 ? 0 : le32(b + at + 16);
    free(b);
    if (at < 0 || (u64)off + len > (u64)size) return -1;
    u8 *d = read_at(f, (long)off, len);
    if (!d) return -1;
    int added = 0;
    for (u64 p = 0; count-- && p + 46 <= len && le32(d + p) == 0x02014B50u;) {
        u32 n = le16(d + p + 28);
        if (p + 46 + n > len) break;
        char *path = mod_path(d + p + 46, n);
        if (path && s_n == s_cap) {
            Entry *g = realloc(s_e, (size_t)(s_cap ? s_cap * 2 : 1024) * sizeof *g);
            if (g) { s_e = g; s_cap = s_cap ? s_cap * 2 : 1024; }
            else { free(path); break; }
        }
        if (path) {
            u32 method = le16(d + p + 8) & 1u ? 0xFFFFu : le16(d + p + 10);     /* encrypted: unreadable */
            s_e[s_n++] = (Entry){ path, le32(d + p + 42), le32(d + p + 20), le32(d + p + 24), le32(d + p + 16), (u16)method, (u8)zip };
            added++;
        }
        p += 46u + n + le16(d + p + 30) + le16(d + p + 32);
    }
    free(d);
    return added;
}

int sasr_modzip_open(const char *dir)
{
    sasr_modzip_close();
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d)) != NULL) {
        if (!sasr_modzip_is_zip(e->d_name)) continue;
        if (found == MAX_ZIPS) { SLOG_W("mods: more than %d zip files, %s left out", MAX_ZIPS, e->d_name); continue; }
        if ((s_name[found] = strdup(e->d_name)) != NULL) found++;
    }
    closedir(d);
    qsort(s_name, (size_t)found, sizeof s_name[0], by_name);
    s_nzip = found;
    for (int i = 0; i < found; i++) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, s_name[i]);
        s_zip[i] = fopen(path, "rb");
        int n = s_zip[i] ? read_directory(s_zip[i], i) : -1;
        if (n < 0) SLOG_W("mods: %s is not a readable zip file", s_name[i]);
        else SLOG_I("mods: %s: %d files", s_name[i], n);
    }
    if (!s_n) return 0;
    qsort(s_e, (size_t)s_n, sizeof *s_e, by_path);
    int k = 1;
    for (int i = 1; i < s_n; i++) {
        if (icmp(s_e[i].path, s_e[k - 1].path)) s_e[k++] = s_e[i];
        else free(s_e[i].path);
    }
    return s_n = k;
}

void sasr_modzip_close(void)
{
    for (int i = 0; i < s_n; i++) free(s_e[i].path);
    free(s_e);
    s_e = NULL;
    s_n = s_cap = 0;
    for (int i = 0; i < s_nzip; i++) {
        if (s_zip[i]) fclose(s_zip[i]);
        free(s_name[i]);
        s_zip[i] = NULL;
        s_name[i] = NULL;
    }
    s_nzip = 0;
}

int sasr_modzip_count(void) { return s_n; }
const char *sasr_modzip_path(int i) { return s_e[i].path; }

int sasr_modzip_find(const char *path)
{
    int lo = 0, hi = s_n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = icmp(path, s_e[mid].path);
        if (!c) return mid;
        if (c < 0) hi = mid - 1; else lo = mid + 1;
    }
    return -1;
}

u8 *sasr_modzip_read(int i, long *size)
{
    const Entry *e = &s_e[i];
    FILE *f = s_zip[e->zip];
    u8 *h = read_at(f, (long)e->at, 30), *out = NULL;
    if (h && le32(h) == 0x04034B50u && e->size <= 0x10000000u && e->packed <= 0x10000000u) {
        u8 *in = read_at(f, (long)(e->at + 30u + le16(h + 26) + le16(h + 28)), e->packed);
        if (in && e->method == 0 && e->packed == e->size) { out = in; in = NULL; }
        else if (in && e->method == 8 && (out = malloc(e->size ? e->size : 1)) != NULL
                 && sasr_inflate(in, e->packed, out, e->size) != e->size) { free(out); out = NULL; }
        free(in);
    }
    free(h);
    if (out && crc32_of(out, e->size) != e->crc) { free(out); out = NULL; }
    if (!out) SLOG_W("mods: %s in %s is damaged or packed in an unknown way", e->path, s_name[e->zip]);
    *size = out ? (long)e->size : -1;
    return out;
}
