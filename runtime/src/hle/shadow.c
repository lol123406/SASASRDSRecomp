/* Racer drop shadow: tags the polygons the game's shadow routine emits, so a renderer can draw them
 * as a projected decal (see gl_renderer.c "drop shadows").
 *
 * Reverse engineered (CS3E, Ghidra):
 *  - FUN_0203c608(shadow) draws one racer's shadow: if shadow+0x50 (alpha) != 0 and the byte at
 *    shadow+4 (visible) is set, it builds the matrix from the position (+0x10/+0x14/+0x18, 20.12,
 *    >> 3), a scale (+0x1C/+0x20/+0x24) and the 3x3 rotation at +0x28 (FUN_020d5144), sets
 *    POLYGON_ATTR = 0x0000C0C0-style flags | alpha << 16 | id << 24 (id = a rolling counter mod 63,
 *    so polygon IDs say nothing about what is drawn), TEXIMAGE_PARAM from shadow+0x4C, and sends a
 *    unit quad display list (FUN_01fffa40). The quad is flat and laid on the ground at the racer:
 *    on uneven ground (Billy Hatcher's snow) the ground rises through it and buries it.
 * The routine runs unchanged; only g_sasr_gx_tag is set around it. */
#include "sasr/runtime.h"
#include "sasr/gx.h"
#include "sasr/shiny.h"
#include "sasr/gx_interp.h"

void O_0203C608(Cpu *c);

void hle_drop_shadow(Cpu *c)
{
    if (g_sasr_interp) { sasr_interp_camera(); sasr_interp_key(c->r[0]); }
    g_sasr_gx_tag = GXP_DROP_SHADOW;
    if (g_sasr_shiny & SASR_SHINY_RACERS) sasr_gx_mesh_begin(SASR_MESH_GROUND, 0);
    O_0203C608(c);
    if (g_sasr_shiny & SASR_SHINY_RACERS) sasr_gx_mesh_end(NULL, 0);
    g_sasr_gx_tag = 0;
    if (g_sasr_interp) sasr_interp_key(0);
}
