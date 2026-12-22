/* Game heap in expansion RAM: room for mods (imported tracks) beyond the DS's 4 MB.
 *
 * Reverse engineered (CS3E, Ghidra; docs/TRACK_IMPORT.md "Memory"):
 *  - FUN_02037F88 = heap init: block = FUN_020383BC(0x2B2C00) (OS_AllocFromHeap on the main RAM
 *    arena, its only caller), sizes[0..2] = 0xF5800, 0x1BD000, 0x20, then FUN_0203818C lays out.
 *  - State 0x0211479C: +0 u8 laid out, +1 u8 "allocate from the top" (no bounds check! the track
 *    loader sets it around Track_texture), +8 top allocation count, +0xC block base.
 *    sizes 0x021147AC (u32 x3, FUN_02037FC8(i, size) rounds to 32), arenas 0x021147D8 (3 x 16 bytes
 *    {base, cur, end, size}); each arena starts with a 0x14-byte header {&arena, 0, 0, 0, 0x1EA7BEEF}.
 *  - FUN_0203803C allocates bottom-up in the current arena (spins forever when full) or, with the
 *    top flag, top-down from arena 1's end with no check: a big Track_texture overruns live data.
 *  - Mode changes (FUN_02016C84/CA4/CC0) set arena 1 = 0x89800 / 0x1BD000 / 0x1BD000 and arena 2 =
 *    0x12C000 / 0 / 0 and re-lay out (FUN_0203818C: arena 0 kept if unchanged, arenas 1-2 reset;
 *    the sizes must sum to less than 0x2B2C00). Track data lives in arena 1 during a race.
 *
 * With expansion RAM on, the block is placed at SASR_XRAM_BASE and arena 1 gets XRAM_EXTRA more
 * in every mode; the layout limit grows by the same amount. Off (the default without added mod
 * files), every function runs unchanged: the unmodded game keeps its exact memory layout.
 * SASR_XRAM_MB=<n> (environment) forces it on with n MB extra, 0 forces it off. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/romfs.h"
#include "sasr/video.h"

void O_020383BC(Cpu *c);
void O_02037FC8(Cpu *c);
void O_02037F88(Cpu *c);
void O_0203818C(Cpu *c);
void O_0203ABD8(Cpu *c);
void O_020C786C(Cpu *c);
void hle_snd_heap_create(Cpu *c);
void hle_track_tex_upload(Cpu *c);
void hle_heap_block_alloc(Cpu *c);
void hle_heap_set_arena_size(Cpu *c);
void hle_heap_init(Cpu *c);
void hle_heap_layout(Cpu *c);

#define HEAP_STATE   0x0211479Cu
#define HEAP_SIZES   0x021147ACu
#define HEAP_ARENAS  0x021147D8u
#define HEAP_MAGIC   0x1EA7BEEFu
#define HEAP_BLOCK   0x2B2C00u          /* the game's block size and layout limit */
#define XRAM_DEFAULT (8u << 20)         /* extra for arena 1 */
#define SONG_HEAP    0x30000u           /* after the block: the song in play (hle_snd_heap_create) */
#define PORT_RAM     0x10000u           /* after the block: the port's own guest data */

u8 *g_xram;
u32 g_xram_size;
static u32 s_extra;                     /* bytes added to arena 1 (0 = off) */
static int s_decided;

static void decide(void)
{
    if (s_decided) return;
    s_decided = 1;
    const char *e = getenv("SASR_XRAM_MB");
    u32 extra = e && *e ? (u32)atoi(e) << 20 : sasr_romfs_mods_added() ? XRAM_DEFAULT : 0u;
    if (!extra) return;
    u32 size = ((HEAP_BLOCK + extra + 0xFFFFu) & ~0xFFFFu) + SONG_HEAP + PORT_RAM;
    g_xram = calloc(1, size);
    if (!g_xram) { SLOG_W("heap: no host memory for %u KB expansion RAM, DS heap kept", size >> 10); return; }
    g_xram_size = size;
    s_extra = extra;
    SLOG_I("heap: game heap in expansion RAM at %08X (%u KB; race arena +%u KB)", SASR_XRAM_BASE, size >> 10, extra >> 10);
}

