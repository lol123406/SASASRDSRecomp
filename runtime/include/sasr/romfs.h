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

/* Card read hook (card.c): a read run starting at off. */
void sasr_romfs_note_read(u32 off);

/* A file's bytes inside the ROM image by path ("/dir/name.ext", case-insensitive; a missing
 * leading '/' is allowed), or NULL. Read-only; valid while the ROM is loaded. */
const u8 *sasr_romfs_file(const char *path, u32 *size);

/* Shell-style match of a path against a pattern: '*' matches any run of characters (including
 * '/'), '?' any one character; case-insensitive. */
int sasr_romfs_match(const char *pattern, const char *path);

/* Mod/override folder. Every ROM file whose NitroFS path exists under dir (same relative path,
 * e.g. <dir>/Resource/SumoToolResources/Assets/title.dat, as written by scripts/ui/siff.py pack)
 * replaces the ROM's copy: written into the image in place when it fits before the next used
 * region, else appended (the image is realloc'd), and its FAT entry is updated, so the game's own
 * FS layer loads it. Call before sasr_boot with the malloc'd ROM image. Returns the number of
 * files replaced (0 when dir is missing). */
int sasr_romfs_apply_overrides(u8 **rom, size_t *size, const char *dir);

#endif
