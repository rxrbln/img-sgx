/* SPDX-License-Identifier: MIT */
/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#include "sgx_winsys.h"
#include "sgx_drm.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* Mirrors the table the kernel enforces. Keeping a copy here rather than
 * asking every time is only safe because GET_PARAM reports the same values and
 * sgx_winsys_create() checks them - a driver that assumed would drift. */
/* dyn is where bump allocation starts. It is the window start for the windows
 * nothing binds at a fixed address, and above the reserved block for the two
 * that the frame does: the surface window, where the render target, the depth
 * buffer and the two texture units sit at fixed addresses, and the raster
 * geometry window, where the frame's own vertex and index block does.
 *
 * Running the bump allocator from the window start in either of those hands a
 * caller's buffer the address the frame is about to want. It is not a
 * theoretical collision: a display server allocates its vertex buffer before
 * it sets a framebuffer, so the frame's raster geometry block was refused and
 * nothing rendered at all. sgx_ctx_va and sgx_ctx_size in the Gallium context
 * are the other half of this and have to agree with it. */
static struct { uint64_t start, size, next, dyn; } win[SGX_VM_COUNT] = {
	{ 0x31000000ull, 0x0ee00000ull, 0, 0x31000000ull },
	{ 0x20010000ull, 0x00ff0000ull, 0, 0x20010000ull },
	{ 0x80000000ull, 0x20000000ull, 0, 0x85000000ull },
	{ 0x30000000ull, 0x01000000ull, 0, 0x30020000ull },
	{ 0x40000000ull, 0x02000000ull, 0, 0x40000000ull },
};

/* Live bindings, sorted by address, one list per window. A bump pointer was
 * enough while a context allocated once and kept everything, but anything that
 * allocates and frees - a display server, or a test that walks texture sizes -
 * exhausts the window instead of reusing what it returned. */
struct sgx_vm_range {
	uint64_t va, size;
	struct sgx_vm_range *next;
};

/* The USE base registers this file may be granted, and how much of the address
 * space one covers. Both are the kernel's, in sgx_use.h: thirteen registers
 * from three, each covering 512 KiB. Mirrored rather than included because the
 * winsys builds against the uapi header alone. */
#define SGX_USE_CACHE_NUM	13u
#define SGX_USE_CACHE_WINDOW	0x80000u

/* Released buffers kept for reuse, and the most memory they may hold between
 * them. Both are policy rather than hardware: enough to cover a display
 * server's pixmap churn without hoarding. */
#define SGX_BO_CACHE_NUM	64u
#define SGX_BO_CACHE_BYTES	(24u * 1024u * 1024u)

/* getenv() walks the environment, and the debug test below sits on a path
 * taken per relocation. Asked once. */
/* Asked once, like the debug test: this sits on the free path. */
static int sgx_ws_env(const char *name, signed char *cache)
{
	if (*cache < 0)
		*cache = getenv(name) != NULL;
	return *cache;
}

#define SGX_ENVS_WS(n) __extension__({					\
	static signed char sgx_ws_env_cached_ = -1;			\
	sgx_ws_env(n, &sgx_ws_env_cached_);				\
})

static int sgx_ws_debug(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("SGX_DEBUG");

		on = e && *e && *e != '0';
	}
	return on;
}

/* One entry per place a wait came from, allocated as they turn up - the set is
 * whatever the caller happens to have, not a table to be kept in step. The
 * name is __func__, so it is a pointer comparison. */
struct sgx_wait_site {
	const char *where;
	unsigned n;
	struct sgx_wait_site *next;
};

