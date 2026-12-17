/* ARM9 BIOS SWI functions (high-level). Register effects follow the real BIOS (GBATEK). */
#include "sasr/runtime.h"

#define CHECK_FLAGS (SASR_DTCM_BASE + 0x3FF8u)

static void intr_wait(Cpu *c, int discard, u32 flags)
{
    if (discard) wr32(CHECK_FLAGS, rd32(CHECK_FLAGS) & ~flags);
    IO32(0x208) = 1u;                       /* the BIOS sets IME */
    u32 saved_ctl = c->cpsr_ctl;
    c->cpsr_ctl &= ~0x80u;                  /* it halts with IRQs enabled */
    for (;;) {
        u32 v = rd32(CHECK_FLAGS);
        if (v & flags) { wr32(CHECK_FLAGS, v & ~flags); break; }
        sasr_idle(c);
    }
    c->cpsr_ctl = saved_ctl;
}

static void cpu_set(Cpu *c, int fast)
{
    u32 src = c->r[0], dst = c->r[1], ctl = c->r[2];
    u32 n = ctl & 0x1FFFFFu;
    int fill = (ctl >> 24) & 1, word = fast || ((ctl >> 26) & 1);
    if (fast) n = (n + 7u) & ~7u;
    if (word) {
        src &= ~3u; dst &= ~3u;
        u32 v = fill ? sasr_read32(src) : 0;
        for (u32 i = 0; i < n; i++) {
            sasr_write32(dst + 4 * i, fill ? v : sasr_read32(src + 4 * i));
        }
    } else {
        src &= ~1u; dst &= ~1u;
        u16 v = fill ? sasr_read16(src) : 0;
        for (u32 i = 0; i < n; i++) sasr_write16(dst + 2 * i, fill ? v : sasr_read16(src + 2 * i));
    }
}

/* Decompressors write through `put`: Wram variants bytewise, Vram variants in 16-bit units. */
typedef struct { u32 dst; int vram; u16 pend; int npend; } Out;

static void put(Out *o, u8 b)
{
    if (!o->vram) { sasr_write8(o->dst++, b); return; }
    o->pend |= (u16)(b << (8 * o->npend));
    if (++o->npend == 2) { sasr_write16(o->dst, o->pend); o->dst += 2; o->pend = 0; o->npend = 0; }
}

static u8 out_peek(Out *o, u32 back)
{
    /* Byte `back` positions behind the write cursor (including a pending vram byte). */
    u32 pos = o->dst + (u32)o->npend - back;
    if (o->vram && o->npend && pos == o->dst) return (u8)o->pend;
    return sasr_read8(pos);
}

static void lz77(Cpu *c, int vram)
{
    u32 src = c->r[0];
    u32 hdr = sasr_read32(src); src += 4;
    u32 size = hdr >> 8, done = 0;
    Out o = { c->r[1], vram, 0, 0 };
    while (done < size) {
        u8 flags = sasr_read8(src++);
        for (int i = 0; i < 8 && done < size; i++, flags <<= 1) {
            if (flags & 0x80u) {
                u8 b1 = sasr_read8(src++), b2 = sasr_read8(src++);
                u32 len = (b1 >> 4) + 3u, disp = (((u32)(b1 & 15u) << 8) | b2) + 1u;
                for (u32 k = 0; k < len && done < size; k++, done++) put(&o, out_peek(&o, disp));
            } else {
                put(&o, sasr_read8(src++)); done++;
            }
        }
    }
}

static void rl(Cpu *c, int vram)
{
    u32 src = c->r[0];
    u32 size = sasr_read32(src) >> 8, done = 0;
    src += 4;
    Out o = { c->r[1], vram, 0, 0 };
    while (done < size) {
        u8 f = sasr_read8(src++);
        if (f & 0x80u) {
            u32 n = (f & 0x7Fu) + 3u; u8 b = sasr_read8(src++);
            for (u32 k = 0; k < n && done < size; k++, done++) put(&o, b);
        } else {
            for (u32 k = 0, n = (f & 0x7Fu) + 1u; k < n && done < size; k++, done++) put(&o, sasr_read8(src++));
        }
    }
}

