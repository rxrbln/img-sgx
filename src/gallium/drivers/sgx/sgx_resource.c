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
	 * hardware will read whatever the driver allocates. */
	return (uint32_t)bpp * ((width + 31u) & ~31u);
}

int sgx_resource_window(unsigned bind)
{
	/* Render targets and textures are both reached through the surface
	 * window; vertex and index data are not, and putting them there would
	 * bind them behind the wrong requestor. */
	if (bind & (SGX_BIND_SAMPLER_VIEW | SGX_BIND_RENDER_TARGET |
		    SGX_BIND_DEPTH_STENCIL))
		return SGX_VM_SURFACE;
	if (bind & (SGX_BIND_VERTEX_BUFFER | SGX_BIND_INDEX_BUFFER))
		return SGX_VM_RASTGEOM;
	return -1;
}

enum sgx_resource_status
sgx_resource_create(struct sgx_resource *r, struct sgx_winsys *ws,
		    enum sgx_format fmt, uint32_t w, uint32_t h, unsigned bind)
{
	int window;
	int ret;

	if (!r || !ws || !w || !h)
		return SGX_RESOURCE_BAD_SIZE;
	window = sgx_resource_window(bind);
	if (window < 0)
		return SGX_RESOURCE_BAD_BIND;

	memset(r, 0, sizeof(*r));
	r->format = fmt;
	r->width = w;
	r->height = h;
	r->bind = bind;

	if (bind & SGX_BIND_DEPTH_STENCIL) {
		if (w > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE) ||
		    h > (uint32_t)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE))
			return SGX_RESOURCE_BAD_SIZE;
		r->stride = 4u * ((w + 31u) & ~31u);
		r->size = r->stride * (h + 32u);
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
	}

	ret = sgx_bo_new(ws, &r->bo, r->size, 0);
	if (ret)
		return SGX_RESOURCE_NOMEM;
	if (bind & (SGX_BIND_RENDER_TARGET | SGX_BIND_DEPTH_STENCIL)) {
		/* Its address is the one the frame's relocations use, and only
		 * the bound framebuffer's colour buffer is at it, so it is
		 * assigned when the resource becomes the target. */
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

void sgx_resource_destroy(struct sgx_resource *r, struct sgx_winsys *ws)
{
	if (!r)
		return;
	/* Unbind and close, rather than just forgetting the struct. Forgetting
	 * it leaks the object in the kernel, where the binding holds a
	 * reference that nothing else will ever drop. */
	if (r->bo.handle)
		sgx_bo_free(ws, &r->bo);
	memset(r, 0, sizeof(*r));
}

enum sgx_resource_status
sgx_resource_map(struct sgx_resource *r, struct sgx_winsys *ws, void **out)
{
	/* On the object existing, not on it having an address: a render
	 * target has no address until it is the bound framebuffer's, and is
	 * mappable throughout. */
	if (!r || !ws || !out || !r->bo.handle)
		return SGX_RESOURCE_NOT_MAPPED;
	if (!r->map) {
		if (sgx_bo_map(ws, &r->bo))
			return SGX_RESOURCE_NOMEM;
		r->map = r->bo.map;
	}
	r->map_count++;
	*out = r->map;
	return SGX_RESOURCE_OK;
}

enum sgx_resource_status sgx_resource_unmap(struct sgx_resource *r)
{
	if (!r || !r->map_count)
		return SGX_RESOURCE_NOT_MAPPED;
	r->map_count--;
	return SGX_RESOURCE_OK;
}
