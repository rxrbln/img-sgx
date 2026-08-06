/* Open replacement for Xpsb.so - YUV to RGB video blit.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _XPSB_YUV_H_
#define _XPSB_YUV_H_

#include "xpsb_pixel.h"

#define XPSB_FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | \
				 ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define XPSB_FOURCC_YUY2 XPSB_FOURCC('Y', 'U', 'Y', '2')
#define XPSB_FOURCC_UYVY XPSB_FOURCC('U', 'Y', 'V', 'Y')
#define XPSB_FOURCC_YV12 XPSB_FOURCC('Y', 'V', '1', '2')
#define XPSB_FOURCC_I420 XPSB_FOURCC('I', '4', '2', '0')
#define XPSB_FOURCC_NV12 XPSB_FOURCC('N', 'V', '1', '2')

/* Integer form of the colour space conversion, one row per RGB component:
 * out = (c[i][0] * Y + c[i][1] * U + c[i][2] * V + k[i]) >> shift[i]. */
struct xpsb_yuv_conv {
	int32_t c[3][3];
	int32_t k[3];
	int shift[3];
};

struct xpsb_yuv_src {
	const uint8_t *plane[3];
	int stride[3];
	unsigned int w, h;	/* luma dimensions in pixels */
	uint32_t fourcc;
	int filter;
};

/* The DDX hands packed formats a float matrix already divided by the luma
 * range, with the luma offset in element 9; planar formats get the nine
 * packed fixed-point words psb_pack_coeffs builds. */
void xpsb_yuv_conv_packed(const float *conversion_data,
			  struct xpsb_yuv_conv *conv);
void xpsb_yuv_conv_planar(const uint32_t *sgx_coeffs,
			  struct xpsb_yuv_conv *conv);
void xpsb_yuv_conv_default(struct xpsb_yuv_conv *conv);

int xpsb_yuv_planes(uint32_t fourcc);

void xpsb_yuv_blit(const struct xpsb_image *dst, int dx, int dy,
		   int dw, int dh, float u0, float v0, float u1, float v1,
		   const struct xpsb_yuv_src *src,
		   const struct xpsb_yuv_conv *conv);

#endif /* _XPSB_YUV_H_ */
