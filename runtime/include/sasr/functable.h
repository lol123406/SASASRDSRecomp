/* Table of recompiled functions, sorted by guest address (bit 0 = Thumb), for indirect calls. */
#ifndef SASR_FUNCTABLE_H
#define SASR_FUNCTABLE_H

#include "sasr/cpu.h"

typedef struct SasrFuncEntry {
    u32 addr;      /* guest address | 1 if Thumb */
    SasrFn fn;
} SasrFuncEntry;

extern const SasrFuncEntry g_sasr_functable[];
extern const unsigned g_sasr_functable_count;

/* Binary search; returns NULL if `target` (with mode bit) is not a function entry. */
SasrFn sasr_lookup(u32 target);

#endif