struct sgx_winsys {
	struct sgx_ioctl_ops ops;
	struct sgx_vm_range *live[SGX_VM_COUNT];
	uint64_t next[SGX_VM_COUNT];
	int fd;			/* -1 unless a real device backs this */
	/* Whether a submit may come back before the render has ended, and
	 * whether one has. The pair is here rather than in the Gallium context
	 * because the frame is not the only thing that reads GPU memory: every
	 * resource map goes through this layer, and that is the choke point
	 * where the wait has to happen. */
	int async, busy;
	/* A wait that failed means a frame the core never finished. It is
	 * sticky because that is what GL asks about: a context wants to know
	 * that it lost work at some point, not whether the last wait failed. */
	int lost;
	/* Bumped per loss, so a caller can tell a new one from the last. */
	unsigned lost_gen;
	unsigned deferred;		/* submits that did not wait */
	struct sgx_wait_site *sites;	/* where the waits landed */
	/* The USE base registers the kernel has handed out, mirrored so a
	 * repeat of the same question is answered here. sgx_use_grab() is a
	 * search for a register that already covers the range and only claims
	 * a free one when none does, and nothing releases them for the life
	 * of the file - so this can be an exact copy rather than a guess.
	 *
	 * It matters because the question is asked per relocation while a
	 * frame is built: one twm menu asked it 2844 times, which was 93% of
	 * the server's system time and most of the second the menu took to
	 * appear. */
	struct {
		uint32_t base;		/* window base, va - offset */
		uint32_t reg;
		uint8_t dm;
		uint8_t valid;
	} use[SGX_USE_CACHE_NUM];
	unsigned use_hit, use_miss;
	/* Buffers a caller has released, kept rather than handed back to the
	 * kernel. Creating one costs set_pages_array_wc() over its pages, a
	 * zeroing memset and the page allocation itself, and freeing costs
	 * set_pages_array_wb() - which is why a twm menu, which creates and
	 * destroys forty of them, spent a quarter of its time in
	 * change_page_attr_set_clr() and memset() with the GPU idle.
	 *
	 * A parked buffer keeps its mapping and its binding, so a hit also
	 * saves the map and the ten binds each one costs.
	 *
	 * safe_after is what makes reuse safe: a render already fired may
	 * still be reading the buffer, so an entry parked while the core was
	 * busy cannot be handed out until a wait has completed. */
	struct {
		struct sgx_bo bo;
		unsigned safe_after;
		uint8_t valid;
	} cache[SGX_BO_CACHE_NUM];
	unsigned completed;		/* waits that have finished */
	uint64_t cached_bytes;
	unsigned bo_hit, bo_miss;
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

/* Deferred waiting is opt-in, and only on a real device: a test's winsys has
 * no kernel behind it to drain, and its mock would be asked for an ioctl it
 * does not implement.
 *
 * And only on a kernel that has the drain, which is asked rather than assumed:
 * an older module refuses the ioctl, and it would also refuse the submit flag -
 * so without this probe a driver built against a new header and run on an old
 * module would lose every frame instead of a little overlap. */
void sgx_winsys_set_async(struct sgx_winsys *ws, int on)
{
	struct drm_sgx_wait a;

	if (!ws || ws->fd < 0)
		return;
	ws->async = 0;
	if (!on)
		return;
	memset(&a, 0, sizeof a);
	if (ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_WAIT, &a)) {
		if (getenv("SGX_DEBUG"))
			fprintf(stderr, "sgx: the kernel has no drain; the "
				"submit stays synchronous\n");
		return;
	}
	ws->async = 1;
}

static void wait_count(struct sgx_winsys *ws, const char *where)
{
	struct sgx_wait_site *s;

	for (s = ws->sites; s; s = s->next)
		if (s->where == where) {
			s->n++;
			return;
		}
	s = calloc(1, sizeof *s);
	if (!s)
		return;
	s->where = where;
	s->n = 1;
	s->next = ws->sites;
	ws->sites = s;
}

/* Wait for the render the last submit fired, if the ioctl came back before it
 * had ended. Everything that reads or overwrites memory the GPU may still be
 * reading calls this first; it costs a branch when nothing is outstanding. */
