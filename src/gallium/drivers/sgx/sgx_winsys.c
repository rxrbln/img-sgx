/* SPDX-License-Identifier: MIT */
/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#include "sgx_winsys.h"
#include "sgx_drm.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* Mirrors the table the kernel enforces. Keeping a copy here rather than
 * asking every time is only safe because GET_PARAM reports the same values and
 * sgx_winsys_create() checks them - a driver that assumed would drift. */
/* dyn is where bump allocation starts, which is the window start everywhere
 * except the surface window: the frame binds its render target, depth buffer
 * and two texture units at fixed addresses there, and a bump allocator running
 * from the window start would hand those same addresses out to somebody else.
 * The reserved region is the low 96 MiB, four 24 MiB slots; see sgx_ctx_va in
 * the Gallium context, which has to agree with it. */
static struct { uint64_t start, size, next, dyn; } win[SGX_VM_COUNT] = {
	{ 0x30100000ull, 0x0fe00000ull, 0, 0x30100000ull },
	{ 0x20010000ull, 0x00ff0000ull, 0, 0x20010000ull },
	{ 0x80000000ull, 0x08000000ull, 0, 0x86000000ull },
	{ 0x30000000ull, 0x00100000ull, 0, 0x30000000ull },
	{ 0x40000000ull, 0x02000000ull, 0, 0x40000000ull },
};

struct sgx_winsys {
	struct sgx_ioctl_ops ops;
	uint64_t next[SGX_VM_COUNT];
	int fd;			/* -1 unless a real device backs this */
};

int sgx_winsys_fd(struct sgx_winsys *ws)
{
	return ws ? ws->fd : -1;
}

void sgx_winsys_set_fd(struct sgx_winsys *ws, int fd)
{
	if (ws)
		ws->fd = fd;
}

uint64_t sgx_window_start(uint32_t w) { return w < 4 ? win[w].start : 0; }
uint64_t sgx_window_size(uint32_t w)  { return w < 4 ? win[w].size  : 0; }

struct sgx_winsys *sgx_winsys_create(const struct sgx_ioctl_ops *ops)
{
	struct sgx_winsys *ws;
	unsigned i;

	if (!ops || !ops->ioctl)
		return NULL;
	ws = calloc(1, sizeof *ws);
	if (!ws)
		return NULL;
	ws->ops = *ops;
	ws->fd = -1;

	/* The kernel is the authority on the address map; check rather than
	 * assume the compiled-in copy still matches it. */
	for (i = 0; i < SGX_VM_COUNT; i++) {
		struct drm_sgx_get_param p;

		memset(&p, 0, sizeof p);
		p.param = SGX_PARAM_VM_START; p.index = i;
		if (ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_GET_PARAM, &p) ||
		    p.value != win[i].start)
			goto bad;
		memset(&p, 0, sizeof p);
		p.param = SGX_PARAM_VM_SIZE; p.index = i;
		if (ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_GET_PARAM, &p) ||
		    p.value != win[i].size)
			goto bad;
		ws->next[i] = win[i].start;
	}
	return ws;
bad:
	free(ws);
	return NULL;
}

void sgx_winsys_destroy(struct sgx_winsys *ws) { free(ws); }

int sgx_bo_new(struct sgx_winsys *ws, struct sgx_bo *bo, uint64_t size,
	       uint32_t flags)
{
	struct drm_sgx_gem_new a;
	int ret;

	if (!ws || !bo || !size)
		return -EINVAL;
	memset(&a, 0, sizeof a);
	a.size = (size + 0xfff) & ~0xfffull;
	a.flags = flags;
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_GEM_NEW, &a);
	if (ret)
		return ret;
	memset(bo, 0, sizeof *bo);
	bo->handle = a.handle;
	bo->size = a.size;
	return 0;
}

int sgx_bo_map(struct sgx_winsys *ws, struct sgx_bo *bo)
{
	struct drm_sgx_gem_map a;
	int ret;

	if (!ws || !bo || !ws->ops.mmap)
		return -EINVAL;
	memset(&a, 0, sizeof a);
	a.handle = bo->handle;
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_GEM_MAP, &a);
	if (ret)
		return ret;
	bo->map = ws->ops.mmap(ws->ops.dev, a.offset, (size_t)bo->size);
	return bo->map ? 0 : -ENOMEM;
}

int sgx_get_scanout(struct sgx_winsys *ws, struct sgx_scanout *out)
{
	struct drm_sgx_scanout a;
	int ret;

	if (!ws || !out)
		return -EINVAL;
	memset(&a, 0, sizeof a);
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_SCANOUT, &a);
	if (ret)
		return ret;
	out->gpu_va = a.gpu_va;
	out->pitch = a.pitch;
	out->width = a.width;
	out->height = a.height;
	out->size = a.size;
	return 0;
}

int sgx_use_base(struct sgx_winsys *ws, uint64_t gpu_va, uint32_t size,
		 uint32_t data_master, uint32_t *reg, uint32_t *offset)
{
	struct drm_sgx_use_base a;
	int ret;

	if (!ws || !reg || !offset)
		return -EINVAL;
	memset(&a, 0, sizeof a);
	a.gpu_va = gpu_va;
	a.size = size;
	a.data_master = data_master;
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_USE_BASE, &a);
	if (ret)
		return ret;
	*reg = a.reg;
	*offset = a.offset;
	return 0;
}

