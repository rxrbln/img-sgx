/* Open replacement for Xpsb.so - PICT format handling and texture sampling.
 *
 * The unpack path reproduces psbPixelARGB8888 in the DDX bit for bit,
 * including its bit-expansion rule, so a scalar pixel the DDX computed and a
 * texel this file reads agree.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <stddef.h>

#include "xpsb_pixel.h"

#define PICT_FORMAT_BPP(f)  (((f) >> 24) & 0xff)
#define PICT_FORMAT_TYPE(f) (((f) >> 16) & 0xff)
#define PICT_FORMAT_A(f)    (((f) >> 12) & 0x0f)
#define PICT_FORMAT_R(f)    (((f) >>  8) & 0x0f)
#define PICT_FORMAT_G(f)    (((f) >>  4) & 0x0f)
#define PICT_FORMAT_B(f)    (((f)      ) & 0x0f)

#define PICT_TYPE_A    1
#define PICT_TYPE_ARGB 2
#define PICT_TYPE_ABGR 3

#define IDX_A 0
#define IDX_R 1
#define IDX_G 2
#define IDX_B 3

/* The DDX widens a component by shifting it up and filling the low bits from
 * its least significant bit rather than by replication. */
static unsigned int bit_expand(unsigned int v, unsigned int bits)
{
	unsigned int mask = (1u << (8 - bits)) - 1u;
	unsigned int tmp = v << (8 - bits);

	return (v & 1) ? (tmp | mask) : tmp;
}

int xpsb_format_parse(unsigned int pict_format, struct xpsb_format *f)
{
	unsigned int order[4], i, shift = 0;

	f->bpp = PICT_FORMAT_BPP(pict_format);
	if (f->bpp != 8 && f->bpp != 16 && f->bpp != 32)
		return -1;

	f->bits[IDX_A] = PICT_FORMAT_A(pict_format);
	f->bits[IDX_R] = PICT_FORMAT_R(pict_format);
	f->bits[IDX_G] = PICT_FORMAT_G(pict_format);
	f->bits[IDX_B] = PICT_FORMAT_B(pict_format);
	f->has_alpha = f->bits[IDX_A] != 0;

	switch (PICT_FORMAT_TYPE(pict_format)) {
	case PICT_TYPE_A:
		if (!f->bits[IDX_A])
			return -1;
		f->shift[IDX_A] = 0;
		f->shift[IDX_R] = f->shift[IDX_G] = f->shift[IDX_B] = 0;
		return 0;
	case PICT_TYPE_ARGB:
		order[0] = IDX_B; order[1] = IDX_G;
		order[2] = IDX_R; order[3] = IDX_A;
		break;
	case PICT_TYPE_ABGR:
		order[0] = IDX_R; order[1] = IDX_G;
		order[2] = IDX_B; order[3] = IDX_A;
		break;
	default:
		return -1;
	}

	for (i = 0; i < 4; i++) {
		f->shift[order[i]] = shift;
		shift += f->bits[order[i]];
	}
	if (shift > f->bpp)
		return -1;
	return 0;
}

static uint32_t raw_load(const struct xpsb_format *f, const uint8_t *p)
{
	if (f->bpp == 8)
		return *p;
	if (f->bpp == 16)
		return *(const uint16_t *)p;
	return *(const uint32_t *)p;
}

static void raw_store(const struct xpsb_format *f, uint8_t *p, uint32_t v)
{
	if (f->bpp == 8)
		*p = (uint8_t)v;
	else if (f->bpp == 16)
		*(uint16_t *)p = (uint16_t)v;
	else
		*(uint32_t *)p = v;
}

uint32_t xpsb_pix_load(const struct xpsb_format *f, const uint8_t *p)
{
	uint32_t pixel = raw_load(f, p);
	uint32_t argb = 0;
	unsigned int i;

	for (i = 0; i < 4; i++) {
		unsigned int bits = f->bits[i], v;

		if (!bits) {
			/* No alpha channel means opaque; a colour channel a
			 * format does not carry reads as zero. */
			v = (i == IDX_A) ? 0xff : 0;
		} else {
			v = (pixel >> f->shift[i]) & ((1u << bits) - 1u);
			v = bit_expand(v, bits);
		}
		argb |= v << (24 - 8 * i);
	}
	return argb;
}

void xpsb_pix_store(const struct xpsb_format *f, uint8_t *p, uint32_t argb)
{
	uint32_t pixel = 0;
	unsigned int i;

	for (i = 0; i < 4; i++) {
		unsigned int bits = f->bits[i];
		uint32_t v = (argb >> (24 - 8 * i)) & 0xff;

		if (bits)
			pixel |= (v >> (8 - bits)) << f->shift[i];
	}
	raw_store(f, p, pixel);
}

/* Xpsb_clampGL is clamped the same way: neither psbExaSrfInfo nor psb_video.c
 * ever selects it, so its border behaviour is unobserved. */
static int wrap_coord(int x, int n, int mode)
{
	if (mode == XPSB_ADDR_REPEAT) {
		x %= n;
		if (x < 0)
			x += n;
		return x;
	}
	if (x < 0)
		return 0;
	if (x >= n)
		return n - 1;
	return x;
}

static uint32_t texel(const struct xpsb_image *img, int x, int y)
{
	x = wrap_coord(x, (int)img->w, img->umode);
	y = wrap_coord(y, (int)img->h, img->vmode);
	return xpsb_pix_load(&img->fmt,
			     img->base + (ptrdiff_t)y * img->stride +
			     (ptrdiff_t)x * (img->fmt.bpp >> 3));
}

static uint32_t lerp_argb(uint32_t a, uint32_t b, int w)
{
	uint32_t out = 0;
	int i;

	for (i = 0; i < 4; i++) {
		int shift = 8 * i;
		int ca = (a >> shift) & 0xff, cb = (b >> shift) & 0xff;

		out |= (uint32_t)(ca + (((cb - ca) * w + 128) >> 8)) << shift;
	}
	return out;
}

uint32_t xpsb_image_sample(const struct xpsb_image *img, float u, float v)
{
	float fx, fy;
	int x, y, wx, wy;

	if (img->filter == XPSB_FILTER_NEAREST)
		return texel(img, (int)floorf(u * (float)img->w),
			     (int)floorf(v * (float)img->h));

	fx = u * (float)img->w - 0.5f;
	fy = v * (float)img->h - 0.5f;
	x = (int)floorf(fx);
	y = (int)floorf(fy);
	wx = (int)((fx - (float)x) * 256.0f + 0.5f);
	wy = (int)((fy - (float)y) * 256.0f + 0.5f);

	return lerp_argb(lerp_argb(texel(img, x, y), texel(img, x + 1, y), wx),
			 lerp_argb(texel(img, x, y + 1),
				   texel(img, x + 1, y + 1), wx), wy);
}
