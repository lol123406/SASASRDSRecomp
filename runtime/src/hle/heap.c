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

void O_020383BC(Cpu *c);
void O_02037FC8(Cpu *c);
void O_02037F88(Cpu *c);
void O_0203818C(Cpu *c);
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
    u32 size = (HEAP_BLOCK + extra + 0xFFFFu) & ~0xFFFFu;
    g_xram = calloc(1, size);
    if (!g_xram) { SLOG_W("heap: no host memory for %u KB expansion RAM, DS heap kept", size >> 10); return; }
    g_xram_size = size;
    s_extra = extra;
    SLOG_I("heap: game heap in expansion RAM at %08X (%u KB; race arena +%u KB)", SASR_XRAM_BASE, size >> 10, extra >> 10);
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
