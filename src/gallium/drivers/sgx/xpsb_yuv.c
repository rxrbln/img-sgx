/* Open replacement for Xpsb.so - YUV to RGB video blit.
 *
 * psbDisplayVideo in the DDX ignores the return value of psbBlitYUV, so this
 * path has to produce pixels rather than decline: an unimplemented blit shows
 * as a video window that stays blank. Sampling and the colour space transform
 * follow the same coefficients the DDX prepares for the 3D pipeline, so the
 * output matches what the closed module would have drawn.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <stddef.h>

#include "xpsb_yuv.h"

/* The chroma bias is not part of conversion_data - the DDX folds only the
 * luma offset into element 9 and leaves the fixed -128 to the shader. */
#define CHROMA_BIAS 128.0f

void xpsb_yuv_conv_packed(const float *conversion_data,
			  struct xpsb_yuv_conv *conv)
{
	float y_off = conversion_data[9];
	int i, j;

	for (i = 0; i < 3; i++) {
		const float *m = &conversion_data[3 * i];
		float bias = m[0] * y_off -
			     CHROMA_BIAS * (m[1] + m[2]);

		for (j = 0; j < 3; j++)
			conv->c[i][j] = (int32_t)lrintf(255.0f * 256.0f * m[j]);
		conv->k[i] = (int32_t)lrintf(255.0f * 256.0f * bias);
		conv->shift[i] = 8;
	}
}

void xpsb_yuv_conv_planar(const uint32_t *sgx_coeffs, struct xpsb_yuv_conv *conv)
{
	int i;

	for (i = 0; i < 3; i++) {
		const uint32_t *w = &sgx_coeffs[3 * i];

		conv->c[i][0] = (int8_t)((w[0] >> 24) & 0xff);
		conv->c[i][1] = (int8_t)(w[0] & 0xff);
		conv->c[i][2] = (int8_t)((w[1] >> 8) & 0xff);
		conv->k[i] = (int16_t)((w[2] >> 4) & 0xffff);
		conv->shift[i] = (int)(w[2] & 0xf);
	}
}

/* BT.601 limited range, used when the DDX passes no coefficients at all. */
void xpsb_yuv_conv_default(struct xpsb_yuv_conv *conv)
{
	static const float bt601[11] = {
		1.0f, 0.0f, 1.4075f,
		1.0f, -0.3455f, -0.7169f,
		1.0f, 1.7790f, 0.0f,
		-16.0f, 0.0f
	};
	float scaled[11];
	int i;

	for (i = 0; i < 9; i++)
		scaled[i] = bt601[i] / 219.0f;
	scaled[9] = bt601[9];
	scaled[10] = bt601[10];
	xpsb_yuv_conv_packed(scaled, conv);
}

int xpsb_yuv_planes(uint32_t fourcc)
{
	switch (fourcc) {
	case XPSB_FOURCC_YUY2:
	case XPSB_FOURCC_UYVY:
		return 1;
	case XPSB_FOURCC_NV12:
		return 2;
	case XPSB_FOURCC_YV12:
	case XPSB_FOURCC_I420:
		return 3;
	default:
		return 0;
	}
}

