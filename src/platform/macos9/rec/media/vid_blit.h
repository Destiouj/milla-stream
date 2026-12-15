/* Fast integer BT.601 YUV420 -> Mac RGB555 (16-bit) & xRGB8888 (32-bit) blitter.
 * Zero floating-point math, zero QuickTime dependency. */
#ifndef RECORDILLA_VID_BLIT_H
#define RECORDILLA_VID_BLIT_H

#include "vid_dec.h"

#include <stdint.h>

/* Initializes integer YCbCr lookup tables (safe to call multiple times). */
void vid_blit_init(void);

/* Converts planar 4:2:0 YUV frame into big-endian Mac 16-bit RGB555 (0rrrrrgggggbbbbb).
 * Uses fast 2x2 unrolled 1:1 path when dst_w == f->width && dst_h == f->height,
 * otherwise nearest-neighbor 16.16 fixed-point scaling. */
void vid_blit_rgb16(const VidFrame *f, uint16_t *dst, int dst_stride_bytes, int dst_w, int dst_h);

/* Converts planar 4:2:0 YUV frame into Mac 32-bit xRGB8888 (0x00RRGGBB in native PPC order). */
void vid_blit_rgb32(const VidFrame *f, uint32_t *dst, int dst_stride_bytes, int dst_w, int dst_h);

#endif
