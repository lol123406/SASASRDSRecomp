/* The official Android release (Humble Bundle APK, package com.sega.ssasrsa) as an optional asset
 * source: when the player's own copy sits next to the ROM, the port can use its higher quality
 * assets (docs/ANDROID_APK_NOTES.md). Nothing from it is required; every user of this API falls
 * back to the DS data when it is missing.
 *
 * Read in place: the zip's stored members (all media and assets/packres.png are stored) are read
 * at their offsets inside the APK file, nothing is extracted or copied. Deflated members are
 * listed but cannot be read yet (sasr_apk_find reports them; no user needs one so far).
 *
 * assets/packres.png is a Sumo "D0" pack (tracks/racers .sif/.sig, .star UI, params, audio.wad):
 * its directory is indexed too, and its files are addressed by their pack names
 * ("racers/sonic.sif"), see sasr_apk_pack_find.
 *
 * Threading: open on the platform's startup thread before boot; reads on the game thread. */
#ifndef SASR_APK_H
#define SASR_APK_H

#include <stddef.h>
#include "sasr/cpu.h"

/* Looks for the official APK: path may be an .apk file or a folder (every *.apk in it is tried,
 * the first official one wins). Returns 1 when found (replacing an earlier one). */
int sasr_apk_open(const char *path);
int sasr_apk_present(void);
const char *sasr_apk_path(void);
u32 sasr_apk_generation(void);             /* changes on every open/close (for caches) */
void sasr_apk_close(void);

/* A stored zip member ("res/raw/music_main_menu.mp3"): its data's absolute offset in the APK
 * file and its size. Returns 1 if present and stored, 0 otherwise. */
int sasr_apk_find(const char *member, u64 *off, u32 *size);
/* A file of assets/packres.png by pack name ("tracks/samba_jumpparade.sig"). */
int sasr_apk_pack_find(const char *name, u64 *off, u32 *size);
int sasr_apk_pack_count(void);
const char *sasr_apk_pack_name(int i);

/* Reads n bytes at an absolute offset of the APK file. Returns the bytes read. */
size_t sasr_apk_read(u64 off, void *dst, size_t n);

#endif
