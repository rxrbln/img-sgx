/* Resources and transfers: allocating a texture or a render target, and
 * getting CPU access to it.
 *
 * The interesting part is not the allocation, it is the layout. The surface
 * descriptor carries a width and a format, not a pitch, so the hardware works
 * out where each row starts - which means a driver does not get to choose the
 * stride. A resource whose rows are packed tightly is read as though they were
 * padded, so the padding is a property of the resource and is computed here,
 * once, rather than assumed at each use.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SGX_RESOURCE_H_
#define _SGX_RESOURCE_H_

#include <stdint.h>

#include "sgx_screen.h"
#include "sgx_winsys.h"

/* pipe_resource::bind, the subset that changes the layout or the placement. */
#define SGX_BIND_SAMPLER_VIEW	(1u << 0)
#define SGX_BIND_RENDER_TARGET	(1u << 1)
#define SGX_BIND_VERTEX_BUFFER	(1u << 2)
#define SGX_BIND_INDEX_BUFFER	(1u << 3)
/* The depth buffer. It has no entry in the format table - the frame owns it
 * and never describes it with a surface descriptor - so it is laid out here by
 * what the hardware writes rather than by a pixel format: four bytes a pixel,
 * the same row padding as a render target, and the same rows of slack. */
#define SGX_BIND_DEPTH_STENCIL	(1u << 4)
/* The display engine will scan this out. It changes which kind of object the
 * kernel allocates, not just where it goes: only gma500's own GEM objects
 * carry the GTT resource the display pins, so this cannot be decided after
 * the fact. */
#define SGX_BIND_SCANOUT	(1u << 5)

/* The largest object worth allowing. The surface window is 128 MiB and the
 * parameter window 254 MiB, so nothing legitimate approaches this; it exists so
 * that a size computation cannot wrap. */
#define SGX_RESOURCE_MAX_BYTES	0x08000000u

/* 2048 is the largest texture, so twelve levels reach 1x1; one more so a
 * loop that writes level nlevels has somewhere to stop. */
#define SGX_MAX_LEVELS		13

struct sgx_resource_level {
	uint32_t offset;		/* bytes from the start of the object */
	uint32_t width, height;
	uint32_t depth;			/* slices; 1 for a 2D level */
	uint32_t stride;		/* 0 for a twiddled level, which has no
					 * pitch at all */
};

/* A cube map's six faces, in the order GL numbers them: +X -X +Y -Y +Z -Z.
 * The hardware takes one base address for the whole texture and finds a face
 * by multiplying this index by the face stride, so the order is the layout. */
#define SGX_CUBE_FACES		6u
/* Faces of a mipmapped cube start on a 2048-byte boundary - the DDK's
 * EURASIA_TAG_CUBEMAP_FACE_ALIGN - unless the top level is small enough not to
 * need it. The threshold is per format: sixteen texels at one byte a texel,
 * eight at two or four. An unmipmapped cube is packed with no alignment. */
#define SGX_CUBE_FACE_ALIGN	2048u
#define SGX_CUBE_NO_ALIGN_8BPP	16u
#define SGX_CUBE_NO_ALIGN_WIDE	8u

