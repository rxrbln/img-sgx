/* Resources and transfers - see sgx_resource.h.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include "sgx_resource.h"
#include "sgx_drm.h"
#include "xpsb_frame.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "sgx_context.h"		/* sgx_log() */

/* A refused allocation reaches the caller as GL_OUT_OF_MEMORY and nothing
 * else, so the size that was refused has to be reportable. */
#define sgx_dbg(...) \
	do { if (sgx_res_debug()) fprintf(sgx_log(), "sgx: " __VA_ARGS__); } \
	while (0)

/* Asked once: this sits on the map and upload paths */
static int sgx_res_debug(void)
{
	static int on = -1;

	if (on < 0)
		on = getenv("SGX_DEBUG") != NULL;
	return on;
}

const char *sgx_resource_status_name(enum sgx_resource_status st)
{
	switch (st) {
	case SGX_RESOURCE_OK:		return "ok";
	case SGX_RESOURCE_BAD_FORMAT:	return "format is not supported";
	case SGX_RESOURCE_BAD_SIZE:	return "size out of range";
	case SGX_RESOURCE_BAD_BIND:	return "format cannot serve that binding";
	case SGX_RESOURCE_NOMEM:	return "out of memory";
	case SGX_RESOURCE_NOT_MAPPED:	return "not mapped";
	}
	return "?";
}

uint32_t sgx_resource_stride(enum sgx_format fmt, uint32_t width)
{
	unsigned bpp = xpsb_format_bpp((uint32_t)fmt);

	if (!bpp || !width)
		return 0;
	/* Not a choice: the descriptor has no pitch field, so this is what the
	 * hardware will read whatever the driver allocates. One definition,
	 * shared with the two surface checks that used to carry their own
	 * copy of it. */
	return xpsb_linear_stride((uint32_t)fmt, width);
}

int sgx_resource_window(unsigned bind)
{
	/* Render targets and textures are both reached through the surface
	 * window; vertex and index data are not, and putting them there would
	 * bind them behind the wrong requestor. */
	if (bind & (SGX_BIND_SAMPLER_VIEW | SGX_BIND_RENDER_TARGET |
		    SGX_BIND_DEPTH_STENCIL | SGX_BIND_SCANOUT))
		return SGX_VM_SURFACE;
	if (bind & (SGX_BIND_VERTEX_BUFFER | SGX_BIND_INDEX_BUFFER))
		return SGX_VM_RASTGEOM;
	return -1;
}

int sgx_resource_can_twiddle(uint32_t w, uint32_t h)
{
	return w && h && !(w & (w - 1u)) && !(h & (h - 1u));
}

static uint32_t next_pow2(uint32_t v)
{
	uint32_t n = 1;

	while (n < v) n <<= 1;
	return n;
}

/* The texel offset of a level from the start of its face; asked for level
 * nlevels it is the texel count of the whole chain. Both rules are the
 * vendor's, and the hardware derives every level's address from the base and
 * the top level's size alone, so neither is a choice.
 *
 * Twiddled: GetMipMapOffset, gfx_linux_ddk opengles2/texdata.c:1740-1768.
 * Levels are packed largest first with no padding, w*h texels each, both
 * sides halved to a floor of one. The chain always runs to 1x1
 * (texmgmt.c:1741-1748) and level 0 sits at the base the descriptor names.
 *
 * Linear, the STRIDE texture type the descriptor's 0x60000000 selects:
 * GetNPOTMipMapOffset, texdata.c:1857-2015, the vendor's own layout for a
 * non-power-of-two chain (texmgmt.c:1773-1779). The top width is aligned to
 * the 32-texel stride grain first (EURASIA_TAG_STRIDE_ALIGN1, sgxdefs.h:5039
 * for SGX_FEATURE_TEXTURE_STRIDE_GRANULARITY_32) and both sides are raised to
 * a power of two; then every level's sides are aligned to 32 again before
 * they are multiplied. The last step is what the blob's layout - the one this
 * driver had - left out: it padded only the width, so a level whose height
 * fell below 32 was placed too early and everything after it read garbage.
 * Each level is still read at the pitch of its own width, ALIGN(w,32)
 * (TranslateLevel, texdata.c:2210 and 2244-2251). */
uint32_t sgx_resource_level_texels(uint32_t w0, uint32_t h0, int twiddled,
				   uint32_t level)
{
	uint32_t u = w0, v = h0, off = 0, i;

	if (!twiddled) {
		u = next_pow2((w0 + 31u) & ~31u);
		v = next_pow2(h0);
	}
	for (i = 0; i < level; i++) {
		if (twiddled)
			off += u * v;
		else
			off += ((u + 31u) & ~31u) * ((v + 31u) & ~31u);
		u = u > 1u ? u >> 1 : 1u;
		v = v > 1u ? v >> 1 : 1u;
	}
	return off;
}

/* A volume's chain: each level w*h*d texels packed, every axis halving to a
 * floor of one - the twiddled rule above with a third axis, which is not the
 * vendor's (nothing in the vendor stack lays a volume out) but the only one
 * consistent with it. */
static uint32_t level_texels(const struct sgx_resource *r, uint32_t level)
{
	if (r->depth)
		return xpsb_twiddle3_level_offset(r->width, r->height,
						  r->depth, level);
	return sgx_resource_level_texels(r->width, r->height,
					 (int)r->twiddled, level);
}

/* One plane's texel, and one CPU texel across the planes. */
static unsigned plane_bpp(const struct sgx_resource *r)
{
	return xpsb_format_bpp((uint32_t)r->format);
}

unsigned sgx_resource_texel_bytes(const struct sgx_resource *r)
{
	unsigned bb;

	if (!r)
		return 0;
	if (sgx_format_block(r->format, NULL, NULL, &bb))
		return bb;
	return plane_bpp(r) * (r->nchunks ? r->nchunks : 1u);
}

/* Bytes of one plane ahead of a level: texels at the plane's size, or
 * blocks for a block format - a level is never smaller than one block, the
 * vendor's GetCompressedMipMapOffset (opengles2/texdata.c:1779). */
static uint32_t level_bytes_before(const struct sgx_resource *r,
				   unsigned bpp, uint32_t level)
{
	unsigned bw, bh, bb;
	uint32_t w = r->width, h = r->height, off = 0, i;

	if (!sgx_format_block(r->format, &bw, &bh, &bb))
		return bpp * level_texels(r, level);
	for (i = 0; i < level; i++) {
		off += bb * ((w + bw - 1u) / bw) * ((h + bh - 1u) / bh);
		w = w > 1u ? w >> 1 : 1u;
		h = h > 1u ? h >> 1 : 1u;
	}
	return off;
}