static int bind_at(struct sgx_winsys *ws, struct sgx_bo *bo, uint32_t window,
		   uint64_t va)
{
	struct drm_sgx_vm_bind a;
	int ret;

	if (va < win[window].start ||
	    va + bo->size > win[window].start + win[window].size)
		return -ENOSPC;

	memset(&a, 0, sizeof a);
	a.handle = bo->handle;
	a.gpu_va = va;
	a.size = bo->size;
	a.window = window;
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_VM_BIND, &a);
	if (ret)
		return ret;
	bo->gpu_va = va;
	bo->window = window;
	return 0;
}

int sgx_winsys_reserve(struct sgx_winsys *ws, uint32_t window, uint64_t upto)
{
	if (!ws || window >= SGX_VM_COUNT)
		return -EINVAL;
	if (upto < win[window].start ||
	    upto > win[window].start + win[window].size)
		return -EINVAL;
	if (upto > ws->next[window])
		ws->next[window] = upto;
	return 0;
}

int sgx_bo_unbind(struct sgx_winsys *ws, struct sgx_bo *bo)
{
	struct drm_sgx_vm_bind a;
	int ret;

	if (!ws || !bo)
		return -EINVAL;
	if (!bo->gpu_va)
		return 0;
	memset(&a, 0, sizeof a);
	a.handle = bo->handle;
	a.flags = SGX_BIND_UNBIND;
	a.gpu_va = bo->gpu_va;
	a.size = bo->size;
	a.window = bo->window;
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_VM_BIND, &a);
	if (ret)
		return ret;
	bo->gpu_va = 0;
	return 0;
}

int sgx_bo_bind_at(struct sgx_winsys *ws, struct sgx_bo *bo, uint32_t window,
		   uint64_t gpu_va)
{
	if (!ws || !bo || window >= SGX_VM_COUNT)
		return -EINVAL;
	if (gpu_va & 0xfff)
		return -EINVAL;
	return bind_at(ws, bo, window, gpu_va);
}

int sgx_bo_bind(struct sgx_winsys *ws, struct sgx_bo *bo, uint32_t window)
{
	uint64_t va;
	int ret;

	if (!ws || !bo || window >= SGX_VM_COUNT)
		return -EINVAL;
	va = ws->next[window] ? ws->next[window] : win[window].dyn;
	va = (va + 0xfff) & ~0xfffull;
	ret = bind_at(ws, bo, window, va);
	if (ret)
		return ret;
	ws->next[window] = va + bo->size;
	return 0;
}

void sgx_bo_free(struct sgx_winsys *ws, struct sgx_bo *bo)
{
	struct drm_gem_close c;

	if (!ws || !bo || !bo->handle)
		return;

	if (bo->gpu_va) {
		struct drm_sgx_vm_bind a;

		memset(&a, 0, sizeof a);
		a.handle = bo->handle;
		a.flags = SGX_BIND_UNBIND;
		a.gpu_va = bo->gpu_va;
		a.size = bo->size;
		a.window = bo->window;
		/* Unbind first: the kernel holds a reference for the binding,
		 * so closing the handle without it leaks the object rather
		 * than freeing it. */
		(void)ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_VM_BIND, &a);
	}

	memset(&c, 0, sizeof c);
	c.handle = bo->handle;
	(void)ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_GEM_CLOSE, &c);
	memset(bo, 0, sizeof(*bo));
}

int sgx_submit_oom(struct sgx_winsys *ws, const uint32_t *ta, uint32_t ta_dwords,
		   const uint32_t *raster, uint32_t raster_dwords,
		   const uint32_t *oom, uint32_t oom_dwords,
		   struct sgx_bo *const *bos, uint32_t nbo,
		   uint32_t width, uint32_t height, int *out_fence)
{
	struct drm_sgx_submit a;
	uint32_t *handles;
	uint32_t i;
	int ret;

	if (!ws || !ta || !ta_dwords || !bos || !nbo)
		return -EINVAL;
	/* Every object a frame names has to be bound before it is submitted:
	 * the kernel has no relocations to fix up an unbound one, so an
	 * address in the stream that nothing backs is a fault rather than a
	 * patch. Catch it here, where the caller can still be told which. */
	for (i = 0; i < nbo; i++)
		if (!bos[i] || !bos[i]->gpu_va)
			return -EINVAL;

	handles = calloc(nbo, sizeof *handles);
	if (!handles)
		return -ENOMEM;
	for (i = 0; i < nbo; i++)
		handles[i] = bos[i]->handle;

	memset(&a, 0, sizeof a);
	a.ta_stream = (uint64_t)(uintptr_t)ta;
	a.ta_stream_count = ta_dwords;
	a.raster_stream = (uint64_t)(uintptr_t)raster;
	a.raster_stream_count = raster_dwords;
	a.bo_handles = (uint64_t)(uintptr_t)handles;
	a.bo_count = nbo;
	a.oom_stream = (uint64_t)(uintptr_t)oom;
	a.oom_stream_count = oom_dwords;
	a.width = width;
	a.height = height;
	/* No fence is asked for: the fire is synchronous, so one would be a
	 * descriptor per frame with nothing ever waiting on it. */
	a.in_sync_fd = -1;
	a.out_sync_fd = -1;
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_SUBMIT, &a);
	if (!ret && out_fence)
		*out_fence = a.out_sync_fd;
	free(handles);
	return ret;
}

int sgx_submit(struct sgx_winsys *ws, const uint32_t *ta, uint32_t ta_dwords,
	       const uint32_t *raster, uint32_t raster_dwords,
	       struct sgx_bo *const *bos, uint32_t nbo,
	       uint32_t width, uint32_t height, int *out_fence)
{
	return sgx_submit_oom(ws, ta, ta_dwords, raster, raster_dwords,
			      NULL, 0, bos, nbo, width, height, out_fence);
}
