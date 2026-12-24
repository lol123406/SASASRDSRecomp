/* Native versions of the NitroSDK routines behind loading: LZ77 decompression, memory copy, card reads,
 * cache maintenance, busy waits.
 *
 * Why: the game loads files on its main thread, so every menu change stopped the picture for as long as the
 * DS needs for it: 14-18 frames without a new 3D list at each transition, on every device (measured
 * 2026-12-23), and on the Shield each of those frames took 30-58 ms to emulate, as the loops below ran at full
 * emulated speed. They were 80% of that time. Done natively they give the same bytes in memory, cost the host
 * little and the guest no time, so the picture goes on much sooner.
 * The routines stream: their state (a context in guest memory) is read and written back exactly as by the
 * original, so files may arrive in any chunks. Anything unusual goes to the original code.
 * g_sasr_sdk_native = 2 (host -sdkverify): both, compared (LZ77 to RAM and VRAM). 0 (host -nosdknative, debug.sasr.sdknative=2): the originals, with the DS's timing. */
#include <string.h>
#include "sasr/runtime.h"

int g_sasr_sdk_native = 1;

void O_020D5BDC(Cpu *c);
void O_020D5D60(Cpu *c);
void O_020D51F4(Cpu *c);
void O_020CA090(Cpu *c);
void O_020D7480(Cpu *c);
void O_020D74AC(Cpu *c);
void O_020D74E0(Cpu *c);
void O_020D74FC(Cpu *c);
void O_020D7518(Cpu *c);
void O_020D8458(Cpu *c);
void O_020D6EB4(Cpu *c);
void sasr_card_copy(u8 *dst, u32 src, u32 len);     /* card.c */

/* n bytes at a, all in one block of plain memory (RAM; DTCM, where the stack is: files are read through a 64-byte
 * buffer there) -> host pointer, else NULL */
static u8 *ram_range(u32 a, u32 n)
{
    u8 *p = sasr_fast_ptr(a);
    if (a < 0x02000000u || a + n < a) return NULL;
    return p && (!n || sasr_fast_ptr(a + n - 1u) == p + (n - 1u)) ? p : NULL;
}

/* ------------------------------------------------------------------ MI_ReadUncompLZ8 / LZ16 */
/* u32 (context, source chunk, its size) -> bytes still to be written. Context: +0 destination, +4 bytes left,
 * +8 match length so far, +C half-word being put together (LZ16), +E its bits, +F flag byte, +10 flags
 * left, +11 bytes of the match code still to come, +12 long-match format. */
#define MAX_MATCH 0x11110u      /* the longest match code: a damaged file may write this far past the end */

typedef struct { const u8 *s; u32 n; u32 len, need; u8 flags, left, ext; } Lz;

/* Reads the match code; 0 = the chunk ended inside it (the state says where to go on). */
static int lz_match(Lz *z, u32 *back)
{
    while (z->need) {
        if (z->ext != 1) { z->len = *z->s++ + 0x30u; z->need = 0; if (!--z->n) return 0; break; }
        z->need--;
        if (z->need == 0) { z->len += *z->s++; if (!--z->n) return 0; break; }
        if (z->need == 1) { z->len += (u32)*z->s++ << 8; if (!--z->n) return 0; continue; }
        z->len = *z->s++;
        if (z->len & 0xE0u) { z->len += 0x10u; z->need = 0; if (!--z->n) return 0; break; }
        if (z->len & 0x10u) z->len = ((z->len & 0xFu) << 16) + 0x1110u;
        else { z->len = ((z->len & 0xFu) << 8) + 0x110u; z->need = 1; }
        if (!--z->n) return 0;
    }
    *back = ((z->len & 0xFu) << 8 | *z->s++) + 1u;
    z->need = 3;
    z->n--;
    z->len = (u32)((s32)z->len >> 4);
    return 1;
}

static u32 s_native_runs;
static void lz_load(Lz *z, u32 ctx, const u8 *s, u32 n)
{
    s_native_runs++;
    z->s = s; z->n = n;
    z->len = rd32a(ctx + 8u); z->flags = (u8)rd8(ctx + 0xFu); z->left = (u8)rd8(ctx + 0x10u);
    z->need = rd8(ctx + 0x11u); z->ext = (u8)rd8(ctx + 0x12u);
}
static void lz_store(const Lz *z, u32 ctx, u32 dst, s32 left)
{
    wr32(ctx, dst); wr32(ctx + 4u, (u32)left); wr32(ctx + 8u, z->len);
    wr8(ctx + 0xFu, z->flags); wr8(ctx + 0x10u, z->left); wr8(ctx + 0x11u, z->need);
}

