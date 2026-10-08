/* SPDX-License-Identifier: MIT */
/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#include "sgx_winsys.h"
#include "sgx_drm.h"
#include "sgx_twod.h"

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
	{ 0x20010000ull, 0x01ff0000ull, 0, 0x20010000ull },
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
/* Slots, bounded in bytes by SGX_BO_CACHE_BYTES below rather than by this.
 * At sixty-four the slots filled with large one-off objects and then every
 * streaming buffer a frame freed was closed instead of parked - a client that
 * recycles two sizes missed on every allocation while megabytes sat parked,
 * which for ioquake3 was thirty-eight fresh GEM objects a frame for the kernel
 * to zero and set the cache attributes of. An entry is forty bytes. */
#define SGX_BO_CACHE_NUM	512u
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

/* Where the winsys writes: SGX_LOG's file when set, since a display server
 * closes stderr; the same sink the driver's sgx_log() uses. */
static FILE *sgx_ws_log(void)
{
	static FILE *f;
	static int tried;

	if (!tried) {
		const char *e = getenv("SGX_LOG");

		tried = 1;
		if (e && *e) {
			f = fopen(e, "ae");
			if (f)
				setvbuf(f, NULL, _IOLBF, 0);
		}
	}
	return f ? f : stderr;
}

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
	/* The next submit carries SGX_SUBMIT_VISTEST, because the frame it
	 * builds has an object armed for a visibility counter. Consumed by
	 * that submit: arming is per frame, not per context. */
	int vistest_next;
	/* Samples along one axis, 1 or 2, for the next submit. Here rather
	 * than a submit argument because the kernel needs it to size the
	 * scene, and every caller of sgx_submit() would otherwise have to
	 * carry a parameter that is only ever the framebuffer's. */
	unsigned msaa_axis;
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
	unsigned completed;		/* renders known to have ended */
	unsigned submitted;		/* renders handed to the kernel */
	uint64_t cached_bytes;
	unsigned bo_hit, bo_miss;
	/* The 2D block: whether the kernel has it, and where its request
	 * base is. -1 until asked. */
	int twod;
	uint64_t twod_base;
	unsigned twod_jobs, twod_blits;
	/* The blits promised and not yet handed to the kernel.
	 *
	 * A job costs one synchronous ioctl - about 48 us on the part - and a
	 * display server's copies come a glyph or a rectangle at a time, so
	 * one job per copy made the engine 25x slower than the CPU at text
	 * while being 12x quicker per byte. The job stays open instead and
	 * the blits accumulate in it; what closes it is something that has to
	 * observe the result, which is what the flush hooks below are. */
	struct sgx_twod *job;
	unsigned twod_queued, twod_flushes;
	/* A job handed over with SGX_BLIT_DEFER_WAIT and not yet waited for.
	 * Kept apart from busy, which is the render's: the kernel drains them
	 * at the same places but only a render advances the completion count
	 * that the per-buffer busy test is written against. */
	int twod_busy;
};

/* Close the open job. The addresses in a job are absolute and were taken when
 * the blit was appended, so anything that can move an object, free it, read it
 * or render over it has to come after the engine has run - these are what put
 * it there. twod_flush_named() closes the job only if it names that buffer. */
static int twod_flush_all(struct sgx_winsys *ws, const char *why);
static void twod_flush_named(struct sgx_winsys *ws, const struct sgx_bo *bo,
			     const char *why);
static void range_drop(struct sgx_winsys *ws, uint32_t window, uint64_t va);
static int range_add(struct sgx_winsys *ws, uint32_t window, uint64_t va,
		     uint64_t size);
static void wait_count(struct sgx_winsys *ws, const char *where);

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
/* The sample count the frames that follow are built for. Refuses anything the
 * part cannot tile rather than rounding it, and reports what is in force. */
int sgx_winsys_set_msaa(struct sgx_winsys *ws, unsigned samples)
{
	/* One sample a pixel or 2x2; the part reaches no other count -
	 * xpsb_msaa_axis() is the same rule with the citations. */
	unsigned axis = samples == 1u ? 1u : samples == 4u ? 2u : 0u;

	if (!ws || !axis)
		return -EINVAL;
	ws->msaa_axis = axis;
	return 0;
}

