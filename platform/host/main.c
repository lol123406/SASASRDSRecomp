/* Host (desktop) bring-up driver: boots the recompiled ARM9 code headless and reports progress.
 * Usage: sasr_host <rom.nds> [-v] [-frames N] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "sasr/runtime.h"

u64 sasr_gx_stat_commands(void);
u64 sasr_gx_stat_swaps(void);
void sasr_prof_report(int top, int reset);

static long s_frames, s_max_frames = -1;
static clock_t s_t0;

static void on_vblank(void *user)
{
    (void)user;
    s_frames++;
    if (s_frames % 60 == 0) {
        double sec = (double)(clock() - s_t0) / CLOCKS_PER_SEC;
        SLOG_I("frame %ld (%.1f fps host), gx cmds %llu, swaps %llu", s_frames, s_frames / (sec > 0 ? sec : 1),
               (unsigned long long)sasr_gx_stat_commands(), (unsigned long long)sasr_gx_stat_swaps());
        sasr_prof_report(5, 1);
    }
    if (s_max_frames >= 0 && s_frames >= s_max_frames) {
        SLOG_I("reached %ld frames, exiting", s_frames);
        exit(0);
    }
}

#include <signal.h>
void sasr_trace_dump(int n);
extern Cpu *g_cpu;
static void on_crash(int sig)
{
    SLOG_E("host signal %d", sig);
    sasr_trace_dump(32);
    if (g_cpu)
        for (int i = 0; i < 16; i += 4)
            SLOG_E("  r%-2d %08X  r%-2d %08X  r%-2d %08X  r%-2d %08X", i, g_cpu->r[i], i + 1, g_cpu->r[i + 1],
                   i + 2, g_cpu->r[i + 2], i + 3, g_cpu->r[i + 3]);
    _Exit(128 + sig);
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static LONG CALLBACK on_seh(EXCEPTION_POINTERS *ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code < 0x80000000u) return EXCEPTION_CONTINUE_SEARCH;   /* informational (debug strings etc.) */
    HMODULE mod = GetModuleHandleA(NULL);
    SLOG_E("host exception %08lX at %p (exe+0x%llx)", (unsigned long)code, ep->ExceptionRecord->ExceptionAddress,
           (unsigned long long)((char *)ep->ExceptionRecord->ExceptionAddress - (char *)mod));
    if (code == EXCEPTION_ACCESS_VIOLATION)
        SLOG_E("  access %s %p", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
               (void *)ep->ExceptionRecord->ExceptionInformation[1]);
    on_crash(11);
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

int main(int argc, char **argv)
{
#ifdef _WIN32
    AddVectoredExceptionHandler(1, on_seh);
#endif
    signal(SIGSEGV, on_crash);
    signal(SIGILL, on_crash);
    signal(SIGFPE, on_crash);
    const char *path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) g_sasr_log_level = SASR_LOG_DEBUG;
        else if (!strcmp(argv[i], "-frames") && i + 1 < argc) s_max_frames = atol(argv[++i]);
        else path = argv[i];
    }
    if (!path) { fprintf(stderr, "usage: %s <rom.nds> [-v] [-frames N]\n", argv[0]); return 2; }
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *rom = malloc((size_t)size);
    if (!rom || fread(rom, 1, (size_t)size, f) != (size_t)size) { fprintf(stderr, "read failed\n"); return 1; }
    fclose(f);
    setvbuf(stderr, NULL, _IONBF, 0);

    g_sasr_platform.vblank = on_vblank;
    s_t0 = clock();
    Cpu *c = sasr_boot(rom, (size_t)size);
    sasr_run(c);
    return 0;
}