static void read_lz8(Cpu *c)
{
    u32 ctx = c->r[0], n = c->r[2], dst = rd32a(ctx);
    s32 left = (s32)rd32a(ctx + 4u);
    const u8 *s = ram_range(c->r[1], n);
    u8 *d = left > 0 && left < 0x1000000 ? ram_range(dst, (u32)left + MAX_MATCH) : NULL;
    if (!g_sasr_sdk_native || !s || !d || (dst & 0xFFFFFFu) < 0x1000u) { O_020D5BDC(c); return; }
    u8 *d0 = d;
    Lz z;
    lz_load(&z, ctx, s, n);
    while (left > 0) {
        if (!z.left) {
            if (!z.n) break;
            z.flags = *z.s++; z.left = 8; z.n--;
        }
        if (!z.n) break;
        if (!(z.flags & 0x80u)) { *d++ = *z.s++; z.n--; left--; }
        else {
            u32 back;
            if (!lz_match(&z, &back)) break;
            left -= (s32)z.len;
            for (; z.len; z.len--, d++) *d = d[-(s32)back];
        }
        if (!left) break;
        z.flags = (u8)(z.flags << 1);
        z.left--;
    }
    lz_store(&z, ctx, dst + (u32)(d - d0), left);
    c->r[0] = (u32)left;
}

/* The same into memory that takes half-words only (VRAM). */
static void read_lz16(Cpu *c)
{
    u32 ctx = c->r[0], n = c->r[2], dst = rd32a(ctx);
    s32 left = (s32)rd32a(ctx + 4u);
    const u8 *s = ram_range(c->r[1], n);
    if (!g_sasr_sdk_native || !s || left <= 0 || (dst & 1u)) { O_020D5D60(c); return; }
    u8 *d = left < 0x1000000 && (dst & 0xFFFFFFu) >= 0x1000u ? ram_range(dst, (u32)left + MAX_MATCH) : NULL;
    u32 half = rd16(ctx + 0xCu), bits = rd8(ctx + 0xEu);
    Lz z;
    lz_load(&z, ctx, s, n);
    while (left > 0) {
        if (!z.left) {
            if (!z.n) break;
            z.flags = *z.s++; z.left = 8; z.n--;
        }
        if (!z.n) break;
        u32 back = 0, cnt = 1;
        if (!(z.flags & 0x80u)) { half |= (u32)*z.s++ << bits; z.n--; }
        else {
            if (!lz_match(&z, &back)) break;
            cnt = z.len; z.len = 0;
        }
        for (; cnt; cnt--) {
            if (back) {
                u32 k = back - (bits >> 3), v;
                if (!k) v = half & 0xFu;            /* as the original (never asked for: distances are 2 and up) */
                else {
                    u32 off = (k + 1u) >> 1 << 1;
                    if (d) { u16 h; memcpy(&h, d - off, 2); v = h; } else v = rd16(dst - off);
                    v = k & 1u ? v >> 8 : v & 0xFFu;
                }
                half |= v << bits;
            }
            bits += 8u;
            if (bits == 16u) {
                if (d) { u16 h = (u16)half; memcpy(d, &h, 2); d += 2; } else wr16(dst, half & 0xFFFFu);
                dst += 2u; left -= 2;
                half = bits = 0;
            }
        }
        if (!left) break;
        z.flags = (u8)(z.flags << 1);
        z.left--;
    }
    lz_store(&z, ctx, dst, left);
    wr16(ctx + 0xCu, half); wr8(ctx + 0xEu, bits);
    c->r[0] = (u32)left;
}

