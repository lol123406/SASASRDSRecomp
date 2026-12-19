/* Game folder, storage permission and setup messages (storage.h). UI thread unless noted. */
#include "storage.h"
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <jni.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "sasr/runtime.h"

static const char k_write[] = "android.permission.WRITE_EXTERNAL_STORAGE";
static const char k_read[] = "android.permission.READ_EXTERNAL_STORAGE";

static char s_games[600];              /* <shared storage>/games/sasr */
static char s_legacy[600];             /* the app's external files dir */
static char s_dir[600];                /* chosen game folder (valid once s_ready) */
static volatile int s_ready;
static char s_version[96] = "?";
static float s_hz;
enum { PEND_NONE, PEND_REQUEST, PEND_SETTINGS, PEND_ALLFILES };
static int s_pending, s_msg_shown;

/* ------------------------------------------------------------------ files (any thread) */
int sasr_mkdirs(const char *dir)
{
    char p[700];
    snprintf(p, sizeof p, "%s", dir);
    for (char *q = p + 1; *q; q++)
        if (*q == '/') { *q = 0; mkdir(p, 0775); *q = '/'; }
    if (mkdir(p, 0775) && errno != EEXIST) return 0;
    struct stat st;
    return !stat(p, &st) && S_ISDIR(st.st_mode);
}

int sasr_find_rom(const char *dir, char *path, size_t n)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    int result = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t len = strlen(e->d_name);
        if (len <= 4 || strcasecmp(e->d_name + len - 4, ".nds")) continue;
        char p[900], hdr[16];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        FILE *f = fopen(p, "rb");
        if (!f) continue;
        size_t got = fread(hdr, 1, sizeof hdr, f);
        fclose(f);
        if (got == sizeof hdr && !memcmp(hdr + 0x0C, "CS3E", 4)) {   /* game code: SASR, USA */
            snprintf(path, n, "%s", p);
            result = 1;
            break;
        }
        result = -1;
    }
    closedir(d);
    return result;
}

/* ------------------------------------------------------------------ JNI helpers */
static int jfail(JNIEnv *env)
{
    if (!(*env)->ExceptionCheck(env)) return 0;
    (*env)->ExceptionClear(env);
    return 1;
}

static jobject call_obj(JNIEnv *env, jobject o, const char *name, const char *sig, ...)
{
    jclass c = (*env)->GetObjectClass(env, o);
    jmethodID m = (*env)->GetMethodID(env, c, name, sig);
    (*env)->DeleteLocalRef(env, c);
    if (!m) { jfail(env); return NULL; }
    va_list ap;
    va_start(ap, sig);
    jobject r = (*env)->CallObjectMethodV(env, o, m, ap);
    va_end(ap);
    return jfail(env) ? NULL : r;
}

static void copy_jstring(JNIEnv *env, jstring s, char *out, size_t n)
{
    if (!s) return;
    const char *c = (*env)->GetStringUTFChars(env, s, NULL);
    if (c) { snprintf(out, n, "%s", c); (*env)->ReleaseStringUTFChars(env, s, c); }
}

static int permission_granted(ANativeActivity *a, const char *perm)
{
    JNIEnv *env = a->env;
    jclass c = (*env)->GetObjectClass(env, a->clazz);
    jmethodID m = (*env)->GetMethodID(env, c, "checkSelfPermission", "(Ljava/lang/String;)I");
    (*env)->DeleteLocalRef(env, c);
    if (!m) { jfail(env); return 1; }
    jstring s = (*env)->NewStringUTF(env, perm);
    jint r = (*env)->CallIntMethod(env, a->clazz, m, s);
    (*env)->DeleteLocalRef(env, s);
    return jfail(env) ? 1 : r == 0;   /* PERMISSION_GRANTED */
}

