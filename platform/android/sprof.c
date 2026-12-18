/* Sampling profiler for the game thread (debug tool, any Android version; simpleperf needs 5.0+).
 *
 * debug.sasr.sprof=HZ (e.g. 1000) arms a per-thread CPU-time timer on the game thread (and/or the
 * GL glue thread: debug.sasr.sprofthread 0 = game, 1 = GL, 2 = both): each expiry sends SIGPROF to
 * that thread, and the handler counts the interrupted PC in one shared open-addressed table.
 * Time spent blocked (VBlank handoff, pacing sleep, vsync) is not sampled, so the profile is CPU
 * time: on the game thread guest code, ds2d, gx, sound; on the GL thread the renderer and driver.
 * sasr_sprof_dump() writes <files dir>/sprof.txt: "module offset count" per PC, most hits first.
 * Symbolize on the host with scripts/sprof.py (llvm-symbolizer on build/android/symbols/<abi>/). */
#include <dlfcn.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/syscall.h>
#include "sprof.h"

#ifndef SIGEV_THREAD_ID
#define SIGEV_THREAD_ID 4
#endif

#define SPROF_N 65536u
static uintptr_t s_pc[SPROF_N];
static unsigned s_hits[SPROF_N];
static volatile unsigned s_total, s_lost;
static int s_armed;              /* threads armed (one timer each; samples share the table) */

static void on_prof(int sig, siginfo_t *si, void *ucv)
{
    (void)sig; (void)si;
    ucontext_t *uc = (ucontext_t *)ucv;
#if defined(__aarch64__)
    uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
#elif defined(__arm__)
    uintptr_t pc = (uintptr_t)uc->uc_mcontext.arm_pc;
#elif defined(__x86_64__)
    uintptr_t pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#else
    uintptr_t pc = 0;
#endif
    unsigned h = (unsigned)((pc >> 1) * 2654435761u) & (SPROF_N - 1);
    for (unsigned i = 0; i < 64; i++) {
        unsigned s = (h + i) & (SPROF_N - 1);
        if (s_pc[s] == pc) { s_hits[s]++; s_total++; return; }
        if (!s_pc[s]) { s_pc[s] = pc; s_hits[s] = 1; s_total++; return; }
    }
    s_lost++;
}

int sasr_sprof_start(int hz)
{
    if (hz <= 0 || s_armed >= 4) return 0;
    /* Signals land on whatever stack the thread is on (guest coroutine stacks included): give the
     * handler its own, per thread. Two threads may sample at once; a lost count is acceptable. */
    void *altstack = malloc(64 * 1024);
    if (!altstack) return 0;
    stack_t ss = { .ss_sp = altstack, .ss_size = 64 * 1024, .ss_flags = 0 };
    sigaltstack(&ss, NULL);
    timer_t timer;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_prof;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGPROF, &sa, NULL)) return 0;
    struct sigevent sev;
    memset(&sev, 0, sizeof sev);
    sev.sigev_notify = SIGEV_THREAD_ID;
    sev.sigev_signo = SIGPROF;
    sev._sigev_un._tid = (int)syscall(__NR_gettid);
    if (timer_create(CLOCK_THREAD_CPUTIME_ID, &sev, &timer)) return 0;
    long ns = 1000000000L / hz;
    struct itimerspec its = { { ns / 1000000000L, ns % 1000000000L }, { ns / 1000000000L, ns % 1000000000L } };
    if (timer_settime(timer, 0, &its, NULL)) return 0;
    s_armed++;
    return 1;
}

static int cmp_desc(const void *a, const void *b)
{
    unsigned ha = s_hits[*(const unsigned *)a], hb = s_hits[*(const unsigned *)b];
    return ha < hb ? 1 : ha > hb ? -1 : 0;
}

int sasr_sprof_dump(const char *path, int reset)
{
    if (!s_armed) return 0;
    static unsigned idx[SPROF_N];
    unsigned n = 0;
    for (unsigned i = 0; i < SPROF_N; i++) if (s_pc[i]) idx[n++] = i;
    qsort(idx, n, sizeof idx[0], cmp_desc);
    FILE *f = fopen(path, "w");
    if (!f) return 0;
    fprintf(f, "# total %u lost %u unique %u\n", s_total, s_lost, n);
    for (unsigned k = 0; k < n; k++) {
        unsigned i = idx[k];
        Dl_info di;
        if (dladdr((void *)s_pc[i], &di) && di.dli_fname) {
            const char *mod = strrchr(di.dli_fname, '/');
            fprintf(f, "%s 0x%lx %u\n", mod ? mod + 1 : di.dli_fname,
                    (unsigned long)(s_pc[i] - (uintptr_t)di.dli_fbase), s_hits[i]);
        } else {
            fprintf(f, "? 0x%lx %u\n", (unsigned long)s_pc[i], s_hits[i]);
        }
    }
    fclose(f);
    if (reset) { memset(s_pc, 0, sizeof s_pc); memset(s_hits, 0, sizeof s_hits); s_total = s_lost = 0; }
    return (int)n;
}