u32 sasr_port_ram(u32 *size)
{
    decide();
    if (size) *size = s_extra ? PORT_RAM : 0u;
    return s_extra ? SASR_XRAM_BASE + g_xram_size - PORT_RAM : 0u;
}

/* FUN_020383BC(size): the heap block. */
void hle_heap_block_alloc(Cpu *c)
{
    decide();
    if (!s_extra) { O_020383BC(c); return; }
    c->r[0] = SASR_XRAM_BASE;
}

/* FUN_02037FC8(index, size): arena 1 always gets the extra. */
void hle_heap_set_arena_size(Cpu *c)
{
    u32 idx = c->r[0];
    O_02037FC8(c);
    if (s_extra && idx == 1) wr32(HEAP_SIZES + 4u, rd32(HEAP_SIZES + 4u) + s_extra);
}

/* FUN_02037F88: init sets the default sizes directly; add the extra and lay out again (arena 1 is
 * still empty here, and a re-layout resets it anyway). */
void hle_heap_init(Cpu *c)
{
    O_02037F88(c);
    if (!s_extra) return;
    wr32(HEAP_SIZES + 4u, rd32(HEAP_SIZES + 4u) + s_extra);
    hle_heap_layout(c);
}

/* NNS_SndHeapCreate(memory, size). FUN_02059AC8 loads each song (sequence, bank, waves) and the archive's tables
 * into a fresh heap of 0x20800 bytes. The game's songs take up to 117 KB, Mario Kart DS's up to 138 KB. */
void hle_snd_heap_create(Cpu *c)
{
    if (s_extra && c->r[1] == 0x20800u) {
        c->r[0] = SASR_XRAM_BASE + g_xram_size - PORT_RAM - SONG_HEAP;
        c->r[1] = SONG_HEAP;
    }
    O_020C786C(c);
}

static void arena_reset(u32 i, u32 base, u32 size)
{
    u32 a = HEAP_ARENAS + i * 16u;
    wr32(a, base); wr32(a + 4u, base); wr32(a + 8u, base + size); wr32(a + 12u, size);
    u8 *p = sasr_ram_ptr(base);
    if (p && size) memset(p, 0, size);
    else for (u32 k = 0; k < size; k += 4) wr32(base + k, 0);
    wr32(base, a); wr32(base + 4u, 0); wr32(base + 8u, 0); wr32(base + 12u, 0); wr32(base + 16u, HEAP_MAGIC);
}

/* FUN_0203818C: native copy with the larger limit. */
void hle_heap_layout(Cpu *c)
{
    if (!s_extra) { O_0203818C(c); return; }
    u32 block = rd32(HEAP_STATE + 0xCu), limit = HEAP_BLOCK + s_extra;
    int laid = rd8(HEAP_STATE) != 0;
    int redo[3];
    u32 off = block;
    for (u32 i = 0; i < 3; i++) {
        u32 size = rd32(HEAP_SIZES + i * 4u);
        if (!laid || i != 0) redo[i] = 1;
        else if (off != rd32(HEAP_ARENAS) || size != rd32(HEAP_ARENAS + 12u)) {
            /* arena 0 moved or resized: emptied (header only), then laid out again below */
            u32 b = rd32(HEAP_ARENAS);
            wr32(HEAP_ARENAS + 4u, b);
            wr32(b, HEAP_ARENAS); wr32(b + 4u, 0); wr32(b + 8u, 0); wr32(b + 12u, 0); wr32(b + 16u, HEAP_MAGIC);
            redo[i] = 1;
        } else redo[i] = 0;
        off += size;
    }
    off = block;
    for (u32 i = 0; i < 3; i++) {
        u32 size = rd32(HEAP_SIZES + i * 4u);
        if (redo[i]) {
            if (off - block + size >= limit)
                SLOG_E("heap: arenas exceed the expansion block (%u + %u >= %u)", off - block, size, limit);
            arena_reset(i, off, size);
        }
        off += size;
    }
    wr32(HEAP_STATE + 8u, 0);
    wr8(HEAP_STATE, 1);
    (void)c;
}

