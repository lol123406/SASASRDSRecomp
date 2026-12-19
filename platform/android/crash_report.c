/* Beta diagnostics: session log, native crash reports, one-time device report (crash_report.h).
 *
 * The signal handler only uses async-signal-safe calls (open/write/read/close, syscall) on
 * buffers prepared beforehand, and reads memory through process_vm_readv so a bad pointer cannot
 * fault inside it. Afterwards it hands the signal to the previous handler (debuggerd), so the
 * system tombstone and logcat report still appear. */
#include "crash_report.h"
#include <android/log.h>
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/system_properties.h>
#include <sys/uio.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include "sasr/runtime.h"
#include "../gl/sasr_gl.h"

#if defined(__aarch64__)
#define ABI_NAME "arm64-v8a"
#elif defined(__arm__)
#define ABI_NAME "armeabi-v7a"
#else
#define ABI_NAME "unknown"
#endif

static const int k_fatal[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGSYS, SIGTRAP };
#define FATAL_COUNT (int)(sizeof k_fatal / sizeof k_fatal[0])
static struct sigaction s_prev[FATAL_COUNT];
static uintptr_t s_lib_base, s_lib_start, s_lib_end;
static char s_build_id[41] = "unknown";
static char s_header[1024];            /* "app ..., <abi>, build-id ...\ndevice ...\n" (crash + session files) */
static char s_crash_path[600];         /* next crash file (empty: no folder yet) */
static char s_session_path[600];
static int s_session_fd = -1;
static volatile int s_crashing;
static const Cpu *s_guest;
static const volatile long *s_frames;
static struct timespec s_t0;

/* ------------------------------------------------------------------ session log */
static pthread_mutex_t s_log_mx = PTHREAD_MUTEX_INITIALIZER;
static char s_early[16384];            /* lines logged before the folder is known */
static size_t s_early_len;
static size_t s_session_bytes;
#define SESSION_CAP (4u << 20)         /* stop writing past 4 MB (a log storm must not fill storage) */

static void log_sink(int level, const char *line)
{
    static const char tag[] = "EWID";
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    double s = (double)(t.tv_sec - s_t0.tv_sec) + (double)(t.tv_nsec - s_t0.tv_nsec) / 1e9;
    char buf[1100];
    int n = snprintf(buf, sizeof buf, "[%9.3f] %c %s\n", s, tag[level & 3], line);
    if (n <= 0) return;
    if (n >= (int)sizeof buf) n = (int)sizeof buf - 1;
    pthread_mutex_lock(&s_log_mx);
    if (s_session_fd >= 0) {
        if (s_session_bytes < SESSION_CAP) {
            s_session_bytes += (size_t)n;
            if (s_session_bytes >= SESSION_CAP) {
                static const char cut[] = "[log capped at 4 MB]\n";
                (void)!write(s_session_fd, cut, sizeof cut - 1);
            } else (void)!write(s_session_fd, buf, (size_t)n);
        }
    } else if (s_early_len + (size_t)n < sizeof s_early) {
        memcpy(s_early + s_early_len, buf, (size_t)n);
        s_early_len += (size_t)n;
    }
    pthread_mutex_unlock(&s_log_mx);
}

/* ------------------------------------------------------------------ async-signal-safe output */
typedef struct { int fd; } Out;