static int clamp_int(int v, int lo, int hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static void fetch_yuv(const struct xpsb_yuv_src *s, int x, int y, int *yuv)
{
	const uint8_t *p;

	x = clamp_int(x, 0, (int)s->w - 1);
	y = clamp_int(y, 0, (int)s->h - 1);

	switch (s->fourcc) {
	case XPSB_FOURCC_YUY2:
		p = s->plane[0] + (ptrdiff_t)y * s->stride[0] + (x & ~1) * 2;
		yuv[0] = p[(x & 1) * 2];
		yuv[1] = p[1];
		yuv[2] = p[3];
		return;
	case XPSB_FOURCC_UYVY:
		p = s->plane[0] + (ptrdiff_t)y * s->stride[0] + (x & ~1) * 2;
		yuv[0] = p[1 + (x & 1) * 2];
		yuv[1] = p[0];
		yuv[2] = p[2];
		return;
	case XPSB_FOURCC_NV12:
		yuv[0] = s->plane[0][(ptrdiff_t)y * s->stride[0] + x];
		p = s->plane[1] + (ptrdiff_t)(y >> 1) * s->stride[1] +
		    (x >> 1) * 2;
		yuv[1] = p[0];
		yuv[2] = p[1];
		return;
	default:
		/* YV12 and I420 both reach us as Y, U, V; psbCopyPlanarYUVData
		 * normalises the plane order when it fills the buffer. */
		yuv[0] = s->plane[0][(ptrdiff_t)y * s->stride[0] + x];
		yuv[1] = s->plane[1][(ptrdiff_t)(y >> 1) * s->stride[1] +
				     (x >> 1)];
		yuv[2] = s->plane[2][(ptrdiff_t)(y >> 1) * s->stride[2] +
				     (x >> 1)];
		return;
	}
}

static void sample_yuv(const struct xpsb_yuv_src *s, float fx, float fy,
		       int linear, int *yuv)
{
	int x, y, wx, wy, i;
	int a[3], b[3], c[3], d[3];

	if (!linear) {
		fetch_yuv(s, (int)floorf(fx), (int)floorf(fy), yuv);
		return;
	}

	fx -= 0.5f;
	fy -= 0.5f;
	x = (int)floorf(fx);
	y = (int)floorf(fy);
	wx = (int)((fx - (float)x) * 256.0f + 0.5f);
	wy = (int)((fy - (float)y) * 256.0f + 0.5f);

	fetch_yuv(s, x, y, a);
	fetch_yuv(s, x + 1, y, b);
	fetch_yuv(s, x, y + 1, c);
	fetch_yuv(s, x + 1, y + 1, d);

	for (i = 0; i < 3; i++) {
		int top = a[i] + (((b[i] - a[i]) * wx + 128) >> 8);
		int bot = c[i] + (((d[i] - c[i]) * wx + 128) >> 8);

		yuv[i] = top + (((bot - top) * wy + 128) >> 8);
	}
}

void xpsb_yuv_blit(const struct xpsb_image *dst, int dx, int dy,
		   int dw, int dh, float u0, float v0, float u1, float v1,
		   const struct xpsb_yuv_src *src,
		   const struct xpsb_yuv_conv *conv)
{
	unsigned int dbytes = dst->fmt.bpp >> 3;
	int linear, i, j;
	float sx_span, sy_span, x_base, y_base, dfx, dfy;

	if (dw <= 0 || dh <= 0 || !xpsb_yuv_planes(src->fourcc))
		return;

	/* Point sampling is both faster and exact at 1:1, which is the common
	 * case for an unscaled overlay. */
	sx_span = (u1 - u0) * (float)src->w;
	sy_span = (v1 - v0) * (float)src->h;
	linear = src->filter == XPSB_FILTER_LINEAR &&
		 (fabsf(sx_span - (float)dw) > 0.01f ||
		  fabsf(sy_span - (float)dh) > 0.01f);

	x_base = u0 * (float)src->w;
	y_base = v0 * (float)src->h;
	dfx = sx_span / (float)dw;
	dfy = sy_span / (float)dh;

	for (j = 0; j < dh; j++) {
		int y = dy + j;
		float fy = y_base + ((float)j + 0.5f) * dfy;
		uint8_t *row;

		if (y < 0 || y >= (int)dst->h)
			continue;
		row = dst->base + (ptrdiff_t)y * dst->stride;

		for (i = 0; i < dw; i++) {
			int x = dx + i;
			float fx = x_base + ((float)i + 0.5f) * dfx;
			int yuv[3], k;
			uint32_t argb = 0xff000000u;

			if (x < 0 || x >= (int)dst->w)
				continue;
			sample_yuv(src, fx, fy, linear, yuv);

			for (k = 0; k < 3; k++) {
				int32_t v = conv->c[k][0] * yuv[0] +
					    conv->c[k][1] * yuv[1] +
					    conv->c[k][2] * yuv[2] + conv->k[k];

				v >>= conv->shift[k];
				argb |= (uint32_t)clamp_int((int)v, 0, 255)
					<< (16 - 8 * k);
			}
			xpsb_pix_store(&dst->fmt,
				       row + (ptrdiff_t)x * dbytes, argb);
		}
	}
}
