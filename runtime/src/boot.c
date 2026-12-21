/* Boot: put memory in the state the DS BIOS/firmware leave it in for a direct boot, then enter crt0. */
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/video.h"
#include "sasr/gx.h"
#include "sasr/threads.h"

extern Cpu *g_cpu;
static Cpu s_cpu;

static u32 le32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static void put16(u32 a, u16 v) { wr16(a, v); }
static void put32(u32 a, u32 v) { wr32(a, v); }

static void firmware_user_settings(u32 base)
{
    static const char nick[] = "SASR";
    for (u32 i = 0; i < 0x70; i += 4) put32(base + i, 0);
    put16(base + 0x00, 5);                  /* version */
    g_main_ram[(base + 0x02) & 0x3FFFFFu] = 11;   /* favourite colour */
    g_main_ram[(base + 0x03) & 0x3FFFFFu] = 1;    /* birthday month/day */
    g_main_ram[(base + 0x04) & 0x3FFFFFu] = 1;
    for (u32 i = 0; nick[i]; i++) put16(base + 0x06 + 2 * i, (u16)nick[i]);
    put16(base + 0x1A, (u16)(sizeof nick - 1));
    /* Touch calibration: ADC (0x200,0x200)->(32,32), (0xE00,0xA00)->(224,160). The ARM7 HLE produces
     * ADC values with the same mapping, so the SDK's calibration is the identity in screen space. */
    put16(base + 0x58, 0x200); put16(base + 0x5A, 0x200);
    g_main_ram[(base + 0x5C) & 0x3FFFFFu] = 32; g_main_ram[(base + 0x5D) & 0x3FFFFFu] = 32;
    put16(base + 0x5E, 0xE00); put16(base + 0x60, 0xA00);
    g_main_ram[(base + 0x62) & 0x3FFFFFu] = 224; g_main_ram[(base + 0x63) & 0x3FFFFFu] = 160;
    put16(base + 0x64, 0x0001u | (3u << 4));   /* language English, max backlight */
    put16(base + 0x66, 26);                     /* year 2026 */
}

Cpu *sasr_boot(const u8 *rom, size_t size)
{
    if (size < 0x200) sasr_panic("ROM too small");
    g_rom = rom;
    g_rom_size = size;
    memset(g_main_ram, 0, sizeof g_main_ram);
    memset(g_itcm, 0, sizeof g_itcm);
    memset(g_dtcm, 0, sizeof g_dtcm);
    memset(&g_cp15, 0, sizeof g_cp15);
    g_cp15.dtcm_region = SASR_DTCM_BASE | 0x0Au;
    sasr_io_reset();
    sasr_sched_init();
    sasr_card_reset();
    sasr_gx_reset();
    sasr_video_reset();
    sasr_raster3d_init();     /* software 3D reference until the GPU renderer exists */

    u32 rom_off = le32(rom + 0x20), entry = le32(rom + 0x24), ram = le32(rom + 0x28), len = le32(rom + 0x2C);
    if (rom_off + len > size || (ram >> 24) != 0x02 || (ram & 0x3FFFFFu) + len > SASR_MAIN_RAM_SIZE)
        sasr_panic("bad ARM9 header fields");
    memcpy(g_main_ram + (ram & 0x3FFFFFu), rom + rom_off, len);
    SLOG_I("ARM9: %u bytes at %08X, entry %08X", len, ram, entry);

    /* Shared work area written by the BIOS/firmware before the game starts. */
    u32 id = sasr_card_chip_id();   /* header capacity, not the image size (mods grow the image) */
    memcpy(g_main_ram + 0x3FFE00u, rom, 0x170);                   /* 0x027FFE00: ROM header */
    put32(0x027FF800u, id); put32(0x027FF804u, id);
    put16(0x027FF808u, (u16)(rom[0x15E] | (rom[0x15F] << 8)));   /* header CRC */
    put16(0x027FF80Au, (u16)(rom[0x6C] | (rom[0x6D] << 8)));     /* secure area CRC */
    put16(0x027FF850u, 0x5835);
    put32(0x027FFC00u, id); put32(0x027FFC04u, id);
    put16(0x027FFC08u, (u16)(rom[0x15E] | (rom[0x15F] << 8)));
    put16(0x027FFC0Au, (u16)(rom[0x6C] | (rom[0x6D] << 8)));
    put16(0x027FFC10u, 0x5835);
    put16(0x027FFC30u, 0xFFFF);                                    /* no GBA cartridge */
    put16(0x027FFC40u, 1);                                         /* booted from card */
    firmware_user_settings(0x027FFC80u);

    sasr_arm7_reset();
    sasr_threads_init();

    memset(&s_cpu, 0, sizeof s_cpu);
    s_cpu.cpsr_ctl = 0xC0u | MODE_SYS;      /* IRQ/FIQ disabled, like the BIOS hand-off */
    s_cpu.r[13] = 0x027E3F00u;
    s_cpu.bank_r13[2] = 0x027E3FA0u;        /* IRQ */
    s_cpu.bank_r13[3] = 0x027E3FC0u;        /* SVC */
    s_cpu.r[15] = entry;
    g_cpu = &s_cpu;
    return &s_cpu;
}

void sasr_run(Cpu *c)
{
    c->r[14] = c->ret = 0xFFFF0000u;
    sasr_call(c, c->r[15]);
    sasr_panic("ARM9 entry returned");
}