static void put(Out *o, const char *t)
{
    size_t n = strlen(t);
    while (n) {
        ssize_t w = write(o->fd, t, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        t += w;
        n -= (size_t)w;
    }
}

static void put_hex(Out *o, uint64_t v, int digits)
{
    char t[20];
    t[0] = '0'; t[1] = 'x';
    for (int i = digits + 1; i >= 2; i--) { t[i] = "0123456789abcdef"[v & 15u]; v >>= 4; }
    t[digits + 2] = 0;
    put(o, t);
}

static void put_ptr(Out *o, uintptr_t v) { put_hex(o, v, (int)sizeof(void *) * 2); }

static void put_dec(Out *o, long v)
{
    char t[24];
    int i = (int)sizeof t - 1;
    t[i] = 0;
    unsigned long u = v < 0 ? (unsigned long)-v : (unsigned long)v;
    do { t[--i] = (char)('0' + u % 10u); u /= 10u; } while (u && i > 1);
    if (v < 0) t[--i] = '-';
    put(o, t + i);
}

static size_t safe_read(void *dst, uintptr_t src, size_t n)
{
    struct iovec l = { dst, n }, r = { (void *)src, n };
    long got = syscall(__NR_process_vm_readv, (long)getpid(), &l, 1UL, &r, 1UL, 0UL);
    return got > 0 ? (size_t)got : 0;
}

static int in_lib(uintptr_t a) { return s_lib_end && a >= s_lib_start && a < s_lib_end; }

/* "addr (libsasr.so+0xOFF)" when inside the library */
static void put_addr(Out *o, uintptr_t a)
{
    put_ptr(o, a);
    if (in_lib(a)) { put(o, " libsasr.so+"); put_hex(o, a - s_lib_base, 8); }
}

static const char *sig_name(int s)
{
    switch (s) {
    case SIGSEGV: return "SIGSEGV"; case SIGBUS: return "SIGBUS"; case SIGILL: return "SIGILL";
    case SIGFPE: return "SIGFPE"; case SIGABRT: return "SIGABRT"; case SIGSYS: return "SIGSYS";
    case SIGTRAP: return "SIGTRAP"; default: return "signal";
    }
}

static void put_thread_name(Out *o, long tid)
{
    char path[64] = "/proc/self/task/", num[24];
    int i = (int)sizeof num - 1;
    num[i] = 0;
    do { num[--i] = (char)('0' + tid % 10); tid /= 10; } while (tid && i > 0);
    strcat(path, num + i);
    strcat(path, "/comm");
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    char name[32];
    ssize_t n = read(fd, name, sizeof name - 1);
    close(fd);
    if (n <= 0) return;
    name[n] = 0;
    if (name[n - 1] == '\n') name[n - 1] = 0;
    put(o, " (");
    put(o, name);
    put(o, ")");
}

static void report(Out *o, int sig, siginfo_t *info, void *ctx)
{
    put(o, "SASR native crash report\n");
    put(o, s_header);
    put(o, "symbolize: .venv\\Scripts\\python.exe -I scripts\\crash_symbolize.py <this file>\n");
    put(o, "\n== crash ==\nsignal ");
    put(o, sig_name(sig));
    put(o, " ("); put_dec(o, sig); put(o, ") code "); put_dec(o, info ? info->si_code : 0);
    put(o, " fault addr "); put_ptr(o, info ? (uintptr_t)info->si_addr : 0);
    long tid = syscall(__NR_gettid);
    put(o, "\nthread "); put_dec(o, tid); put_thread_name(o, tid);
    if (s_frames) { put(o, "\ngame frame "); put_dec(o, *s_frames); }
    put(o, "\nlibsasr.so base "); put_ptr(o, s_lib_base); put(o, "\n\n== registers ==\n");
    uintptr_t pc = 0, sp = 0, fp = 0, lr = 0;
#if defined(__aarch64__)
    if (ctx) {
        const mcontext_t *m = &((const ucontext_t *)ctx)->uc_mcontext;
        for (int i = 0; i < 31; i++) {
            put(o, "x"); put_dec(o, i); put(o, i < 10 ? "  " : " ");
            put_hex(o, m->regs[i], 16); put(o, (i & 3) == 3 ? "\n" : "  ");
        }
        pc = m->pc; sp = m->sp; fp = m->regs[29]; lr = m->regs[30];
        put(o, "\nsp  "); put_hex(o, m->sp, 16); put(o, "  pstate "); put_hex(o, m->pstate, 8); put(o, "\n");
    }
#elif defined(__arm__)
    if (ctx) {
        const struct sigcontext *m = &((const ucontext_t *)ctx)->uc_mcontext;
        const unsigned long r[] = { m->arm_r0, m->arm_r1, m->arm_r2, m->arm_r3, m->arm_r4, m->arm_r5, m->arm_r6,
                                    m->arm_r7, m->arm_r8, m->arm_r9, m->arm_r10, m->arm_fp, m->arm_ip };
        static const char *const nm[] = { "r0 ", "r1 ", "r2 ", "r3 ", "r4 ", "r5 ", "r6 ", "r7 ", "r8 ", "r9 ", "r10", "fp ", "ip " };
        for (int i = 0; i < 13; i++) { put(o, nm[i]); put(o, " "); put_hex(o, r[i], 8); put(o, (i & 3) == 3 ? "\n" : "  "); }
        put(o, "\nsp  "); put_hex(o, m->arm_sp, 8); put(o, "  cpsr "); put_hex(o, m->arm_cpsr, 8); put(o, "\n");
        pc = m->arm_pc; sp = m->arm_sp; fp = m->arm_fp; lr = m->arm_lr;
    }
#else
    (void)ctx;
#endif
    put(o, "pc  "); put_addr(o, pc); put(o, "\nlr  "); put_addr(o, lr); put(o, "\n");

#if defined(__aarch64__)
    /* Frame-pointer chain (AArch64 keeps frame records: [fp] = previous fp, [fp+8] = return). */
    put(o, "\n== backtrace (frame records) ==\n");
    for (int depth = 0; fp && depth < 48; depth++) {
        uintptr_t rec[2];
        if (safe_read(rec, fp, sizeof rec) != sizeof rec || !rec[1]) break;
        put(o, "#"); put_dec(o, depth); put(o, " "); put_addr(o, rec[1]); put(o, "\n");
        if (rec[0] <= fp) break;
        fp = rec[0];
    }
#else
    (void)fp;
#endif
    /* Candidate return addresses on the stack (not an unwinder: the first entries matter most). */
    put(o, "\n== stack words inside libsasr.so ==\n");
    if (sp && s_lib_end) {
        static uintptr_t words[1024];
        size_t got = safe_read(words, sp, sizeof words) / sizeof words[0];
        int shown = 0;
        for (size_t i = 0; i < got && shown < 64; i++)
            if (in_lib(words[i])) {
                put(o, "sp+"); put_hex(o, i * sizeof words[0], 4); put(o, " "); put_addr(o, words[i]); put(o, "\n");
                shown++;
            }
    }
    /* Guest ARM9 state (as last stored to the Cpu struct; generated code keeps some in locals). */
    if (s_guest) {
        Cpu g;
        if (safe_read(&g, (uintptr_t)s_guest, sizeof g) == sizeof g) {
            put(o, "\n== guest ARM9 (last stored) ==\n");
            for (int i = 0; i < 16; i++) {
                put(o, "r"); put_dec(o, i); put(o, i < 10 ? "  " : " "); put_hex(o, g.r[i], 8);
                put(o, (i & 3) == 3 ? "\n" : "  ");
            }
            put(o, "cpsr_ctl "); put_hex(o, g.cpsr_ctl, 8); put(o, "  ret "); put_hex(o, g.ret, 8);
            put(o, "  nzcv "); put_dec(o, g.n); put_dec(o, g.z); put_dec(o, g.c); put_dec(o, g.v); put(o, "\n");
        }
    }
    /* The session log's tail (the last 24 KB). */
    if (s_session_path[0]) {
        int fd = open(s_session_path, O_RDONLY);
        if (fd >= 0) {
            put(o, "\n== session log (tail) ==\n");
            off_t end = lseek(fd, 0, SEEK_END);
            lseek(fd, end > 24576 ? end - 24576 : 0, SEEK_SET);
            char buf[4096];
            ssize_t n;
            while ((n = read(fd, buf, sizeof buf)) > 0) (void)!write(o->fd, buf, (size_t)n);
            close(fd);
        }
    }
    put(o, "\n== end ==\n");
}

static void handler(int sig, siginfo_t *info, void *ctx)
{
    int saved = errno;
    int idx = 0;
    while (idx < FATAL_COUNT && k_fatal[idx] != sig) idx++;
    if (!__atomic_exchange_n(&s_crashing, 1, __ATOMIC_ACQ_REL) && s_crash_path[0]) {
        Out o = { open(s_crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0644) };
        if (o.fd >= 0) {
            report(&o, sig, info, ctx);
            fsync(o.fd);
            close(o.fd);
            __android_log_write(ANDROID_LOG_FATAL, "sasr", "crash report written:");
            __android_log_write(ANDROID_LOG_FATAL, "sasr", s_crash_path);
        }
    }
    /* Hand over to the previous handler (debuggerd). A fault re-executes on return; signals sent
     * by kill/abort (si_code <= 0) are raised again. */
    if (idx < FATAL_COUNT) sigaction(sig, &s_prev[idx], NULL);
    else signal(sig, SIG_DFL);
    if (!info || info->si_code <= 0 || sig == SIGABRT)
        syscall(__NR_tgkill, (long)getpid(), (long)syscall(__NR_gettid), (long)sig);
    errno = saved;
}

/* ------------------------------------------------------------------ setup */
static void lib_range(void)
{
    Dl_info self;
    if (!dladdr((void *)&sasr_crash_install, &self) || !self.dli_fname) return;
    s_lib_base = (uintptr_t)self.dli_fbase;
    const char *slash = strrchr(self.dli_fname, '/');
    const char *name = slash ? slash + 1 : self.dli_fname;
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    uintptr_t lo = 0, hi = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long a, b;
        if (!strstr(line, name) || sscanf(line, "%lx-%lx", &a, &b) != 2) continue;
        if (!lo || a < lo) lo = a;
        if (b > hi) hi = b;
    }
    fclose(f);
    s_lib_start = lo;
    s_lib_end = hi;
    /* GNU build-id note from the loaded program headers: names the unstripped copy that
     * build_android.py keeps under build/android/symbols/<abi>/libsasr-<id>.so. */
    const ElfW(Ehdr) *eh = (const ElfW(Ehdr) *)s_lib_base;
    if (!s_lib_base || memcmp(eh->e_ident, ELFMAG, SELFMAG)) return;
    const ElfW(Phdr) *ph = (const ElfW(Phdr) *)(s_lib_base + eh->e_phoff);
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_NOTE) continue;
        const uint8_t *p = (const uint8_t *)(s_lib_base + ph[i].p_vaddr), *end = p + ph[i].p_memsz;
        while (p + sizeof(ElfW(Nhdr)) <= end) {
            const ElfW(Nhdr) *n = (const ElfW(Nhdr) *)p;
            const uint8_t *nm = p + sizeof *n, *desc = nm + ((n->n_namesz + 3u) & ~3u);
            if (desc + n->n_descsz > end) break;
            if (n->n_type == NT_GNU_BUILD_ID && n->n_namesz == 4 && !memcmp(nm, "GNU", 4)) {
                unsigned k, bytes = n->n_descsz < 20u ? n->n_descsz : 20u;
                for (k = 0; k < bytes; k++) {
                    s_build_id[2 * k] = "0123456789abcdef"[desc[k] >> 4];
                    s_build_id[2 * k + 1] = "0123456789abcdef"[desc[k] & 15u];
                }
                s_build_id[2 * k] = 0;
                return;
            }
            p = desc + ((n->n_descsz + 3u) & ~3u);
        }
    }
}

