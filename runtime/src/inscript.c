/* Scripted input, see sasr/inscript.h. */
#include "sasr/inscript.h"
#include <stdlib.h>
#include <string.h>

typedef struct { long frame, dur; int key, tx, ty; } InputEv;
static InputEv s_ev[512];
static int s_nev;
static const char *const k_names[12] = { "A", "B", "SELECT", "START", "RIGHT", "LEFT", "UP", "DOWN", "R", "L", "X", "Y" };

int sasr_inscript_parse(const char *spec)
{
    char tok[64];
    const char *p = spec;
    while (*p) {
        size_t n = strcspn(p, ", \t\r\n");
        if (n > 0 && n < sizeof tok && s_nev < (int)(sizeof s_ev / sizeof s_ev[0])) {
            memcpy(tok, p, n);
            tok[n] = 0;
            InputEv ev = { atol(tok), 6, -1, 0, 0 };
            char *k = strchr(tok, ':');
            if (k) {
                k++;
                char *d = strchr(k, ':');
                if (d) { *d = 0; ev.dur = atol(d + 1); }
                if (k[0] == 'T') {
                    char *dot;
                    ev.key = 100;
                    ev.tx = (int)strtol(k + 1, &dot, 10);
                    ev.ty = *dot == '.' ? atoi(dot + 1) : 0;
                } else {
                    for (int i = 0; i < 12; i++) if (!strcmp(k, k_names[i])) ev.key = i;
                }
                if (ev.key < 0) { SLOG_W("input script: unknown key %s", k); return 0; }
                s_ev[s_nev++] = ev;
            }
        }
        p += n;
        if (*p) p++;
    }
    return 1;
}

int sasr_inscript_count(void) { return s_nev; }

void sasr_inscript_apply(long frame, u32 *keys, int *touch, int *tx, int *ty)
{
    for (int i = 0; i < s_nev; i++) {
        const InputEv *ev = &s_ev[i];
        if (frame < ev->frame || frame >= ev->frame + ev->dur) continue;
        if (ev->key == 100) { *touch = 1; *tx = ev->tx; *ty = ev->ty; }
        else *keys |= 1u << ev->key;
    }
}
