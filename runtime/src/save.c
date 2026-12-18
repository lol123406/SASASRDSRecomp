/* Save persistence for the cartridge backup memory (g_sasr_save, served by the ARM7 CARD HLE).
 *
 * File format: the raw backup chip image (this game: 64 KB EEPROM), the same .sav layout desktop
 * DS emulators use, so a save from one of them can be dropped in and back out.
 *
 * Flow: the game writes its save as a burst of CARD WRITE/PROGRAM requests (128 B pages). The
 * VBlank hook waits until no request has touched the image for SAVE_QUIET_FRAMES frames, copies it
 * (a VBlank is a consistent point: CARD requests complete synchronously inside guest code), and
 * hands the copy to a writer thread, so the game thread never waits on flash.
 *
 * Power-loss safety: the writer writes <path>.tmp, flushes it to storage, moves the current file
 * to <path>.bak and renames .tmp over <path>. At any instant at least one complete image exists;
 * loading falls back to .bak when <path> is missing or short. */
#include "sasr/runtime.h"
#include "sasr/save.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

#define SAVE_QUIET_FRAMES 30     /* 0.5 s with no CARD write before the image is written out */

static char s_path[1024];
static int s_enabled;
static u32 s_quiet;              /* VBlanks since the last CARD write seen */
static u32 s_writes;             /* images written (log) */

/* Writer thread state: one pending image (newer copies replace an unwritten older one). */
static u8 s_buf[SASR_SAVE_MAX];
static u32 s_buf_len;
static int s_pending, s_busy, s_quit;
#ifdef _WIN32
static CRITICAL_SECTION s_mx;
static CONDITION_VARIABLE s_cv;
static HANDLE s_thread;
#define LOCK() EnterCriticalSection(&s_mx)
#define UNLOCK() LeaveCriticalSection(&s_mx)
#define WAIT() SleepConditionVariableCS(&s_cv, &s_mx, INFINITE)
#define WAKE() WakeAllConditionVariable(&s_cv)
#else
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cv = PTHREAD_COND_INITIALIZER;
static pthread_t s_thread;
#define LOCK() pthread_mutex_lock(&s_mx)
#define UNLOCK() pthread_mutex_unlock(&s_mx)
#define WAIT() pthread_cond_wait(&s_cv, &s_mx)
#define WAKE() pthread_cond_broadcast(&s_cv)
#endif

static long read_image(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(g_sasr_save, 1, SASR_SAVE_MAX, f);
    fclose(f);
    return (long)n;
}

static int replace_file(const char *from, const char *to)
{
#ifdef _WIN32
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : -1;
#else
    return rename(from, to);
#endif
}