static void huff(Cpu *c)
{
    u32 src = c->r[0], dst = c->r[1];
    u32 hdr = sasr_read32(src);
    u32 bits = hdr & 15u, size = hdr >> 8;
    u32 tree = src + 4, tree_size = (sasr_read8(tree) + 1u) * 2u;
    u32 data = tree + tree_size;
    u32 out = 0, nout = 0, written = 0;
    u32 node = tree + 1;
    while (written < size) {
        u32 word = sasr_read32(data); data += 4;
        for (int i = 31; i >= 0 && written < size; i--) {
            u8 n = sasr_read8(node);
            u32 bit = (word >> i) & 1u;
            u32 next = (node & ~1u) + ((u32)(n & 0x3Fu)) * 2u + 2u + bit;
            int is_leaf = bit ? (n & 0x40u) : (n & 0x80u);
            if (is_leaf) {
                out |= (u32)sasr_read8(next) << nout;
                nout += bits;
                node = tree + 1;
                if (nout == 32) { sasr_write32(dst, out); dst += 4; written += 4; out = 0; nout = 0; }
            } else {
                node = next;
            }
        }
    }
}

static void bit_unpack(Cpu *c)
{
    u32 src = c->r[0], dst = c->r[1], info = c->r[2];
    u32 len = sasr_read16(info), sw = sasr_read8(info + 2), dw = sasr_read8(info + 3);
    u32 off = sasr_read32(info + 4);
    int zero = (off >> 31) & 1; off &= 0x7FFFFFFFu;
    u32 out = 0, nout = 0;
    for (u32 i = 0; i < len; i++) {
        u8 b = sasr_read8(src + i);
        for (u32 s = 0; s < 8; s += sw) {
            u32 v = (b >> s) & ((1u << sw) - 1u);
            if (v || zero) v += off;
            out |= v << nout;
            nout += dw;
            if (nout >= 32) { sasr_write32(dst, out); dst += 4; out = 0; nout = 0; }
        }
    }
}

static void diff_unfilter(Cpu *c, int wide)
{
    u32 src = c->r[0], dst = c->r[1];
    u32 size = sasr_read32(src) >> 8; src += 4;
    if (wide) {
        u16 acc = 0;
        for (u32 i = 0; i < size; i += 2) { acc = (u16)(acc + sasr_read16(src + i)); sasr_write16(dst + i, acc); }
    } else {
        u8 acc = 0;
        for (u32 i = 0; i < size; i++) { acc = (u8)(acc + sasr_read8(src + i)); sasr_write8(dst + i, acc); }
    }
}

static u16 crc16(u16 crc, u32 addr, u32 len)
{
    /* Reflected CRC-16, polynomial 0xA001 (the BIOS's nibble table computes the same thing). */
    for (u32 i = 0; i < (len & ~1u); i++) {
        crc ^= sasr_read8(addr + i);
        for (int j = 0; j < 8; j++) crc = (crc & 1u) ? (u16)((crc >> 1) ^ 0xA001u) : (u16)(crc >> 1);
    }
    return crc;
}

void sasr_swi(Cpu *c, u32 num, u32 at)
{
    switch (num) {
    case 0x03: sasr_advance(c->r[0] * 4u); break;                       /* WaitByLoop */
    case 0x04: intr_wait(c, c->r[0] != 0, c->r[1]); break;             /* IntrWait */
    case 0x05: intr_wait(c, 1, IRQ_VBLANK); break;                     /* VBlankIntrWait */
    case 0x06: sasr_idle(c); break;                                    /* Halt */
    case 0x09: {                                                       /* Div */
        s32 n = (s32)c->r[0], d = (s32)c->r[1];
        if (d == 0) sasr_panic("SWI Div by zero at %08X", at);
        s32 q = (n == INT32_MIN && d == -1) ? n : n / d;
        s32 r = (n == INT32_MIN && d == -1) ? 0 : n % d;
        c->r[0] = (u32)q; c->r[1] = (u32)r; c->r[3] = (u32)(q < 0 ? -q : q);
        break;
    }
    case 0x0B: cpu_set(c, 0); break;
    case 0x0C: cpu_set(c, 1); break;
    case 0x0D: {                                                        /* Sqrt */
        u32 v = c->r[0], r = 0, bit = 1u << 30;
        while (bit > v) bit >>= 2;
        while (bit) { if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; } else r >>= 1; bit >>= 2; }
        c->r[0] = r;
        break;
    }
    case 0x0E: c->r[0] = crc16((u16)c->r[0], c->r[1], c->r[2]); break;
    case 0x0F: c->r[0] = 0; break;                                      /* IsDebugger */
    case 0x10: bit_unpack(c); break;
    case 0x11: lz77(c, 0); break;
    case 0x12: lz77(c, 1); break;
    case 0x13: huff(c); break;
    case 0x14: rl(c, 0); break;
    case 0x15: rl(c, 1); break;
    case 0x16: diff_unfilter(c, 0); break;
    case 0x18: diff_unfilter(c, 1); break;
    case 0x1F: break;                                                    /* CustomPost */
    default: sasr_panic("SWI %02X at %08X not implemented", num, at);
    }
}