static int exact_log2(uint32_t v)
{
	int n = 0;

	if (!v || (v & (v - 1u)))
		return -1;
	while (v > 1u) { v >>= 1; n++; }
	return n;
}

static void layout_levels(struct sgx_resource *r, unsigned bpp)
{
	uint32_t w = r->width, h = r->height, d = r->depth ? r->depth : 1u;
	uint32_t off, i;

	for (i = 0; i < r->nlevels; i++) {
		r->level[i].width = w;
		r->level[i].height = h;
		r->level[i].depth = d;
		/* The border map, when there is one, sits ahead of level 0
		 * and the chain follows it, behind the low guard. */
		r->level[i].offset = r->border_guard + r->border_map +
				     level_bytes_before(r, bpp, i);
		/* The pitch is never a choice: the descriptor has no pitch
		 * field, so the hardware reads a level at ALIGN(width,32)
		 * whatever is allocated. A twiddled level has none. */
		r->level[i].stride = r->twiddled ? 0u :
				     xpsb_linear_stride((uint32_t)r->format, w);
		w = w > 1u ? w >> 1 : 1u;
		h = h > 1u ? h >> 1 : 1u;
		d = d > 1u ? d >> 1 : 1u;
	}
	off = r->border_guard + r->border_map +
	      level_bytes_before(r, bpp, r->nlevels);
	/* A cube map is six of that chain in one object, and the hardware
	 * finds a face by multiplying the index by a stride it is never told -
	 * so the stride has to be the one the unit assumes. The DDK aligns it
	 * to 2048 bytes, but only for a mipmapped cube whose top level is
	 * above the per-format threshold; an unmipmapped one is packed. Get
	 * this wrong and every face but the first samples from a shifted
	 * address, which reads as five wrong faces rather than as a fault. */
	if (r->nfaces) {
		uint32_t thresh = bpp == 1 ? SGX_CUBE_NO_ALIGN_8BPP :
					     SGX_CUBE_NO_ALIGN_WIDE;

		if (r->nlevels > 1 && r->width > thresh)
			off = (off + (SGX_CUBE_FACE_ALIGN - 1u)) &
			      ~(SGX_CUBE_FACE_ALIGN - 1u);
		r->face_stride = off;
		off *= r->nfaces;
	}
	/* The high guard. A texture with a map has no faces, so this lands
	 * past the whole chain either way. */
	off += r->border_guard;
	/* Diagnostic slack, in rows of the top level's stride. The hardware
	 * walks a linear chain at a stride this layout does not use, so a
	 * minified sample can compute an address past the object - see
	 * IOQUAKE3-PROFILE.md. Measuring how much slack stops the fault is
	 * what says how far past it reaches. */
	off += sgx_resource_slack_rows() * r->level[0].stride;
	/* The raster pass writes past the last row, and sgx_resource_create()
	 * gives a linear render target thirty-two rows for it. A twiddled
	 * level has no row stride to count in, so the same allowance is made
	 * here in bytes off the top level's width. Nothing renders into a
	 * twiddled surface today - it is why generate_mipmap is advertised -
	 * but a texture carrying the bind can be handed to one, and an
	 * overrun outside the object corrupts whatever follows rather than
	 * drawing wrongly. It is a rounding on the smallest textures there
	 * are. */
	if (r->bind & SGX_BIND_RENDER_TARGET)
		off += 32u * bpp * ((r->width + 31u) & ~31u);
	/* Each plane is a whole texture of its own, the next starting on a
	 * texture address boundary (EURASIA_PDS_DOUTT2_TEXADDR_ALIGNSHIFT
	 * is 2; the vendor's chunks follow one another at the chain's size,
	 * texmgmt.c:1231). */
	if (r->nchunks > 1)
		off = (off + 63u) & ~63u;
	r->chunk_size = off;
	r->size = off * (r->nchunks ? r->nchunks : 1u);
}

/* Rows of top-level stride to over-allocate a sampled texture by. Zero unless
 * SGX_TEX_SLACK_ROWS asks, so it costs nothing by default. */
unsigned sgx_resource_slack_rows(void)
{
	static int rows = -1;

	if (rows < 0) {
		const char *e = getenv("SGX_TEX_SLACK_ROWS");

		rows = e && *e ? (int)strtoul(e, NULL, 0) : 0;
		if (rows < 0)
			rows = 0;
	}
	return (unsigned)rows;
}

int sgx_border_ruler(void)
{
	const char *e = getenv("SGX_BORDER_RULER");

	return e && *e && *e != '0';
}

unsigned sgx_border_guard_mult(void)
{
	const char *e = getenv("SGX_BORDER_GUARD");
	unsigned long n = e && *e ? strtoul(e, NULL, 0) : 0ul;

	if (n > 64ul)
		n = 64ul;
	return (unsigned)n;
}

/* Not cached: the host suite sets SGX_BORDER around a case. */
enum sgx_border_policy sgx_border_policy(void)
{
	const char *e = getenv("SGX_BORDER");

	if (!e || !*e || *e == '0')
		return SGX_BORDER_EDGE;
	if (!strcmp(e, "fixed"))
		return SGX_BORDER_FIXED;
	if (!strcmp(e, "bdr1"))
		return SGX_BORDER_BDR_BASE;
	if (!strcmp(e, "bdr2"))
		return SGX_BORDER_BDR_TEXELS;
	if (*e == '2')
		return SGX_BORDER_MAP_TEXELS;
	return SGX_BORDER_MAP_BASE;
}

int sgx_resource_border_maps(void)
{
	return sgx_border_policy() >= SGX_BORDER_MAP_BASE;
}

enum xpsb_twiddle3 sgx_resource_twiddle3_order(void)
{
	static int order = -1;

	if (order < 0) {
		const char *e = getenv("SGX_3D_LAYOUT");

		order = e && !strcmp(e, "slices") ? XPSB_TWIDDLE3_SLICES
						   : XPSB_TWIDDLE3_MORTON;
	}
	return (enum xpsb_twiddle3)order;
}

/* The one allocator behind the 2D, cube and volume entry points. faces is
 * zero for an ordinary texture and six for a cube, depth zero except for a
 * volume; they have to be threaded here rather than set by the caller because
 * the descriptor is zeroed below, and a count set before the call would be
 * the first thing lost. */