static u32 s_checked, s_wrong;
static void verify(Cpu *c, void (*native)(Cpu *), void (*orig)(Cpu *), const char *name)
{
    static u8 before[1u << 20], mine[1u << 20];
    static u8 cb[32], cm[32];
    u32 ctx = c->r[0], dst = rd32a(ctx), chunk = c->r[2], n = rd32a(ctx + 4u) + 0x40u;
    Cpu c0 = *c;
    if (n > sizeof before) n = sizeof before;
    for (u32 i = 0; i < n; i += 2) { u16 h = (u16)rd16(dst + i); memcpy(before + i, &h, 2); }
    for (u32 i = 0; i < 20; i++) cb[i] = (u8)rd8(ctx + i);
    native(c);
    u32 r = c->r[0];
    for (u32 i = 0; i < n; i += 2) { u16 h = (u16)rd16(dst + i); memcpy(mine + i, &h, 2); }
    for (u32 i = 0; i < 20; i++) cm[i] = (u8)rd8(ctx + i);
    for (u32 i = 0; i < n; i += 2) { u16 h; memcpy(&h, before + i, 2); wr16(dst + i, h); }
    for (u32 i = 0; i < 20; i++) wr8(ctx + i, cb[i]);
    *c = c0;
    orig(c);
    int bad = r != c->r[0];
    for (u32 i = 0; i < n && !bad; i += 2) { u16 h; memcpy(&h, mine + i, 2); bad = h != (u16)rd16(dst + i); }
    for (u32 i = 0; i < 19 && !bad; i++) if (i != 13) bad = cm[i] != (u8)rd8(ctx + i);
    s_checked++; s_wrong += (u32)bad;
    if (bad || s_checked % 500 == 0) SLOG_I("sdk verify: %s to %08X, chunk %u, left %d: %s (%u of %u wrong, %u native)", name, dst, chunk, (s32)r, bad ? "DIFFERENT" : "same", s_wrong, s_checked, s_native_runs);
}
void hle_read_lz8(Cpu *c) { if (g_sasr_sdk_native == 2) verify(c, read_lz8, O_020D5BDC, "LZ8"); else read_lz8(c); }
void hle_read_lz16(Cpu *c) { if (g_sasr_sdk_native == 2) verify(c, read_lz16, O_020D5D60, "LZ16"); else read_lz16(c); }

/* ------------------------------------------------------------------ MI_CpuCopy8(src, dst, size) */
void hle_cpu_copy8(Cpu *c)
{
    u32 s = c->r[0], d = c->r[1], n = c->r[2];
    const u8 *ps;
    u8 *pd;
    if (g_sasr_sdk_native && (d - s >= n) && (ps = ram_range(s, n)) && (pd = ram_range(d, n))) memmove(pd, ps, n);
    else O_020D51F4(c);
}

/* ------------------------------------------------------------------ CARD */
/* CPU card read (card, destination, card address, size): 512-byte pages word by word through the bus, then a check
 * that the card is still there. */
void hle_card_read_cpu(Cpu *c)
{
    u32 n = c->r[3];
    u8 *d = ram_range(c->r[1], n);
    if (!g_sasr_sdk_native || !d || c->r[2] < 0x8000u) { O_020CA090(c); return; }
    sasr_card_copy(d, c->r[2], n);
    c->r[0] = n;
}

/* ------------------------------------------------------------------ caches: there are none */
void hle_dc_flush_all(Cpu *c) { if (!g_sasr_sdk_native) O_020D7480(c); }
void hle_dc_clean_all(Cpu *c) { if (!g_sasr_sdk_native) O_020D74AC(c); }
void hle_dc_invalidate(Cpu *c) { if (!g_sasr_sdk_native) O_020D74E0(c); }
void hle_dc_store(Cpu *c) { if (!g_sasr_sdk_native) O_020D74FC(c); }
void hle_dc_flush(Cpu *c) { if (!g_sasr_sdk_native) O_020D7518(c); }

/* OS_SpinWait(cycles): takes the same emulated time as the loop (one poll per 4 cycles, minus the last round's). */
void hle_spin_wait(Cpu *c)
{
    if (!g_sasr_sdk_native) { O_020D8458(c); return; }
    u32 rounds = c->r[0] >> 2;
    while (rounds) {
        if ((s32)rounds < g_sasr_poll) { g_sasr_poll -= (s32)rounds; break; }
        if (g_sasr_poll > 0) rounds -= (u32)g_sasr_poll; else rounds--;
        g_sasr_poll = 0;
        sasr_poll(c, 0x020D845Cu);
    }
}

/* OS_Sleep(ms). The front end's scene loader (0x0206517C load, 0x020651E4 unload) sleeps 10 ms after every chunk of a
 * file, on the main thread, so that the DS's other threads got some time: 8 and more frames in which the
 * menu stood still at each change of screen. With loading done natively nothing is starved: no pause there. */
void hle_os_sleep(Cpu *c)
{
    u32 lr = c->r[14] & ~1u;
    if (g_sasr_sdk_native && (lr == 0x020651D0u || lr == 0x0206522Au)) return;
    O_020D6EB4(c);
}
