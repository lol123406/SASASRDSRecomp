/* Zip files in the mod folder: <mods>/<any>.zip holds the same paths as the folder itself (Tracks/..., Audio/...). */
#ifndef SASR_MODZIP_H
#define SASR_MODZIP_H

#include "sasr/cpu.h"

/* Reads the directories of dir's zip files, in name order; a path that several hold comes from the first. Returns the number of files. */
int sasr_modzip_open(const char *dir);
void sasr_modzip_close(void);

int sasr_modzip_count(void);
const char *sasr_modzip_path(int i);        /* "/Tracks/x/tc", sorted without case */
int sasr_modzip_find(const char *path);     /* index, or -1 */
/* The file's bytes (free them), or NULL if it is damaged or packed in a way other than stored/deflate. */
u8 *sasr_modzip_read(int i, long *size);

int sasr_modzip_is_zip(const char *name);

#endif
