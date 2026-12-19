/* Game folder on the device's shared storage: <internal storage>/games/sasr/ holds the ROM (*.nds,
 * the USA CS3E dump), mods/, saves/ (sasr.sav, sasr.cfg), logs/ (crash_report.h) and the optional
 * official APK. Fallback for older setups: the app's own external files dir
 * (/sdcard/Android/data/com.sasr.recomp/files), same layout.
 *
 * Access (targetSdk 28 keeps legacy shared storage): API 19-22 granted at install; API 23+ asks at
 * runtime; API 30+ falls back to "All files access" only if legacy access is refused. No Java code:
 * the checks, the permission request and the message dialogs run through JNI on the UI thread,
 * from the activity's focus callback. A dialog's OK just closes it; the next focus gain does the
 * step it announced (ask again, open the settings page) or checks again. */
#ifndef SASR_ANDROID_STORAGE_H
#define SASR_ANDROID_STORAGE_H

#include <android/native_activity.h>
#include <stddef.h>

/* UI thread */
void sasr_storage_on_create(ANativeActivity *a);
void sasr_storage_on_resume(ANativeActivity *a);
void sasr_storage_on_focus(ANativeActivity *a);

/* any thread: the game folder once storage is usable and a ROM is there (NULL until then) */
const char *sasr_storage_game_dir(void);
/* glue thread: starting from the folder failed; check again at the next focus gain */
void sasr_storage_retry(void);
/* app version from the package ("0.2.0-beta1 (2)"), display refresh rate (UI thread data) */
const char *sasr_app_version(void);
float sasr_display_hz(void);

/* 1: the SASR (USA) ROM found -> path; -1: only other .nds files; 0: none (or no folder) */
int sasr_find_rom(const char *dir, char *path, size_t n);
/* creates dir and its parents (0 on failure) */
int sasr_mkdirs(const char *dir);

#endif
