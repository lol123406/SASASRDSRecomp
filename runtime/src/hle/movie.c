/* Movie playback detection: the intro's Mobiclip decoder entries (overrides.txt) count their calls
 * before running the recompiled decoder. Platform layouts use the count to show the movie alone
 * (the other screen only shows a logo meanwhile). */
#include "sasr/runtime.h"

volatile u32 g_sasr_movie_calls;

void O_020ED378(Cpu *c);
void O_020EDD38(Cpu *c);
void O_020F9880(Cpu *c);

void hle_mobi_entry_a(Cpu *c) { g_sasr_movie_calls++; O_020ED378(c); }
void hle_mobi_entry_b(Cpu *c) { g_sasr_movie_calls++; O_020EDD38(c); }
void hle_mobi_entry_c(Cpu *c) { g_sasr_movie_calls++; O_020F9880(c); }
