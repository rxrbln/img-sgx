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

/* The largest object worth allowing. The surface window is 128 MiB and the
 * parameter window 254 MiB, so nothing legitimate approaches this; it exists so
 * that a size computation cannot wrap. */
#define SGX_RESOURCE_MAX_BYTES	0x08000000u

struct sgx_resource {
	struct sgx_bo bo;
	enum sgx_format format;		/* SGX_FMT_NONE for a plain buffer */
	uint32_t width, height;
	uint32_t stride;		/* bytes per row, as the hardware reads */
	uint32_t size;
	unsigned bind;
	int bound;			/* it has a GPU address */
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
