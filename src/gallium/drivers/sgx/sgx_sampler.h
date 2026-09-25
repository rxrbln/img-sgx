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
 * What bounded it here was the primary PDS data segment: the captured slot
 * holds sixteen dwords, and a descriptor triple per issue - control and format
 * at bank 0 dwords 2 + 2i and 3 + 2i, address at bank 1 dword 2 + 2i - runs
 * past that at the fourth. A list too wide for that slot is built in the spare
 * block above the video constants now, which takes eight, and every slot is
 * addressed rather than stepped, so the fourth no longer lands on the first.
 * The frame still binds two units at fixed addresses; the rest are carried by
 * each record's own PDS data, which names the texture's own base. */
#define SGX_MAX_TEX_UNITS	8

/* Sampler units the vertex stage may declare. The part has no vertex
 * texture unit at all - the draw module samples these on the CPU - so this
 * is bounded by what that costs rather than by the hardware. Two is what
 * glmark2's terrain wants (a displacement map and a normal map). */
#define SGX_MAX_VTX_SAMPLERS	4
#define SGX_MAX_SUBMITTABLE_SAMPLERS	1

/* pipe_sampler_state, reduced to what the hardware has a field for. */
/* The unit's address modes, named as the DDK names them
 * (EURASIA_PDS_DOUTT0_ADDRMODE_*). Its own numbering is 0 REPEAT, 1 FLIP,
 * 2 CLAMP, 3 FLIPCLAMP, 4-6 the border-map forms, 7 OGLCLAMP; this enum is
 * the driver's own and xpsb_tex_state_mode() maps it.
 *
 * A border colour on this part is not a register but a border map laid out
 * in front of the texture in memory, in the texture's own format, at the
 * offsets the DDK's EURASIA_TAG_BORDERMAP_* table gives (sgxdefs.h:5061).
 * Nothing in the vendor stack ever builds one, so the modes that read it are
 * offered only on a view that carries a map - sgx_sampler_view.border_map -
 * and refused otherwise, which the caller reports rather than approximates. */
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
	SGX_WRAP_MIRROR_CLAMP,
	/* GL_CLAMP_TO_BORDER: EURASIA_PDS_DOUTT0_ADDRMODE_CLAMPBDRMEM (6).
	 * Measured 2026-09-03: it displaces the address by the DDK's face
	 * offset and then clamps to the edge. No border texel is read, from
	 * the map or anywhere else, so this is a probe and not a mode - the
	 * driver's own clamp-to-edge is the same picture for nothing. */
	SGX_WRAP_CLAMP_TO_BORDER,
	/* CLAMPBDR (5), the form without the MEM suffix, on a texture that
	 * has no map. Measured 2026-09-03: the part renders no frame at all
	 * for it - not the draw and not even the clear - which is what code 7
	 * does too. Kept because it is the probe that produced that, and
	 * sgx_pipe.c selects it only under SGX_BORDER=fixed and says so. */
	SGX_WRAP_CLAMP_TO_BORDER_FIXED,
	/* CLAMPBDR (5) again, on a texture that does have one. Measured
	 * 2026-09-03: indistinguishable from CLAMPBDRMEM at both ends of the
	 * map - the two codes are not told apart by whether a map is there,
	 * and neither reads one. Kept because the pair is what says that. */
	SGX_WRAP_CLAMP_TO_BORDER_FIXED_MAP,
	/* REPEATBDRMEM (4): repeat, with the border map's texels at the
	 * seams. No GL wrap mode is this; it is reachable for the same
	 * experiment. */
	SGX_WRAP_REPEAT_BORDER
};

