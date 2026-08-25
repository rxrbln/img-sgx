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
	uint32_t stride;		/* 0 for a twiddled level, which has no
					 * pitch at all */
};

struct sgx_resource {
	struct sgx_bo bo;
	enum sgx_format format;		/* SGX_FMT_NONE for a plain buffer */
	uint32_t width, height;
	uint32_t stride;		/* bytes per row, as the hardware reads */
	uint32_t size;
	uint32_t nlevels;		/* 1 unless there is a mip chain */
	uint32_t twiddled;
	struct sgx_resource_level level[SGX_MAX_LEVELS];
	/* A twiddled level cannot be written a row at a time, so the CPU gets
	 * a linear staging copy and the swizzle happens on unmap. */
	void *stage;
	uint32_t stage_size;
	uint32_t stage_level;
	int stage_dirty;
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

/* Create a 2D resource. Buffers - no format, height 1 - are allowed and are
 * laid out linearly, because nothing reads them through a surface descriptor. */
enum sgx_resource_status
sgx_resource_create(struct sgx_resource *r, struct sgx_winsys *ws,
		    enum sgx_format fmt, uint32_t w, uint32_t h, unsigned bind);

/* A texture with a mip chain, and optionally in the twiddled layout. The
 * hardware derives every level's address from the base address and the level
 * count alone, so the layout here is not a free choice - see
 * gl-re/textures.md section 3.2. nlevels 0 or 1 is a single level. */
enum sgx_resource_status
sgx_resource_create_tex(struct sgx_resource *r, struct sgx_winsys *ws,
			enum sgx_format fmt, uint32_t w, uint32_t h,
			unsigned bind, uint32_t nlevels, int twiddled);

/* Map one level. For a twiddled resource this hands back linear staging that
 * sgx_resource_unmap_level() swizzles into place. */
enum sgx_resource_status
sgx_resource_map_level(struct sgx_resource *r, struct sgx_winsys *ws,
		       uint32_t level, void **out, uint32_t *stride);
enum sgx_resource_status
sgx_resource_unmap_level(struct sgx_resource *r);

/* Whether a size can be twiddled at all: both dimensions a power of two. */
int sgx_resource_can_twiddle(uint32_t w, uint32_t h);

void sgx_resource_destroy(struct sgx_resource *r, struct sgx_winsys *ws);

/* pipe_context::buffer_map. Nested maps are counted so an unmap does not pull
 * the mapping out from under another user. */
enum sgx_resource_status
sgx_resource_map(struct sgx_resource *r, struct sgx_winsys *ws, void **out);
enum sgx_resource_status
sgx_resource_unmap(struct sgx_resource *r);

/* Which address window a resource belongs in, from what it is bound as. */
int sgx_resource_window(unsigned bind);

#endif