static int can_ask_again(ANativeActivity *a)
{
    JNIEnv *env = a->env;
    jclass c = (*env)->GetObjectClass(env, a->clazz);
    jmethodID m = (*env)->GetMethodID(env, c, "shouldShowRequestPermissionRationale", "(Ljava/lang/String;)Z");
    (*env)->DeleteLocalRef(env, c);
    if (!m) { jfail(env); return 1; }
    jstring s = (*env)->NewStringUTF(env, k_write);
    jboolean r = (*env)->CallBooleanMethod(env, a->clazz, m, s);
    (*env)->DeleteLocalRef(env, s);
    return jfail(env) ? 1 : r;
}

static void request_permissions(ANativeActivity *a)
{
    JNIEnv *env = a->env;
    jclass sc = (*env)->FindClass(env, "java/lang/String");
    jobjectArray arr = (*env)->NewObjectArray(env, 2, sc, NULL);
    jstring r = (*env)->NewStringUTF(env, k_read), w = (*env)->NewStringUTF(env, k_write);
    (*env)->SetObjectArrayElement(env, arr, 0, r);
    (*env)->SetObjectArrayElement(env, arr, 1, w);
    jclass c = (*env)->GetObjectClass(env, a->clazz);
    jmethodID m = (*env)->GetMethodID(env, c, "requestPermissions", "([Ljava/lang/String;I)V");
    if (m) (*env)->CallVoidMethod(env, a->clazz, m, arr, 1);
    jfail(env);
    (*env)->DeleteLocalRef(env, c);
    (*env)->DeleteLocalRef(env, r);
    (*env)->DeleteLocalRef(env, w);
    (*env)->DeleteLocalRef(env, arr);
    (*env)->DeleteLocalRef(env, sc);
    SLOG_I("storage: asked for the storage permission");
}

static int is_storage_manager(ANativeActivity *a)
{
    JNIEnv *env = a->env;
    jclass c = (*env)->FindClass(env, "android/os/Environment");
    if (!c) { jfail(env); return 0; }
    jmethodID m = (*env)->GetStaticMethodID(env, c, "isExternalStorageManager", "()Z");
    jboolean r = m ? (*env)->CallStaticBooleanMethod(env, c, m) : 0;
    jfail(env);
    (*env)->DeleteLocalRef(env, c);
    return r;
}

/* Opens a settings page for this package (falls back to the general page). */
static void open_settings(ANativeActivity *a, const char *action)
{
    JNIEnv *env = a->env;
    jclass uc = (*env)->FindClass(env, "android/net/Uri");
    jclass ic = (*env)->FindClass(env, "android/content/Intent");
    if (!uc || !ic) { jfail(env); return; }
    jmethodID parse = (*env)->GetStaticMethodID(env, uc, "parse", "(Ljava/lang/String;)Landroid/net/Uri;");
    jmethodID ctor = (*env)->GetMethodID(env, ic, "<init>", "(Ljava/lang/String;Landroid/net/Uri;)V");
    jmethodID ctor1 = (*env)->GetMethodID(env, ic, "<init>", "(Ljava/lang/String;)V");
    jclass ac = (*env)->GetObjectClass(env, a->clazz);
    jmethodID start = (*env)->GetMethodID(env, ac, "startActivity", "(Landroid/content/Intent;)V");
    jstring pkg = (jstring)call_obj(env, a->clazz, "getPackageName", "()Ljava/lang/String;");
    char uri[256] = "package:";
    copy_jstring(env, pkg, uri + 8, sizeof uri - 8);
    jstring juri = (*env)->NewStringUTF(env, uri), jact = (*env)->NewStringUTF(env, action);
    jobject u = (*env)->CallStaticObjectMethod(env, uc, parse, juri);
    jobject intent = jfail(env) ? NULL : (*env)->NewObject(env, ic, ctor, jact, u);
    if (intent && !jfail(env)) (*env)->CallVoidMethod(env, a->clazz, start, intent);
    if (!intent || jfail(env)) {
        jstring gen = (*env)->NewStringUTF(env, "android.settings.SETTINGS");
        jobject i2 = (*env)->NewObject(env, ic, ctor1, gen);
        if (i2 && !jfail(env)) (*env)->CallVoidMethod(env, a->clazz, start, i2);
        jfail(env);
    }
    SLOG_I("storage: opened %s", action);
}

