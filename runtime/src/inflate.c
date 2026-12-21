/* DEFLATE decoder (RFC 1951): canonical Huffman tables decoded by code length (count/symbol
 * tables, as in zlib's "puff"). Speed is fine for a few MB per track load. */
#include "sasr/inflate.h"
#include <string.h>

typedef struct {
    const unsigned char *in; size_t n, pos;
    unsigned bitbuf, bitcnt;
    unsigned char *out; size_t cap, len;
    int err;
} St;

typedef struct { short count[16]; short sym[288]; } Huff;

static unsigned bits(St *s, int need)
{
    unsigned v = s->bitbuf;
    while (s->bitcnt < (unsigned)need) {
        if (s->pos >= s->n) { s->err = 1; return 0; }
        v |= (unsigned)s->in[s->pos++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = v >> need;
    s->bitcnt -= (unsigned)need;
    return v & ((1u << need) - 1u);
}

static int decode(St *s, const Huff *h)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        code |= (int)bits(s, 1);
        int count = h->count[len];
        if (code - count < first) return h->sym[index + (code - first)];
        index += count; first += count;
        first <<= 1; code <<= 1;
        if (s->err) return -1;
    }
    s->err = 1;
    return -1;
}

static int build(Huff *h, const short *len, int n)
{
    short offs[16];
    memset(h->count, 0, sizeof h->count);
    for (int i = 0; i < n; i++) h->count[len[i]]++;
    if (h->count[0] == n) return 0;
    int left = 1;
    for (int i = 1; i < 16; i++) { left <<= 1; left -= h->count[i]; if (left < 0) return -1; }
    offs[1] = 0;
    for (int i = 1; i < 15; i++) offs[i + 1] = (short)(offs[i] + h->count[i]);
    for (int i = 0; i < n; i++) if (len[i]) h->sym[offs[len[i]]++] = (short)i;
    return left;
}

static const short k_lbase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const short k_lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const short k_dbase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const short k_dext[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static int codes(St *s, const Huff *lc, const Huff *dc)
{
    for (;;) {
        int sym = decode(s, lc);
        if (sym < 0) return -1;
        if (sym < 256) {
            if (s->len >= s->cap) return -1;
            s->out[s->len++] = (unsigned char)sym;
        } else if (sym == 256) {
            return 0;
        } else {
            sym -= 257;
            if (sym >= 29) return -1;
            size_t len = (size_t)k_lbase[sym] + bits(s, k_lext[sym]);
            int ds = decode(s, dc);
            if (ds < 0 || ds >= 30) return -1;
            size_t dist = (size_t)k_dbase[ds] + bits(s, k_dext[ds]);
            if (s->err || dist > s->len || s->len + len > s->cap) return -1;
            unsigned char *o = s->out + s->len;
            for (size_t i = 0; i < len; i++) o[i] = o[(ptrdiff_t)i - (ptrdiff_t)dist];
            s->len += len;
        }
    }
}

static int stored(St *s)
{
    s->bitbuf = 0; s->bitcnt = 0;
    if (s->pos + 4 > s->n) return -1;
    unsigned len = s->in[s->pos] | (unsigned)s->in[s->pos + 1] << 8;
    unsigned nlen = s->in[s->pos + 2] | (unsigned)s->in[s->pos + 3] << 8;
    s->pos += 4;
    if (len != (~nlen & 0xFFFFu) || s->pos + len > s->n || s->len + len > s->cap) return -1;
    memcpy(s->out + s->len, s->in + s->pos, len);
    s->pos += len; s->len += len;
    return 0;
}

static int fixed(St *s)
{
    static Huff lc, dc;
    static int done;
    if (!done) {
        short l[288];
        int i = 0;
        for (; i < 144; i++) l[i] = 8;
        for (; i < 256; i++) l[i] = 9;
        for (; i < 280; i++) l[i] = 7;
        for (; i < 288; i++) l[i] = 8;
        build(&lc, l, 288);
        for (i = 0; i < 30; i++) l[i] = 5;
        build(&dc, l, 30);
        done = 1;
    }
    return codes(s, &lc, &dc);
}

static int dynamic(St *s)
{
    static const short order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    short l[320];
    Huff lc, dc;
    int nlen = (int)bits(s, 5) + 257, ndist = (int)bits(s, 5) + 1, ncode = (int)bits(s, 4) + 4;
    if (nlen > 286 || ndist > 30) return -1;
    int i = 0;
    for (; i < ncode; i++) l[order[i]] = (short)bits(s, 3);
    for (; i < 19; i++) l[order[i]] = 0;
    if (build(&lc, l, 19) != 0) return -1;
    for (i = 0; i < nlen + ndist;) {
        int sym = decode(s, &lc);
        if (sym < 0) return -1;
        if (sym < 16) { l[i++] = (short)sym; continue; }
        short v = 0;
        int rep;
        if (sym == 16) { if (!i) return -1; v = l[i - 1]; rep = 3 + (int)bits(s, 2); }
        else if (sym == 17) rep = 3 + (int)bits(s, 3);
        else rep = 11 + (int)bits(s, 7);
        if (i + rep > nlen + ndist) return -1;
        while (rep--) l[i++] = v;
    }
    if (!l[256]) return -1;
    int e = build(&lc, l, nlen);
    if (e < 0 || (e > 0 && nlen - lc.count[0] != 1)) return -1;
    e = build(&dc, l + nlen, ndist);
    if (e < 0 || (e > 0 && ndist - dc.count[0] != 1)) return -1;
    return codes(s, &lc, &dc);
}

size_t sasr_inflate(const unsigned char *src, size_t n, unsigned char *dst, size_t cap)
{
    St s = { src, n, 0, 0, 0, dst, cap, 0, 0 };
    int last;
    do {
        last = (int)bits(&s, 1);
        int type = (int)bits(&s, 2);
        int r = type == 0 ? stored(&s) : type == 1 ? fixed(&s) : type == 2 ? dynamic(&s) : -1;
        if (r || s.err) return (size_t)-1;
    } while (!last);
    return s.len;
}

size_t sasr_zlib_inflate(const unsigned char *src, size_t n, unsigned char *dst, size_t cap)
{
    if (n < 2 || (src[0] & 0x0F) != 8 || ((src[0] << 8) | src[1]) % 31 || (src[1] & 0x20)) return (size_t)-1;
    return sasr_inflate(src + 2, n - 2, dst, cap);
}