static enum sgx_resource_status
create_tex_faces(struct sgx_resource *r, struct sgx_winsys *ws,
		 enum sgx_format fmt, uint32_t w, uint32_t h,
		 unsigned bind, uint32_t nlevels, int twiddled,
		 uint32_t faces, uint32_t depth, uint32_t nchunks)
{
	int window;
	unsigned bpp, need = 0, block = sgx_format_block(fmt, NULL, NULL, NULL);
	uint32_t max;

	if (!nlevels)
		nlevels = 1;
	if (!nchunks)
		nchunks = 1;
	if (!r || !ws || !w || !h)
		return SGX_RESOURCE_BAD_SIZE;
	/* A block format is twiddled at block granularity and nothing else:
	 * the descriptor has no pitch for it and the vendor never lays one
	 * out linearly (texdata.c DeTwiddleAddressETC1). */
	if (block)
		twiddled = 1;
	if (nlevels == 1 && !twiddled && !faces && !depth && nchunks == 1)
		return sgx_resource_create(r, ws, fmt, w, h, bind);
	if (twiddled && !sgx_resource_can_twiddle(w, h))
		return SGX_RESOURCE_BAD_SIZE;
	/* A volume has only the log2 encoding, in every axis. */
	if (depth && (!twiddled || faces || (depth & (depth - 1u)) ||
		      depth > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE)))
		return SGX_RESOURCE_BAD_SIZE;

	window = sgx_resource_window(bind);
	if (window < 0)
		return SGX_RESOURCE_BAD_BIND;
	if (bind & SGX_BIND_SAMPLER_VIEW)
		need |= SGX_FMT_BIND_SAMPLER;
	if (bind & SGX_BIND_RENDER_TARGET)
		need |= SGX_FMT_BIND_RENDER;
	if (!need || !sgx_format_supported(fmt, need))
		return SGX_RESOURCE_BAD_BIND;
	bpp = xpsb_format_bpp((uint32_t)fmt);
	if (!bpp && !block)
		return SGX_RESOURCE_BAD_FORMAT;
	if (w > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE) ||
	    h > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE))
		return SGX_RESOURCE_BAD_SIZE;
	/* A chain longer than the size allows would place levels the hardware
	 * never reads, and the top level index has only four bits. */
	for (max = 1; (w >> max) || (h >> max) || (depth >> max); max++)
		;
	if (nlevels > max || nlevels > SGX_MAX_LEVELS || nlevels > 15u)
		return SGX_RESOURCE_BAD_SIZE;

	memset(r, 0, sizeof(*r));
	r->format = fmt;
	r->width = w;
	r->height = h;
	r->bind = bind;
	r->stride = sgx_resource_stride(fmt, w);
	r->nlevels = nlevels;
	r->twiddled = twiddled ? 1u : 0u;
	r->nfaces = faces;
	r->depth = depth;
	r->nchunks = nchunks;
	r->twiddle3 = (uint32_t)sgx_resource_twiddle3_order();
	/* The border map is the DDK's square table, in the texture's own
	 * format, ahead of the texels; a shape it has no entry for gets none
	 * and the border modes are refused on it. */
	if (sgx_resource_border_maps() && twiddled && !faces && !depth &&
	    !block && nchunks == 1 && w == h && (bind & SGX_BIND_SAMPLER_VIEW)) {
		/* The face offset, not the table's whole extent. Handed the
		 * map's base, the unit fetches at base + OFFSET_<n>x<n> -
		 * measured 2026-09-03 at 2x2, 4x4 and 8x8, the last to the
		 * byte - so that is where level 0 has to be. Laying the whole
		 * extent in front put it 8n texels too far on, which is what
		 * every border run until now was measuring. */
		r->border_map = bpp * xpsb_border_map_face_offset(w);
		/* The unit displaces its whole fetch under a border mode, by
		 * an amount and a sign that are what is being measured. The
		 * guard is what that lands in instead of in another object -
		 * several map-sizes of it, because at exactly one the two
		 * candidate displacements land on a boundary and the run that
		 * hit that could not tell them apart. */
		r->border_guard = sgx_border_guard_mult() * r->border_map;
	}
	/* Laid out before anything is allocated, so the chain is allocated
	 * once at its real extent rather than allocated flat and grown. */
	layout_levels(r, bpp);
	if (!r->size || r->size > SGX_RESOURCE_MAX_BYTES)
		return SGX_RESOURCE_BAD_SIZE;

	if (sgx_bo_new(ws, &r->bo, r->size,
		       (bind & SGX_BIND_SCANOUT) ? SGX_BO_SCANOUT : 0)) {
		sgx_dbg("tex: %u levels of %ux%u wants %u bytes, refused\n",
			nlevels, w, h, r->size);
		memset(r, 0, sizeof(*r));
		return SGX_RESOURCE_NOMEM;
	}
	if (sgx_bo_bind(ws, &r->bo, (uint32_t)window)) {
		sgx_dbg("tex: %u bytes allocated but would not bind\n",
			r->size);
		sgx_bo_free(ws, &r->bo);
		memset(r, 0, sizeof(*r));
		return SGX_RESOURCE_NOMEM;
	}
	r->bound = 1;
	/* The layout a border run is measured against. An MMU fault names an
	 * address and nothing else, so without this line it cannot be turned
	 * into a displacement - which is what the first fault cost. */
	if (r->border_map)
		sgx_dbg("border: %ux%u at 0x%08x, guard %u, map %u, "
			"level 0 0x%08x, %u bytes\n", w, h,
			(uint32_t)r->bo.gpu_va, r->border_guard, r->border_map,
			(uint32_t)r->bo.gpu_va + r->level[0].offset, r->size);
	return SGX_RESOURCE_OK;
}

enum sgx_resource_status
sgx_resource_create_tex(struct sgx_resource *r, struct sgx_winsys *ws,
			enum sgx_format fmt, uint32_t w, uint32_t h,
			unsigned bind, uint32_t nlevels, int twiddled)
{
	return create_tex_faces(r, ws, fmt, w, h, bind, nlevels, twiddled, 0u,
				0u, 1u);
}

enum sgx_resource_status
sgx_resource_create_planes(struct sgx_resource *r, struct sgx_winsys *ws,
			   enum sgx_format fmt, uint32_t w, uint32_t h,
			   unsigned bind, uint32_t nlevels, int twiddled,
			   uint32_t nchunks)
{
	return create_tex_faces(r, ws, fmt, w, h, bind, nlevels, twiddled, 0u,
				0u, nchunks);
}

