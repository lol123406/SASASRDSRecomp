/* Determinism checks: hashes of the emulated state, logged at the same VBlank on any platform, so
 * a host run and a device run of the same input script can be compared to find the first frame
 * (and memory region) where they diverge. Use with g_sasr_rtc_fixed so the clock is identical. */
#include "sasr/runtime.h"
#include "sasr/cpu.h"

u32 g_sasr_rtc_fixed;

static u32 fnv(const u8 *p, u32 n)
{
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

/* Raw dump (main RAM, VRAM, then DTCM) for byte-level comparison of two runs. */
#include <stdio.h>
void sasr_state_dump(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) { SLOG_W("cannot write %s", path); return; }
    fwrite(g_main_ram, 1, SASR_MAIN_RAM_SIZE, f);
    fwrite(g_vram, 1, sizeof g_vram, f);
    fwrite(g_dtcm, 1, SASR_DTCM_SIZE, f);
    fclose(f);
    SLOG_I("state dumped to %s", path);
}

void sasr_state_hash_log(long frame)
{
    /* Main RAM in four 1 MB quarters to narrow a divergence down. */
    u32 m[4];
    for (int q = 0; q < 4; q++) m[q] = fnv(g_main_ram + q * (SASR_MAIN_RAM_SIZE / 4), SASR_MAIN_RAM_SIZE / 4);
    SLOG_I("state %ld: main %08X %08X %08X %08X vram %08X pal %08X oam %08X io %08X wram %08X", frame, m[0], m[1], m[2],
           m[3], fnv(g_vram, sizeof g_vram), fnv(g_palette, sizeof g_palette), fnv(g_oam, sizeof g_oam), fnv(g_io, sizeof g_io),
           fnv(g_wram, sizeof g_wram));
}