/* A message dialog with one OK button that just closes it. */
static void dialog(ANativeActivity *a, const char *title, const char *msg)
{
    JNIEnv *env = a->env;
    jclass bc = (*env)->FindClass(env, "android/app/AlertDialog$Builder");
    if (!bc) { jfail(env); return; }
    jmethodID ctor = (*env)->GetMethodID(env, bc, "<init>", "(Landroid/content/Context;)V");
    jobject b = (*env)->NewObject(env, bc, ctor, a->clazz);
    if (!b || jfail(env)) return;
    jstring t = (*env)->NewStringUTF(env, title), m = (*env)->NewStringUTF(env, msg), ok = (*env)->NewStringUTF(env, "OK");
    (*env)->DeleteLocalRef(env, call_obj(env, b, "setTitle", "(Ljava/lang/CharSequence;)Landroid/app/AlertDialog$Builder;", t));
    (*env)->DeleteLocalRef(env, call_obj(env, b, "setMessage", "(Ljava/lang/CharSequence;)Landroid/app/AlertDialog$Builder;", m));
    (*env)->DeleteLocalRef(env, call_obj(env, b, "setPositiveButton",
        "(Ljava/lang/CharSequence;Landroid/content/DialogInterface$OnClickListener;)Landroid/app/AlertDialog$Builder;", ok, NULL));
    (*env)->DeleteLocalRef(env, call_obj(env, b, "show", "()Landroid/app/AlertDialog;"));
    (*env)->DeleteLocalRef(env, t);
    (*env)->DeleteLocalRef(env, m);
    (*env)->DeleteLocalRef(env, ok);
    (*env)->DeleteLocalRef(env, b);
    (*env)->DeleteLocalRef(env, bc);
    SLOG_I("storage: message \"%s\"", title);
}

/* Media scan, so a computer browsing the device over USB (MTP) sees new folders and log files. */
static void media_scan(ANativeActivity *a, const char *const *paths, int n)
{
    if (n <= 0) return;
    JNIEnv *env = a->env;
    jclass mc = (*env)->FindClass(env, "android/media/MediaScannerConnection");
    jclass sc = (*env)->FindClass(env, "java/lang/String");
    if (!mc || !sc) { jfail(env); return; }
    jmethodID m = (*env)->GetStaticMethodID(env, mc, "scanFile",
        "(Landroid/content/Context;[Ljava/lang/String;[Ljava/lang/String;Landroid/media/MediaScannerConnection$OnScanCompletedListener;)V");
    jobjectArray arr = (*env)->NewObjectArray(env, n, sc, NULL);
    for (int i = 0; i < n; i++) {
        jstring s = (*env)->NewStringUTF(env, paths[i]);
        (*env)->SetObjectArrayElement(env, arr, i, s);
        (*env)->DeleteLocalRef(env, s);
    }
    if (m) (*env)->CallStaticVoidMethod(env, mc, m, a->clazz, arr, NULL, NULL);
    jfail(env);
    (*env)->DeleteLocalRef(env, arr);
    (*env)->DeleteLocalRef(env, sc);
    (*env)->DeleteLocalRef(env, mc);
}

static void scan_logs(ANativeActivity *a)
{
    char dir[700];
    snprintf(dir, sizeof dir, "%s/logs", s_dir);
    DIR *d = opendir(dir);
    if (!d) return;
    static char names[32][800];
    const char *list[32];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < 32)
        if (e->d_name[0] != '.') { snprintf(names[n], sizeof names[n], "%s/%s", dir, e->d_name); list[n] = names[n]; n++; }
    closedir(d);
    media_scan(a, list, n);
}