unsigned sgx_winsys_msaa(const struct sgx_winsys *ws)
{
	if (!ws || !ws->msaa_axis)
		return 1;
	return ws->msaa_axis * ws->msaa_axis;
}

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
		if (SGX_ENVS_WS("SGX_DEBUG"))
			fprintf(sgx_ws_log(), "sgx: the kernel has no drain; the "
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

	if (!ws)
		return 0;
	/* Before the test below, not after it: a caller that waits is about
	 * to look at memory, and a promised blit is as invisible as an
	 * unfinished render. This is the hook every CPU map goes through. */
	twod_flush_all(ws, where ? where : "wait");
	if (!ws->busy && !ws->twod_busy)
		return 0;
	/* Which site actually blocks a frame, counted per caller: a wait that
	 * never fires and a wait that fires every frame look the same from a
	 * frame rate. SGX_WAIT_STATS prints the tally at screen teardown. */
	if (SGX_ENVS_WS("SGX_WAIT_STATS"))
		fprintf(sgx_ws_log(), "sgx: wait at %s\n",
			where ? where : "wait");
	if (SGX_ENVS_WS("SGX_ASYNC_STATS"))
		wait_count(ws, where ? where : "?");
	memset(&a, 0, sizeof a);
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_WAIT, &a);
	/* Cleared either way: a failed wait is a frame that will not arrive,
	 * and the kernel has already dropped it. Leaving the flag set would
	 * make every later map retry a wait for nothing.
	 *
	 * The drain covers a deferred 2D job as well, but only a render
	 * advances the completion count: that count is what the per-buffer
	 * busy test compares against, and it counts renders. */
	ws->twod_busy = 0;
	if (!ws->busy)
		return ret;
	ws->busy = 0;
	ws->completed++;
	if (ret) {
		/* Unconditionally: this is a frame that will not arrive, and
		 * behind SGX_DEBUG a locked core looked like a slow one. */
		ws->lost = 1;
		ws->lost_gen++;
		fprintf(sgx_ws_log(), "sgx: the render did not finish: %d - the "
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
	ws->twod = -1;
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
	twod_flush_all(ws, "destroy");
	sgx_twod_abort(ws->job);
	ws->job = NULL;
	if (SGX_ENVS_WS("SGX_ASYNC_STATS") && ws->deferred) {
		const struct sgx_wait_site *s;

		fprintf(sgx_ws_log(), "sgx: %u deferred submit(s); the waits landed "
			"at:\n", ws->deferred);
		for (s = ws->sites; s; s = s->next)
			fprintf(sgx_ws_log(), "sgx:   %-28s %u\n", s->where, s->n);
	}
	while (ws->sites) {
		struct sgx_wait_site *d = ws->sites;

		ws->sites = d->next;
		free(d);
	}
	sgx_bo_cache_drain(ws);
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
	/* SGX_BO_CACHE_STAT says how the cache is doing. A miss is a fresh
	 * GEM object: the kernel zeroes its pages and sets their cache
	 * attributes, which is the change_page_attr_set_clr and memset this
	 * cache was written to avoid. */
	if (SGX_ENVS_WS("SGX_BO_CACHE_STAT"))
		fprintf(stderr, "sgx: bo cache: %u hit, %u miss, %llu KiB "
			"parked, this miss %llu KiB\n", ws->bo_hit,
			ws->bo_miss,
			(unsigned long long)(ws->cached_bytes >> 10),
			(unsigned long long)(a.size >> 10));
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
	/* A buffer back from the cache keeps its mapping: mapping it again
	 * leaked the first one, two per glBufferSubData under ioquake3 */
	if (bo->map)
		return 0;
	memset(&a, 0, sizeof a);
	a.handle = bo->handle;
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_GEM_MAP, &a);
	if (ret)
		return ret;
	bo->map = ws->ops.mmap(ws->ops.dev, a.offset, (size_t)bo->size);
	return bo->map ? 0 : -ENOMEM;
}

/* The header's count and the UAPI's are the same eight registers. */
_Static_assert(SGX_VISTEST_COUNTERS == SGX_VISTEST_REGS,
	       "the winsys and the UAPI disagree on the counter count");

void sgx_vistest_arm(struct sgx_winsys *ws)
{
	if (ws)
		ws->vistest_next = 1;
}

int sgx_vistest_read(struct sgx_winsys *ws, int wait, uint64_t *counts,
		     int *pending)
{
	struct drm_sgx_vistest a;
	unsigned i;
	int ret;

	if (!ws || !counts)
		return -EINVAL;
	/* A promised blit is not a render and adds nothing here, but the wait
	 * this asks for is the same drain every other reader goes through -
	 * so it goes through the same door, which flushes the open job. */
	if (wait)
		(void)sgx_wait_idle(ws);
	memset(&a, 0, sizeof a);
	a.flags = wait ? SGX_VISTEST_WAIT : 0u;
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_VISTEST, &a);
	if (ret)
		return ret;
	for (i = 0; i < SGX_VISTEST_COUNTERS; i++)
		counts[i] = a.count[i];
	if (pending)
		*pending = a.pending != 0;
	return 0;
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

unsigned sgx_winsys_submitted(const struct sgx_winsys *ws)
{
	return ws ? ws->submitted : 0u;
}

/* Wait only if the render numbered seq has not ended. At most one render is
 * ever outstanding, so anything older has already ended and returns at once;
 * waiting for everything instead is what serialised the CPU behind the GPU. */
