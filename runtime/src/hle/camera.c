/* Wide race camera at the source.
 *
 * The race view is widened to the output aspect (g_sasr_gx_wide). gx.c can widen any perspective
 * matrix the game loads into the geometry engine, but the game also keeps its own copy of the
 * projection (NNS G3D global state, 0x027E00A4) and culls objects in software against it, so with
 * only the GX-level widening objects outside the old 4:3 view (item boxes, scenery) vanish at the
 * screen edges. Here MTX_PerspectiveW building that stored projection gets the wide aspect, so the
 * game's own matrix, its culling and the GX copy all agree. gx.c recognises the matrix (it is
 * recorded here) and does not widen it a second time. */
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/gx.h"

#define NNS_GLB_PROJ 0x027E00A4u   /* NNS_G3dGlb projection matrix (written by the camera's SetProjection) */

int g_sasr_wide_src = 1;            /* 0 = widen at the GX level only (A/B: host -nowidesrc) */
s32 g_sasr_gx_src_mtx[16];          /* last projection widened here, row-major 20.12 */
u32 g_sasr_sky_scale_w;             /* scaleW for the sky's projection instead of the game's (track_registry.c), 0 = keep */
s32 g_sasr_gx_src_x;                /* its wide factor (4096 = none recorded) */

void O_020CD574(Cpu *c);

/* MTX_PerspectiveW(fovySin, fovyCos, aspect, near, far, scaleW, MtxFx44 *mtx): r0-r3 + 3 stack args. */
void hle_mtx_perspective_w(Cpu *c)
{
    if (g_sasr_sky_scale_w) wr32(c->r[13] + 4u, g_sasr_sky_scale_w);
    u32 dst = rd32(c->r[13] + 8u);
    s32 wide = g_sasr_gx_wide;
    if (dst == NNS_GLB_PROJ) {   /* log each change of aspect / widening (two callers per race frame) */
        static u32 last_aspect; static s32 last_wide;
        s32 w = g_sasr_wide_src ? wide : 4096;
        if (c->r[2] != last_aspect || w != last_wide)
            SLOG_I("camera: projection from %08X aspect %04X wide %d near %.2f far %.1f", c->r[14], c->r[2], w,
                   (s32)c->r[3] / 4096.0, (s32)rd32(c->r[13]) / 4096.0);
        last_aspect = c->r[2]; last_wide = w;
    }
    if (dst != NNS_GLB_PROJ || !g_sasr_wide_src || wide <= 4096) { O_020CD574(c); return; }
    c->r[2] = (u32)(s32)(((s64)(s32)c->r[2] * wide) >> 12);
    O_020CD574(c);
    for (int i = 0; i < 16; i++) g_sasr_gx_src_mtx[i] = (s32)rd32(NNS_GLB_PROJ + 4u * (u32)i);
    g_sasr_gx_src_x = wide;
}
