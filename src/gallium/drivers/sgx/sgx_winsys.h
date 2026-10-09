/* SPDX-License-Identifier: MIT */
/*
 * The userspace side of driver/uapi/sgx_drm.h: buffer objects, addresses and
 * submission, with the ioctls behind a vtable so the whole layer can be tested
 * on the host against a mock instead of only on hardware.
 *
 * This is the layer a Gallium driver sits on. It exists before the Gallium
 * driver because the UAPI should be exercised by something real before it is
 * frozen, and because the frame builder that would feed it
 * (tools/xpsb-open/xpsb_frame.c) already works.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#ifndef _SGX_WINSYS_H_
#define _SGX_WINSYS_H_

#include <stddef.h>
#include <stdint.h>

struct sgx_winsys;

struct sgx_bo {
	uint32_t handle;
	uint64_t size;
	uint64_t gpu_va;	/* 0 until bound */
	uint32_t window;
	void *map;
	/* The completion count this buffer is idle after. A render already
	 * fired may still be reading or writing it, and moving its mapping
	 * out from under the core loses what has not been written yet - so
	 * whoever wants to move it waits, but only for a buffer the core can
	 * still be using rather than for the core as a whole. */
	unsigned busy_gen;
	/* written through the CPU mapping since it was last bound */
	unsigned cpu_dirty;
	/* A depth/stencil surface holds what was stored or written into it,
	 * so a frame rendering to it loads it back */
	unsigned zs_valid;
};

/* Every ioctl the winsys makes, so a test can supply its own. */
struct sgx_ioctl_ops {
	int (*ioctl)(void *dev, unsigned long req, void *arg);
	void *(*mmap)(void *dev, uint64_t offset, size_t len);
	/* Optional: a winsys without it leaks a mapping per freed object. */
	void (*munmap)(void *dev, void *addr, size_t len);
	void *dev;
};

struct sgx_winsys *sgx_winsys_create(const struct sgx_ioctl_ops *ops);
void sgx_winsys_destroy(struct sgx_winsys *ws);
/* Whether a render has been lost since this winsys was created. */
int sgx_winsys_lost(const struct sgx_winsys *ws);
/* How many renders have been lost. A caller that reports a reset once per loss
 * compares this with what it last saw; the sticky flag above cannot tell a new
 * loss from an old one. */
unsigned sgx_winsys_lost_gen(const struct sgx_winsys *ws);

/* Waits that have completed, and a note that this buffer is in the frame
 * about to be submitted. Together they say whether moving it has to wait. */
unsigned sgx_winsys_completed(const struct sgx_winsys *ws);
/* Renders handed to the kernel. A fence records it, and the render it names
 * has ended once sgx_winsys_completed() reaches it. */
unsigned sgx_winsys_submitted(const struct sgx_winsys *ws);
/* Wait for the render numbered seq, and only that one. */
int sgx_wait_seq(struct sgx_winsys *ws, unsigned seq);
void sgx_bo_mark_busy(struct sgx_winsys *ws, struct sgx_bo *bo);
int sgx_bo_is_busy(const struct sgx_winsys *ws, const struct sgx_bo *bo);
/* Whether touching the buffer from the CPU has to wait: a render still
 * reading it, or a 2D job, whose targets are not tracked by buffer. */
int sgx_bo_needs_wait(const struct sgx_winsys *ws, const struct sgx_bo *bo);

/* The device the winsys was made from, for the callers that have to hand it
 * back - a pipe_screen is asked for its file descriptor. Negative if the
 * winsys is a test's rather than a device's. */
int sgx_winsys_fd(struct sgx_winsys *ws);
void sgx_winsys_set_fd(struct sgx_winsys *ws, int fd);

int sgx_bo_new(struct sgx_winsys *ws, struct sgx_bo *bo, uint64_t size,
	       uint32_t flags);
int sgx_bo_map(struct sgx_winsys *ws, struct sgx_bo *bo);

/*
 * Address assignment is the winsys's job, not the kernel's - that is what
 * makes the submit path relocation free. Each window is a bump allocator,
 * which is enough for one frame at a time and is where a real allocator goes.
 */
int sgx_bo_bind(struct sgx_winsys *ws, struct sgx_bo *bo, uint32_t window);

/* Bind at an address the caller chooses rather than the next free one.
 *
 * The generated frame streams carry absolute GPU addresses - the heap at
 * 0x20010000, the USSE code at 0x20800000, and so on - so anything replaying
 * such a stream has to put its objects exactly there. Bump-allocating would
 * put the second object immediately after the first and the stream would
 * reference nothing. */
/* Ask the kernel which USE base register covers a range of code, and the
 * offset within it. Relocations of USE_REG/USE_OFFSET records need both. */
/* The console framebuffer as a render target: the kernel maps it at the
 * render-target window and reports its geometry. Nothing is allocated and
 * nothing is copied. */
struct sgx_scanout {
	uint64_t gpu_va;
	uint32_t pitch, width, height, size;
};

