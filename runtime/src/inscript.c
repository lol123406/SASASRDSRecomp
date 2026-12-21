/* Scripted input, see sasr/inscript.h. */
#include "sasr/inscript.h"
#include "sasr/analog.h"
#include <stdlib.h>
#include <string.h>

typedef struct { long frame, dur; int key, tx, ty; } InputEv;
static InputEv s_ev[512];
static int s_nev, s_has_analog;
/* analog events "F:LX=-4096:DUR" (key 200 + axis, value in tx) */
static const char *const k_axes[6] = { "LX", "LY", "RX", "RY", "LT", "RT" };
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
                char *eqs = strchr(k, '=');
                if (eqs) {
                    *eqs = 0;
                    for (int i = 0; i < 6; i++) if (!strcmp(k, k_axes[i])) ev.key = 200 + i;
                    ev.tx = atoi(eqs + 1);
                    if (ev.key >= 200) s_has_analog = 1;
                } else if (k[0] == 'T' || k[0] == 'P') {
                    char *dot;
                    ev.key = k[0] == 'T' ? 100 : 101;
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
    s16 ax[6] = { 0 };
    for (int i = 0; i < s_nev; i++) {
        const InputEv *ev = &s_ev[i];
        if (frame < ev->frame || frame >= ev->frame + ev->dur) continue;
        if (ev->key == 101) continue;     /* window pointer: sasr_inscript_pointer */
        if (ev->key == 100) { *touch = 1; *tx = ev->tx; *ty = ev->ty; }
        else if (ev->key >= 200) ax[ev->key - 200] = (s16)ev->tx;
        else *keys |= 1u << ev->key;
    }
    if (s_has_analog) {   /* a script with analog events owns the sticks */
        g_sasr_analog.lx = ax[0]; g_sasr_analog.ly = ax[1]; g_sasr_analog.rx = ax[2];
        g_sasr_analog.ry = ax[3]; g_sasr_analog.lt = ax[4]; g_sasr_analog.rt = ax[5];
    }
}

int sasr_inscript_pointer(long frame, int *x, int *y)
{
    int on = 0;
    for (int i = 0; i < s_nev; i++) {
        const InputEv *ev = &s_ev[i];
        if (ev->key != 101 || frame < ev->frame || frame >= ev->frame + ev->dur) continue;
        *x = ev->tx; *y = ev->ty; on = 1;
    }
    return on;
}
