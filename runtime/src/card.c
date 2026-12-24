/* Gamecard bus as the ARM9 sees it: KEY2-mode commands answered straight from the ROM image. */
#include "sasr/runtime.h"
#include "sasr/romfs.h"

const u8 *g_rom;
size_t g_rom_size;
static u32 s_pos, s_left, s_mode;   /* mode: 0 data, 1 chip id, 2 0xFF fill */
int g_sasr_card_log;                /* debug: log the start of each sequential ROM read run */
static u32 s_log_next;

void sasr_card_reset(void) { s_pos = s_left = s_mode = 0; }

static void finish(void)
{
    IO32(0x1A4) &= ~(0x80000000u | 0x00800000u);
    if (IO16(0x1A0) & 0x4000u) sasr_irq_raise(IRQ_CARD_DONE);
}

u32 sasr_card_chip_id(void)
{
    /* Capacity from the header (0x14: 128 KB << n), not the image size: files appended by the mod
     * folder (romfs.c) grow the image past the chip size, and the game compares chip IDs. */
    u32 mb = g_rom_size > 0x14 && g_rom[0x14] < 16 ? (0x20000u << g_rom[0x14]) >> 20 : (u32)(g_rom_size >> 20);
    return 0xC2u | ((mb ? mb - 1u : 0u) << 8);
}

u32 sasr_card_read_data(void)
{
    if (!s_left) return 0xFFFFFFFFu;
    u32 v;
    if (s_mode == 0) {
        v = 0;
        for (int i = 0; i < 4; i++) {
            u32 a = s_pos + (u32)i;
            v |= (u32)(a < g_rom_size ? g_rom[a] : 0xFFu) << (8 * i);
        }
        s_pos += 4;
    } else if (s_mode == 1) {
        v = sasr_card_chip_id();
    } else {
        v = 0xFFFFFFFFu;
    }
    if (--s_left == 0) finish();
    return v;
}

static int card_dma_enabled(void)
{
    for (int n = 0; n < 4; n++) {
        u32 cnt = IO32(0xB0 + 12 * n + 8);
        if ((cnt & 0x80000000u) && ((cnt >> 27) & 7u) == 5u) return 1;
    }
    return 0;
}

void sasr_card_write_romctrl(u32 v)
{
    u8 *cmd = g_io + 0x1A8;
    u32 blk = (v >> 24) & 7u;
    u32 len = blk == 0 ? 0 : blk == 7 ? 4 : (0x100u << blk);
    switch (cmd[0]) {
    case 0xB7:
        s_mode = 0;
        s_pos = ((u32)cmd[1] << 24) | ((u32)cmd[2] << 16) | ((u32)cmd[3] << 8) | cmd[4];
        if (s_pos < 0x8000u) s_pos = 0x8000u + (s_pos & 0x1FFu);   /* secure area is not readable in KEY2 mode */
        if (s_pos != s_log_next) {
            if (g_sasr_card_log) SLOG_I("card: read run at %08X (%s)", s_pos, sasr_romfs_path_at(s_pos) ? sasr_romfs_path_at(s_pos) : "-");
            sasr_romfs_note_read(s_pos);
        }
        s_log_next = s_pos + len;
        break;
    case 0xB8: s_mode = 1; break;
    default:
        sasr_log_once(0xCA000000u | cmd[0], "card command %02X not handled (returns FF)", cmd[0]);
        s_mode = 2;
        break;
    }
    s_left = len / 4u;
    if (!s_left) { finish(); return; }
    IO32(0x1A4) |= 0x00800000u;     /* data word ready */
    /* Card DMA: each "word ready" triggers the channel; run it until the transfer is drained. */
    while (s_left && card_dma_enabled()) {
        u32 before = s_left;
        sasr_dma_event(5);
        if (s_left == before) break;
    }
}

/* len bytes at card address src, as reading them page by page over the bus gives them (hle/sdk_load.c). */
void sasr_card_copy(u8 *dst, u32 src, u32 len)
{
    u32 page = src & ~511u;
    if (page != s_log_next) {
        if (g_sasr_card_log) SLOG_I("card: read run at %08X (%s)", page, sasr_romfs_path_at(page) ? sasr_romfs_path_at(page) : "-");
        sasr_romfs_note_read(page);
    }
    s_log_next = (src + len + 511u) & ~511u;
    u32 have = src < g_rom_size ? (u32)(g_rom_size - src) : 0;
    if (have > len) have = len;
    memcpy(dst, g_rom + src, have);
    memset(dst + have, 0xFF, len - have);
}