enum sgx_resource_status
sgx_resource_create_3d_planes(struct sgx_resource *r, struct sgx_winsys *ws,
			      enum sgx_format fmt, uint32_t w, uint32_t h,
			      uint32_t d, unsigned bind, uint32_t nlevels,
			      uint32_t nchunks)
{
	if (!r || !d)
		return SGX_RESOURCE_BAD_SIZE;
	return create_tex_faces(r, ws, fmt, w, h, bind, nlevels, 1, 0u, d,
				nchunks);
}

enum sgx_resource_status
sgx_resource_create_3d(struct sgx_resource *r, struct sgx_winsys *ws,
		       enum sgx_format fmt, uint32_t w, uint32_t h, uint32_t d,
		       unsigned bind, uint32_t nlevels)
{
	return sgx_resource_create_3d_planes(r, ws, fmt, w, h, d, bind,
					     nlevels, 1u);
}

/* One side of the guard, as a ruler: each texel names the 64-byte block of
 * the object it lies in, so a probe that reads one says how far the unit's
 * fetch was displaced and in which direction. */
static void fill_guard(struct sgx_resource *r, void *p, uint32_t base,
		       uint32_t bytes, unsigned bpp, unsigned side)
{
	uint32_t i;

	for (i = 0; i + bpp <= bytes; i += bpp) {
		uint32_t blk = (base + i) / SGX_BORDER_GUARD_BLOCK;
		float rgba[4];

		rgba[0] = (float)(blk & 0xffu) / 255.0f;
		rgba[1] = (float)((blk >> 8) & 0xffu) / 255.0f;
		rgba[2] = (float)side / 255.0f;
		rgba[3] = 1.0f;
		sgx_format_pack(r->format, rgba, (unsigned char *)p + base + i);
	}
}

enum sgx_resource_status
sgx_resource_fill_border(struct sgx_resource *r, struct sgx_winsys *ws,
			 const float rgba[4])
{
	enum sgx_resource_status st;
	unsigned char texel[4];
	unsigned bpp, i;
	uint32_t hi;
	void *p = NULL;

	if (!r || !rgba)
		return SGX_RESOURCE_NOT_MAPPED;
	if (!r->border_map)
		return SGX_RESOURCE_BAD_BIND;
	if (r->border_filled && !memcmp(r->border_rgba, rgba, sizeof r->border_rgba))
		return SGX_RESOURCE_OK;
	bpp = sgx_format_pack(r->format, rgba, texel);
	if (!bpp || bpp != xpsb_format_bpp((uint32_t)r->format))
		return SGX_RESOURCE_BAD_FORMAT;
	st = sgx_resource_map(r, ws, &p);
	if (st != SGX_RESOURCE_OK)
		return st;
	fill_guard(r, p, 0u, r->border_guard, bpp, SGX_BORDER_GUARD_LOW_B);
	/* The border colour, or the map's own ruler when a run is asking
	 * where the unit takes its border from rather than what colour it
	 * is. */
	if (sgx_border_ruler())
		fill_guard(r, p, r->border_guard, r->border_map, bpp,
			   SGX_BORDER_MAP_B);
	else
		for (i = 0; i < r->border_map; i += bpp)
			memcpy((char *)p + r->border_guard + i, texel, bpp);
	hi = r->border_guard + r->border_map +
	     level_bytes_before(r, bpp, r->nlevels);
	fill_guard(r, p, hi,
		   hi + r->border_guard <= r->size ? r->border_guard :
						     r->size - hi,
		   bpp, SGX_BORDER_GUARD_HIGH_B);
	sgx_resource_unmap(r);
	memcpy(r->border_rgba, rgba, sizeof r->border_rgba);
	r->border_filled = 1;
	return SGX_RESOURCE_OK;
}

/* Six faces of one chain in one object. The unit takes a single base address
 * and finds a face by multiplying its index by a stride nothing tells it, so
 * the layout here has to be the one it assumes: face-major, each face the
 * whole mip chain, the faces of a mipmapped cube aligned to 2048 bytes.
 *
 * Twiddled, always: the cube texture type is one of the log2-size encodings,
 * which is the twiddled layout. There is no linear cube. */
enum sgx_resource_status
sgx_resource_create_cube_planes(struct sgx_resource *r,
				struct sgx_winsys *ws, enum sgx_format fmt,
				uint32_t size, unsigned bind,
				uint32_t nlevels, uint32_t nchunks)
{
	if (!r)
		return SGX_RESOURCE_BAD_SIZE;
	/* A face is described by log2 of one side, so a cube that is not
	 * square or not a power of two has no encoding at all. */
	if (!size || (size & (size - 1u)))
		return SGX_RESOURCE_BAD_SIZE;
	return create_tex_faces(r, ws, fmt, size, size, bind, nlevels, 1,
				SGX_CUBE_FACES, 0u, nchunks);
}

enum sgx_resource_status
sgx_resource_create_cube(struct sgx_resource *r, struct sgx_winsys *ws,
			 enum sgx_format fmt, uint32_t size,
			 unsigned bind, uint32_t nlevels)
{
	return sgx_resource_create_cube_planes(r, ws, fmt, size, bind,
					       nlevels, 1u);
}

uint32_t sgx_resource_face_offset(const struct sgx_resource *r,
				  uint32_t face, uint32_t level)
{
	uint32_t at;

	if (!r || level >= (r->nlevels ? r->nlevels : 1u))
		return 0;
	at = r->nlevels ? r->level[level].offset : 0u;
	if (r->nfaces && face < r->nfaces)
		at += face * r->face_stride;
	return at;
}

/* Whether the CPU sees a level through a linear staging copy: a twiddled
 * level cannot be written a row at a time, a plane-stored texel is not
 * contiguous, and a block format is both. */
static int needs_stage(const struct sgx_resource *r)
{
	return r->twiddled || r->nchunks > 1 ||
	       sgx_format_block(r->format, NULL, NULL, NULL);
}

/* The planes and blocks take the copy below, a volume's planes too; a plain
 * volume and a plain twiddled 2D level keep the twiddle helpers. */
static int stage_by_copy(const struct sgx_resource *r)
{
	return r->nchunks > 1 ||
	       (!r->depth && sgx_format_block(r->format, NULL, NULL, NULL));
}

/* The staging copy's row, in bytes: texels interleaved across the planes,
 * or a row of blocks. */
