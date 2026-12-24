/* NitroFS view of the ROM image: which file a card read lands in.
 *
 * The game opens files through the SDK's FS layer, which ends in gamecard reads (card.c). Mapping
 * the read offsets back to paths through the ROM's FAT/FNT gives the platform a game-independent
 * signal of what the game is loading (e.g. the UI screen description a menu opens), without
 * hooking game code. */
#ifndef SASR_ROMFS_H
#define SASR_ROMFS_H

#include "sasr/cpu.h"

/* Path ("/dir/name.ext") of the file containing ROM offset off, or NULL (header, code, padding). */
const char *sasr_romfs_path_at(u32 off);

/* Called on the game thread when a card read run starts in a different file than the previous
 * run (path as above). NULL = off. */
extern void (*g_sasr_romfs_on_read)(const char *path);
/* Runtime-side listeners of the same event (the hook above belongs to the platform), e.g. the
 * music replacement watching which course loads. Up to 4; adding one twice is a no-op. */
void sasr_romfs_add_listener(void (*fn)(const char *path));

/* Card read hook (card.c): a read run starting at off. */
void sasr_romfs_note_read(u32 off);

/* A file's bytes inside the ROM image by path ("/dir/name.ext", case-insensitive; a missing
 * leading '/' is allowed), or NULL. Read-only; valid while the ROM is loaded. */
const u8 *sasr_romfs_file(const char *path, u32 *size);

/* Every file of the image, in ROM offset order: count, and the path of file i (NULL out of range). */
int sasr_romfs_count(void);
const char *sasr_romfs_path_index(int i);

/* Shell-style match of a path against a pattern: '*' matches any run of characters (including
 * '/'), '?' any one character; case-insensitive. */
int sasr_romfs_match(const char *pattern, const char *path);

/* Mod/override folder. Every ROM file whose NitroFS path exists under dir (same relative path,
 * e.g. <dir>/Resource/SumoToolResources/Assets/title.dat, as written by scripts/ui/siff.py pack)
 * replaces the ROM's copy: written into the image in place when it fits before the next used
 * region, else appended (the image is realloc'd), and its FAT entry is updated, so the game's own
 * FS layer loads it. A file the ROM does not have is added (e.g. <dir>/Tracks/xp_mytrack/Track.pkg
 * or <dir>/Audio/tracks/xp_mytrack.xml): NitroFS numbers a folder's files consecutively, so a
 * folder that gains files moves to a fresh id range after the last one (its own files keep their
 * data and order) and the FNT/FAT are rebuilt at the end of the image. Zip files directly in dir
 * (<dir>/<any>.zip with those same paths inside, sasr/modzip.h) count too; a loose file goes first. Call before sasr_boot with
 * the malloc'd ROM image. Returns the number of files replaced or added (0 when dir is missing). */
int sasr_romfs_apply_overrides(u8 **rom, size_t *size, const char *dir);

/* Nonzero when the mod folder added files (not only replaced): imported content, which turns on
 * the uncached file table (romfs.c) and the game heap in expansion RAM (hle/heap.c). */
int sasr_romfs_mods_added(void);

#endif
