/* Sampler views - see sgx_sampler.h.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include "sgx_sampler.h"
#include "xpsb_frame.h"

#include <string.h>
#include <stdlib.h>

const char *sgx_sampler_status_name(enum sgx_sampler_status st)
{
	switch (st) {
	case SGX_SAMPLER_OK:		return "ok";
	case SGX_SAMPLER_BAD_UNIT:	return "no such texture unit";
	case SGX_SAMPLER_BAD_FORMAT:	return "format is not samplable";
	case SGX_SAMPLER_BAD_SIZE:	return "size out of range";
	case SGX_SAMPLER_BAD_STRIDE:	return "stride is not the required one";
	case SGX_SAMPLER_UNBOUND:	return "no view bound to that unit";
	}
	return "?";
}

/* Gallium's wrap enumeration is not the hardware's. The index here is into
 * xpsb_tex_state_mode()'s addr_code[], which holds the hardware codes: 0
 * REPEAT, 2 CLAMP, 7 OGLCLAMP, 1 FLIP, 3 FLIPCLAMP.
 *
 * GL_CLAMP_TO_BORDER is still not here: it needs a border map in memory
 * rather than a mode, and mapping it to a clamp would sample the wrong texels
 * at the edges without saying so. */
static uint32_t wrap_hw(enum sgx_wrap w)
{
	switch (w) {
	case SGX_WRAP_CLAMP_TO_EDGE:	return 1;
	case SGX_WRAP_MIRROR_REPEAT:	return 3;
	case SGX_WRAP_CLAMP:		return 2;
	case SGX_WRAP_MIRROR_CLAMP:	return 4;
	case SGX_WRAP_REPEAT:
	default:			return 0;
	}
}

static uint32_t filter_hw(enum sgx_filter f)
{
	return f == SGX_FILTER_LINEAR ? 1u : 0u;
}

/* The ratios the unit has are the powers of two up to sixteen, so anything
 * between two of them takes the lower - a caller asking for 6x gets 4x rather
 * than being refused, which is what GL expects of a value it did not have to
 * clamp itself. Below 2x there is no anisotropy at all. */
uint32_t sgx_aniso_code(float max_anisotropy)
{
	if (!(max_anisotropy >= 2.0f))		/* also catches NaN */
		return 0u;
	if (max_anisotropy >= 16.0f)
		return 4u;
	if (max_anisotropy >= 8.0f)
		return 3u;
	if (max_anisotropy >= 4.0f)
		return 2u;
	return 1u;
}

enum sgx_sampler_status sgx_sampler_view_check(const struct sgx_sampler_view *v)
{
	unsigned bpp;

	if (!v)
		return SGX_SAMPLER_BAD_SIZE;
	if (!sgx_format_supported(v->format, SGX_FMT_BIND_SAMPLER))
		return SGX_SAMPLER_BAD_FORMAT;
	if (!v->width || !v->height ||
	    v->width > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE) ||
	    v->height > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE))
		return SGX_SAMPLER_BAD_SIZE;

	/* The stride is not free. The surface descriptor holds a width and a
	 * format, not a pitch, so the hardware computes where a row starts;
	 * a texture whose rows are packed differently is read as if they were
	 * not. xpsb_surface_check() is the same rule, applied here so the
	 * reason is reportable. */
	bpp = xpsb_format_bpp((uint32_t)v->format);
	if (!bpp)
		return SGX_SAMPLER_BAD_FORMAT;
	/* A twiddled surface is addressed by log2 of its size and carries no
	 * pitch, so the rule above is not merely satisfied differently, it
	 * does not exist. Power of two is required instead. */
	if (v->twiddled) {
		if ((v->width & (v->width - 1u)) ||
		    (v->height & (v->height - 1u)))
			return SGX_SAMPLER_BAD_SIZE;
	} else if (v->stride != bpp * ((v->width + 31u) & ~31u)) {
		return SGX_SAMPLER_BAD_STRIDE;
	}
	if (v->nlevels > 15u)
		return SGX_SAMPLER_BAD_SIZE;
	return SGX_SAMPLER_OK;
}

