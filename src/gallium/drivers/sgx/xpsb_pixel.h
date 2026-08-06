/* Open replacement for Xpsb.so - PICT format handling and texture sampling.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _XPSB_PIXEL_H_
#define _XPSB_PIXEL_H_

#include <stdint.h>

/* Addressing modes, same numbering as XpsbAddrModes in Xpsb.h. */
#define XPSB_ADDR_REPEAT  0
#define XPSB_ADDR_CLAMP   1
#define XPSB_ADDR_CLAMPGL 2

#define XPSB_FILTER_NEAREST 0
#define XPSB_FILTER_LINEAR  1

/* A PICT format broken into shifts and widths. Only the A, ARGB and ABGR
 * types occur in the paths the DDX drives; anything else is rejected so the
 * caller can decline the operation. */
struct xpsb_format {
	unsigned int bpp;
	unsigned int bits[4];	/* a, r, g, b */
	unsigned int shift[4];
	unsigned int has_alpha;
};

/* A mapped surface: pixels, geometry, format and sampler state. */
struct xpsb_image {
	uint8_t *base;
	int stride;
	unsigned int w, h;
	struct xpsb_format fmt;
	int filter;
	int umode, vmode;
};

int xpsb_format_parse(unsigned int pict_format, struct xpsb_format *f);

uint32_t xpsb_pix_load(const struct xpsb_format *f, const uint8_t *p);
void xpsb_pix_store(const struct xpsb_format *f, uint8_t *p, uint32_t argb);

/* Sample at normalised coordinates, honouring filter and addressing mode.
 * Returns premultiplied ARGB8888, alpha forced to 0xff for formats without
 * an alpha channel, exactly as psbPixelARGB8888 in the DDX does. */
uint32_t xpsb_image_sample(const struct xpsb_image *img, float u, float v);

#endif /* _XPSB_PIXEL_H_ */