/* Whether a mode reads the border map, and so needs a view that has one. */
static inline int sgx_wrap_needs_map(enum sgx_wrap w)
{
	return w == SGX_WRAP_CLAMP_TO_BORDER || w == SGX_WRAP_REPEAT_BORDER ||
	       w == SGX_WRAP_CLAMP_TO_BORDER_FIXED_MAP;
}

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
	/* wrap_r is the slice axis of a volume - DOUTT0 SADDRMODE - and is
	 * not written for a 2D view. */
	enum sgx_wrap wrap_s, wrap_t, wrap_r;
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
	/* GL_TEXTURE_BORDER_COLOR, rgba. Not a descriptor field: it is what
	 * the view's border map is filled with when a border mode is bound -
	 * sgx_resource_fill_border() - so it is carried here for that. */
	float border_color[4];
	/* Axes (bit 0 s, 1 t, 2 r) that wrap to the border colour in the
	 * program, and of those the GL_CLAMP ones. */
	unsigned char border_axes, clamp_axes;
	/* GL_TEXTURE_COMPARE_MODE: zero for none, else the pipe comparison
	 * plus one. The unit has no comparison on this core, so the pipe
	 * bakes it into the fragment program from this. */
	unsigned compare;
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
	/* The resource holds a mip chain that this view does not describe - a
	 * linear chain without SGX_LINEAR_MIPS. The unit still minifies, so
	 * such a view has to be described as mipmapped and clamped to level
	 * zero rather than as not mipmapped; see sgx_sampler_words(). */
	uint32_t levels_undescribed;
	uint32_t twiddled;
	/* A cube map: six faces in one object, which the unit reaches from
	 * this one address. The faces must be square and a power of two -
	 * their size is described as log2 - and the layout is the resource
	 * layer's sgx_resource_create_cube(). */
	uint32_t cube;
	/* A volume: slices, a power of two, twiddled in the order
	 * sgx_resource_create_3d() chose. 0 and 1 are a 2D view. */
	uint32_t depth;
	/* Bytes of border map in front of gpu_va, zero for none. A border
	 * mode names the map's base as the texture's address -
	 * sgx_sampler_view_base() - and every other mode names gpu_va;
	 * border_base non-zero names gpu_va for a border mode as well, the
	 * other reading of "offset to the first map face". */
	uint32_t border_map, border_base;
	/* The texels are sRGB and the unit is to decode them before it
	 * filters: DOUTT0 GAMMA, bit 27 (sgxdefs.h:4344). The DDK calls the
	 * feature "gamma correction on texture reads"
	 * (sgxfeaturedefs.h:44-46), which is upstream of the filter and so
	 * the order GL asks for; set only for the formats the unit unpacks
	 * as four unsigned bytes - sgx_srgb_in_unit(). */
	uint32_t srgb;
	/* DOUTT0 CHANREPLICATE on a format the one-byte rule leaves it off
	 * for - the AL88 experiment, sgx_pipe.c. */
	uint32_t chanrep;
	/* Planes the texel is stored in and the bytes between them - the
	 * resource's chunks. One and zero for a texel stored whole. */
	uint32_t nchunks, chunk_size;
};

enum sgx_sampler_status {
	SGX_SAMPLER_OK = 0,
	SGX_SAMPLER_BAD_UNIT,
	SGX_SAMPLER_BAD_FORMAT,		/* not samplable on this hardware */
	SGX_SAMPLER_BAD_SIZE,
	SGX_SAMPLER_BAD_STRIDE,		/* not bpp * align(width, 32) */
	SGX_SAMPLER_UNBOUND,		/* no view on that unit */
	SGX_SAMPLER_NO_BORDER_MAP	/* a border mode on a view without one */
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

/* The address the descriptor's third word names for this pair: gpu_va, or
 * the border map's base in front of it when the state reads the map. Which
 * of the two the unit wants for a map is the first thing the hardware is
 * asked - SGX_BORDER=2 in sgx_pipe.c keeps gpu_va either way. */
uint32_t sgx_sampler_view_base(const struct sgx_sampler_view *v,
			       const struct sgx_sampler_state *st);
/* Whether the state selects a mode that reads the border map on any axis. */
int sgx_sampler_uses_border(const struct sgx_sampler_state *st);

#endif