struct sgx_resource {
	struct sgx_bo bo;
	enum sgx_format format;		/* SGX_FMT_NONE for a plain buffer */
	uint32_t width, height;
	/* Samples a pixel: 1, or 4 for the part's 2x2 mode. Only a depth
	 * surface grows with it - the pixel back end downscales colour on
	 * store, so a multisampled colour target is the same memory a single
	 * sampled one is. */
	uint32_t samples;
	uint32_t stride;		/* bytes per row, as the hardware reads */
	uint32_t size;
	uint32_t nlevels;		/* 1 unless there is a mip chain */
	uint32_t twiddled;
	/* Six for a cube map, zero for everything else - not one, so that
	 * "is this a cube" is the field itself rather than a comparison. */
	uint32_t nfaces;
	/* Bytes from one face's level 0 to the next. Zero unless nfaces. */
	uint32_t face_stride;
	/* Slices of a volume, zero for everything else, in the 3D twiddle
	 * order twiddle3 (enum xpsb_twiddle3) - which order the unit walks is
	 * not in the DDK, so it is a switch until the hardware has said. */
	uint32_t depth;
	uint32_t twiddle3;
	/* Bytes of border map ahead of level 0 - the texels the border modes
	 * read - and the colour it currently holds. Zero for none. */
	uint32_t border_map;
	/* Bytes of guard either side of the map. The unit displaces its whole
	 * fetch when a border mode is selected - measured - and the guard is
	 * what that displacement lands in instead of in another object: a
	 * multiple of the map's size, sgx_border_guard_mult(), so that a
	 * displacement of more than one map is still inside this one. */
	uint32_t border_guard;
	float border_rgba[4];
	int border_filled;
	/* A format wider than the unit fetches in one go is stored as
	 * several planes - the DDK's chunks - each a whole texture of the
	 * plane's own format at chunk_size bytes from the last, and sampled
	 * separately (sgx535pixfmts.h: RGBA32F is four F32 chunks). One for
	 * everything else. format names the plane's format; the CPU sees
	 * the texel interleaved, through the staging copy. */
	uint32_t nchunks;
	uint32_t chunk_size;
	struct sgx_resource_level level[SGX_MAX_LEVELS];
	/* A twiddled level cannot be written a row at a time, so the CPU gets
	 * a linear staging copy and the swizzle happens on unmap. */
	/* A cached copy of a buffer's contents, for the CPU to read.
	 *
	 * The object itself is mapped write-combining, and a CPU read from
	 * write-combining memory is an order of magnitude slower than a cached
	 * one. The hardware transform path reads the caller's vertex data once
	 * per triangle corner per attribute - tens of thousands of small
	 * scattered reads a frame - and that was over half the process's CPU
	 * time on a scene bound by it. One bulk sequential read into this
	 * serves them all. Refreshed when the object is written. */
	void *shadow;
	uint32_t shadow_size;
	int shadow_stale;
	void *stage;
	uint32_t stage_size;
	uint32_t stage_level;
	uint32_t stage_face;
	int stage_dirty;
	/* The staging copy already holds this face and level untwiddled, so a
	 * reader can have it as it stands. Cleared whenever anything writes
	 * the resource. Without it a texture sampled on the CPU - a vertex
	 * texture fetch is the only way that happens - was untwiddled whole
	 * on every draw and twiddled whole back again on the unmap. */
	int stage_valid;
	unsigned bind;
	int bound;			/* it has a GPU address */
	/* The object came from somewhere else - a display server's scanout
	 * buffer, say - so this resource may unbind it but must not close the
	 * handle, which belongs to whoever made it. */
	int foreign;
	void *map;
	unsigned map_count;		/* nesting, so unmap matches map */
};

enum sgx_resource_status {
	SGX_RESOURCE_OK = 0,
	SGX_RESOURCE_BAD_FORMAT,
	SGX_RESOURCE_BAD_SIZE,
	SGX_RESOURCE_BAD_BIND,		/* the format cannot serve that use */
	SGX_RESOURCE_NOMEM,
	SGX_RESOURCE_NOT_MAPPED
};

const char *sgx_resource_status_name(enum sgx_resource_status st);

/* The stride the hardware will read for this width and format, which is not
 * negotiable. Zero for a format with no fixed pixel size. */
uint32_t sgx_resource_stride(enum sgx_format fmt, uint32_t width);
/* Bytes a depth surface of this size needs at a sample count (1 or 4); zero
 * for a count the part cannot reach. The colour target does not grow with the
 * sample count - the part downscales it on store - and depth does. */
uint32_t sgx_resource_depth_bytes(uint32_t w, uint32_t h, unsigned samples);

/* Create a 2D resource. Buffers - no format, height 1 - are allowed and are
 * laid out linearly, because nothing reads them through a surface descriptor. */
/* The multisampled form. samples is 1 or 4; anything else is refused. */
/* A depth surface with a mip chain: each level the padded surface one level
 * gets, page aligned, so a frame renders into a level at its offset. */
enum sgx_resource_status
sgx_resource_create_depth_levels(struct sgx_resource *r, struct sgx_winsys *ws,
				 uint32_t w, uint32_t h, unsigned bind,
				 uint32_t nlevels);
enum sgx_resource_status
sgx_resource_create_ms(struct sgx_resource *r, struct sgx_winsys *ws,
		       enum sgx_format fmt, uint32_t w, uint32_t h,
		       unsigned bind, unsigned samples);

enum sgx_resource_status
sgx_resource_create(struct sgx_resource *r, struct sgx_winsys *ws,
		    enum sgx_format fmt, uint32_t w, uint32_t h, unsigned bind);

/* A texture with a mip chain, and optionally in the twiddled layout. The
 * hardware derives every level's address from the base address and the top
 * level's size alone, so the layout here is not a free choice - it is the
 * vendor's, sgx_resource_level_texels(). nlevels 0 or 1 is a single level. */
enum sgx_resource_status
sgx_resource_create_tex(struct sgx_resource *r, struct sgx_winsys *ws,
			enum sgx_format fmt, uint32_t w, uint32_t h,
			unsigned bind, uint32_t nlevels, int twiddled);