int sgx_wait_idle_where(struct sgx_winsys *ws, const char *where)
{
	struct drm_sgx_wait a;
	int ret;

	if (!ws || !ws->busy)
		return 0;
	if (getenv("SGX_ASYNC_STATS"))
		wait_count(ws, where ? where : "?");
	memset(&a, 0, sizeof a);
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_WAIT, &a);
	/* Cleared either way: a failed wait is a frame that will not arrive,
	 * and the kernel has already dropped it. Leaving the flag set would
	 * make every later map retry a wait for nothing. */
	ws->busy = 0;
	ws->completed++;
	if (ret) {
		/* Unconditionally: this is a frame that will not arrive, and
		 * behind SGX_DEBUG a locked core looked like a slow one. */
		ws->lost = 1;
		ws->lost_gen++;
		fprintf(stderr, "sgx: the render did not finish: %d - the "
			"frame is lost\n", ret);
	}
	return ret;
}

uint64_t sgx_window_start(uint32_t w)
{
	return w < SGX_VM_COUNT ? win[w].start : 0;
}

uint64_t sgx_window_size(uint32_t w)
{
	return w < SGX_VM_COUNT ? win[w].size : 0;
}

static void range_drop(struct sgx_winsys *ws, uint32_t window, uint64_t va);
static int range_add(struct sgx_winsys *ws, uint32_t window, uint64_t va,
		     uint64_t size);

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
		/* Bump allocation starts past whatever the frame reserves in
		 * that window, not at the window's start - starting at the
		 * start is what handed a caller's buffer the address the
		 * frame's own block needs. */
		ws->next[i] = win[i].dyn;
	}
	return ws;
bad:
	free(ws);
	return NULL;
}

void sgx_winsys_destroy(struct sgx_winsys *ws)
{
	unsigned w;

	if (!ws)
		return;
	if (getenv("SGX_ASYNC_STATS") && ws->deferred) {
		const struct sgx_wait_site *s;

		fprintf(stderr, "sgx: %u deferred submit(s); the waits landed "
			"at:\n", ws->deferred);
		for (s = ws->sites; s; s = s->next)
			fprintf(stderr, "sgx:   %-28s %u\n", s->where, s->n);
	}
	while (ws->sites) {
		struct sgx_wait_site *d = ws->sites;

		ws->sites = d->next;
		free(d);
	}
	for (w = 0; w < SGX_VM_COUNT; w++)
		while (ws->live[w]) {
			struct sgx_vm_range *d = ws->live[w];

			ws->live[w] = d->next;
			free(d);
		}
	free(ws);
}