static void prop(const char *name, char *out)
{
    out[0] = 0;
    __system_property_get(name, out);
}

void sasr_crash_install(const char *app_version)
{
    static int done;
    if (done) return;
    done = 1;
    clock_gettime(CLOCK_MONOTONIC, &s_t0);
    lib_range();
    char manu[PROP_VALUE_MAX], model[PROP_VALUE_MAX], rel[PROP_VALUE_MAX], sdk[PROP_VALUE_MAX];
    prop("ro.product.manufacturer", manu);
    prop("ro.product.model", model);
    prop("ro.build.version.release", rel);
    prop("ro.build.version.sdk", sdk);
    snprintf(s_header, sizeof s_header,
             "app %s, %s, build-id %s\ndevice %s %s, Android %s (API %s)\n",
             app_version, ABI_NAME, s_build_id, manu, model, rel, sdk);
    g_sasr_log_sink = log_sink;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    for (int i = 0; i < FATAL_COUNT; i++) sigaction(k_fatal[i], &sa, &s_prev[i]);
    sasr_crash_thread();
    SLOG_I("crash reporter: app %s %s, build-id %s", app_version, ABI_NAME, s_build_id);
}

void sasr_crash_thread(void)
{
    stack_t cur;
    if (!sigaltstack(NULL, &cur) && !(cur.ss_flags & SS_DISABLE) && cur.ss_sp) return;
    size_t bytes = 64u << 10;          /* the report's stack copy (8 KB) fits easily */
    void *mem = malloc(bytes);
    if (!mem) return;
    stack_t st = { .ss_sp = mem, .ss_size = bytes, .ss_flags = 0 };
    if (sigaltstack(&st, NULL)) free(mem);   /* kept for the thread's life otherwise */
}