/* The same, stored as nchunks planes of fmt. A block-compressed format
 * (ETC1) is twiddled whatever is asked: it has no linear form. */
enum sgx_resource_status
sgx_resource_create_planes(struct sgx_resource *r, struct sgx_winsys *ws,
			   enum sgx_format fmt, uint32_t w, uint32_t h,
			   unsigned bind, uint32_t nlevels, int twiddled,
			   uint32_t nchunks);

/* Bytes a texel of the whole resource takes as the CPU sees it: every
 * plane's, or a block's for a block format. */
unsigned sgx_resource_texel_bytes(const struct sgx_resource *r);

/* The same, for a cube map: six faces of the given chain in one object, laid
 * out face-major at the stride the texture unit assumes. Square and power of
 * two, which is what the unit's log2 size fields can describe. */
enum sgx_resource_status
sgx_resource_create_cube(struct sgx_resource *r, struct sgx_winsys *ws,
			 enum sgx_format fmt, uint32_t size,
			 unsigned bind, uint32_t nlevels);

/* A volume: depth slices of every level in one object, twiddled in all
 * three axes, which is what the unit's 3D texture type describes (every
 * axis a log2, so a power of two throughout). The chain halves every axis
 * to a floor of one. */
enum sgx_resource_status
sgx_resource_create_3d(struct sgx_resource *r, struct sgx_winsys *ws,
		       enum sgx_format fmt, uint32_t w, uint32_t h, uint32_t d,
		       unsigned bind, uint32_t nlevels);

/* Both again for a texel in planes (sgx_format_chunks()): each plane holds
 * the whole chain. */
enum sgx_resource_status
sgx_resource_create_cube_planes(struct sgx_resource *r,
				struct sgx_winsys *ws, enum sgx_format fmt,
				uint32_t size, unsigned bind,
				uint32_t nlevels, uint32_t nchunks);
enum sgx_resource_status
sgx_resource_create_3d_planes(struct sgx_resource *r, struct sgx_winsys *ws,
			      enum sgx_format fmt, uint32_t w, uint32_t h,
			      uint32_t d, unsigned bind, uint32_t nlevels,
			      uint32_t nchunks);

/* Where a face's level begins, in bytes from the object's start. */
uint32_t sgx_resource_face_offset(const struct sgx_resource *r,
				  uint32_t face, uint32_t level);

/* What GL_CLAMP_TO_BORDER is given on this part, from SGX_BORDER:
 *
 *   unset, 0	clamp to edge, reported as an approximation - the default
 *   fixed	CLAMPBDR (5) on a texture with no map. Measured 2026-09-03:
 *		the part returns no frame at all for it. Kept as the probe
 *		that said so
 *   1		CLAMPBDRMEM (6), the map's base as the texture address
 *   2		CLAMPBDRMEM (6), the texels' address
 *   bdr1	CLAMPBDR (5) with a map, the map's base as the address
 *   bdr2	CLAMPBDR (5) with a map, the texels' address
 *
 * Settled on the part, 2026-09-03, and the answer is that none of these is a
 * border. A border mode displaces the address the unit reads by the DDK's
 * face offset for the texture's size, 48 + 8n texels, at every size tried -
 * so 1 is the arrangement it wants and it renders the texture correctly with
 * level 0 laid at that offset. It then clamps to the edge: a ruled texture
 * reads back column 0 of the sample's own row outside itself, and nothing is
 * fetched from the map. The default stays the approximation, nothing is laid
 * out for it, and these values remain as the probes that measured it -
 * work/fix-border/README.md. */
enum sgx_border_policy {
	SGX_BORDER_EDGE,
	SGX_BORDER_FIXED,
	/* Everything from here lays a map out. */
	SGX_BORDER_MAP_BASE,
	SGX_BORDER_MAP_TEXELS,
	SGX_BORDER_BDR_BASE,
	SGX_BORDER_BDR_TEXELS
};
enum sgx_border_policy sgx_border_policy(void);

/* Whether a square, twiddled, sampled texture is laid out with a border map
 * in front of it: only the two map policies. CLAMPBDR reads no map, so
 * SGX_BORDER=fixed leaves every texture's layout alone - which is what makes
 * it the cheap experiment. */
int sgx_resource_border_maps(void);
/* The guard is a ruler, not a colour: every texel in it encodes where in the
 * object it sits, so a probe that reads one gives the displacement and its
 * sign rather than only "not the texture". Red is the low byte of the
 * 64-byte block index from the object's start, green the high byte, and blue
 * says which side - 0x20 below the map, 0xe0 above the chain. Neither blue
 * is any landmark colour's, so the decode cannot be confused with the
 * texture, the border, or the clear. */