/* ------------------------------------------------------------------ flow */
void sasr_storage_on_create(ANativeActivity *a)
{
    JNIEnv *env = a->env;
    char root[512] = "/sdcard";
    jclass ec = (*env)->FindClass(env, "android/os/Environment");
    if (ec) {
        jmethodID m = (*env)->GetStaticMethodID(env, ec, "getExternalStorageDirectory", "()Ljava/io/File;");
        jobject f = m ? (*env)->CallStaticObjectMethod(env, ec, m) : NULL;
        if (f && !jfail(env)) {
            jstring p = (jstring)call_obj(env, f, "getAbsolutePath", "()Ljava/lang/String;");
            copy_jstring(env, p, root, sizeof root);
            (*env)->DeleteLocalRef(env, p);
            (*env)->DeleteLocalRef(env, f);
        }
        (*env)->DeleteLocalRef(env, ec);
    }
    jfail(env);
    snprintf(s_games, sizeof s_games, "%s/games/sasr", root);
    snprintf(s_legacy, sizeof s_legacy, "%s", a->externalDataPath ? a->externalDataPath : "");
    /* versionName (versionCode) from the package */
    jobject pm = call_obj(env, a->clazz, "getPackageManager", "()Landroid/content/pm/PackageManager;");
    jstring pkg = (jstring)call_obj(env, a->clazz, "getPackageName", "()Ljava/lang/String;");
    if (pm && pkg) {
        jobject info = call_obj(env, pm, "getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;", pkg, 0);
        if (info) {
            jclass ic = (*env)->GetObjectClass(env, info);
            jfieldID fn = (*env)->GetFieldID(env, ic, "versionName", "Ljava/lang/String;");
            jfieldID fc = (*env)->GetFieldID(env, ic, "versionCode", "I");
            char name[64] = "?";
            if (fn) { jstring s = (jstring)(*env)->GetObjectField(env, info, fn); copy_jstring(env, s, name, sizeof name); (*env)->DeleteLocalRef(env, s); }
            int code = fc ? (*env)->GetIntField(env, info, fc) : 0;
            jfail(env);
            snprintf(s_version, sizeof s_version, "%s (%d)", name, code);
            (*env)->DeleteLocalRef(env, ic);
            (*env)->DeleteLocalRef(env, info);
        }
    }
    if (pm) (*env)->DeleteLocalRef(env, pm);
    if (pkg) (*env)->DeleteLocalRef(env, pkg);
    /* display refresh rate (device report) */
    jobject wm = call_obj(env, a->clazz, "getWindowManager", "()Landroid/view/WindowManager;");
    jobject disp = wm ? call_obj(env, wm, "getDefaultDisplay", "()Landroid/view/Display;") : NULL;
    if (disp) {
        jclass dc = (*env)->GetObjectClass(env, disp);
        jmethodID m = (*env)->GetMethodID(env, dc, "getRefreshRate", "()F");
        if (m) s_hz = (*env)->CallFloatMethod(env, disp, m);
        jfail(env);
        (*env)->DeleteLocalRef(env, dc);
        (*env)->DeleteLocalRef(env, disp);
    }
    if (wm) (*env)->DeleteLocalRef(env, wm);
}

void sasr_storage_on_resume(ANativeActivity *a)
{
    (void)a;
    s_msg_shown = 0;   /* each return to the app may show the setup message once */
}

static void use_dir(const char *dir)
{
    snprintf(s_dir, sizeof s_dir, "%s", dir);
    __atomic_store_n(&s_ready, 1, __ATOMIC_RELEASE);
    SLOG_I("storage: game folder %s", dir);
}

static int legacy_has_rom(void)
{
    char p[900];
    return s_legacy[0] && sasr_find_rom(s_legacy, p, sizeof p) > 0;
}

static void message_once(ANativeActivity *a, const char *title, const char *msg)
{
    if (s_msg_shown) return;
    s_msg_shown = 1;
    dialog(a, title, msg);
}