enum sgx_sampler_status sgx_sampler_words(const struct sgx_sampler_view *v,
					  const struct sgx_sampler_state *st,
					  uint32_t *w0, uint32_t *w1)
{
	struct xpsb_surface_desc d;
	enum sgx_sampler_status s;

	if (!v || !st || !w0 || !w1)
		return SGX_SAMPLER_BAD_SIZE;
	s = sgx_sampler_view_check(v);
	if (s != SGX_SAMPLER_OK)
		return s;

	memset(&d, 0, sizeof(d));
	d.offset = v->gpu_va;
	d.w = v->width;
	d.h = v->height;
	d.stride = v->stride;
	d.format = (uint32_t)v->format;
	d.umode = wrap_hw(st->wrap_s);
	d.vmode = wrap_hw(st->wrap_t);
	d.minfilter = filter_hw(st->min_filter);
	d.magfilter = filter_hw(st->mag_filter);
	/* The ratio alone does nothing: the unit only reads ANISOCTL when the
	 * filter field itself names ANISO. Programming the ratio against a
	 * LINEAR filter leaves the sampling isotropic and silently so, which
	 * is what this descriptor did until it was measured on hardware. */
	if (sgx_aniso_code(st->max_anisotropy)) {
		if (d.minfilter == XPSB_FILTER_LINEAR)
			d.minfilter = XPSB_FILTER_ANISO;
		if (d.magfilter == XPSB_FILTER_LINEAR)
			d.magfilter = XPSB_FILTER_ANISO;
	}
	d.twiddled = v->twiddled;
	/* A chain is only described when the sampler asks for one: a texture
	 * with levels but a non-mipmapping filter must still read as level 0
	 * only, which is what the saturated field means. */
	/* A cube map is the twiddled encoding with a texture type of its own;
	 * the six faces are behind the one address the unit is given. */
	if (v->cube) {
		d.twiddled = 1u;
		d.textype = XPSB_TEXTYPE_CEM;
	}
	if (st->mip_filter != SGX_MIPFILTER_NONE && v->nlevels > 1) {
		d.nlevels = v->nlevels;
		d.mipfilter = st->mip_filter == SGX_MIPFILTER_LINEAR ? 1u : 0u;
		/* A max-LOD below the chain's last level clamps the unit
		 * rather than shortening the chain, so the levels above stay
		 * addressable for a later sampler that wants them. Negative
		 * and enormous values are the GL defaults for "no clamp". */
		if (st->max_lod >= 0.0f &&
		    st->max_lod < (float)(v->nlevels - 1u)) {
			d.max_level = (uint32_t)st->max_lod;
			d.max_level_set = 1u;
		}
	} else if (v->cube && v->nlevels > 1) {
		/* A cube that has levels in memory but is sampled without a
		 * mipmap filter must still be described as mipmapped, clamped
		 * to level zero. The vendor does exactly this and avoids the
		 * not-mipmapped code for that case; saturating the field on a
		 * mipmapped cube is the shape it steps around. */
		d.nlevels = 2u;
		d.max_level = 0u;
		d.max_level_set = 1u;
		d.mipfilter = 0u;
	}
	/* A linear chain - the STRIDE type, which is every non-power-of-two
	 * texture - samples half a level nearer than asked: the vendor adds
	 * a -0.5 LOD adjust to any NPOT texture whose minification filter
	 * mipmaps (opengles2/texmgmt.c:3420-3426, (-0.5 - DADJUST_MIN) * 8),
	 * on top of the sampler's own bias. A twiddled chain gets none. */
	d.lod_bias = xpsb_lod_bias_code(d.nlevels > 1 && !d.twiddled ?
					st->lod_bias - 0.5f : st->lod_bias);
	d.aniso = sgx_aniso_code(st->max_anisotropy);

	/* The captured mode, not the blob's: it is the word the working stream
	 * carries. */
	if (xpsb_tex_state_mode(w0, w1, &d, XPSB_TEXCTL_CAPTURE))
		return SGX_SAMPLER_BAD_FORMAT;
	return SGX_SAMPLER_OK;
}