static uint32_t stage_stride(const struct sgx_resource *r, uint32_t w)
{
	unsigned bw, bb;

	if (sgx_format_block(r->format, &bw, NULL, &bb))
		return bb * ((w + bw - 1u) / bw);
	return sgx_resource_texel_bytes(r) * w;
}

static uint32_t stage_bytes(const struct sgx_resource *r, uint32_t w,
			    uint32_t h)
{
	unsigned bh;

	if (sgx_format_block(r->format, NULL, &bh, NULL))
		h = (h + bh - 1u) / bh;
	return stage_stride(r, w) * h;
}

/* Move one face's level between the object and the staging copy: plane by
 * plane, texel by texel, through the twiddle when the level is twiddled. A
 * block format moves blocks over the block grid, and each block's two dwords
 * go out byte-reversed - the vendor's CopyTextureETC1 (opengles2/tex.c:558,
 * "HW byte ordering is other-endian"). */
static void stage_copy(struct sgx_resource *r, void *obj, uint32_t face,
		       uint32_t level, int to_object)
{
	const struct sgx_resource_level *lv = &r->level[level];
	unsigned bw, bh, bb, bpp = plane_bpp(r);
	unsigned nch = r->nchunks ? r->nchunks : 1u, unit;
	uint32_t w = lv->width, h = lv->height, x, y, z, k, sstride;
	uint32_t d = r->depth && lv->depth ? lv->depth : 1u;
	int lw, lh, ld, block = sgx_format_block(r->format, &bw, &bh, &bb) != 0;
	unsigned char *plane = (unsigned char *)obj +
			       sgx_resource_face_offset(r, face, level);
	unsigned char *st = r->stage;

	sstride = stage_stride(r, w);
	if (block) {
		w = (w + bw - 1u) / bw;
		h = (h + bh - 1u) / bh;
		unit = bb;
		nch = 1;
	} else {
		unit = bpp;
	}
	lw = exact_log2(w);
	lh = exact_log2(h);
	ld = exact_log2(d);
	/* A volume is always twiddled in three axes, and only a power of two
	 * is laid out at all - the same limit as xpsb_untwiddle3_level(). */
	if (r->depth && (lw < 0 || lh < 0 || ld < 0))
		return;
	for (k = 0; k < nch; k++, plane += r->chunk_size) {
		for (z = 0; z < d; z++)
		for (y = 0; y < h; y++) {
			for (x = 0; x < w; x++) {
				unsigned char *a, *b = st +
					((size_t)z * h + y) * sstride +
					(size_t)x * (block ? unit : bpp * nch) +
					(block ? 0u : k * bpp);

				if (r->depth)
					a = plane + (size_t)unit *
					    xpsb_twiddle3_index(x, y, z,
						(uint32_t)lw, (uint32_t)lh,
						(uint32_t)ld,
						(enum xpsb_twiddle3)r->twiddle3);
				else if (r->twiddled && lw >= 0 && lh >= 0)
					a = plane + (size_t)unit *
					    xpsb_twiddle_index(x, y, (uint32_t)lw,
							       (uint32_t)lh);
				else
					a = plane + (size_t)y * lv->stride +
					    (size_t)x * unit;
				if (block) {
					unsigned i;

					for (i = 0; i < unit; i++) {
						unsigned j = (i & ~3u) |
							     (3u - (i & 3u));

						if (to_object)
							a[j] = b[i];
						else
							b[i] = a[j];
					}
				} else if (to_object) {
					memcpy(a, b, unit);
				} else {
					memcpy(b, a, unit);
				}
			}
		}
	}
}

static enum sgx_resource_status
sgx_resource_map_face_level_mode(struct sgx_resource *r, struct sgx_winsys *ws,
				 uint32_t face, uint32_t level, void **out,
				 uint32_t *stride, int ro)
{
	enum sgx_resource_status st;
	unsigned bpp;
	uint32_t at;
	void *p = NULL;

	if (!r || !out || level >= (r->nlevels ? r->nlevels : 1u))
		return SGX_RESOURCE_NOT_MAPPED;
	if (face >= (r->nfaces ? r->nfaces : 1u))
		return SGX_RESOURCE_NOT_MAPPED;
	/* A reader whose staging copy is already good needs nothing from the
	 * object itself, and must not ask for it: sgx_resource_map() waits for
	 * the part to go idle, so mapping a vertex texture once per draw - the
	 * draw module does exactly that - serialised the CPU against the GPU
	 * for the whole scene. That wait is what ioread32 and delay_tsc were
	 * doing at the top of terrain's profile. */
	if (ro && r->nlevels && needs_stage(r) && r->stage && r->stage_valid &&
	    r->stage_level == level && r->stage_face == face) {
		unsigned b = xpsb_format_bpp((uint32_t)r->format);

		if (stride) *stride = stage_by_copy(r) ?
				      stage_stride(r, r->level[level].width) :
				      b * r->level[level].width;
		*out = r->stage;
		return SGX_RESOURCE_OK;
	}
	st = sgx_resource_map(r, ws, &p);
	if (st != SGX_RESOURCE_OK)
		return st;
	if (!r->nlevels) {
		if (stride) *stride = r->stride;
		*out = p;
		return SGX_RESOURCE_OK;
	}
	at = sgx_resource_face_offset(r, face, level);
	if (!needs_stage(r)) {
		if (stride) *stride = r->level[level].stride;
		*out = (char *)p + at;
		return SGX_RESOURCE_OK;
	}

	bpp = xpsb_format_bpp((uint32_t)r->format);
	{
		uint32_t need = bpp * r->width * r->height * r->level[0].depth;
		uint32_t need2 = stage_bytes(r, r->width, r->height) *
				 (r->depth ? r->level[0].depth : 1u);

		if (need2 > need)
			need = need2;
		if (r->stage_size < need) {
			free(r->stage);
			r->stage_size = need;
			r->stage = NULL;
		}
	}
	if (!r->stage) {
		r->stage = malloc(r->stage_size);
		if (!r->stage) {
			r->stage_size = 0;
			sgx_resource_unmap(r);
			return SGX_RESOURCE_NOMEM;
		}
	}
	/* Already untwiddled, and nothing has written the resource since, so
	 * it can be handed over as it stands - which is the whole of what
	 * makes a vertex texture fetch affordable, since the draw module maps
	 * its textures once per draw. */
	if (r->stage_valid && r->stage_level == level &&
	    r->stage_face == face) {
		if (!ro)
			r->stage_dirty = 1;
		if (stride) *stride = stage_by_copy(r) ?
				      stage_stride(r, r->level[level].width) :
				      bpp * r->level[level].width;
		*out = r->stage;
		return SGX_RESOURCE_OK;
	}
	/* The staging copy starts out as what is already there. Without this a
	 * caller that writes part of a level would twiddle undefined bytes
	 * over the rest of it, and one that only reads would see nothing. */
	if (stage_by_copy(r))
		stage_copy(r, p, face, level, 0);
	else if (r->depth)
		xpsb_untwiddle3_level(r->stage, (char *)p + at,
				      r->level[level].width,
				      r->level[level].height,
				      r->level[level].depth,
				      bpp * r->level[level].width,
				      bpp * r->level[level].width *
				      r->level[level].height, bpp,
				      (enum xpsb_twiddle3)r->twiddle3);
	else
		xpsb_untwiddle_level(r->stage, (char *)p + at,
				     r->level[level].width,
				     r->level[level].height,
				     bpp * r->level[level].width, bpp);
	r->stage_level = level;
	r->stage_face = face;
	r->stage_valid = 1;
	r->stage_dirty = !ro;
	if (stride) *stride = stage_by_copy(r) ?
			      stage_stride(r, r->level[level].width) :
			      bpp * r->level[level].width;
	*out = r->stage;
	return SGX_RESOURCE_OK;
}