int sgx_wait_seq(struct sgx_winsys *ws, unsigned seq)
{
	if (!ws)
		return 0;
	if ((int)(ws->completed - seq) >= 0 && !ws->twod_busy)
		return 0;
	return sgx_wait_idle(ws);
}

/* Named by the frame about to be submitted, so it is idle again once that
 * submit's render has ended. */
void sgx_bo_mark_busy(struct sgx_winsys *ws, struct sgx_bo *bo)
{
	if (ws && bo)
		bo->busy_gen = ws->submitted + 1u;
}

int sgx_bo_is_busy(const struct sgx_winsys *ws, const struct sgx_bo *bo)
{
	return ws && bo && ws->busy && bo->busy_gen > ws->completed;
}

int sgx_bo_needs_wait(const struct sgx_winsys *ws, const struct sgx_bo *bo)
{
	return ws && (ws->twod_busy || sgx_bo_is_busy(ws, bo));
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
		fprintf(sgx_ws_log(), "sgx: use base: va 0x%llx size %u dm %u -> "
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
	/* The kernel decides whether an address is free, and it is the only
	 * one that can: this layer's list of live ranges is a mirror, and a
	 * mirror that has drifted refuses a bind the kernel would have taken.
	 * There used to be a check here that did exactly that. It was added
	 * to give a nicer error for a page the kernel reserved inside this
	 * window, which the 2D block no longer has - and what it cost was
	 * that any disagreement between the two became a render target that
	 * did not get bound at all, which the part reports as a fault inside
	 * the target's own address. */

	/* The job's stream carries this object at the address it has now. */
	twod_flush_named(ws, bo, "bind");

	memset(&a, 0, sizeof a);
	a.handle = bo->handle;
	a.gpu_va = va;
	a.size = bo->size;
	a.window = window;
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_VM_BIND, &a);
	if (SGX_ENVS_WS("SGX_DEBUG"))
		fprintf(sgx_ws_log(), "sgx: bind fd %d win %u handle %u at 0x%llx "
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
	/* the kernel flushed the pages it bound */
	bo->cpu_dirty = 0;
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
	twod_flush_named(ws, bo, "unbind");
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
/* How far past a refused address to look next, and how many times. The
 * kernel's own reservations are megabytes wide, so a page at a time would
 * cross the scenes in two thousand ioctls; the two together bound the search
 * at a whole window. */
#define SGX_BIND_STEP		0x10000ull
#define SGX_BIND_MAX_TRIES	512u

static uint64_t range_find(struct sgx_winsys *ws, uint32_t window,
			   uint64_t size, uint64_t above)
{
	uint64_t va = (win[window].dyn + 0xfff) & ~0xfffull;

	if (above > va)
		va = (above + 0xfff) & ~0xfffull;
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
	/* The gap list is this file's own bindings, and the kernel reserves
	 * address space nothing here ever asked for: the scenes, the DPM's
	 * page table and the out-of-memory table all sit in the scene window.
	 * So a gap that looks free can still come back EEXIST - and a refused
	 * bind is a context that draws nothing at all, which is worth more
	 * than one ioctl to avoid. Step over the reservation and take the next
	 * gap instead of giving up. */
	{
		unsigned tries;

		for (tries = 0, va = range_find(ws, window, bo->size, 0);
		     va && tries < SGX_BIND_MAX_TRIES;
		     tries++, va = range_find(ws, window, bo->size,
					      va + SGX_BIND_STEP)) {
			ret = bind_at(ws, bo, window, va);
			if (!ret) {
				if (va + bo->size > ws->next[window])
					ws->next[window] = va + bo->size;
				return 0;
			}
			if (ret != -EEXIST)
				return ret;
		}
	}
	return -ENOSPC;
}

/* Give an unbound buffer back to the kernel. The mapping goes with it:
 * nothing else drops it, so a client that allocates and frees - a display
 * server does it per pixmap - exhausts its address space rather than its
 * memory. */
static void bo_close(struct sgx_winsys *ws, struct sgx_bo *bo)
{
	struct drm_gem_close c;

	if (bo->map && ws->ops.munmap)
		ws->ops.munmap(ws->ops.dev, bo->map, (size_t)bo->size);

	memset(&c, 0, sizeof c);
	c.handle = bo->handle;
	(void)ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_GEM_CLOSE, &c);
	memset(bo, 0, sizeof(*bo));
}

void sgx_bo_free(struct sgx_winsys *ws, struct sgx_bo *bo)
{
	unsigned i;

	if (!ws || !bo || !bo->handle)
		return;
	/* Named by a promised blit, and about to be parked or closed. */
	twod_flush_named(ws, bo, "free");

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
	 * already holding enough.
	 *
	 * A parked buffer keeps its mapping and the cache must not take it
	 * away: the pointer can still be held elsewhere - the context's own
	 * vertex buffer entries name it, and the draw module reads the
	 * caller's arrays through it - so an entry closed to make room for
	 * another faulted in JIT-compiled shader code reading a vertex array
	 * that had just been unmapped. That is why the cache is bounded by
	 * its slots and its byte cap and never evicts: the winsys cannot know
	 * what still points into a mapping it handed out. The binding has just been dropped above and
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

	bo_close(ws, bo);
}

/* Hand back what the cache holds. The kernel closes handles only when the
 * file descriptor goes, so a winsys destroyed with entries parked leaked
 * their objects and mappings for the rest of the process: destroy calls
 * this, and so may a caller under memory pressure. */
void sgx_bo_cache_drain(struct sgx_winsys *ws)
{
	unsigned i;

	if (!ws)
		return;
	for (i = 0; i < SGX_BO_CACHE_NUM; i++) {
		if (!ws->cache[i].valid)
			continue;
		ws->cached_bytes -= ws->cache[i].bo.size;
		ws->cache[i].valid = 0;
		bo_close(ws, &ws->cache[i].bo);
	}
}

unsigned sgx_bo_cache_count(const struct sgx_winsys *ws)
{
	unsigned i, n = 0;

	if (!ws)
		return 0;
	for (i = 0; i < SGX_BO_CACHE_NUM; i++)
		n += ws->cache[i].valid;
	return n;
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

	/* The ordering rule, kept: every blit promised before this frame has
	 * run before the frame does. The kernel drains a render before it
	 * runs a job, and this drains the jobs before a render - so the two
	 * never overlap, whatever memory they name. */
	twod_flush_all(ws, "submit");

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
	/* Cleared whether or not the submit succeeds: the arming belongs to
	 * the frame that has just been handed over, and a frame that was
	 * refused took its armed objects with it. */
	if (ws->vistest_next) {
		a.flags |= SGX_SUBMIT_VISTEST;
		ws->vistest_next = 0;
	}
	if (ws->msaa_axis == 2)
		a.flags |= SGX_SUBMIT_MSAA_2X2;
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_SUBMIT, &a);
	if (!ret && out_fence)
		*out_fence = a.out_sync_fd;
	/* SGX_SUBMIT_DEFER_WAIT's contract: the next submit drains the render
	 * before it reprograms anything, refused or not. So whatever was
	 * outstanding has ended now - and not counting it is what left every
	 * fence meaning "wait for everything". */
	if (ws->busy) {
		ws->busy = 0;
		ws->completed++;
	}
	if (!ret) {
		ws->submitted++;
		if (ws->async) {
			ws->busy = 1;
			ws->deferred++;
		} else {
			ws->completed++;	/* ended before the ioctl came back */
		}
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

/* ---- the 2D block ---- */

/* Drain this CPU's write-combining buffers.
 *
 * Every surface the engine reads was filled through a write-combining
 * mapping, and a write-combining buffer is emptied by a store fence on the
 * CPU that filled it. The kernel fences before it pushes the stream, but by
 * then the thread may be on another CPU and the buffer holding the last of
 * the pixels is on the one it left - which is the reasoning sgx_flush()
 * already carries for a frame's own contents, and the 2D path had no fence at
 * all. A source the CPU wrote and the engine then read as zeros is what that
 * costs; XPutImage is the case with no render behind it, so nothing else
 * could have made those bytes visible.
 *
 * Cheap enough to do at both ends: once where the caller's writes just
 * happened, and once where the job is handed over. */
static void twod_store_fence(void)
{
#if defined(__i386__) || defined(__x86_64__)
	__builtin_ia32_sfence();
#else
	__sync_synchronize();
#endif
}

struct sgx_twod {
	struct sgx_winsys *ws;
	uint32_t *w;			/* the stream, grown as blits are added */
	unsigned n, cap;
	/* Every object the stream names, by GEM handle. Not by struct address:
	 * the driver above holds one object through several struct sgx_bo of
	 * its own - the context copies the render target and each texture slot
	 * by value, and the buffer cache parks and hands back copies - so a
	 * pointer match misses the very rebind and free twod_flush_named() is
	 * there to catch, and can match a struct that has since been reused
	 * for a different handle. The handle is what the kernel is given and
	 * what identifies the object. */
	struct { uint32_t handle; } *named;
	unsigned nh, hcap;
	unsigned blits;
	/* What the engine currently has bound, so a surface is described once
	 * per run of blits into it rather than once per blit, and the offset
	 * each was described at - the address is what the stream carries, and
	 * an object that moved between two blits of one job needs describing
	 * again however alike the two surfaces look. */
	struct sgx_twod_surf dst, src;
	uint32_t dst_off, src_off;
	int dst_set, src_set;
	/* Blits per job before it is submitted on its own: SGX_2D_BATCH, and
	 * unlimited by default. Multi-blit streams are the vendor's shape;
	 * this is the knob that tests one blit per job on hardware. */
	unsigned batch;
};

int sgx_twod_available(struct sgx_winsys *ws)
{
	struct drm_sgx_get_param p;

	if (!ws)
		return 0;
	if (ws->twod < 0) {
		memset(&p, 0, sizeof p);
		p.param = SGX_PARAM_TWOD_BASE;
		ws->twod = !ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_GET_PARAM,
					  &p) && !SGX_ENVS_WS("SGX_NO_2D");
		/* Whatever the kernel says, rather than a copy of it: the base
		 * is the kernel's own page, outside every window, and a
		 * surface is reachable when it falls inside the 28-bit offset
		 * field from there - which twod_surf_offset() is what tests. */
		ws->twod_base = p.value;
		/* Said once, and not only under SGX_DEBUG. Whether the block
		 * is in use is a variable experiments are controlled on, and
		 * an environment variable set on the wrong process reads as a
		 * control that is not one - the same trap
		 * LIBGL_ALWAYS_SOFTWARE=1 on an X server is. This line is in
		 * the log of the process that actually reads the switch. */
		fprintf(sgx_ws_log(),
			"sgx: 2D block %s (SGX_NO_2D %s, base 0x%llx, reach to 0x%llx)\n",
			ws->twod > 0 ? "in use" : "not in use",
			SGX_ENVS_WS("SGX_NO_2D") ? "set" : "unset",
			(unsigned long long)ws->twod_base,
			(unsigned long long)(ws->twod_base + SGX_2D_REACH));
	}
	return ws->twod > 0;
}

uint64_t sgx_twod_base(struct sgx_winsys *ws)
{
	return sgx_twod_available(ws) ? ws->twod_base : 0;
}

struct sgx_twod *sgx_twod_begin(struct sgx_winsys *ws)
{
	struct sgx_twod *t;
	const char *e;

	if (!sgx_twod_available(ws))
		return NULL;
	t = calloc(1, sizeof *t);
	if (!t)
		return NULL;
	t->ws = ws;
	e = getenv("SGX_2D_BATCH");
	t->batch = e && *e ? (unsigned)strtoul(e, NULL, 0) : 0u;
	return t;
}

static int twod_room(struct sgx_twod *t, unsigned dwords)
{
	if (t->n + dwords > t->cap) {
		unsigned cap = t->cap ? t->cap * 2u : 64u;
		uint32_t *w;

		while (cap < t->n + dwords)
			cap *= 2u;
		w = realloc(t->w, cap * sizeof *w);
		if (!w)
			return -ENOMEM;
		t->w = w;
		t->cap = cap;
	}
	return 0;
}

static int twod_name(struct sgx_twod *t, const struct sgx_bo *bo)
{
	unsigned i;

	if (!bo || !bo->handle)
		return -EINVAL;
	for (i = 0; i < t->nh; i++)
		if (t->named[i].handle == bo->handle)
			return 0;
	if (t->nh == t->hcap) {
		unsigned cap = t->hcap ? t->hcap * 2u : 8u;
		void *h = realloc(t->named, cap * sizeof *t->named);

		if (!h)
			return -ENOMEM;
		t->named = h;
		t->hcap = cap;
	}
	t->named[t->nh].handle = bo->handle;
	t->nh++;
	return 0;
}

static int twod_names(const struct sgx_twod *t, const struct sgx_bo *bo)
{
	unsigned i;

	if (!bo || !bo->handle)
		return 0;
	for (i = 0; t && i < t->nh; i++)
		if (t->named[i].handle == bo->handle)
			return 1;
	return 0;
}

/* The offset a surface word carries, or -ERANGE for one the engine cannot
 * reach: unbound, in another window, above the 28-bit field, or with rows
 * past the object. rows is how many the caller will touch from the top. */
static int twod_surf_offset(const struct sgx_winsys *ws,
			    const struct sgx_twod_surf *s, unsigned rows,
			    uint32_t *out)
{
	uint64_t at;

	if (!s || !s->bo || !s->bo->gpu_va || s->bo->window != SGX_VM_SURFACE)
		return -ERANGE;
	at = s->bo->gpu_va + s->offset;
	if (at < ws->twod_base || at - ws->twod_base >= SGX_2D_REACH)
		return -ERANGE;
	if (!s->stride || (s->stride & 3u) ||
	    s->stride > SGX_2D_SURF_STRIDE_MASK || (s->offset & 3u))
		return -EINVAL;
	if (!sgx_2d_format_bpp(s->format))
		return -EINVAL;
	if ((uint64_t)s->offset + (uint64_t)rows * s->stride > s->bo->size)
		return -EINVAL;
	*out = (uint32_t)(at - ws->twod_base);
	return 0;
}

static int twod_same_surf(const struct sgx_twod_surf *a,
			  const struct sgx_twod_surf *b)
{
	return a->bo == b->bo && a->offset == b->offset &&
	       a->stride == b->stride && a->format == b->format;
}

static int twod_submit(struct sgx_twod *t);

/* Describe a surface to the engine if it is not the one it has. The vendor
 * driver puts a FENCE before every blit after the first and before a
 * surface it re-describes (psb_accel.c:752, :801, :902); the same shape here. */
static int twod_bind(struct sgx_twod *t, unsigned bh,
		     const struct sgx_twod_surf *s, uint32_t off)
{
	struct sgx_twod_surf *cur = bh == SGX_2D_DST_SURF_BH ? &t->dst : &t->src;
	uint32_t *curoff = bh == SGX_2D_DST_SURF_BH ? &t->dst_off : &t->src_off;
	int *set = bh == SGX_2D_DST_SURF_BH ? &t->dst_set : &t->src_set;
	int ret;

	if (*set && *curoff == off && twod_same_surf(cur, s))
		return 0;
	ret = twod_room(t, 2);
	if (ret)
		return ret;
	/* Named before it is described, so a job that cannot record the object
	 * has not already written the block that reaches its memory. */
	ret = twod_name(t, s->bo);
	if (ret)
		return ret;
	t->w[t->n++] = sgx_2d_surf_word(bh, s->format, s->stride);
	t->w[t->n++] = off & SGX_2D_ADDR_MASK;
	*cur = *s;
	*curoff = off;
	*set = 1;
	return 0;
}

/* A job that has grown to the kernel's limit, or to the batch size, goes on
 * its own; the caller's next blit starts a fresh one. */
static int twod_make_room(struct sgx_twod *t, unsigned dwords)
{
	if (t->n + dwords + 1u + SGX_2D_TRAILER_DWORDS > SGX_2D_MAX_DWORDS ||
	    (t->batch && t->blits >= t->batch))
		return twod_submit(t);
	return 0;
}

static int twod_fence(struct sgx_twod *t)
{
	int ret = twod_room(t, 1);

	if (ret)
		return ret;
	if (t->blits)
		t->w[t->n++] = SGX_2D_FENCE_BH;
	return 0;
}

/* Where a job stood before a blit started appending to it, so a blit that
 * cannot be completed leaves nothing behind. A surface block with no blit
 * after it is not inert: it describes what the engine draws into next, and
 * the job carries it into whatever is appended after. */
struct twod_mark {
	unsigned n, nh;
	struct sgx_twod_surf dst, src;
	uint32_t dst_off, src_off;
	int dst_set, src_set;
};

static void twod_mark_take(const struct sgx_twod *t, struct twod_mark *m)
{
	m->n = t->n;
	m->nh = t->nh;
	m->dst = t->dst;
	m->src = t->src;
	m->dst_off = t->dst_off;
	m->src_off = t->src_off;
	m->dst_set = t->dst_set;
	m->src_set = t->src_set;
}

static void twod_rewind(struct sgx_twod *t, const struct twod_mark *m)
{
	t->n = m->n;
	t->nh = m->nh;
	t->dst = m->dst;
	t->src = m->src;
	t->dst_off = m->dst_off;
	t->src_off = m->src_off;
	t->dst_set = m->dst_set;
	t->src_set = m->src_set;
}

int sgx_twod_copy(struct sgx_twod *t, const struct sgx_twod_surf *dst,
		  int dx, int dy, const struct sgx_twod_surf *src,
		  int sx, int sy, int w, int h)
{
	uint32_t doff, soff, order;
	struct twod_mark mark;
	int ret;

	if (!t || !dst || !src || w <= 0 || h <= 0 || dx < 0 || dy < 0 ||
	    sx < 0 || sy < 0)
		return -EINVAL;
	if (dst->format != src->format)
		return -EINVAL;
	if (dx + w > (int)SGX_2D_COORD_MAX + 1 ||
	    dy + h > (int)SGX_2D_COORD_MAX + 1 ||
	    sx + w > (int)SGX_2D_COORD_MAX + 1 ||
	    sy + h > (int)SGX_2D_COORD_MAX + 1)
		return -EINVAL;
	ret = twod_surf_offset(t->ws, dst, (unsigned)(dy + h), &doff);
	if (ret)
		return ret;
	ret = twod_surf_offset(t->ws, src, (unsigned)(sy + h), &soff);
	if (ret)
		return ret;
	ret = twod_make_room(t, 2 + 2 + 1 + 4);
	if (ret)
		return ret;
	twod_mark_take(t, &mark);
	/* Within one surface the walk has to start at the far corner when the
	 * destination is below or to the right of the source, or the copy
	 * reads what it has already written - psbAccelCopyDirection() at
	 * psb_accel.c:396 and the overlap fix at :990-1006. */
	order = SGX_2D_COPYORDER_TL2BR;
	if (twod_same_surf(dst, src) && dx < sx + w && sx < dx + w &&
	    dy < sy + h && sy < dy + h) {
		int xback = dx > sx, yback = dy > sy;

		order = xback ? (yback ? SGX_2D_COPYORDER_BR2TL :
					 SGX_2D_COPYORDER_TR2BL)
			      : (yback ? SGX_2D_COPYORDER_BL2TR :
					 SGX_2D_COPYORDER_TL2BR);
		if (xback) {
			sx += w - 1;
			dx += w - 1;
		}
		if (yback) {
			sy += h - 1;
			dy += h - 1;
		}
	}
	ret = twod_fence(t);
	if (!ret)
		ret = twod_bind(t, SGX_2D_DST_SURF_BH, dst, doff);
	if (!ret)
		ret = twod_bind(t, SGX_2D_SRC_SURF_BH, src, soff);
	if (!ret)
		ret = twod_room(t, 5);
	if (ret) {
		twod_rewind(t, &mark);
		return ret;
	}
	t->w[t->n++] = SGX_2D_SRC_OFF_BH | SGX_2D_XY(sx, sy);
	t->w[t->n++] = SGX_2D_BLIT_BH | SGX_2D_ROT_NONE | order |
		       SGX_2D_USE_FILL | SGX_2D_ROP3(SGX_2D_ROP_SRCCOPY);
	t->w[t->n++] = 0;		/* the fill word USE_FILL asks for */
	t->w[t->n++] = SGX_2D_XY(dx, dy);
	t->w[t->n++] = SGX_2D_XY(w, h);
	t->blits++;
	return 0;
}

int sgx_twod_fill(struct sgx_twod *t, const struct sgx_twod_surf *dst,
		  int x, int y, int w, int h, uint32_t argb)
{
	uint32_t doff;
	struct twod_mark mark;
	int ret;

	if (!t || !dst || w <= 0 || h <= 0 || x < 0 || y < 0)
		return -EINVAL;
	if (x + w > (int)SGX_2D_COORD_MAX + 1 || y + h > (int)SGX_2D_COORD_MAX + 1)
		return -EINVAL;
	ret = twod_surf_offset(t->ws, dst, (unsigned)(y + h), &doff);
	if (ret)
		return ret;
	ret = twod_make_room(t, 2 + 4);
	if (ret)
		return ret;
	twod_mark_take(t, &mark);
	ret = twod_fence(t);
	if (!ret)
		ret = twod_bind(t, SGX_2D_DST_SURF_BH, dst, doff);
	if (!ret)
		ret = twod_room(t, 4);
	if (ret) {
		twod_rewind(t, &mark);
		return ret;
	}
	t->w[t->n++] = SGX_2D_BLIT_BH | SGX_2D_ROT_NONE |
		       SGX_2D_COPYORDER_TL2BR | SGX_2D_USE_FILL |
		       SGX_2D_ROP3(SGX_2D_ROP_PATCOPY);
	t->w[t->n++] = argb;
	t->w[t->n++] = SGX_2D_XY(x, y);
	t->w[t->n++] = SGX_2D_XY(w, h);
	t->blits++;
	return 0;
}

unsigned sgx_twod_count(const struct sgx_twod *t)
{
	return t ? t->blits : 0u;
}

/* Hand the stream to the kernel and start the job over. */
static int twod_submit(struct sgx_twod *t)
{
	struct drm_sgx_blit a;
	struct sgx_winsys *ws = t->ws;
	uint32_t *handles;
	unsigned i;
	int ret;

	/* Nothing to run, and nothing may be left behind either: dwords with
	 * no blit among them are a surface description the next job would
	 * open with, naming an address that is a flush old. */
	if (!t->blits) {
		t->n = 0;
		t->nh = 0;
		t->dst_set = t->src_set = 0;
		return 0;
	}
	handles = calloc(t->nh ? t->nh : 1u, sizeof *handles);
	if (!handles)
		return -ENOMEM;
	for (i = 0; i < t->nh; i++)
		handles[i] = t->named[i].handle;
	memset(&a, 0, sizeof a);
	a.stream = (uint64_t)(uintptr_t)t->w;
	a.stream_count = t->n;
	a.bo_handles = (uint64_t)(uintptr_t)handles;
	a.bo_count = t->nh;
	a.in_sync_fd = -1;
	a.out_sync_fd = -1;
	twod_store_fence();
	/* Deferred when asked for: the ioctl then comes back once the stream
	 * is on the engine, and the kernel drains it wherever it drains a
	 * deferred render - the next submit, a bind, a wait. Off unless
	 * SGX_2D_ASYNC asks, because the queue is what removed the round trip
	 * per copy and this only removes the one per flush. */
	if (SGX_ENVS_WS("SGX_2D_ASYNC"))
		a.flags |= SGX_BLIT_DEFER_WAIT;
	ret = ws->ops.ioctl(ws->ops.dev, DRM_IOCTL_SGX_BLIT, &a);
	if (sgx_ws_debug())
		fprintf(sgx_ws_log(), "sgx: 2D job: %u blit(s), %u dword(s), %u "
			"object(s) -> %d\n", t->blits, t->n, t->nh, ret);
	/* A job the kernel ran drained the deferred render on the way in, so
	 * what was outstanding is done and the next map or rebind need not
	 * wait for it again.
	 *
	 * Only a job it ran. The argument checks at the head of the ioctl
	 * come before that drain, so a refused job has drained nothing - and
	 * recording it as drained is worse than doing nothing at all: it
	 * takes ws->busy down, and with it every later sgx_wait_idle() and
	 * every sgx_bo_is_busy(). The guard in sgx_use_target() that keeps a
	 * render target from moving out from under a running render is one of
	 * those, and what it prevents is a copy that comes back black. Left
	 * set, the cost is one wait that finds nothing to do. */
	if (!ret && ws->busy) {
		if (SGX_ENVS_WS("SGX_ASYNC_STATS"))
			wait_count(ws, "sgx_twod");
		ws->busy = 0;
		ws->completed++;
	}
	if (!ret) {
		ws->twod_jobs++;
		ws->twod_blits += t->blits;
		if (a.flags & SGX_BLIT_DEFER_WAIT)
			ws->twod_busy = 1;
	}
	free(handles);
	t->n = 0;
	t->nh = 0;
	t->blits = 0;
	t->dst_set = t->src_set = 0;
	return ret;
}

int sgx_twod_end(struct sgx_twod *t)
{
	int ret;

	if (!t)
		return -EINVAL;
	ret = twod_submit(t);
	sgx_twod_abort(t);
	return ret;
}

void sgx_twod_abort(struct sgx_twod *t)
{
	if (!t)
		return;
	free(t->w);
	free(t->named);
	free(t);
}

unsigned sgx_winsys_lost_gen(const struct sgx_winsys *ws)
{
	return ws ? ws->lost_gen : 0;
}

/* ---- the open job ----
 *
 * The blits a caller promises go here and stay until something has to see
 * them. What forces a flush is not a policy choice: the stream carries the
 * addresses the objects had when the blit was appended, and the result is not
 * in memory until the engine has run - so every hook is one of "this object
 * is about to move or go" (twod_flush_named, from bind, unbind and free),
 * "someone is about to look at memory" (sgx_wait_idle) or "a render is about
 * to run" (sgx_submit_oom). The Gallium driver adds the two Mesa asks for by
 * name, flush and flush_resource.
 */
static struct sgx_twod *twod_open(struct sgx_winsys *ws)
{
	if (!ws->job)
		ws->job = sgx_twod_begin(ws);
	return ws->job;
}

static int twod_flush_all(struct sgx_winsys *ws, const char *why)
{
	int ret;

	if (!ws || !ws->job || !sgx_twod_count(ws->job))
		return 0;
	ws->twod_flushes++;
	if (sgx_ws_debug())
		fprintf(sgx_ws_log(), "sgx: 2D flush (%s): %u blit(s)\n",
			why ? why : "?", sgx_twod_count(ws->job));
	ret = twod_submit(ws->job);
	if (ret)
		fprintf(sgx_ws_log(), "sgx: a 2D job of %u blit(s) was lost: "
			"%d\n", ws->twod_queued, ret);
	ws->twod_queued = 0;
	return ret;
}

static void twod_flush_named(struct sgx_winsys *ws, const struct sgx_bo *bo,
			     const char *why)
{
	if (ws && ws->job && bo && twod_names(ws->job, bo))
		(void)twod_flush_all(ws, why);
}

int sgx_twod_flush(struct sgx_winsys *ws)
{
	return twod_flush_all(ws, "caller");
}

unsigned sgx_twod_pending(const struct sgx_winsys *ws)
{
	return ws && ws->job ? sgx_twod_count(ws->job) : 0u;
}

int sgx_twod_queue_copy(struct sgx_winsys *ws, const struct sgx_twod_surf *dst,
			int dx, int dy, const struct sgx_twod_surf *src,
			int sx, int sy, int w, int h)
{
	struct sgx_twod *t = twod_open(ws);
	int ret;

	if (!t)
		return -ENODEV;
	ret = sgx_twod_copy(t, dst, dx, dy, src, sx, sy, w, h);
	if (!ret) {
		/* Here, rather than only at the flush: this is the CPU the
		 * caller's writes were made on, and the flush may be on
		 * another one an unbounded time later. */
		twod_store_fence();
		ws->twod_queued++;
	}
	return ret;
}

int sgx_twod_queue_fill(struct sgx_winsys *ws, const struct sgx_twod_surf *dst,
			int x, int y, int w, int h, uint32_t argb)
{
	struct sgx_twod *t = twod_open(ws);
	int ret;

	if (!t)
		return -ENODEV;
	ret = sgx_twod_fill(t, dst, x, y, w, h, argb);
	if (!ret) {
		twod_store_fence();
		ws->twod_queued++;
	}
	return ret;
}
