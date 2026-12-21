/* Track expansion packs (runtime/src/hle/track_registry.c): extra tracks registered in the game's
 * track registry from "/Expansions/<name>.trk" files, each borrowing a base track's world. */
#ifndef SASR_TRACK_REGISTRY_H
#define SASR_TRACK_REGISTRY_H

#include "sasr/cpu.h"

#define SASR_TRACK_EXPANSIONS_MAX 64

typedef struct {
    char name[20];        /* registry name = folder under Tracks/ */
    char base[20];        /* registry name of the base track */
    u32 stage, level;     /* world and level copied from the base record */
    s32 track_index;      /* base record's track index (records, ghosts) */
    int registered;       /* inserted into the game's registry */
} SasrTrackExpansion;

/* Declared expansions (scanned from the ROM image on first use). */
int sasr_track_expansions(const SasrTrackExpansion **list);
/* 1 while the selected track is an expansion (its record key's level >= 0x100). */
int sasr_track_expansion_selected(void);

#endif