enum sgx_resource_status
sgx_resource_map_face_level(struct sgx_resource *r, struct sgx_winsys *ws,
			    uint32_t face, uint32_t level, void **out,
			    uint32_t *stride)
{
	return sgx_resource_map_face_level_mode(r, ws, face, level, out,
						stride, 0);
}

enum sgx_resource_status
sgx_resource_map_level(struct sgx_resource *r, struct sgx_winsys *ws,
		       uint32_t level, void **out, uint32_t *stride)
{
	return sgx_resource_map_face_level(r, ws, 0u, level, out, stride);
}

enum sgx_resource_status
sgx_resource_map_level_ro(struct sgx_resource *r, struct sgx_winsys *ws,
			  uint32_t level, void **out, uint32_t *stride)
{
	return sgx_resource_map_face_level_mode(r, ws, 0u, level, out, stride,
						1);
}

enum sgx_resource_status sgx_resource_unmap_level(struct sgx_resource *r)
{
	if (!r)
		return SGX_RESOURCE_NOT_MAPPED;
	if (needs_stage(r) && r->stage_dirty && r->map) {
		unsigned bpp = xpsb_format_bpp((uint32_t)r->format);
		uint32_t l = r->stage_level;

		char *at = (char *)r->map +
			   sgx_resource_face_offset(r, r->stage_face, l);

		if (stage_by_copy(r))
			stage_copy(r, r->map, r->stage_face, l, 1);
		else if (r->depth)
			xpsb_twiddle3_level(at, r->stage, r->level[l].width,
					    r->level[l].height,
					    r->level[l].depth,
					    bpp * r->level[l].width,
					    bpp * r->level[l].width *
					    r->level[l].height, bpp,
					    (enum xpsb_twiddle3)r->twiddle3);
		else
			xpsb_twiddle_level(at, r->stage, r->level[l].width,
					   r->level[l].height,
					   bpp * r->level[l].width, bpp);
		r->stage_dirty = 0;
		r->stage_valid = 0;
	}
	return sgx_resource_unmap(r);
}

/* Bytes a depth surface needs, at a sample count.
 *
 * The colour target does not grow with the sample count and this does. The
 * part resolves colour on store: the vendor's EGL allocates the drawable's
 * colour buffer at the drawable's size whether or not the surface is
 * multisampled and records the render target as SGX_DOWNSCALING instead
 * (srv_sgx.c:485-537, sgxrender_targets.c:1067-1091), while the same code
 * multiplies the depth allocation by four and the ZLS extent by two for a 2x2
 * surface (srv_sgx.c:704-713, 410-414).
 *
 * Zero for a sample count the part cannot reach, so a caller cannot be handed
 * a buffer sized for a mode that will not run. */
uint32_t sgx_resource_depth_bytes(uint32_t w, uint32_t h, unsigned samples)
{
	uint32_t stride = 4u * ((w + 31u) & ~31u);
	uint32_t axis = xpsb_msaa_axis(samples ? samples : 1u);
	uint32_t rows;

	if (!axis || !w || !h)
		return 0;
	/* The raster pass writes past the last row, so the same 32 rows of
	 * slack the target gets - at the sample resolution the ISP stores. */
	rows = (h + 32u) * axis;
	if (stride * axis > SGX_RESOURCE_MAX_BYTES / rows)
		return 0;
	return stride * axis * rows;
}

enum sgx_resource_status
sgx_resource_create_depth_levels(struct sgx_resource *r, struct sgx_winsys *ws,
				 uint32_t w, uint32_t h, unsigned bind,
				 uint32_t nlevels)
{
	uint64_t off = 0;
	uint32_t l;
	int window;

	if (!r || !ws || !w || !h || !nlevels || nlevels > SGX_MAX_LEVELS)
		return SGX_RESOURCE_BAD_SIZE;
	if (!(bind & SGX_BIND_DEPTH_STENCIL) ||
	    w > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE) ||
	    h > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE))
		return SGX_RESOURCE_BAD_SIZE;
	window = sgx_resource_window(bind);
	if (window < 0)
		return SGX_RESOURCE_BAD_BIND;
	memset(r, 0, sizeof(*r));
	r->format = SGX_FMT_NONE;
	r->width = w;
	r->height = h;
	r->samples = 1;
	r->bind = bind;
	r->nlevels = nlevels;
	for (l = 0; l < nlevels; l++) {
		uint32_t lw = w >> l ? w >> l : 1u, lh = h >> l ? h >> l : 1u;
		uint32_t bytes = sgx_resource_depth_bytes(lw, lh, 1);

		if (!bytes)
			return SGX_RESOURCE_BAD_SIZE;
		r->level[l].offset = (uint32_t)off;
		r->level[l].width = lw;
		r->level[l].height = lh;
		r->level[l].depth = 1;
		r->level[l].stride = 4u * ((lw + 31u) & ~31u);
		off = (off + bytes + 4095u) & ~(uint64_t)4095u;
		if (off > SGX_RESOURCE_MAX_BYTES)
			return SGX_RESOURCE_BAD_SIZE;
	}
	r->stride = r->level[0].stride;
	r->size = (uint32_t)off;
	if (sgx_bo_new(ws, &r->bo, r->size, 0))
		return SGX_RESOURCE_NOMEM;
	if (sgx_bo_bind(ws, &r->bo, (uint32_t)window)) {
		sgx_bo_free(ws, &r->bo);
		return SGX_RESOURCE_NOMEM;
	}
	r->bound = 1;
	return SGX_RESOURCE_OK;
}