int sgx_get_scanout(struct sgx_winsys *ws, struct sgx_scanout *out);

int sgx_use_base(struct sgx_winsys *ws, uint64_t gpu_va, uint32_t size,
		 uint32_t data_master, uint32_t *reg, uint32_t *offset);

/* Take a binding back, so the address it held can be given to another object.
 * A render target's address is fixed by the frame's relocations, so which
 * object is at it changes as the bound framebuffer does. */
int sgx_bo_unbind(struct sgx_winsys *ws, struct sgx_bo *bo);

/* Keep the bump allocator off a range. Some objects have addresses the frame's
 * relocations already name - the render target, the depth buffer and the
 * frame's own texture all sit at fixed places in the surface window - so an
 * allocation that started at the window's beginning would be handed one of
 * them. Call it once, before anything is allocated in that window. */
int sgx_winsys_reserve(struct sgx_winsys *ws, uint32_t window, uint64_t upto);

/* How large a window is, so a caller sizing an allocation against it does not
 * have to carry its own copy of the table. Zero for a window that does not
 * exist. */
uint64_t sgx_window_bytes(uint32_t window);

int sgx_bo_bind_at(struct sgx_winsys *ws, struct sgx_bo *bo, uint32_t window,
		   uint64_t gpu_va);

/* The out-of-memory stream goes with every frame, not only one that runs out:
 * the fire path branches on having been given one. */
int sgx_submit_oom(struct sgx_winsys *ws, const uint32_t *ta, uint32_t ta_dwords,
		   const uint32_t *raster, uint32_t raster_dwords,
		   const uint32_t *oom, uint32_t oom_dwords,
		   struct sgx_bo *const *bos, uint32_t nbo,
		   uint32_t width, uint32_t height, int *out_fence);

int sgx_submit(struct sgx_winsys *ws, const uint32_t *ta, uint32_t ta_dwords,
	       const uint32_t *raster, uint32_t raster_dwords,
	       struct sgx_bo *const *bos, uint32_t nbo,
	       uint32_t width, uint32_t height, int *out_fence);

uint64_t sgx_window_start(uint32_t window);
uint64_t sgx_window_size(uint32_t window);

/* Release a buffer object: unbind it if it is bound, then either park it in
 * the winsys' cache for the next allocation of its size or, when the cache is
 * full or SGX_NO_BO_CACHE is set, close the handle. A parked object is still
 * the winsys' to close: the drain does that for every entry, and destroying
 * the winsys drains it, so nothing outlives the winsys but what a caller
 * still holds. The count is for callers that want to account for what is
 * parked - a test that checks nothing leaked asks it, or drains and counts
 * the closes.
 */
void sgx_bo_free(struct sgx_winsys *ws, struct sgx_bo *bo);
void sgx_bo_cache_drain(struct sgx_winsys *ws);
unsigned sgx_bo_cache_count(const struct sgx_winsys *ws);

/*
 * Deferred waiting.
 *
 * With it on, the submit ioctl comes back once the render is fired rather than
 * once it has ended, so the application builds the next frame while the core
 * is still on this one. The wait does not go away, it moves: the kernel drains
 * it at the head of the next submit, and sgx_wait_idle() is where userspace
 * drains it before it touches anything the render may still be reading.
 *
 * That makes every caller of this layer responsible for one rule: nothing may
 * read or overwrite GPU-visible memory between a submit and the next
 * sgx_wait_idle(). sgx_resource_map() and sgx_flush() are where that is
 * honoured, so a caller going through them does not have to think about it.
 *
 * Off unless asked for, and never on a winsys without a real device behind it.
 */
void sgx_winsys_set_async(struct sgx_winsys *ws, int on);

/* Multisampling for the frames that follow. samples is XPSB_MSAA_1X or
 * XPSB_MSAA_4X; anything else is refused with -EINVAL rather than rounded,
 * because the kernel sizes the scene's region-header array from this and a
 * count it did not expect has the tiler write past the end of it. */
int sgx_winsys_set_msaa(struct sgx_winsys *ws, unsigned samples);
unsigned sgx_winsys_msaa(const struct sgx_winsys *ws);

/* Wait for a deferred render to end. A no-op when none is outstanding.
 *
 * The site name is not decoration: how much a frame actually overlaps is
 * exactly the question of which of these ten places the wait lands in, and
 * that cannot be reasoned about from the source - SGX_ASYNC_STATS=1 prints the
 * tally when the winsys goes. The macro fills it in, so callers write
 * sgx_wait_idle(ws) as they would any other. */
int sgx_wait_idle_where(struct sgx_winsys *ws, const char *where);
#define sgx_wait_idle(ws) sgx_wait_idle_where((ws), __func__)

