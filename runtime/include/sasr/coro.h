/* Minimal stackful coroutines (one per guest OS thread). Backends: Win32 fibers (host),
 * ucontext (other desktop hosts); Android gets a hand-written switch (armv7/aarch64) later. */
#ifndef SASR_CORO_H
#define SASR_CORO_H

#include <stddef.h>

typedef struct SasrCoro SasrCoro;

void sasr_coro_init_main(void);                 /* adopt the calling thread as coroutine 0 */
SasrCoro *sasr_coro_create(void (*fn)(void *), void *arg, size_t stack_size);
void sasr_coro_switch(SasrCoro *to);            /* returns when someone switches back */
SasrCoro *sasr_coro_main(void);

#endif