static int write_image(const u8 *data, u32 len)
{
    char tmp[1100], bak[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", s_path);
    snprintf(bak, sizeof bak, "%s.bak", s_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { SLOG_W("save: cannot create %s", tmp); return 0; }
    int ok = fwrite(data, 1, len, f) == len && fflush(f) == 0;
#ifdef _WIN32
    ok = ok && _commit(_fileno(f)) == 0;
#else
    ok = ok && fsync(fileno(f)) == 0;
#endif
    ok = fclose(f) == 0 && ok;
    if (!ok) { SLOG_W("save: writing %s failed", tmp); remove(tmp); return 0; }
    /* The current file becomes the backup, unless it is itself short (a damaged file must not
     * replace a good backup: between the two renames the backup is the only complete copy). */
    FILE *cur = fopen(s_path, "rb");
    if (cur) {
        fseek(cur, 0, SEEK_END);
        long n = ftell(cur);
        fclose(cur);
        if (n >= 512) replace_file(s_path, bak);
        else remove(s_path);
    }
    if (replace_file(tmp, s_path) != 0) { SLOG_W("save: cannot rename %s to %s", tmp, s_path); return 0; }
    return 1;
}

#ifdef _WIN32
static DWORD WINAPI writer_main(LPVOID arg)
#else
static void *writer_main(void *arg)
#endif
{
    (void)arg;
    static u8 local[SASR_SAVE_MAX];
    LOCK();
    for (;;) {
        while (!s_pending && !s_quit) WAIT();
        if (!s_pending) break;
        u32 len = s_buf_len;
        memcpy(local, s_buf, len);
        s_pending = 0;
        s_busy = 1;
        UNLOCK();
        int ok = write_image(local, len);
        LOCK();
        s_busy = 0;
        if (ok) s_writes++;
        WAKE();
        if (ok) SLOG_I("save: wrote %s (%u bytes, #%u)", s_path, len, s_writes);
    }
    UNLOCK();
    return 0;
}

static u32 image_len(void)
{
    u32 n = g_sasr_save_size ? g_sasr_save_size : 0x10000u;
    return n > SASR_SAVE_MAX ? SASR_SAVE_MAX : n;
}

int sasr_save_open(const char *path)
{
    memset(g_sasr_save, 0xFF, SASR_SAVE_MAX);           /* blank chip */
    g_sasr_save_dirty = 0;
    s_quiet = SAVE_QUIET_FRAMES;                        /* nothing to write until the game writes */
    if (!path || !path[0]) { SLOG_I("save: persistence off (blank backup memory)"); return 0; }
    snprintf(s_path, sizeof s_path, "%s", path);
    long n = read_image(s_path);
    const char *from = s_path;
    char bak[1100];
    if (n < 512) {                                      /* missing or truncated: try the backup copy */
        snprintf(bak, sizeof bak, "%s.bak", s_path);
        memset(g_sasr_save, 0xFF, SASR_SAVE_MAX);
        long nb = read_image(bak);
        if (nb >= 512) { n = nb; from = bak; }
        else { memset(g_sasr_save, 0xFF, SASR_SAVE_MAX); n = -1; }
    }
    if (n > 0 && n < (long)SASR_SAVE_MAX) memset(g_sasr_save + n, 0xFF, SASR_SAVE_MAX - (size_t)n);
    if (n > 0) SLOG_I("save: loaded %s (%ld bytes)", from, n);
    else SLOG_I("save: no save at %s, starting blank", s_path);
#ifdef _WIN32
    InitializeCriticalSection(&s_mx);
    InitializeConditionVariable(&s_cv);
    s_thread = CreateThread(NULL, 0, writer_main, NULL, 0, NULL);
    if (!s_thread) { SLOG_W("save: no writer thread, persistence off"); return 0; }
#else
    if (pthread_create(&s_thread, NULL, writer_main, NULL) != 0) { SLOG_W("save: no writer thread, persistence off"); return 0; }
#endif
    s_enabled = 1;
    return 1;
}

/* Copy the image for the writer. Called on the game thread (VBlank) or by sasr_save_flush. */
static void queue_image(void)
{
    LOCK();
    s_buf_len = image_len();
    memcpy(s_buf, g_sasr_save, s_buf_len);
    s_pending = 1;
    WAKE();
    UNLOCK();
}

void sasr_save_vblank(void)
{
    if (!s_enabled) return;
    if (g_sasr_save_dirty) { g_sasr_save_dirty = 0; s_quiet = 0; return; }
    if (s_quiet == SAVE_QUIET_FRAMES - 1) queue_image();  /* once per burst */
    if (s_quiet < SAVE_QUIET_FRAMES) s_quiet++;
}

void sasr_save_flush(void)
{
    if (!s_enabled) return;
    /* A burst still inside its quiet window (or an unseen dirty flag) is written now. */
    if (g_sasr_save_dirty || s_quiet < SAVE_QUIET_FRAMES) {
        g_sasr_save_dirty = 0;
        s_quiet = SAVE_QUIET_FRAMES;
        queue_image();
    }
    LOCK();
    while (s_pending || s_busy) WAIT();
    UNLOCK();
}