#define SGX_BORDER_GUARD_BLOCK	64u
#define SGX_BORDER_GUARD_LOW_B	32u
#define SGX_BORDER_GUARD_HIGH_B	224u
/* The map's own ruler, SGX_BORDER_RULER. A flat border colour says a probe
 * read the map; a ruler says which byte of it - and, with the texture ruled
 * too, tells "the unit clamped to the edge" apart from "the unit read a
 * border face that lands inside the texture", which one colour each cannot.
 * Off by default: the map holds the border colour, which is what it is for. */
#define SGX_BORDER_MAP_B	96u
int sgx_border_ruler(void);

/* How many map-sizes of guard go either side, from SGX_BORDER_GUARD. None by
 * default: the guard is a probe's scaffolding and a texture that ships must
 * not carry map-sizes of ruler around. Set it - four is what measured the
 * displacement - for any run that puts a new address in front of the unit,
 * because without it a wrong one is an MMU fault rather than a colour. Zero
 * to sixty-four. */
unsigned sgx_border_guard_mult(void);
/* The 3D twiddle order volumes are laid out in: SGX_3D_LAYOUT=slices for
 * the per-slice form, the three-axis interleave otherwise. */
enum xpsb_twiddle3 sgx_resource_twiddle3_order(void);
/* Fill the border map with one colour, in the resource's own format, and the
 * guard either side of it with SGX_BORDER_GUARD_RGBA so that a read from the
 * end of the map the unit was not handed is a colour and not a fault. A
 * no-op when the map already holds that colour. */
enum sgx_resource_status
sgx_resource_fill_border(struct sgx_resource *r, struct sgx_winsys *ws,
			 const float rgba[4]);

/* Map one level of one face. For a twiddled resource this hands back linear
 * staging that sgx_resource_unmap_level() swizzles into place - one level at
 * a time, so a second map before the unmap would alias the first. Face is 0
 * for anything but a cube. A volume's staging is the whole level, slices at
 * stride * level height. */
enum sgx_resource_status
sgx_resource_map_face_level(struct sgx_resource *r, struct sgx_winsys *ws,
			    uint32_t face, uint32_t level, void **out,
			    uint32_t *stride);
enum sgx_resource_status
sgx_resource_map_level(struct sgx_resource *r, struct sgx_winsys *ws,
		       uint32_t level, void **out, uint32_t *stride);
/* As above, for a caller that only reads: the staging copy is kept rather than
 * twiddled back, and a second map of the same level does no work at all. */
enum sgx_resource_status
sgx_resource_map_level_ro(struct sgx_resource *r, struct sgx_winsys *ws,
			  uint32_t level, void **out, uint32_t *stride);
enum sgx_resource_status
sgx_resource_unmap_level(struct sgx_resource *r);

/* The texel offset of a level from the start of its face, by the vendor's
 * rule for the layout - GetMipMapOffset for a twiddled chain,
 * GetNPOTMipMapOffset's STRIDE case for a linear one. Level nlevels is the
 * texel count of the whole chain. */
uint32_t sgx_resource_level_texels(uint32_t w0, uint32_t h0, int twiddled,
				   uint32_t level);

/* Whether a size can be twiddled at all: both dimensions a power of two. */
/* Diagnostic over-allocation for sampled textures, in rows of the top
 * level's stride; SGX_TEX_SLACK_ROWS, zero by default. */
unsigned sgx_resource_slack_rows(void);

int sgx_resource_can_twiddle(uint32_t w, uint32_t h);

/* Lay the resource out linearly, keeping its contents. A resource that is
 * rendered into cannot stay twiddled: the raster pass writes linearly. Call it
 * the first time one is attached as a colour target. */
enum sgx_resource_status
sgx_resource_make_linear(struct sgx_resource *r, struct sgx_winsys *ws);

void sgx_resource_destroy(struct sgx_resource *r, struct sgx_winsys *ws);

/* pipe_context::buffer_map. Nested maps are counted so an unmap does not pull
 * the mapping out from under another user. */
enum sgx_resource_status
sgx_resource_map(struct sgx_resource *r, struct sgx_winsys *ws, void **out);
/* The same, but without draining the part first. Only for a caller that has
 * promised the memory is not what the part is reading - PIPE_MAP_UNSYNCHRONIZED
 * - because the wait here is what keeps every upload of a client array behind
 * the previous frame's render. */
enum sgx_resource_status
sgx_resource_map_nowait(struct sgx_resource *r, struct sgx_winsys *ws,
			void **out, int nowait);
enum sgx_resource_status
sgx_resource_unmap(struct sgx_resource *r);

/* Which address window a resource belongs in, from what it is bound as. */
int sgx_resource_window(unsigned bind);

#endif
