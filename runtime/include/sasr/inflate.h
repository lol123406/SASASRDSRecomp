/* Raw DEFLATE / zlib decoder (RFC 1950/1951), for the APK's zlib-wrapped files (track .sif/.sig
 * "COMP" chunks). Small and dependency-free: the NDK has libz but the host build does not, and only
 * a few megabytes are inflated per track load. */
#ifndef SASR_INFLATE_H
#define SASR_INFLATE_H

#include <stddef.h>

/* Inflates a zlib stream (2-byte header, deflate data, Adler-32 not checked) into dst.
 * Returns the number of bytes written, or (size_t)-1 on corrupt data or if dst is too small. */
size_t sasr_zlib_inflate(const unsigned char *src, size_t n, unsigned char *dst, size_t cap);
/* The same for a raw deflate stream. */
size_t sasr_inflate(const unsigned char *src, size_t n, unsigned char *dst, size_t cap);

#endif
