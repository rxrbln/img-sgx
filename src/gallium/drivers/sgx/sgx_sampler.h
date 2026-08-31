/* Sampler views and sampler state: binding a texture to a unit.
 *
 * The two hardware words a texture unit needs are built by
 * xpsb_tex_state_mode() in tools/xpsb-open, which is reverse engineered and
 * exercised on hardware. This file is not a second implementation of that -
 * it is the driver-side question of which textures are bound where, what a
 * Gallium sampler state means in the hardware's terms, and what has to be
 * refused because the descriptor cannot express it.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SGX_SAMPLER_H_
#define _SGX_SAMPLER_H_

#include <stdint.h>

#include "sgx_screen.h"

/* Only one sampled unit can actually be submitted - see the note on
 * xpsb_frame_set_ntex(). More can be described, which is how the tables were
 * checked, so the limit is on submitting rather than on binding. */
#define SGX_MAX_SAMPLERS	8
/* What the frame can actually carry. Not a hardware limit: the part has eight
 * units and the vendor's own compiler fills a format record for each, in a
 * loop over eight guarded by the fragment program's sampler-used mask
 * (gl-re/textures.md section 2.2).
 *
 * What bounds it here is the primary PDS data segment. It holds a descriptor
 * triple per issue - control and format at bank 0 dwords 2 + 2i and 3 + 2i,
 * address at bank 1 dword 2 + 2i - and bank 0 is eight dwords, so the fourth
 * issue's control word would land in bank 1. XPSB_MAX_TEX says the same 3.
 * Going past it needs a larger data segment and a primary program generated to
 * issue that many DOUTTs; see work/q3-opengl2/, which needs seven. */
#define SGX_MAX_TEX_UNITS	3
#define SGX_MAX_SUBMITTABLE_SAMPLERS	1

/* pipe_sampler_state, reduced to what the hardware has a field for. */
/* The unit's address modes, named as the DDK names them
 * (EURASIA_PDS_DOUTT0_ADDRMODE_*). Its own numbering is 0 REPEAT, 1 FLIP,
 * 2 CLAMP, 3 FLIPCLAMP, 4-6 the border-map forms, 7 OGLCLAMP; this enum is
 * the driver's own and xpsb_tex_state_mode() maps it.
 *
 * The two border modes are absent deliberately: a border colour on this part
 * is not a register but a border map laid out in front of the texture in
 * memory, in the texture's own format, at the offsets the DDK's
 * EURASIA_TAG_BORDERMAP_* table gives. Nothing in the vendor stack ever
 * builds one, so GL_CLAMP_TO_BORDER stays unimplemented rather than being
 * mapped to something that silently is not it. */
enum sgx_wrap {
	SGX_WRAP_REPEAT = 0,
	SGX_WRAP_CLAMP_TO_EDGE,
	SGX_WRAP_MIRROR_REPEAT,
	/* Legacy GL_CLAMP: clamps to the edge of the border, which without a
	 * border map is a half-texel differently placed than clamp-to-edge.
	 * The hardware has it outright - it is the mode Xpsb.so's own
	 * clampGL symbol selects. */
	SGX_WRAP_CLAMP,
	/* GL_MIRROR_CLAMP_TO_EDGE. */
	SGX_WRAP_MIRROR_CLAMP
};

enum sgx_filter {
	SGX_FILTER_NEAREST = 0,
	SGX_FILTER_LINEAR
};

/* How the two levels either side of the computed LOD are combined. NONE is
 * not a filter but the absence of a chain: it makes the descriptor say "not
 * mipmapped" however many levels the texture happens to carry. */
enum sgx_mipfilter {
	SGX_MIPFILTER_NONE = 0,
	SGX_MIPFILTER_NEAREST,
	SGX_MIPFILTER_LINEAR
};

struct sgx_sampler_state {
	enum sgx_wrap wrap_s, wrap_t;
	enum sgx_filter min_filter, mag_filter;
	enum sgx_mipfilter mip_filter;
	/* GL_TEXTURE_LOD_BIAS, in levels. The unit has a six-bit adjust for
	 * it - see xpsb_lod_bias_code() - so the range is what
	 * PIPE_CAP_MAX_TEXTURE_LOD_BIAS reports rather than unbounded. */
	float lod_bias;
	/* GL_TEXTURE_MAX_LOD as a level index. There is no minimum-LOD field
	 * on this part (the DDK gates one behind SGX_FEATURE_TAG_MINLOD, which
	 * is a later core), so min_lod cannot be honoured and the caller's is
	 * not carried here at all. */
	float max_lod;
	/* GL_TEXTURE_MAX_ANISOTROPY_EXT, as the caller asked for it. Rounded
	 * down to a ratio the unit has by sgx_aniso_code(). */
	float max_anisotropy;
};

/* The anisotropic ratio field's encoding: 0 none, 1 2x, 2 4x, 3 8x, 4 16x.
 * A ratio the hardware does not have rounds down, which is what GL asks an
 * implementation to do with a value between two it supports. */
#define SGX_MAX_ANISOTROPY	16.0f
uint32_t sgx_aniso_code(float max_anisotropy);

/* pipe_sampler_view: the texture itself. */
struct sgx_sampler_view {
	uint32_t gpu_va;
	uint32_t width, height, stride;
	enum sgx_format format;
	/* The chain the view exposes. The hardware has no first-level field -
	 * gl-re/textures.md section 3.1 - so a view that does not start at
	 * level 0 has to point gpu_va at its own base level instead. */
	uint32_t nlevels;
	uint32_t twiddled;
	/* A cube map: six faces in one object, which the unit reaches from
	 * this one address. The faces must be square and a power of two -
	 * their size is described as log2 - and the layout is the resource
	 * layer's sgx_resource_create_cube(). */
	uint32_t cube;
};

enum sgx_sampler_status {
	SGX_SAMPLER_OK = 0,
	SGX_SAMPLER_BAD_UNIT,
	SGX_SAMPLER_BAD_FORMAT,		/* not samplable on this hardware */
	SGX_SAMPLER_BAD_SIZE,
	SGX_SAMPLER_BAD_STRIDE,		/* not bpp * align(width, 32) */
	SGX_SAMPLER_UNBOUND		/* no view on that unit */
};

const char *sgx_sampler_status_name(enum sgx_sampler_status st);

/* Validate a view against what the hardware can address. Called before the
 * words are built, because xpsb_tex_state() reports a bad surface the same way
 * whatever is wrong with it. */
enum sgx_sampler_status sgx_sampler_view_check(const struct sgx_sampler_view *v);

/* Build the two texture-unit words for a view and a sampler state. */
enum sgx_sampler_status sgx_sampler_words(const struct sgx_sampler_view *v,
					  const struct sgx_sampler_state *st,
					  uint32_t *w0, uint32_t *w1);

#endif