void sasr_storage_on_focus(ANativeActivity *a)
{
    if (__atomic_load_n(&s_ready, __ATOMIC_ACQUIRE)) { scan_logs(a); return; }
    char msg[1024];
    int sdk = a->sdkVersion;
    if (sdk >= 23 && !(permission_granted(a, k_write) && permission_granted(a, k_read))) {
        /* "asked before" survives restarts, so a "don't ask again" refusal (no system prompt
         * appears, no focus change follows) leads to the settings page instead of a silent wait. */
        char marker[600];
        snprintf(marker, sizeof marker, "%s/storage.asked", a->internalDataPath ? a->internalDataPath : s_legacy);
        if (s_pending == PEND_SETTINGS) { s_pending = PEND_NONE; open_settings(a, "android.settings.APPLICATION_DETAILS_SETTINGS"); return; }
        if (s_pending == PEND_REQUEST || access(marker, F_OK)) {
            FILE *f = fopen(marker, "w");
            if (f) fclose(f);
            s_pending = PEND_NONE;
            request_permissions(a);
            return;
        }
        if (legacy_has_rom()) { use_dir(s_legacy); return; }   /* older setup still works without it */
        int again = can_ask_again(a);
        snprintf(msg, sizeof msg,
                 "SASR reads the game ROM and keeps its saves and logs in\n%s\n\n%s", s_games,
                 again ? "Tap OK, then allow access to files."
                       : "Tap OK to open the app's settings, then allow Storage (Files and media) under Permissions.");
        s_pending = again ? PEND_REQUEST : PEND_SETTINGS;
        dialog(a, "Storage access needed", msg);
        return;
    }
    if (s_pending == PEND_ALLFILES) {
        s_pending = PEND_NONE;
        open_settings(a, "android.settings.MANAGE_APP_ALL_FILES_ACCESS_PERMISSION");
        return;
    }
    struct stat st;
    int had = !stat(s_games, &st);
    DIR *probe = NULL;
    if (!sasr_mkdirs(s_games) || !(probe = opendir(s_games))) {
        int err = errno;
        if (legacy_has_rom()) { use_dir(s_legacy); return; }
        if (sdk >= 30 && !is_storage_manager(a)) {
            snprintf(msg, sizeof msg, "This Android version blocks access to\n%s\n\nTap OK, then enable \"Allow access to manage all files\" for SASR and come back.", s_games);
            s_pending = PEND_ALLFILES;
            dialog(a, "All files access needed", msg);
            return;
        }
        snprintf(msg, sizeof msg, "Cannot open or create\n%s\n(%s)\n\nCheck that the device storage is mounted.", s_games, strerror(err));
        message_once(a, "Storage unavailable", msg);
        return;
    }
    closedir(probe);
    static const char *const subs[] = { "saves", "logs", "mods" };
    char made[4][700];
    const char *list[4];
    int n = 0;
    if (!had) { snprintf(made[n], sizeof made[n], "%s", s_games); list[n] = made[n]; n++; }
    for (int i = 0; i < 3; i++) {
        char p[700];
        snprintf(p, sizeof p, "%s/%s", s_games, subs[i]);
        if (stat(p, &st) && sasr_mkdirs(p)) { snprintf(made[n], sizeof made[n], "%s", p); list[n] = made[n]; n++; }
    }
    media_scan(a, list, n);
    char rom[900];
    int r = sasr_find_rom(s_games, rom, sizeof rom);
    if (r > 0) { use_dir(s_games); return; }
    if (legacy_has_rom()) { use_dir(s_legacy); return; }
    snprintf(msg, sizeof msg,
             r < 0 ? "The .nds file(s) in\n%s\nare not Sonic & SEGA All-Stars Racing (USA, game code CS3E).\n\nCopy that ROM into the folder, then come back to the app."
                   : "Copy your Sonic & SEGA All-Stars Racing (USA) ROM (.nds) into\n%s\n\nthen come back to the app. Saves go to saves/, logs to logs/, mods to mods/.",
             s_games);
    message_once(a, r < 0 ? "Wrong game ROM" : "Game ROM not found", msg);
}

const char *sasr_storage_game_dir(void)
{
    return __atomic_load_n(&s_ready, __ATOMIC_ACQUIRE) ? s_dir : NULL;
}

void sasr_storage_retry(void)
{
    __atomic_store_n(&s_ready, 0, __ATOMIC_RELEASE);
}

const char *sasr_app_version(void) { return s_version; }
float sasr_display_hz(void) { return s_hz; }
