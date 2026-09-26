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
	case SGX_SAMPLER_NO_BORDER_MAP:	return "a border mode needs a border map";
	}
	return "?";
}

/* Gallium's wrap enumeration is not the hardware's. The index here is into
 * xpsb_tex_state_mode()'s addr_code[], which holds the hardware codes: 0
 * REPEAT, 2 CLAMP, 7 OGLCLAMP, 1 FLIP, 3 FLIPCLAMP, 5 CLAMPBDR,
 * 6 CLAMPBDRMEM, 4 REPEATBDRMEM. */
static uint32_t wrap_hw(enum sgx_wrap w)
{
	switch (w) {
	case SGX_WRAP_CLAMP_TO_EDGE:	return XPSB_WRAP_CLAMP;
	case SGX_WRAP_MIRROR_REPEAT:	return XPSB_WRAP_MIRROR;
	case SGX_WRAP_CLAMP:		return XPSB_WRAP_CLAMPGL;
	case SGX_WRAP_MIRROR_CLAMP:	return 4;
	case SGX_WRAP_CLAMP_TO_BORDER_FIXED:
	case SGX_WRAP_CLAMP_TO_BORDER_FIXED_MAP:
					return XPSB_WRAP_CLAMP_BORDER;
	case SGX_WRAP_CLAMP_TO_BORDER:	return XPSB_WRAP_CLAMP_BORDER_MAP;
	case SGX_WRAP_REPEAT_BORDER:	return XPSB_WRAP_REPEAT_BORDER_MAP;
	case SGX_WRAP_REPEAT:
	default:			return XPSB_WRAP_REPEAT;
	}
}

int sgx_sampler_uses_border(const struct sgx_sampler_state *st)
{
	return st && (sgx_wrap_needs_map(st->wrap_s) ||
		      sgx_wrap_needs_map(st->wrap_t) ||
		      sgx_wrap_needs_map(st->wrap_r));
}

uint32_t sgx_sampler_view_base(const struct sgx_sampler_view *v,
			       const struct sgx_sampler_state *st)
{
	if (!v)
		return 0;
	if (v->border_map && !v->border_base && sgx_sampler_uses_border(st))
		return v->gpu_va - v->border_map;
	return v->gpu_va;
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
	/* A block format has no texel size and only the twiddled form. */
	if (sgx_format_block(v->format, NULL, NULL, NULL)) {
		if (!v->twiddled)
			return SGX_SAMPLER_BAD_STRIDE;
	} else if (!bpp) {
		return SGX_SAMPLER_BAD_FORMAT;
	}
	/* A twiddled surface is addressed by log2 of its size and carries no
	 * pitch, so the rule above is not merely satisfied differently, it
	 * does not exist. Power of two is required instead. */
	if (v->twiddled) {
		if ((v->width & (v->width - 1u)) ||
		    (v->height & (v->height - 1u)))
			return SGX_SAMPLER_BAD_SIZE;
	} else if (v->stride != xpsb_linear_stride((uint32_t)v->format,
						  v->width)) {
		return SGX_SAMPLER_BAD_STRIDE;
	}
	/* A volume is described in log2 on every axis, so it is twiddled and
	 * its depth is a power of two within the same size cap. */
	if (v->depth > 1) {
		if (!v->twiddled || v->cube ||
		    (v->depth & (v->depth - 1u)) ||
		    v->depth > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE))
			return SGX_SAMPLER_BAD_SIZE;
	}
	/* The map's table is square: a map on any other shape describes
	 * texels at offsets the unit will not read from. */
	if (v->border_map &&
	    (!v->twiddled || v->cube || v->depth > 1 ||
	     v->width != v->height ||
	     v->border_map != bpp * xpsb_border_map_face_offset(v->width)))
		return SGX_SAMPLER_BAD_SIZE;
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
	/* Not approximated here: which mode replaces it, and that it has,
	 * is the caller's to say. */
	if (sgx_sampler_uses_border(st) && !v->border_map)
		return SGX_SAMPLER_NO_BORDER_MAP;

	memset(&d, 0, sizeof(d));
	d.offset = sgx_sampler_view_base(v, st);
	d.w = v->width;
	d.h = v->height;
	d.stride = v->stride;
	d.format = (uint32_t)v->format;
	d.umode = wrap_hw(st->wrap_s);
	d.vmode = wrap_hw(st->wrap_t);
	d.border_map = v->border_map ? 1u : 0u;
	d.gamma = v->srgb ? 1u : 0u;
	d.chanrep = v->chanrep ? 1u : 0u;
	d.twiddled = v->twiddled;
	/* The slice axis. A volume is one of the log2 encodings, so it is
	 * twiddled whatever the resource said - and the assignment that used
	 * to follow this block undid that. */
	if (v->depth > 1) {
		d.depth = v->depth;
		d.smode = wrap_hw(st->wrap_r);
		d.twiddled = 1u;
	}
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
	} else if ((v->cube && v->nlevels > 1) || v->levels_undescribed) {
		/* A texture that has levels in memory but is sampled without a
		 * mipmap filter must still be described as mipmapped, clamped
		 * to level zero. The vendor does exactly this and avoids the
		 * not-mipmapped code for that case; saturating the field on a
		 * mipmapped cube is the shape it steps around.
		 *
		 * The same holds for a chain this view does not describe. Left
		 * as not mipmapped the unit still worked out an LOD and
		 * fetched against it, which is what washed out every minified
		 * sample in glmark2's terrain: its bloom pass reduces 1280x720
		 * to 256x256, an LOD of about 2.3, and read past the one level
		 * it had been given. */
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
	{
		/* The unit's isotropic LOD is 0.2 to 0.5 of a level coarser
		 * than GL's on oblique surfaces and exact on aligned ones;
		 * a quarter back is the compromise. SGX_LOD_BIAS sets it. */
		static float extra = -100.0f;
		float bias = st->lod_bias;

		if (extra == -100.0f) {
			const char *e = getenv("SGX_LOD_BIAS");

			extra = e && *e ? (float)atof(e) : -0.25f;
		}
		bias += extra;
		d.lod_bias = xpsb_lod_bias_code(d.nlevels > 1 && !d.twiddled ?
						bias - 0.5f : bias);
	}
	d.aniso = sgx_aniso_code(st->max_anisotropy);

	/* The captured mode, not the blob's: it is the word the working stream
	 * carries. */
	if (xpsb_tex_state_mode(w0, w1, &d, XPSB_TEXCTL_CAPTURE))
		return SGX_SAMPLER_BAD_FORMAT;
	return SGX_SAMPLER_OK;
}
