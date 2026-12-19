/* Beta diagnostics for the Android app, all written to the game folder's logs/ (nothing leaves the
 * device):
 *   session.txt       this run's log lines (session-prev.txt = the run before), size-capped
 *   crash-NNN.txt     one per native crash (signal handler): registers, library offsets, stack,
 *                     guest CPU state, the session log's tail. The newest 10 are kept. Symbolize
 *                     with scripts/crash_symbolize.py (build-id -> build/android/symbols).
 *   device.txt        anonymous device/GPU report, written once per app version (no serials,
 *                     account or network identifiers).
 * Numbered, not dated: the Shield's clock can read 2000-01-01. */
#ifndef SASR_ANDROID_CRASH_REPORT_H
#define SASR_ANDROID_CRASH_REPORT_H

#include "sasr/cpu.h"

/* Installs the signal handlers and the log sink (lines are held in memory until a folder is set). */
void sasr_crash_install(const char *app_version);
/* Every long-lived thread calls this once: an alternate signal stack, so stack overflows report. */
void sasr_crash_thread(void);
/* logs folder known: open session.txt there (flushing the held lines) and number the crash files. */
void sasr_crash_set_dir(const char *logs_dir);
/* Guest state shown in a crash report (game thread), and the frame counter. */
void sasr_crash_set_guest(const Cpu *cpu, const volatile long *frames);
/* device.txt, once per app version; the GL context must be current (GL strings). */
void sasr_crash_device_report(const char *logs_dir, const char *app_version, float refresh_hz, int win_w, int win_h,
                              const char *rom_path, const unsigned char *rom, unsigned long rom_size);

#endif