enum sgx_resource_status
sgx_resource_create_ms(struct sgx_resource *r, struct sgx_winsys *ws,
		       enum sgx_format fmt, uint32_t w, uint32_t h,
		       unsigned bind, unsigned samples)
{
	int window;
	int ret;

	if (!r || !ws || !w || !h)
		return SGX_RESOURCE_BAD_SIZE;
	if (!xpsb_msaa_axis(samples))
		return SGX_RESOURCE_BAD_SIZE;
	window = sgx_resource_window(bind);
	if (window < 0)
		return SGX_RESOURCE_BAD_BIND;

	memset(r, 0, sizeof(*r));
	r->format = fmt;
	r->width = w;
	r->height = h;
	r->samples = samples;
	r->bind = bind;

	if (bind & SGX_BIND_DEPTH_STENCIL) {
		if (w > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE) ||
		    h > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE))
			return SGX_RESOURCE_BAD_SIZE;
		r->stride = 4u * ((w + 31u) & ~31u);
		r->size = sgx_resource_depth_bytes(w, h, samples);
		if (!r->size)
			return SGX_RESOURCE_BAD_SIZE;
	} else if (fmt == SGX_FMT_NONE) {
		/* A plain buffer. Nothing reads it through a surface
		 * descriptor, so the row padding does not apply. */
		if (bind & (SGX_BIND_SAMPLER_VIEW | SGX_BIND_RENDER_TARGET))
			return SGX_RESOURCE_BAD_BIND;
		/* Nothing bounds a buffer's dimensions the way a texture's are
		 * bounded, so w * h can wrap. It wraps to a small number, the
		 * allocation succeeds, and the caller believes it has the
		 * buffer it asked for - which is worse than failing. */
		if (h && w > SGX_RESOURCE_MAX_BYTES / h)
			return SGX_RESOURCE_BAD_SIZE;
		r->stride = w;
		r->size = w * h;
	} else {
		unsigned need = 0;

		if (bind & SGX_BIND_SAMPLER_VIEW)
			need |= SGX_FMT_BIND_SAMPLER;
		if (bind & SGX_BIND_RENDER_TARGET)
			need |= SGX_FMT_BIND_RENDER;
		if (!need)
			return SGX_RESOURCE_BAD_BIND;
		/* Checked against every binding at once: a format that can be
		 * sampled but not rendered must fail for a resource that is
		 * both, not succeed on the strength of the first. */
		if (!sgx_format_supported(fmt, need))
			return SGX_RESOURCE_BAD_BIND;

		if (w > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE) ||
		    h > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE))
			return SGX_RESOURCE_BAD_SIZE;

		r->stride = sgx_resource_stride(fmt, w);
		if (!r->stride)
			return SGX_RESOURCE_BAD_FORMAT;
		/* The size limits above make this safe today - 4 bytes times
		 * 2048 padded times 2048 is 16 MiB - but the check is here
		 * rather than in a comment, because the limits are a table
		 * someone will edit. */
		if (h && r->stride > SGX_RESOURCE_MAX_BYTES / h)
			return SGX_RESOURCE_BAD_SIZE;
		r->size = r->stride * h;
		/* The raster pass writes past the last row - sgxtri gives the
		 * target 32 rows of slack and so does the context's own
		 * allocation, so one the caller supplies needs the same or the
		 * overrun lands outside the object. */
		if (bind & SGX_BIND_RENDER_TARGET)
			r->size = r->stride * (h + 32);
		else if (bind & SGX_BIND_SAMPLER_VIEW)
			r->size += sgx_resource_slack_rows() * r->stride;
	}

	ret = sgx_bo_new(ws, &r->bo, r->size,
			 (bind & SGX_BIND_SCANOUT) ? SGX_BO_SCANOUT : 0);
	if (ret)
		return SGX_RESOURCE_NOMEM;
	/* One level, described the way a chain describes its first. Every
	 * reader that asks a resource about level zero rather than about the
	 * resource - the draw module's vertex textures do, through
	 * sgx_pipe_map_vtx_textures() - was handed a width and height of zero
	 * here, because only the multi-level path filled this in. A zero-sized
	 * texture clamps every coordinate to its first texel, which is why
	 * glmark2's terrain sampled one heightmap texel for every vertex and
	 * drew a flat plane. */
	if (!r->nlevels) {
		r->nlevels = 1;
		r->level[0].width = r->width;
		r->level[0].height = r->height;
		r->level[0].depth = r->depth > 1 ? r->depth : 1;
		r->level[0].stride = r->stride;
		r->level[0].offset = 0;
	}

	/* Vertex and index data never reach the part through an address of
	 * their own: the context reads them with the CPU and copies what a
	 * draw needs into the frame's own vertex object. Binding them anyway
	 * spent the raster-geometry window, which the 24-bit offsets the
	 * relocations carry hold to sixteen megabytes - Quake 3 ran out of
	 * buffers there after fifteen and three quarters. An object with no
	 * address still maps, which is all these need. */
	if (window == SGX_VM_RASTGEOM &&
	    !(bind & (SGX_BIND_SAMPLER_VIEW | SGX_BIND_RENDER_TARGET |
		      SGX_BIND_DEPTH_STENCIL | SGX_BIND_SCANOUT))) {
		r->bound = 0;
		return SGX_RESOURCE_OK;
	}
	ret = sgx_bo_bind(ws, &r->bo, (uint32_t)window);
	if (ret) {
		/* The object exists even though the bind failed, so it has to
		 * be closed here. Returning without this leaks it, and the
		 * caller has no handle to close it with. */
		sgx_bo_free(ws, &r->bo);
		return SGX_RESOURCE_NOMEM;
	}
	r->bound = 1;
	return SGX_RESOURCE_OK;
}

enum sgx_resource_status
sgx_resource_create(struct sgx_resource *r, struct sgx_winsys *ws,
		    enum sgx_format fmt, uint32_t w, uint32_t h, unsigned bind)
{
	return sgx_resource_create_ms(r, ws, fmt, w, h, bind, 1u);
}

