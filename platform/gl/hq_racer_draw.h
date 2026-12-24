/* HQ racer drawing for the GL renderer: the APK models (sasr/hq_racer.h) that SASR_GXN_RACER native
 * draws ask for, skinned on the GPU with the DS joints the list carries (SasrGxFrame.pose). */
#ifndef SASR_HQ_RACER_DRAW_H
#define SASR_HQ_RACER_DRAW_H

#include "hq_draw.h"

/* Compiles the program; the lighting's shader text as for hqd_init (kept, not copied). */
int hqr_init(HqdLinkFn link, const char *lit_vs, const char *lit_decl, const char *lit_body);
/* Game stopped: takes what the list's racers need. Returns how many will be drawn; hqr_live tells
 * whether native draw i is one of them (its polygons, SasrGxPoly.rep = i + 1, are then left out). */
int hqr_latch(const SasrGxFrame *F);
int hqr_live(u32 native);
/* The near plane's w of their projection, 0 = none drawn (hqd_near_w). */
float hqr_near_w(void);
/* The DS fog a racer stands in, one value each: at(w, ndc z) = its density 0..1. */
void hqr_fog(const float col[3], float (*at)(float w, float z));
/* Draws the opaque or the blended (also: see-through racers) parts; GL state as hqd_draw leaves it, and
 * attributes 3-5 off. No HQD_SHADOW. Returns 0 when it touched no GL state. */
int hqr_draw(int translucent, float wmin, const HqdLight *L);
/* Drops the GL objects. */
void hqr_reset(void);

#endif
