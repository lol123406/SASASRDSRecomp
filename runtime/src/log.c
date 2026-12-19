/* Logging (stderr on hosts, logcat on Android). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "sasr/runtime.h"
#ifdef __ANDROID__
#include <android/log.h>
#endif

int g_sasr_log_level = SASR_LOG_INFO;
void (*g_sasr_log_sink)(int level, const char *line);

static void vlog(int level, const char *fmt, va_list ap)
{
    if (g_sasr_log_sink) {
        char line[1024];
        va_list cp;
        va_copy(cp, ap);
        vsnprintf(line, sizeof line, fmt, cp);
        va_end(cp);
        g_sasr_log_sink(level, line);
    }
#ifdef __ANDROID__
    static const int prio[] = { ANDROID_LOG_ERROR, ANDROID_LOG_WARN, ANDROID_LOG_INFO, ANDROID_LOG_DEBUG };
    __android_log_vprint(prio[level & 3], "sasr", fmt, ap);
#else
    static const char *tag[] = { "E", "W", "I", "D" };
    fprintf(stderr, "[%s] ", tag[level & 3]);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
#endif
}

void sasr_log(int level, const char *fmt, ...)
{
    if (level > g_sasr_log_level) return;
    va_list ap;
    va_start(ap, fmt);
    vlog(level, fmt, ap);
    va_end(ap);
}

void sasr_log_once(u32 key, const char *fmt, ...)
{
    static u32 seen[4096];
    static u8 used[4096];
    u32 h = (key * 2654435761u) >> 20;
    for (u32 i = 0; i < 4096; i++) {
        u32 s = (h + i) & 4095u;
        if (!used[s]) { used[s] = 1; seen[s] = key; break; }
        if (seen[s] == key) return;
    }
    va_list ap;
    va_start(ap, fmt);
    vlog(SASR_LOG_WARN, fmt, ap);
    va_end(ap);
}

void sasr_panic(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog(SASR_LOG_ERR, fmt, ap);
    va_end(ap);
#ifndef __ANDROID__
    fflush(stderr);
#endif
    abort();
}