int sgx_bo_new(struct sgx_winsys *ws, struct sgx_bo *bo, uint64_t size,
	       uint32_t flags)
{
	struct drm_sgx_gem_new a;
	int ret;

	if (!ws || !bo || !size)
		return -EINVAL;
	a.size = (size + 0xfff) & ~0xfffull;
	/* A buffer of exactly this size that nothing can still be reading.
	 * Exactly, not at least: the caller is told the size it got and the
	 * frame is built from it, so handing back a larger one would describe
	 * a surface that is not the one asked for. */
	if (!flags) {
		unsigned i;

		for (i = 0; i < SGX_BO_CACHE_NUM; i++)
			if (ws->cache[i].valid &&
			    ws->cache[i].bo.size == a.size &&
			    ws->completed >= ws->cache[i].safe_after) {
				*bo = ws->cache[i].bo;
				ws->cache[i].valid = 0;
				ws->cached_bytes -= bo->size;
				ws->bo_hit++;
				return 0;
			}
	}
	ws->bo_miss++;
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

/* The kernel's own test, in sgx_use_grab(): the range has to sit inside the
 * register's 512 KiB window and want the same data master. */
static int use_covers(uint32_t base, uint64_t va, uint32_t size)
{
	return base <= va && va - base < SGX_USE_CACHE_WINDOW &&
	       size < SGX_USE_CACHE_WINDOW - (uint32_t)(va - base);
}

unsigned sgx_winsys_completed(const struct sgx_winsys *ws)
{
	return ws ? ws->completed : 0u;
}

/* Named by the frame being submitted: it is idle again once one more wait has
 * completed. */
void sgx_bo_mark_busy(struct sgx_winsys *ws, struct sgx_bo *bo)
{
	if (ws && bo)
		bo->busy_gen = ws->completed + 1u;
}

int sgx_bo_is_busy(const struct sgx_winsys *ws, const struct sgx_bo *bo)
{
	return ws && bo && ws->busy && bo->busy_gen > ws->completed;
}

int sgx_use_base(struct sgx_winsys *ws, uint64_t gpu_va, uint32_t size,
		 uint32_t data_master, uint32_t *reg, uint32_t *offset)
{
	struct drm_sgx_use_base a;
	unsigned i;
	int ret;

	if (!ws || !reg || !offset)
		return -EINVAL;
	for (i = 0; i < SGX_USE_CACHE_NUM; i++)
		if (ws->use[i].valid && ws->use[i].dm == data_master &&
		    use_covers(ws->use[i].base, gpu_va, size)) {
			*reg = ws->use[i].reg;
			*offset = (uint32_t)(gpu_va - ws->use[i].base);
			ws->use_hit++;
			return 0;
		}
	ws->use_miss++;
	memset(&a, 0, sizeof a);
	a.gpu_va = gpu_va;
	a.size = size;
	a.data_master = data_master;
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_USE_BASE, &a);
	if (ret)
		return ret;
	if (sgx_ws_debug())
		fprintf(stderr, "sgx: use base: va 0x%llx size %u dm %u -> "
			"reg %u offset 0x%x\n", (unsigned long long)gpu_va,
			size, data_master, a.reg, a.offset);
	/* Record the window the kernel granted. Its base is what the address
	 * was less the offset it came back with, which is the same value the
	 * kernel keeps. */
	for (i = 0; i < SGX_USE_CACHE_NUM; i++)
		if (!ws->use[i].valid) {
			ws->use[i].base = (uint32_t)(gpu_va - a.offset);
			ws->use[i].reg = a.reg;
			ws->use[i].dm = (uint8_t)data_master;
			ws->use[i].valid = 1;
			break;
		}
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
	if (getenv("SGX_DEBUG"))
		fprintf(stderr, "sgx: bind fd %d win %u handle %u at 0x%llx "
			"+0x%llx -> %d\n", ws->fd, window, bo->handle,
			(unsigned long long)va, (unsigned long long)bo->size,
			ret);
	if (ret)
		return ret;
	/* Every binding is recorded, the ones at a caller-chosen address
	 * included: the frame's fixed slots sit in the same windows the
	 * allocator hands out from, and an unrecorded range is one it will
	 * hand out twice. */
	if (range_add(ws, window, va, bo->size)) {
		a.flags = SGX_BIND_UNBIND;
		(void)ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_VM_BIND, &a);
		return -ENOMEM;
	}
	bo->gpu_va = va;
	bo->window = window;
	return 0;
}