static int crash_num(const char *name)
{
    int n;
    char tail[8];
    return sscanf(name, "crash-%d.tx%1s", &n, tail) == 2 && tail[0] == 't' ? n : -1;
}

void sasr_crash_set_dir(const char *dir)
{
    /* Number the next crash file after the highest one there; keep the newest 9 old ones. */
    int max = 0;
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) { int n = crash_num(e->d_name); if (n > max) max = n; }
        rewinddir(d);
        while ((e = readdir(d))) {
            int n = crash_num(e->d_name);
            if (n > 0 && n <= max - 9) {
                char p[700];
                snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
                unlink(p);
            }
        }
        closedir(d);
    }
    char prev[620];
    snprintf(prev, sizeof prev, "%s/session-prev.txt", dir);
    pthread_mutex_lock(&s_log_mx);
    snprintf(s_crash_path, sizeof s_crash_path, "%s/crash-%03d.txt", dir, max + 1);
    snprintf(s_session_path, sizeof s_session_path, "%s/session.txt", dir);
    if (s_session_fd < 0) {
        rename(s_session_path, prev);
        s_session_fd = open(s_session_path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
        if (s_session_fd >= 0) {
            static const char title[] = "SASR session log\n";
            (void)!write(s_session_fd, title, sizeof title - 1);
            (void)!write(s_session_fd, s_header, strlen(s_header));
            (void)!write(s_session_fd, s_early, s_early_len);
            s_session_bytes = s_early_len;
        }
    }
    pthread_mutex_unlock(&s_log_mx);
    SLOG_I("logs: %s (session.txt, next crash report crash-%03d.txt)", dir, max + 1);
}