/*
 * The ISP's visibility counters, which is what an occlusion query counts.
 *
 * Eight of them and they are device registers on this core, so the kernel is
 * what reads them: it harvests all eight when a render armed for them ends,
 * adds them into a per-file running total and clears the registers - the same
 * accumulate-and-clear the vendor's microkernel does per render
 * (3d.asm:714-776). What comes back here is that total, so a caller reads it
 * once before a query and once after and takes the difference; a query that
 * spanned several frames has every one of them in it.
 *
 * A frame is armed by sgx_vistest_arm(), which the next submit consumes: a
 * frame that has no visibility-tested object costs the kernel nothing.
 */
#define SGX_VISTEST_COUNTERS	8

void sgx_vistest_arm(struct sgx_winsys *ws);
/* The totals. With wait, drains a deferred render first, so what comes back
 * includes the frame the last submit fired; without it, *pending says a render
 * of this file's is still outstanding and a count in it has not landed.
 * counts[] takes SGX_VISTEST_COUNTERS entries. */
int sgx_vistest_read(struct sgx_winsys *ws, int wait, uint64_t *counts,
		     int *pending);

/* A winsys on a real DRM file descriptor: the ioctl and mmap the tests
 * inject, done for real. Kept separate from sgx_winsys_create() so the tests
 * can supply their own without this file ever opening anything. */
struct sgx_winsys *sgx_winsys_create_drm(int fd);

/*
 * The 2D block: copies and solid fills without a scene, a shader or the
 * tiler. A job is built here in the engine's own block-header format
 * (kernel/sgx_twod.h) and handed to DRM_IOCTL_SGX_BLIT, which checks every
 * block, appends its own completion and returns once the engine has finished
 * - so a job is complete when sgx_twod_end() comes back, and the kernel has
 * drained any deferred render before running it.
 *
 * A surface is a bound object in the surface window, an offset into it, a
 * byte stride and a 2D format code. The engine reaches the first 256 MiB of
 * that window: the offset field is 28 bits from BIF_TWOD_REQ_BASE.
 */
struct sgx_twod_surf {
	const struct sgx_bo *bo;
	uint32_t offset;		/* bytes into the object */
	uint32_t stride;		/* bytes per row, a multiple of 4 */
	uint32_t format;		/* SGX_2D_FMT_* */
};

struct sgx_twod;

/* Nonzero if the kernel has the 2D path. Asked once. */
int sgx_twod_available(struct sgx_winsys *ws);
/* Where the engine's offsets are based, once available. */
uint64_t sgx_twod_base(struct sgx_winsys *ws);

/* A job to add copies and fills to. NULL if the kernel has no 2D path. */
struct sgx_twod *sgx_twod_begin(struct sgx_winsys *ws);

/* A w by h copy from (sx, sy) of src to (dx, dy) of dst, both in pixels of
 * the surfaces' formats, which must match. Overlap within one surface is
 * handled by walking the rectangle in the safe order. -ERANGE if a surface
 * is not one the engine can reach, -EINVAL if the rectangle does not fit. */
int sgx_twod_copy(struct sgx_twod *t, const struct sgx_twod_surf *dst,
		  int dx, int dy, const struct sgx_twod_surf *src,
		  int sx, int sy, int w, int h);

/* Fill w by h at (x, y) with a colour in ARGB8888, which the engine converts
 * to the destination's format. */
int sgx_twod_fill(struct sgx_twod *t, const struct sgx_twod_surf *dst,
		  int x, int y, int w, int h, uint32_t argb);

/* Submit what was added and free the job. Zero once the engine has done all
 * of it; a job with nothing in it costs no ioctl. */
int sgx_twod_end(struct sgx_twod *t);
void sgx_twod_abort(struct sgx_twod *t);

/* Blits added so far, and the dwords they take. */
unsigned sgx_twod_count(const struct sgx_twod *t);

/*
 * The open job.
 *
 * A job costs one synchronous ioctl, so a caller that makes one per copy pays
 * a round trip per glyph. These append to a job the winsys keeps open and
 * hand it to the kernel only when something has to observe the result: a CPU
 * map or any other sgx_wait_idle(), a bind, unbind or free of a buffer the
 * job names, a 3D frame, or sgx_twod_flush() by name. The ordering rule is
 * unchanged - a blit still never overlaps a render that touches the same
 * memory - because the frame path flushes the job before it fires and the
 * kernel drains a render before it runs a job.
 *
 * What this costs: a queued blit has been promised, not done. If the job is
 * later refused or lost the copy is gone, where an immediate job could still
 * have fallen back to the CPU - so everything a job can be refused for is
 * checked here, at append time, and a lost job is reported.
 */
int sgx_twod_queue_copy(struct sgx_winsys *ws, const struct sgx_twod_surf *dst,
			int dx, int dy, const struct sgx_twod_surf *src,
			int sx, int sy, int w, int h);
int sgx_twod_queue_fill(struct sgx_winsys *ws, const struct sgx_twod_surf *dst,
			int x, int y, int w, int h, uint32_t argb);
/* Hand the open job to the kernel now. Zero when there was nothing to do. */
int sgx_twod_flush(struct sgx_winsys *ws);
/* Blits promised and not yet submitted. */
unsigned sgx_twod_pending(const struct sgx_winsys *ws);

#endif