/* Lay a resource out linearly, keeping what it holds.
 *
 * The raster pass writes a linear surface whatever the resource says, so a
 * twiddled one that is rendered into is written one way and sampled another -
 * the texels come back moved about in blocks. Nothing can be decided at
 * creation: Mesa gives every colour-renderable texture the render-target bind
 * whether or not the caller ever attaches it, so a mipmapped texture and an
 * FBO attachment arrive here identical. This is called the first time one is
 * really attached.
 *
 * The chain comes with it, read through the staging path that de-twiddles and
 * written back into the linear layout. A linear chain is not described to the
 * unit, so the texture samples its base level from here on - correct texels,
 * no minification quality, which is the trade the linear layout already makes
 * everywhere else.
 */
enum sgx_resource_status
sgx_resource_make_linear(struct sgx_resource *r, struct sgx_winsys *ws)
{
	struct sgx_resource n;
	enum sgx_resource_status st;
	unsigned char **keep;
	uint32_t *keep_stride;
	uint32_t l, nl;
	int ok = 1;

	if (!r || !ws)
		return SGX_RESOURCE_BAD_SIZE;
	if (!r->twiddled || r->nfaces > 1 || r->depth > 1 || r->nchunks > 1)
		return SGX_RESOURCE_OK;	/* nothing to do, or not a form this moves */
	nl = r->nlevels ? r->nlevels : 1u;
	keep = calloc(nl, sizeof *keep);
	keep_stride = calloc(nl, sizeof *keep_stride);
	if (!keep || !keep_stride) {
		free(keep);
		free(keep_stride);
		return SGX_RESOURCE_NOMEM;
	}
	/* Read the whole chain out before the object goes: one level at a
	 * time, because a twiddled resource has a single staging buffer. */
	for (l = 0; l < nl; l++) {
		unsigned char *src = NULL;
		uint32_t stride = 0;
		size_t bytes;

		if (sgx_resource_map_face_level(r, ws, 0u, l, (void **)&src,
						&stride) != SGX_RESOURCE_OK) {
			ok = 0;
			break;
		}
		if (!stride)
			stride = sgx_format_bytes(r->format) * r->level[l].width;
		bytes = (size_t)stride * r->level[l].height;
		keep[l] = malloc(bytes);
		if (keep[l])
			memcpy(keep[l], src, bytes);
		else
			ok = 0;
		keep_stride[l] = stride;
		sgx_resource_unmap_level(r);
		if (!ok)
			break;
	}

	memset(&n, 0, sizeof n);
	st = sgx_resource_create_planes(&n, ws, r->format, r->width, r->height,
					r->bind, nl, 0, 1u);
	if (st != SGX_RESOURCE_OK) {
		for (l = 0; l < nl; l++)
			free(keep[l]);
		free(keep);
		free(keep_stride);
		return st;
	}
	if (ok) {
		for (l = 0; l < nl; l++) {
			unsigned char *dst = NULL;
			uint32_t dstride = 0;
			uint32_t y, row;

			if (!keep[l] ||
			    sgx_resource_map_face_level(&n, ws, 0u, l,
							(void **)&dst,
							&dstride) !=
			    SGX_RESOURCE_OK)
				continue;
			if (!dstride)
				dstride = sgx_format_bytes(n.format) *
					  n.level[l].width;
			row = dstride < keep_stride[l] ? dstride :
			      keep_stride[l];
			for (y = 0; y < n.level[l].height; y++)
				memcpy(dst + (size_t)y * dstride,
				       keep[l] + (size_t)y * keep_stride[l],
				       row);
			sgx_resource_unmap_level(&n);
		}
	}
	for (l = 0; l < nl; l++)
		free(keep[l]);
	free(keep);
	free(keep_stride);

	sgx_resource_destroy(r, ws);
	*r = n;
	return SGX_RESOURCE_OK;
}

void sgx_resource_destroy(struct sgx_resource *r, struct sgx_winsys *ws)
{
	if (!r)
		return;
	/* Unbind and close, rather than just forgetting the struct. Forgetting
	 * it leaks the object in the kernel, where the binding holds a
	 * reference that nothing else will ever drop. */
	if (r->bo.handle) {
		if (r->foreign)
			sgx_bo_unbind(ws, &r->bo);
		else
			sgx_bo_free(ws, &r->bo);
	}
	free(r->stage);
	free(r->shadow);
	memset(r, 0, sizeof(*r));
}

enum sgx_resource_status
sgx_resource_map_nowait(struct sgx_resource *r, struct sgx_winsys *ws,
			void **out, int nowait)
{
	/* On the object existing, not on it having an address: a render
	 * target has no address until it is the bound framebuffer's, and is
	 * mappable throughout. */
	if (!r || !ws || !out || !r->bo.handle)
		return SGX_RESOURCE_NOT_MAPPED;
	/* Every CPU access to a resource comes through here - a transfer map,
	 * a subdata upload, a copy, an export - so this is where a deferred
	 * render is waited for. Reading before it has ended returns the frame
	 * before; writing into a texture it is still sampling corrupts the
	 * frame on the core. A no-op unless a frame is outstanding.
	 *
	 * Unless the caller says it does not need one. PIPE_MAP_UNSYNCHRONIZED
	 * is a promise that what is about to be written is not what the part
	 * is reading - Mesa's stream uploader appends into a region it has
	 * just taken, and every upload of a client array is one of those. The
	 * wait is not merely wasted there: it drains the part on every upload,
	 * which is a frame's worth of serialisation for nothing. */
	/* And only for a render that names this buffer: the submit marks every
	 * buffer it hands the kernel, so anything else is not being read. */
	if (!nowait && sgx_bo_needs_wait(ws, &r->bo))
		sgx_wait_idle(ws);
	if (!r->map) {
		if (sgx_bo_map(ws, &r->bo))
			return SGX_RESOURCE_NOMEM;
		r->map = r->bo.map;
	}
	r->map_count++;
	r->bo.cpu_dirty = 1;
	*out = r->map;
	return SGX_RESOURCE_OK;
}

enum sgx_resource_status
sgx_resource_map(struct sgx_resource *r, struct sgx_winsys *ws, void **out)
{
	return sgx_resource_map_nowait(r, ws, out, 0);
}

enum sgx_resource_status sgx_resource_unmap(struct sgx_resource *r)
{
	if (!r || !r->map_count)
		return SGX_RESOURCE_NOT_MAPPED;
	r->map_count--;
	return SGX_RESOURCE_OK;
}
