/* Scripted input (frame-timed key/touch events), shared by all platform layers for automated
 * testing. Spec: "F:KEY[:DUR],..." holds KEY for DUR frames (default 6) from frame F, where KEY is
 * A B SELECT START RIGHT LEFT UP DOWN R L X Y, or Tx.y for a touch at bottom-screen (x, y), or an
 * analog axis AXIS=value (LX LY RX RY -4096..4096, y down positive; LT RT 0..4096, sasr/analog.h),
 * or Px.y for a finger on the window at (x, y) in thousandths of its width / height (the on-screen
 * touch controls, sasr/touchpad.h; one scripted finger, moved by consecutive events). */
#ifndef SASR_INSCRIPT_H
#define SASR_INSCRIPT_H
#include "sasr/runtime.h"

/* Appends the events in spec; returns 0 (and stops) at an unknown key. Whitespace/newlines are
 * accepted as separators, so a script file can be passed as is. */
int sasr_inscript_parse(const char *spec);
int sasr_inscript_count(void);
/* Events active at frame: ORs their keys into *keys; a scripted touch overrides the touch outputs. */
void sasr_inscript_apply(long frame, u32 *keys, int *touch, int *tx, int *ty);
/* The scripted window finger at frame (Px.y events): 1 and its position in thousandths, else 0. */
int sasr_inscript_pointer(long frame, int *x, int *y);

#endif
