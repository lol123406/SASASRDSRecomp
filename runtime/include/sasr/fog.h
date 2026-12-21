/* DS 3D fog (GBATEK "DS 3D Fog"; density interpolation as melonDS).
 *
 * Registers: DISP3DCNT (0x04000060) bit 7 fog on, bit 6 alpha only, bits 8-11 FOG_SHIFT;
 * FOG_COLOR 0x04000358 (BGR555 + alpha << 16), FOG_OFFSET 0x0400035C (15 bits), FOG_TABLE
 * 0x04000360-0x0400037F (32 x 7-bit densities). A pixel is fogged when its fog flag is set: an
 * opaque pixel takes its polygon's attribute bit 15, a translucent one ANDs it into the pixel's,
 * the rear plane has CLEAR_COLOR bit 15.
 *
 * Depth is the 24-bit depth-buffer value: W-buffered frames (SWAP_BUFFERS bit 1) store the clip w
 * (20.12, i.e. eye distance in 1/4096 units under a projection with w scale 1), Z-buffered ones
 * (z/w * 0x4000 + 0x3FFF) * 0x200. With offset O (x 0x200) and shift S the table index advances by
 * 1 every 0x80000 >> S depth units: d = (depth - O * 0x200) * 2^S / 2^19, clamped to 0..32, and the
 * density is the linear blend of R[floor d], R[floor d + 1] over R = { T0, T0..T31, T31 } (34 values;
 * so below the offset it is T0). Density >= 127 counts as 128 (full fog). */
#ifndef SASR_FOG_H
#define SASR_FOG_H
#include <stdint.h>

#define SASR_FOG_LUT 34

/* R[0..33] from the 32 table bytes. */
static inline void sasr_fog_lut(const uint8_t table[32], uint8_t r[SASR_FOG_LUT])
{
    r[0] = table[0] & 127u;
    for (int i = 0; i < 32; i++) r[i + 1] = table[i] & 127u;
    r[33] = table[31] & 127u;
}

/* Table position of a depth-buffer value. */
static inline float sasr_fog_pos(float depth24, uint32_t offset, uint32_t shift)
{
    float d = (depth24 - (float)(offset & 0x7FFFu) * 512.0f) * (float)(1u << (shift & 15u)) * (1.0f / 524288.0f);
    return d < 0.0f ? 0.0f : d > 32.0f ? 32.0f : d;
}

/* Density 0..128 at table position d. */
static inline uint32_t sasr_fog_density(const uint8_t r[SASR_FOG_LUT], float d)
{
    int i = (int)d;
    if (i >= 32) return r[32] >= 127u ? 128u : r[32];
    float f = d - (float)i;
    uint32_t v = (uint32_t)((float)r[i] * (1.0f - f) + (float)r[i + 1] * f);
    return v >= 127u ? 128u : v;
}

#endif