/* ------------------------------------------------------------------ texture banks
 * FUN_0203ABD8(bank, tex_key, pal_key) uploads a track texture bank (`tt`: {id, ntex, npal, key, key}
 * then entries {name[16], size, param, data}): allocates texture/palette VRAM (keys at +0xC/+0x10
 * when the caller passes 0), copies every texture and palette and rewrites each entry's param with
 * its VRAM place (texture: param & 0xFFFF0000 | addr >> 3; palette: byte address). The remap patch
 * (FUN_02038944) then writes TEXIMAGE = DL & 0xC0030000 | param and PLTT = palette >> 4 (>> 3 for
 * 4-colour textures) into the display lists.
 * Banks marked 'XTEX' at +0xC (imported tracks, scripts/trackpack) go to an extended texture page
 * instead (video/texture.c) when expansion RAM is on: the palette "address" carries the page in bits
 * 21+, so the game's own remap puts it in PLTT bits 17+/18+. The bank then uses none of the DS's
 * shared 512 KB, and has 512 KB of image + 128 KB of palette to itself. */
#define XTEX_MAGIC 0x58544558u

static void copy_in(u8 *dst, u32 src, u32 n)
{
    const u8 *p = sasr_ram_ptr(src), *q = n ? sasr_ram_ptr(src + n - 1u) : p;
    if (p && q == p + n - 1u) memcpy(dst, p, n);
    else for (u32 i = 0; i < n; i++) dst[i] = (u8)rd8(src + i);
}

void hle_track_tex_upload(Cpu *c)
{
    u32 bank = c->r[0];
    if (!s_extra || c->r[1] || c->r[2] || rd32(bank + 0xCu) != XTEX_MAGIC) { O_0203ABD8(c); return; }
    u32 ntex = rd32(bank + 4u), npal = rd32(bank + 8u), e = bank + 0x14u, img = 0, pal = 0;
    for (u32 i = 0; i < ntex; i++) { u32 n = rd32(e + 0x10u); img += n; e += 0x18u + n; }
    for (u32 i = 0; i < npal; i++) { u32 n = rd32(e + 0x10u); pal += (n + 15u) & ~15u; e += 0x18u + n; }
    u32 page = img <= 0x80000u && pal <= 0x20000u ? sasr_xtex_new_page() : 0u;
    if (!page) {
        SLOG_W("xtex: bank %u KB image / %u KB palette does not fit a page: DS VRAM upload", img >> 10, pal >> 10);
        wr32(bank + 0xCu, 0xFFFFFFFFu);
        O_0203ABD8(c);
        return;
    }
    u8 *im = sasr_xtex_img(page), *pa = sasr_xtex_pal(page);
    wr32(bank + 0xCu, 0); wr32(bank + 0x10u, 0);
    e = bank + 0x14u;
    u32 off = 0;
    for (u32 i = 0; i < ntex; i++) {
        u32 n = rd32(e + 0x10u);
        copy_in(im + off, e + 0x18u, n);
        wr32(e + 0x14u, (rd32(e + 0x14u) & 0xFFFF0000u) | (off >> 3));
        off += n;
        e += 0x18u + n;
    }
    off = 0;
    for (u32 i = 0; i < npal; i++) {
        u32 n = rd32(e + 0x10u);
        copy_in(pa + off, e + 0x18u, n);
        wr32(e + 0x14u, page << 21 | off);
        off = (off + n + 15u) & ~15u;
        e += 0x18u + n;
    }
    SLOG_I("xtex: bank %08X -> page %u (%u KB image, %u KB palette)", bank, page, img >> 10, pal >> 10);
}