uint64_t sgx_window_bytes(uint32_t window)
{
	return window < SGX_VM_COUNT ? win[window].size : 0;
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
	range_drop(ws, bo->window, bo->gpu_va);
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

/* Record a binding so the address is not handed out twice, and so it can be
 * reused once it comes back. A range that cannot be recorded is not bound: a
 * silent omission here is a double allocation later. */
static int range_add(struct sgx_winsys *ws, uint32_t window, uint64_t va,
		     uint64_t size)
{
	struct sgx_vm_range *r, **pp;

	r = calloc(1, sizeof *r);
	if (!r)
		return -ENOMEM;
	r->va = va;
	r->size = size;
	for (pp = &ws->live[window]; *pp && (*pp)->va < va; pp = &(*pp)->next)
		;
	r->next = *pp;
	*pp = r;
	return 0;
}

static void range_drop(struct sgx_winsys *ws, uint32_t window, uint64_t va)
{
	struct sgx_vm_range **pp;

	for (pp = &ws->live[window]; *pp; pp = &(*pp)->next)
		if ((*pp)->va == va) {
			struct sgx_vm_range *d = *pp;

			*pp = d->next;
			free(d);
			return;
		}
}

/* First fit above the window's dynamic start, in the gaps between what is
 * live. */
static uint64_t range_find(struct sgx_winsys *ws, uint32_t window,
			   uint64_t size)
{
	uint64_t va = (win[window].dyn + 0xfff) & ~0xfffull;
	uint64_t end = win[window].start + win[window].size;
	const struct sgx_vm_range *r;

	for (r = ws->live[window]; r; r = r->next) {
		if (r->va + r->size <= va)
			continue;
		if (va + size <= r->va)
			break;		/* fits in the gap before r */
		va = (r->va + r->size + 0xfff) & ~0xfffull;
	}
	return va + size <= end ? va : 0;
}

int sgx_bo_bind(struct sgx_winsys *ws, struct sgx_bo *bo, uint32_t window)
{
	uint64_t va;
	int ret;

	if (!ws || !bo || window >= SGX_VM_COUNT)
		return -EINVAL;
	va = range_find(ws, window, bo->size);
	if (!va)
		return -ENOSPC;
	ret = bind_at(ws, bo, window, va);
	if (ret)
		return ret;
	if (va + bo->size > ws->next[window])
		ws->next[window] = va + bo->size;
	return 0;
}

void sgx_bo_free(struct sgx_winsys *ws, struct sgx_bo *bo)
{
	struct drm_gem_close c;
	unsigned i;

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
		range_drop(ws, bo->window, bo->gpu_va);
	}

	/* Park it rather than give it back, unless the cache is full or
	 * already holding enough. The binding has just been dropped above and
	 * the mapping is kept, so what comes back out is what a fresh buffer
	 * looks like - unbound, with an address the caller chooses - which is
	 * what callers expect: they bind only when gpu_va is zero, and a
	 * parked binding left them naming an address the frame never meant.
	 *
	 * SGX_NO_BO_CACHE gives the buffer straight back, as this did before. */
	if (!SGX_ENVS_WS("SGX_NO_BO_CACHE") &&
	    ws->cached_bytes + bo->size <= SGX_BO_CACHE_BYTES)
		for (i = 0; i < SGX_BO_CACHE_NUM; i++)
			if (!ws->cache[i].valid) {
				ws->cache[i].bo = *bo;
				ws->cache[i].bo.gpu_va = 0;
				ws->cache[i].bo.window = 0;
				/* Nothing outstanding means nothing can still
				 * be reading it, so it is free at once;
				 * otherwise it waits for a completion. */
				ws->cache[i].safe_after = ws->busy ?
							  ws->completed + 1u :
							  0u;
				ws->cache[i].valid = 1;
				ws->cached_bytes += bo->size;
				memset(bo, 0, sizeof *bo);
				return;
			}

	/* The mapping outlives the handle otherwise: nothing else drops it,
	 * so a client that allocates and frees - a display server does it per
	 * pixmap - exhausts its address space rather than its memory. */
	if (bo->map && ws->ops.munmap)
		ws->ops.munmap(ws->ops.dev, bo->map, (size_t)bo->size);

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
	/* No fence is asked for: nothing here waits on one, and asking makes
	 * the kernel wait in line for the render so it can hand out a fence
	 * that is already signalled - which is exactly what this is avoiding.
	 * sgx_wait_idle() is the wait instead. */
	a.in_sync_fd = -1;
	a.out_sync_fd = -1;
	if (ws->async)
		a.flags |= SGX_SUBMIT_DEFER_WAIT;
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_SUBMIT, &a);
	if (!ret && out_fence)
		*out_fence = a.out_sync_fd;
	/* Only on success: a submit that failed fired nothing, and the kernel
	 * has already drained whatever was outstanding before it refused. */
	if (!ret && ws->async) {
		ws->busy = 1;
		ws->deferred++;
	}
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

int sgx_winsys_lost(const struct sgx_winsys *ws)
{
	return ws ? ws->lost : 0;
}

unsigned sgx_winsys_lost_gen(const struct sgx_winsys *ws)
{
	return ws ? ws->lost_gen : 0;
}