void sasr_crash_set_guest(const Cpu *cpu, const volatile long *frames)
{
    s_guest = cpu;
    s_frames = frames;
}

/* ------------------------------------------------------------------ device report */
static void file_line(FILE *out, const char *label, const char *path, const char *key)
{
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f))
        if (!key || !strncmp(line, key, strlen(key))) {
            fprintf(out, "%s: %s", label, line + (key ? strlen(key) : 0));
            if (!strchr(line, '\n')) fputc('\n', out);
            break;
        }
    fclose(f);
}

void sasr_crash_device_report(const char *dir, const char *app_version, float refresh_hz, int win_w, int win_h,
                              const char *rom_path, const unsigned char *rom, unsigned long rom_size)
{
    char path[620], first[128] = { 0 }, want[128];
    snprintf(path, sizeof path, "%s/device.txt", dir);
    snprintf(want, sizeof want, "SASR device report, app %s\n", app_version);
    FILE *f = fopen(path, "r");
    if (f) {
        if (!fgets(first, sizeof first, f)) first[0] = 0;
        fclose(f);
        if (!strcmp(first, want)) return;   /* already written for this version */
    }
    f = fopen(path, "w");
    if (!f) { SLOG_W("device report: cannot write %s", path); return; }
    fputs(want, f);
    fprintf(f, "(anonymous: hardware and software versions only; written once per app version)\n\n");
    fprintf(f, "abi (this process): %s, build-id %s\n", ABI_NAME, s_build_id);
    static const char *const props[][2] = {
        { "manufacturer", "ro.product.manufacturer" }, { "model", "ro.product.model" },
        { "device", "ro.product.device" }, { "product", "ro.product.name" }, { "board", "ro.board.platform" },
        { "hardware", "ro.hardware" }, { "android", "ro.build.version.release" }, { "api", "ro.build.version.sdk" },
        { "build", "ro.build.display.id" }, { "abi list", "ro.product.cpu.abilist" }, { "abi (4.4)", "ro.product.cpu.abi" },
        { "opengles", "ro.opengles.version" }, { "egl", "ro.hardware.egl" }, { "vulkan", "ro.hardware.vulkan" },
    };
    for (size_t i = 0; i < sizeof props / sizeof props[0]; i++) {
        char v[PROP_VALUE_MAX];
        prop(props[i][1], v);
        if (v[0]) fprintf(f, "%s: %s\n", props[i][0], v);
    }
    fprintf(f, "cpu cores: %ld online / %ld configured\n", sysconf(_SC_NPROCESSORS_ONLN), sysconf(_SC_NPROCESSORS_CONF));
    file_line(f, "cpu", "/proc/cpuinfo", "Hardware\t: ");
    for (int c = 0; c < 16; c++) {
        char p[96], v[32] = { 0 };
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        FILE *q = fopen(p, "r");
        if (!q) continue;
        if (fgets(v, sizeof v, q)) fprintf(f, "cpu%d max: %ld MHz\n", c, atol(v) / 1000);
        fclose(q);
    }
    file_line(f, "memory", "/proc/meminfo", "MemTotal:");
    const char *gv = (const char *)p_glGetString(0x1F00), *gr = (const char *)p_glGetString(GL_RENDERER);
    const char *gver = (const char *)p_glGetString(GL_VERSION), *gs = (const char *)p_glGetString(0x8B8C);
    fprintf(f, "gl vendor: %s\ngl renderer: %s\ngl version: %s\nglsl: %s\n", gv ? gv : "?", gr ? gr : "?",
            gver ? gver : "?", gs ? gs : "?");
    fprintf(f, "window: %dx%d, display refresh %.2f Hz\n", win_w, win_h, refresh_hz);
    if (rom && rom_size >= 0x20)
        fprintf(f, "rom: game code %.4s, %lu bytes with port data/mods, %s\n", (const char *)rom + 0x0C, rom_size,
                strstr(rom_path, "/games/sasr") ? "games/sasr folder" : "app files folder");
    const char *ext = (const char *)p_glGetString(GL_EXTENSIONS);
    fprintf(f, "gl extensions: %s\n", ext ? ext : "?");
    fclose(f);
    SLOG_I("device report written: %s", path);
}
