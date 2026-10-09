/* The driver-side context - see sgx_context.h.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include "sgx_context.h"
#include "sgx_hwtcl.h"
#include "sgx_cookie.h"
#include "sgx_drm.h"
#include "xpsb_frame.h"
#include "xpsb_shader.h"
#include "sgx_sampler.h"
#include "usse_isa.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <stdarg.h>
#include <time.h>

/* SGX535 rev 1.2.1 enables neither workaround; see sgx_cookie.h. *//* getenv() is a linear scan of the environment, and this file asks it about
 * twenty times per draw record. What it answers cannot change during a run, so
 * each site remembers it. Measured on ioquake3, where the per-draw and
 * per-record diagnostics were a large part of a frame's CPU time. */
#define SGX_ENV(name) __extension__({					\
	static int sgx_env_cached_ = -1;				\
	if (sgx_env_cached_ < 0)					\
		sgx_env_cached_ = getenv(name) != NULL;			\
	sgx_env_cached_;						\
})

/* The same for a knob whose value is read, not just its presence. getenv() is
 * a linear scan of the environment and glibc's does a strncmp per entry, which
 * measured at nearly two fifths of ioquake3's CPU once the per-record loops
 * below started asking it per record and per texture unit. The answer cannot
 * change during a run, so each site remembers it. */
#define SGX_ENVS(name) __extension__({					\
	static const char *sgx_envs_cached_;				\
	static int sgx_envs_got_;					\
	if (!sgx_envs_got_) {						\
		sgx_envs_cached_ = getenv(name);			\
		sgx_envs_got_ = 1;					\
	}								\
	sgx_envs_cached_;						\
})


/* Whether the MTE applies the viewport, rather than a shader epilogue reading
 * it out of the vertex record. The vendor programs group 8 of the state block
 * and clears bit 16 of group 12; the transform then happens in fixed function
 * after emitvtx (gl-re/hw-tcl-enabling.md).
 *
 * On by default. It is proven in circuit - scaling the group 8 floats by half
 * halves the rendered box, while the same perturbation on the software path
 * changes nothing - and it is what frees record dwords 8..13, so a fragment
 * program with a varying no longer has to be kept off the part's transform.
 * SGX_MTE_VP=0 puts the viewport back in the shader epilogue, which is the
 * arrangement every measurement before 2026-08-28 was taken on.
 *
 * Here rather than in sgx_pipe.c because both layers ask, and the host tests
 * build this file without that one. */
/* Where diagnostics go. The X server closes the driver's stderr, so every
 * sgx_dbg() from inside it is lost and the whole 2D path has to be debugged
 * blind - which is why SGX_LOG names a file instead. Opened once, appended to,
 * line buffered so a lockup still leaves the last line on disk. */
FILE *sgx_log(void)
{
	static FILE *f;
	static int tried;

	if (!tried) {
		const char *e = SGX_ENVS("SGX_LOG");

		tried = 1;
		if (e && *e) {
			f = fopen(e, "ae");
			if (f)
				setvbuf(f, NULL, _IOLBF, 0);
		}
	}
	return f ? f : stderr;
}

int sgx_mte_viewport(void)
{
	static int v = -1;

	if (v < 0) {
		const char *e = SGX_ENVS("SGX_MTE_VP");

		v = !(e && *e == '0');
	}
	return v;
}

static uint32_t sgx_ctx_draw_cmd(const struct sgx_context *ctx, uint32_t n);
static uint32_t sgx_ctx_draw_cmd_for(const struct sgx_context *ctx,
				     unsigned objtype, uint32_t n);
static unsigned sgx_ctx_prim_width(const struct sgx_context *ctx);

static const struct sgx_cookie_caps sgx_caps = { 0, 0 };

/* Which window each object belongs in. Not an allocator choice - the hardware
 * reaches them through different requestors. */
static const uint32_t sgx_ctx_window[SGX_CTX_BO_COUNT] = {
	[SGX_CTX_BO_PARAM]    = SGX_VM_PARAM,
	[SGX_CTX_BO_HEAP]     = SGX_VM_PDS,
	[SGX_CTX_BO_TARGET]   = SGX_VM_SURFACE,
	[SGX_CTX_BO_RASTGEOM] = SGX_VM_RASTGEOM,
	[SGX_CTX_BO_USSE]     = SGX_VM_PDS,
	[SGX_CTX_BO_VTX]      = SGX_VM_SCENE,
	[SGX_CTX_BO_DEPTH]    = SGX_VM_SURFACE,
	[SGX_CTX_BO_TEX]      = SGX_VM_SURFACE,
	[SGX_CTX_BO_TEX2]     = SGX_VM_SURFACE,
};

/* Where each object has to sit. The heap and the shader code share a window
 * but not an address, and the frame's relocations are generated against these
 * exact addresses, so they are fixed rather than allocated. */
static const uint64_t sgx_ctx_va[SGX_CTX_BO_COUNT] = {
	/* Moved with its window, which moved to make room for the raster
	 * geometry one below it. */
	[SGX_CTX_BO_PARAM]    = 0x31000000ull,
	[SGX_CTX_BO_HEAP]     = 0x20010000ull,
	[SGX_CTX_BO_TARGET]   = 0x80000000ull,
	[SGX_CTX_BO_RASTGEOM] = 0x30000000ull,
	[SGX_CTX_BO_USSE]     = 0x20800000ull,
	[SGX_CTX_BO_VTX]      = 0x40000000ull,
	[SGX_CTX_BO_DEPTH]    = 0x81200000ull,
	[SGX_CTX_BO_TEX]      = 0x82400000ull,
	[SGX_CTX_BO_TEX2]     = 0x83a00000ull,
};

/* The colour target's window, up to the depth buffer's own address, is cut
 * into slots the size of the target, a megabyte granular. A client cycling
 * several buffers - a double buffered one, or three when Mesa's loader flips
 * - keeps each in a slot of its own, so the incoming one is not moved and the
 * outgoing one stays exactly where the render still running into it expects
 * to find it: the frame is built without waiting for that render. A target
 * too large for two slots keeps the single address and the wait. */
#define SGX_CTX_TARGET_ALIGN	0x00100000ull
#define SGX_CTX_TARGET_REGION	(sgx_ctx_va[SGX_CTX_BO_DEPTH] - \
				 sgx_ctx_va[SGX_CTX_BO_TARGET])

/* Two target slots, off by default: it changes when a frame may be built
 * against a render still running, which is the kind of thing that renders a
 * plausible wrong picture rather than failing. */
static int sgx_target_slots(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = SGX_ENVS("SGX_TARGET_SLOTS");

		on = !(e && *e == '0');
	}
	return on;
}

/* The four surface slots above are sized to the largest thing the caps allow
 * to be bound at each: 18 MiB for the render target and the depth buffer,
 * which at 2048x2048 are 17 with the raster pass's slack, and 22 MiB for the
 * two texture units, which at 2048x2048 with a mip chain are 21. That is 80
 * MiB of the 128 MiB surface window; the winsys bump-allocates above them,
 * from 0x85000000, and the two tables have to agree.
 *
 * They used to be 8 MiB apart, and that was the real ceiling however large the
 * advertised cap was: both a 2048 target and a 2048 chain ran into the next
 * slot and the hardware faulted on an address the object no longer owned.
 * Making them 24 MiB each went too far the other way and starved the bump
 * region, which is where every resource is first bound. Nothing else names
 * these addresses - every descriptor is relocated from what the bind
 * returned. */

/* The sizes the captured frame's buffers had; xpsb_frame_bufs carries the
 * same figures for the buffers that are not sized by the framebuffer. */
static const uint64_t sgx_ctx_size[SGX_CTX_BO_COUNT] = {
	[SGX_CTX_BO_HEAP]     = 7864320ull,
	[SGX_CTX_BO_RASTGEOM] =   98304ull,
	/* Each draw record gets its own program slot in here, so this bounds
	 * how many draws one frame can hold - at 128 KiB it was ninety, and a
	 * game frame is hundreds. The PDS window runs to 0x21000000, which
	 * leaves eight megabytes above the buffer's base. */
	[SGX_CTX_BO_USSE]     = 2097152ull,
	[SGX_CTX_BO_VTX]      = 4554752ull,
	[SGX_CTX_BO_TEX]      =   98304ull,
	[SGX_CTX_BO_TEX2]     =   98304ull,
};

int sgx_context_init(struct sgx_context *ctx, struct sgx_winsys *ws)
{
	if (!ctx || !ws)
		return -EINVAL;
	memset(ctx, 0, sizeof(*ctx));
	ctx->fb.cbuf_format = SGX_CBUF_FMT_NONE;
	ctx->ws = ws;
	ctx->isp_dirty = 1;
	ctx->colormask = 0xfu;
	ctx->vis_reg = -1;		/* no query counting */
	{
		/* A diagnostic knob: each draw record is a primitive block and
		 * the DPM allocates parameter memory per block, so a frame
		 * with several may need a bigger heap than one with one. */
		const char *e = SGX_ENVS("SGX_MAX_PRIMS");

		ctx->max_prims = (e && *e) ? (uint32_t)strtoul(e, NULL, 0) :
				 SGX_DPM_DEFAULT_MAX_PRIMS;
		if (!ctx->max_prims)
			ctx->max_prims = SGX_DPM_DEFAULT_MAX_PRIMS;
	}
	/* The submit comes back once the render is fired, so the application
	 * builds its next frame while the core is still on this one. Every
	 * point that then has to see the result waits for it: the head of the
	 * next flush, every resource map, and pipe_screen::fence_finish.
	 *
	 * SGX_ASYNC=0 puts the wait back inside the ioctl; sgx_async=0 on the
	 * kernel module does the same for a machine that cannot be rebuilt. */
	{
		const char *e = SGX_ENVS("SGX_ASYNC");

		sgx_winsys_set_async(ws, !e || *e != '0');
	}
	ctx->clear_color = XPSB_CLEAR_DEFAULT;
	ctx->clear_depth = 0x3f800000u;
	ctx->blend_op = SGX_BLEND_NONE;
	/* Off until a caller asks. Every frame used to begin by clearing the
	 * target, which is right for something that redraws the whole picture
	 * every time and wrong for everything else: a display server draws
	 * one rectangle and expects the rest of the screen to still be there,
	 * and instead each frame wiped the one before it. */
	ctx->clear_on = 0;
	ctx->zclear_on = 0;
	ctx->line_width = 1.0f;
	ctx->vtx_floats = SGX_VTX_FLOATS;
	/* The render target, the depth buffer and the frame's own texture have
	 * fixed addresses in the surface window, and the frame's relocations
	 * name them. Anything the caller allocates - a texture of its own -
	 * has to come after them, or the first allocation is handed the render
	 * target's address. */
	sgx_winsys_reserve(ws, SGX_VM_SURFACE,
			   sgx_ctx_va[SGX_CTX_BO_TEX2] +
			   sgx_ctx_size[SGX_CTX_BO_TEX2] + 0xfffull);
	return 0;
}

void sgx_context_fini(struct sgx_context *ctx)
{
	unsigned i;

	if (!ctx)
		return;
	free(ctx->dmg_span);
	ctx->dmg_span = NULL;
	/* The context owns its four objects, so it releases them. Zeroing the
	 * struct without this leaves them bound in the kernel for the lifetime
	 * of the file descriptor. */
	for (i = 0; i < SGX_CTX_BO_COUNT; i++) {
		if (ctx->bound[i])
			sgx_bo_free(ctx->ws, &ctx->bo[i]);
		if (ctx->bound_alt[i])
			sgx_bo_free(ctx->ws, &ctx->bo_alt[i]);
	}
	free(ctx->range);
	free(ctx->vtx_row);
	ctx->vtx_row = NULL;
	ctx->vtx_row_cap = 0;
	free(ctx->uni_set);
	free(ctx->uni_set_dwords);
	free(ctx->fs_uni_set);
	free(ctx->fs_uni_set_dwords);
	memset(ctx, 0, sizeof(*ctx));
}

/* Whether a texture keeps an address of its own instead of being cycled
 * through the unit's fixed one. Read here as sgx_pipe.c reads it. */
static int sgx_tex_keep_va(void)
{
	static int v = -1;

	if (v < 0)
		v = SGX_ENVS("SGX_TEX_KEEP_VA") != NULL;
	return v;
}

static int ctx_alloc_into(struct sgx_context *ctx, enum sgx_ctx_bo which,
			  uint64_t size, struct sgx_bo *bo, int *bound,
			  int canonical)
{
	int ret;

	if ((*bound)) {
		if ((*bo).size >= size)
			return 0;
		/* The caller's window grew. These live at fixed addresses and
		 * the raster pass writes the whole target, so keeping the
		 * smaller buffer means writing past the end of its mapping -
		 * an MMU fault, which on this part is a lock that needs the
		 * power button. Replace it at the size now asked for. */
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: ctx_alloc: slot %d grows from "
				"%llu to %llu byte(s)\n", (int)which,
				(unsigned long long)(*bo).size,
				(unsigned long long)size);
		sgx_bo_free(ctx->ws, bo);
		(*bound) = 0;
	}
	ret = sgx_bo_new(ctx->ws, bo, size, 0);
	if (ret) {
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: ctx_alloc: slot %d, %llu bytes: "
				"allocation refused %d\n", (int)which,
				(unsigned long long)size, ret);
		return ret;
	}
	/* The second set takes whatever its window has free. */
	ret = canonical ? sgx_bo_bind_at(ctx->ws, bo, sgx_ctx_window[which],
					 sgx_ctx_va[which]) : -EEXIST;
	/* The canonical address first, because a relocation that can be read
	 * against a known number is worth keeping. But a second context in the
	 * same file has the same canonical address, so a slot large enough to
	 * reach its neighbour's comes back EEXIST - and a slot that fails to
	 * bind is a frame that is never built, which reads as a frame rate
	 * rather than as an error. Every address here is relocated through the
	 * frame's buffer table, so anywhere in the same window will do. */
	if (ret) {
		int any = sgx_bo_bind(ctx->ws, bo,
				      sgx_ctx_window[which]);

		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: ctx_alloc: slot %d, %llu bytes "
				"at 0x%llx: bind refused %d, anywhere %d -> "
				"0x%llx\n", (int)which,
				(unsigned long long)size,
				(unsigned long long)sgx_ctx_va[which], ret, any,
				(unsigned long long)(*bo).gpu_va);
		if (any) {
			/* Loudly, always. A slot that fails to bind is a frame
			 * that is never built, and this driver then reports a
			 * frame rate for frames it never submitted - 26.4 fps
			 * drawing nothing, measured, against 13.6 drawing the
			 * game. A silent -EEXIST here is worth more confusion
			 * than every diagnostic in this file. */
			fprintf(sgx_log(), "sgx: slot %d could not be bound at "
				"0x%llx (%d) or anywhere in its window (%d) - "
				"nothing this context draws will appear\n",
				(int)which,
				(unsigned long long)sgx_ctx_va[which], ret,
				any);
			return ret;
		}
	}
	(*bound) = 1;
	return 0;
}

static int ctx_alloc(struct sgx_context *ctx, enum sgx_ctx_bo which,
		     uint64_t size)
{
	return ctx_alloc_into(ctx, which, size, &ctx->bo[which],
			      &ctx->bound[which], 1);
}

/* The heap the DPM bins a scene into, sized as sgxtri sizes it.
 *
 * The kernel owns the heap now - it has to, because the hardware takes one
 * heap load per boot and every client must share the memory that load
 * describes. This is kept because it is the reasoning about how big the heap
 * has to be, and the kernel's fixed size is checked against it. */
static uint64_t __attribute__((unused))
sgx_dpm_param_bytes(const struct sgx_context *ctx)
{
	uint64_t work = (uint64_t)ctx->cookie[1] * SGX_DPM_BYTES_PER_MTILE +
			(uint64_t)ctx->max_prims * SGX_DPM_BYTES_PER_PRIM *
			SGX_DPM_PRIM_MTILE_SPREAD;
	uint32_t pages = (uint32_t)((work + 4095u) >> 12);
	uint32_t est, cap, first, room;

	if (pages < SGX_DPM_MIN_WORK_PAGES)
		pages = SGX_DPM_MIN_WORK_PAGES;
	est = pages + SGX_DPM_RESERVE_PAGES;

	/* Map more than the kernel hands the DPM. The tiler overruns the
	 * estimate it is given, and sgxtri leaves it room to: it maps four
	 * times as much and reports the estimate alone. Mapping exactly what
	 * the DPM is told means the first page past the estimate is not
	 * mapped, so the overrun is an MMU fault a page or two past the end -
	 * with no out-of-memory event, because from the DPM's side there was
	 * still room. That is what a heavy GL client hit.
	 *
	 * Two things bound the cap: the DPM packs a page index in sixteen
	 * bits, counted from the base of the 256 MiB region the heap sits in,
	 * and the window itself. */
	cap = est * SGX_DPM_CAP_MULTIPLIER;
	first = (uint32_t)((sgx_ctx_va[SGX_CTX_BO_PARAM] & 0x0fffffffu) >> 12);
	room = SGX_DPM_MAX_PAGE_INDEX > first ?
	       SGX_DPM_MAX_PAGE_INDEX - first : 0u;
	if (cap > room)
		cap = room;
	{
		uint32_t wpages = (uint32_t)(sgx_window_bytes(
			(uint32_t)sgx_ctx_window[SGX_CTX_BO_PARAM]) >> 12);

		if (wpages && cap > wpages)
			cap = wpages;
	}
	if (cap < SGX_DPM_MIN_CAP_PAGES) {
		uint32_t want = SGX_DPM_MIN_CAP_PAGES;

		if (want > room)
			want = room;
		{
			uint32_t wp = (uint32_t)(sgx_window_bytes(
				(uint32_t)sgx_ctx_window[SGX_CTX_BO_PARAM]) >> 12);

			if (wp && want > wp)
				want = wp;
		}
		if (cap < want)
			cap = want;
	}
	if (cap < est)
		cap = est;
	return (uint64_t)cap << 12;
}

/* The frame's static content: the state heap, the shader code, the raster
 * geometry, the draw records and the geometry itself. sgxtri's frame_build()
 * writes the same buffers; this is that sequence with the parts driven by
 * environment variables and by its own capture hooks left out. */
/* Dwords the parameter stream carries ahead of the first draw record: the
 * input-state record, when the uniforms live in the secondary bank. */
/* SGX_TA_INBLOCK puts the input-state record where the vendor puts it -
 * inside the draw block, between the state pair and the index list - instead
 * of at the head of the parameter stream. A valid record naming nothing but a
 * HALT still kills every triangle when it sits at the head, so the position is
 * what the parser objects to, not the program it names. Then there is no head
 * shift: the pair is spliced in after the relocations have run. */
static int ctx_ta_inblock(void)
{
	static int v = -1;

	if (v < 0)
		v = SGX_ENVS("SGX_TA_INBLOCK") != NULL;
	return v;
}

static unsigned ctx_ta_prefix(const struct sgx_context *ctx)
{
	return (ctx->hwtcl && sgx_hwtcl_ta_record() && !ctx_ta_inblock()) ?
	       SGX_HWTCL_TA_PREFIX_DW : 0u;
}

/* How large the object behind a texture unit's fixed address has to be. The
 * unit's address is fixed and a draw record keeps the descriptor it was built
 * with, so the fallback has to cover the largest extent any descriptor has
 * named there - otherwise a record outliving its caller's texture samples past
 * the smaller object and faults the texture cache, which is what ioquake3 did
 * once or twice a minute. */
static uint64_t ctx_tex_fallback_size(const struct sgx_context *ctx,
				      unsigned unit)
{
	enum sgx_ctx_bo slot = unit ? SGX_CTX_BO_TEX2 : SGX_CTX_BO_TEX;
	uint64_t want = sgx_ctx_size[slot];
	unsigned u;

	/* The largest extent named at any unit, not only at this one. Eight
	 * units share two fixed addresses, so every unit above the first
	 * names the second object, and a record outliving its caller's
	 * texture can name any of their extents at whatever is mapped there.
	 * Sized from one unit's own need the object was a fifth of what a
	 * record asked for, and the texture cache faulted at 0x82555000 on
	 * every glmark2 terrain frame. */
	for (u = 0; u < SGX_MAX_TEX_UNITS; u++)
		if (ctx->tex_need[u] > want)
			want = (ctx->tex_need[u] + 0xfffull) & ~0xfffull;
	return want;
}

/* The buffers a frame is built into, and so the ones a fired render is still
 * reading after the submit returns: everything else a frame names does not
 * change between frames, or belongs to the caller and is waited for as such. */
static const enum sgx_ctx_bo sgx_ctx_framebufs[] = {
	SGX_CTX_BO_HEAP, SGX_CTX_BO_USSE, SGX_CTX_BO_RASTGEOM, SGX_CTX_BO_VTX,
};
#define SGX_CTX_NFRAMEBUF (sizeof sgx_ctx_framebufs / sizeof sgx_ctx_framebufs[0])

/* Two sets unless SGX_PIPELINE=0 asks for one. */
static int sgx_pipeline_wanted(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = SGX_ENVS("SGX_PIPELINE");

		on = !(e && *e == '0');
	}
	return on;
}

/* The second set, the size of the first. Failing is not fatal: the frame is
 * built into the one set and the wait comes back. */
static void ctx_alloc_alt(struct sgx_context *ctx)
{
	unsigned i;

	for (i = 0; i < SGX_CTX_NFRAMEBUF; i++) {
		enum sgx_ctx_bo w = sgx_ctx_framebufs[i];

		if (!ctx->bound[w])
			return;
		if (ctx->bound_alt[w] && ctx->bo_alt[w].size >= ctx->bo[w].size)
			continue;
		if (ctx_alloc_into(ctx, w, ctx->bo[w].size, &ctx->bo_alt[w],
				   &ctx->bound_alt[w], 0)) {
			if (SGX_ENV("SGX_DEBUG"))
				fprintf(sgx_log(), "sgx: pipeline: slot %d has "
					"no second buffer; keeping the wait\n",
					(int)w);
			return;
		}
	}
	ctx->pipelined = 1;
}

/* Every address in the frame is relocated out of ctx->bo[].gpu_va, so a set
 * at other addresses needs nothing more than being put in place. */
static void ctx_swap_framebufs(struct sgx_context *ctx)
{
	unsigned i;

	for (i = 0; i < SGX_CTX_NFRAMEBUF; i++) {
		enum sgx_ctx_bo w = sgx_ctx_framebufs[i];
		struct sgx_bo tb = ctx->bo[w];
		int tn = ctx->bound[w];

		ctx->bo[w] = ctx->bo_alt[w];
		ctx->bound[w] = ctx->bound_alt[w];
		ctx->bo_alt[w] = tb;
		ctx->bound_alt[w] = tn;
	}
}

/* Wait for the render still reading the set in place, and only then. */
static void ctx_wait_framebufs(struct sgx_context *ctx)
{
	unsigned i;

	for (i = 0; ctx->pipelined && i < SGX_CTX_NFRAMEBUF; i++)
		if (sgx_bo_is_busy(ctx->ws, &ctx->bo[sgx_ctx_framebufs[i]]))
			break;
	if (!ctx->pipelined || i < SGX_CTX_NFRAMEBUF)
		sgx_wait_idle(ctx->ws);
}

static int ctx_build_frame_inner(struct sgx_context *ctx);

/* Timed as one section: it runs once per submit, so at ioquake3's six submits
 * a swap it runs six times a displayed frame. */
static int ctx_build_frame(struct sgx_context *ctx)
{
	uint64_t t = sgx_perf_mark();
	int r = ctx_build_frame_inner(ctx);

	sgx_perf_add(0, t);
	return r;
}

/* The template's triangle at the head of the vertex buffer, at the record
 * width the frame reads: a frame with no record of its own still rasterises
 * it. */
static int ctx_lay_builtin_tri(struct sgx_context *ctx, unsigned width,
			       uint16_t *idx)
{
	char *v = ctx->bo[SGX_CTX_BO_VTX].map;
	float vtx[4 * XPSB_VTX_STRIDE_MAX];
	struct xpsb_quad q;

	if (!v)
		return -EINVAL;
	memset(&q, 0, sizeof q);
	{
		const char *e = SGX_ENVS("SGX_TMPL_INSET");

		if (e) {
			float in = (float)strtod(e, NULL);

			q.x0 = in;
			q.y0 = in;
			q.x1 = (float)ctx->fb.width - in;
			q.y1 = (float)ctx->fb.height - in;
		} else {
			q.x0 = q.x1 = q.y0 = q.y1 = 0.0f;
		}
	}
	q.u1 = 1.0f; q.v1 = 1.0f;
	q.r = 1.0f; q.g = 1.0f; q.b = 1.0f; q.a = 1.0f;
	/* One width for both: generated at eleven floats and copied at
	 * fourteen, the wide record's vertices were laid out at the wrong
	 * stride and its tail came from uninitialised stack. */
	{
		unsigned ntex = ctx->hwtcl ? 2u : 1u;

		unsigned gs = xpsb_vtx_stride(ntex);
		unsigned rs = width ? width : gs;
		unsigned kv, ncopy = gs < rs ? gs : rs;

		memset(vtx, 0, sizeof vtx);
		if (!xpsb_gen_quad_n(vtx, idx, &q, ntex, NULL))
			return -EINVAL;
		/* At the width the frame declares, not the generator's. The
		 * quad comes out on xpsb_vtx_stride()'s three-float sets -
		 * fourteen dwords - while a frame carrying three four-float
		 * sets reads records twenty apart, so its corners were fetched
		 * from the wrong offsets and one arrived with w of zero, which
		 * the rasteriser runs to the corner of the viewport. Only a
		 * frame with no record of its own draws this triangle, and a
		 * clear with no draw behind it opens exactly one: that is the
		 * needle glmark2's refract drew from its bunny on every frame
		 * after the first. */
		memset(v + XPSB_VTX_OFF, 0, 4u * rs * sizeof vtx[0]);
		for (kv = 0; kv < 4u; kv++)
			memcpy((float *)(v + XPSB_VTX_OFF) + kv * rs,
			       vtx + kv * gs, ncopy * sizeof vtx[0]);
	}
	return 0;
}

static int ctx_build_frame_inner(struct sgx_context *ctx)
{
	struct xpsb_surface_desc dest, tex;
	uint32_t w0, w1;
	uint16_t idx[6];
	uint32_t *heap, *use;
	char *v;
	int ret;
	unsigned i;

	for (i = 0; i < SGX_CTX_BO_COUNT; i++) {
		if (!ctx->bound[i] || ctx->bo[i].map)
			continue;
		ret = sgx_bo_map(ctx->ws, &ctx->bo[i]);
		if (ret)
			return ret;
	}
	heap = ctx->bo[SGX_CTX_BO_HEAP].map;
	use  = ctx->bo[SGX_CTX_BO_USSE].map;
	v    = ctx->bo[SGX_CTX_BO_VTX].map;
	if (!heap || !use || !v)
		return -EINVAL;
	/* This rebuilds the template the render reads - the state windows and
	 * the PDS programs in the heap, the clearing program in the USSE
	 * buffer, the raster geometry - so a render still on the core has to
	 * have ended. It is one of the three places a frame's memory is
	 * written outside the flush, and so one of the three that limit how
	 * far a deferred wait can be carried.
	 *
	 * SGX_UNSAFE_NOWAIT skips it, which is not a mode to run anything in -
	 * it writes the template under a live render. It exists to bound what
	 * pipelining the frame is worth before the work of double buffering
	 * the template is undertaken, since that means making XPSB_HEAP_ADDR a
	 * runtime address rather than the constant it is. */
	{
		uint64_t t = sgx_perf_mark();

		if (!SGX_ENV("SGX_UNSAFE_NOWAIT"))
			ctx_wait_framebufs(ctx);
		sgx_perf_add(1, t);
	}

	/* Whether the frame carries a depth test at all follows the caller's
	 * framebuffer. It was hard-coded on, and has_zsbuf was computed in
	 * sgx_pipe.c and read nowhere - so a target with no depth attachment
	 * still got the captured frame's depth state. The per-draw ISP word
	 * from the depth-stencil state refines it from there. */
	/* SGX_FORCE_DEPTH builds the frame with the depth test even when the
	 * caller bound no depth attachment, to tell a frame that will not
	 * rasterise without one apart from a geometry problem. */
	xpsb_gen_heap(heap, (int)ctx->fb.width, (int)ctx->fb.height,
		      ctx->stride,
		      (ctx->fb.has_zsbuf || SGX_ENV("SGX_FORCE_DEPTH")) ? 1 : 0);
	if (SGX_ENV("SGX_DUMP_BG")) {
		unsigned k;

		fprintf(sgx_log(), "sgx: heap 0x0c0 (clear object):");
		for (k = 0x30; k < 0x40; k++)
			fprintf(sgx_log(), " %08x", heap[k]);
		fprintf(sgx_log(), "\nsgx: heap 0x120 (load-back object):");
		for (k = 0x48; k < 0x58; k++)
			fprintf(sgx_log(), " %08x", heap[k]);
		fprintf(sgx_log(), "\nsgx: rt descriptor heap[1] %08x heap[3] %08x\n",
			heap[1], heap[3]);
	}
	xpsb_gen_usse(use, ctx->clear_color);
	if (ctx->fb.cbuf_format == XPSB_FMT_A8)
		xpsb_usse_set_emit(use, ctx->fb.byte_sel);

	/* The wide record first, then the program that reads it: installing
	 * the uniform DMA before the record is described would have it patch
	 * a vertex PDS program that set_ntex then rewrites. */
	if (ctx->hwtcl) {
		xpsb_heap_set_ntex(heap, (unsigned)sgx_hwtcl_ntex());
		ret = sgx_hwtcl_install(heap, use,
					ctx->bo[SGX_CTX_BO_HEAP].gpu_va,
					SGX_HWTCL_MAT_N);
		if (ret)
			return ret;
	}
	{
		/* The records are always all there: the user draw needs the
		 * state the earlier blocks carry, and a stream without them
		 * leaves the tiler unfinished. What changes is whether the
		 * clearing ones cover anything. */
		unsigned first = 0u;

		xpsb_gen_rastgeom_from(ctx->bo[SGX_CTX_BO_RASTGEOM].map,
				       (int)ctx->fb.width, (int)ctx->fb.height,
				       first);
		xpsb_rastgeom_set_z(ctx->bo[SGX_CTX_BO_RASTGEOM].map, first,
				    ctx->clear_depth);
		/* Record 1 is the background object for a frame that does not
		 * clear, so its geometry has to stay. Blanking it was what
		 * left the load-back with nothing to paint. */
		unsigned pre = ctx_ta_prefix(ctx);

		/* The same shape set_ntex just gave the fetch: the record's
		 * granule count and the DMA have to describe one width. */
		ctx->ndraw = xpsb_gen_draw_records_n((uint32_t *)v + pre,
						     first,
						     ctx->hwtcl ?
						     (unsigned)sgx_hwtcl_ntex() : 1u);
		ctx->draw_cmd_off = xpsb_draw_cmd_off(first) + pre * 4;
	}

	memset(&dest, 0, sizeof dest);
	dest.w = ctx->fb.width;
	dest.h = ctx->fb.height;
	/* Filled in below, once the format says how wide a pixel is. */
	dest.stride = 0;
	/* What the caller's colour buffer actually is, when it said. The
	 * constant here ignored cbuf_format entirely, so the pixel back end
	 * was configured for the captured frame's format whatever was bound.
	 * XPSB_FMT_8888 and XPSB_FMT_BGR8888 are the same numbering as
	 * SGX_FMT_A8R8G8B8 and SGX_FMT_A8B8G8R8, so it passes straight
	 * through. */
	dest.format = ctx->fb.cbuf_format != SGX_CBUF_FMT_NONE ?
		      ctx->fb.cbuf_format : XPSB_FMT_8888;
	{
		unsigned bpp = xpsb_format_bpp(dest.format);

		if (!bpp)
			return -EINVAL;
		/* At the target's own depth. The stride is kept in pixels and
		 * was turned into bytes as though every target were four of
		 * them, so an eight-bit one - a glyph mask - was described
		 * four times too wide. */
		dest.stride = ctx->stride * bpp;
	}
	if (xpsb_heap_set_dest(heap, &dest))
		return -EINVAL;

	/* The frame issues a texture fetch whatever the program does - ntex is
	 * never zero and the relocation path refuses less - so the unit's
	 * address must have something behind it or the render faults. The
	 * context's own object is that backing and nothing more.
	 *
	 * It used to carry a blue and white checkerboard copied from the
	 * bare-metal cube's own texture, which turned "no texture bound" into
	 * plausible output rather than a failure: a moved window rendered as
	 * that checkerboard, and it took tracing the pattern back to its own
	 * formula to see it was ours. */
	memset(&tex, 0, sizeof tex);
	tex.w = 64;
	tex.h = 64;
	tex.stride = 64 * 4;
	tex.format = XPSB_FMT_8888;
	tex.umode = XPSB_WRAP_REPEAT;
	tex.vmode = XPSB_WRAP_REPEAT;
	tex.minfilter = XPSB_FILTER_NEAREST;
	tex.magfilter = XPSB_FILTER_NEAREST;
	if (xpsb_tex_state_mode(&w0, &w1, &tex, XPSB_TEXCTL_CAPTURE))
		return -EINVAL;
	heap[XPSB_TEXCTL_OFF / 4] = w0;
	heap[XPSB_TEXSTATE_OFF / 4] = w1;

	/* One triangle from the quad generator's four vertices, the index
	 * count cut to three. Until set_vertex_buffers is wired this is the
	 * geometry every draw gets.
	 *
	 * It covers nothing, because it was being rasterised. The capture's
	 * eight-pixel inset makes a triangle that on a 64x64 surface is
	 * (8,8)-(56,8)-(8,56), and that is exactly the 1128 pixels in the box
	 * 8,8..54,54 a clear used to leave black - measured at four insets,
	 * 2016 / 1128 / 496 / 120 pixels, each the triangle's own area, and 0
	 * once it is collapsed. Nothing else needs it: every real draw brings
	 * its own geometry, and the four load-back cases pass with the whole
	 * suite otherwise unchanged. SGX_TMPL_INSET restores it. */
	ret = ctx_lay_builtin_tri(ctx, ctx->vtx_floats, idx);
	if (ret)
		return ret;
	memcpy(v + XPSB_IDX_OFF, idx, sizeof idx);
	ctx->nidx = 3;
	*(uint32_t *)(v + ctx->draw_cmd_off) =
		sgx_ctx_draw_cmd(ctx, ctx->nidx);
	return 0;
}

int sgx_set_framebuffer(struct sgx_context *ctx,
			const struct sgx_framebuffer *fb)
{
	uint64_t target_size, depth_size;
	uint32_t samples, axis;
	int ret;

	if (!ctx || !fb || !fb->width || !fb->height)
		return -EINVAL;
	/* EURASIA_RENDERSIZE_MAXX/MAXY. This said 4096, which is what the
	 * scene cookie's twelve-bit extent fields hold, not what the ISP
	 * renders - and a claim the part cannot honour is worse than a
	 * refusal, because the caller gets a target it believes in. */
	if (fb->width > XPSB_RENDER_SIZE_MAX ||
	    fb->height > XPSB_RENDER_SIZE_MAX)
		return -EINVAL;
	/* One sample or 2x2, and refused rather than rounded: everything from
	 * the region-header array to the ZLS extent is sized from this, and a
	 * count the scene was not built for has the tiler run past the end of
	 * the array. */
	samples = fb->samples ? fb->samples : 1u;
	axis = xpsb_msaa_axis(samples);
	if (!axis)
		return -EINVAL;
	/* At 2x2 the ISP's render box is in sample tiles and its field is
	 * eight bits a side, so the largest square a multisampled frame
	 * reaches is short of the 2048 a single-sampled one does. Checked
	 * here so the refusal names the framebuffer rather than surfacing as
	 * a frame that builds and then fires at a truncated box. */
	if (axis > 1 &&
	    (((fb->width + 15u) / 16u) * axis > 0xffu ||
	     ((fb->height + 15u) / 16u) * axis > 0xffu))
		return -EINVAL;


	/* Only when the target really changes. Depth stored at another
	 * target's extent and stride would be read back at the wrong layout,
	 * so it has to be dropped then - but Gallium re-sets the same
	 * framebuffer routinely, and dropping it every time meant a pass that
	 * continues a picture never loaded depth back. The feature suite's
	 * depth test saw it as soon as frames began splitting on a program
	 * change: the second pass started every tile at the background depth
	 * and the far quad drew over the near one. */
	{
		int same = ctx->cookie_valid &&
			   ctx->fb.width == fb->width &&
			   ctx->fb.height == fb->height &&
			   ctx->fb.cbuf_format == fb->cbuf_format &&
			   ctx->fb.has_zsbuf == fb->has_zsbuf &&
			   ctx->fb.samples == samples;

		if (!same)
			ctx->depth_stored = 0;
	}
	ctx->fb = *fb;
	ctx->fb.samples = samples;
	/* the frame is built and loaded back at the level it renders */
	if (ctx->target_bo)
		ctx->bo[SGX_CTX_BO_TARGET].gpu_va = ctx->target_bo->gpu_va +
						    fb->target_off;
	/* The scene at the sample resolution: the tail-pointer and
	 * region-header arrays hold one entry per sample tile, so both grow
	 * by four at 2x2. The kernel builds its own copy of this from the
	 * submit's SGX_SUBMIT_MSAA_2X2 flag; this one sizes the heap the
	 * context asks for. */
	if (sgx_scene_info_ms(&sgx_caps, fb->width, fb->height, axis, axis,
			      ctx->cookie, &ctx->scene_size, &ctx->clear_start,
			      &ctx->clear_pages))
		return -EINVAL;
	ctx->cookie_valid = 1;
	/* And the kernel, which sizes its scene from the submit's flag rather
	 * than from anything in the streams. */
	if (ctx->ws && sgx_winsys_set_msaa(ctx->ws, samples))
		return -EINVAL;

	/* How many triangles this target may bin. The kernel hands the DPM a
	 * quarter of the mapped heap - the ratio the heap is allocated at, so
	 * the tiler has room to overrun - and holds SGX_DPM_RESERVE_PAGES of
	 * that back; what is left, less the macrotile working set, is
	 * parameter memory at SGX_DPM_BYTES_PER_PRIM per primitive per
	 * macrotile it spreads across.
	 *
	 * This was a flat four thousand and ninety-six, which is a quarter of
	 * what the heap actually holds: glmark2's models are seven thousand
	 * triangles and every scene using one was refused outright, so the
	 * frame was dropped and the clear was all that reached the screen. */
	/* The heap is mapped SGX_DPM_CAP_MULTIPLIER times the size the DPM is
	 * told, and that headroom is exactly the overrun the macrotile spread
	 * describes - so the spread is not multiplied in here. A flat 4096 was
	 * a quarter of what the heap holds and refused a seven-thousand
	 * triangle model outright.
	 *
	 * 6d90f50 divided by the spread as well, on the reading that this was
	 * what drew glmark2 refract's needle. It was not - bb7ce71 found the
	 * needle in the frame's built-in triangle - and the division cost
	 * build 17 fps to 12 and shading 11 to 7 for nothing, measured on one
	 * binary from a clean boot with SGX_MAX_PRIMS either way. */
	if (!SGX_ENV("SGX_MAX_PRIMS")) {
		uint64_t avail = (uint64_t)(SGX_PARAM_HEAP_PAGES /
					    SGX_DPM_CAP_MULTIPLIER);

		if (avail > SGX_DPM_RESERVE_PAGES) {
			uint64_t bytes = (avail - SGX_DPM_RESERVE_PAGES) << 12;
			uint64_t mt = (uint64_t)ctx->cookie[1] *
				      SGX_DPM_BYTES_PER_MTILE;

			bytes = bytes > mt ? bytes - mt : 0;
			bytes /= SGX_DPM_BYTES_PER_PRIM;
			if (bytes > SGX_DPM_DEFAULT_MAX_PRIMS)
				ctx->max_prims = (uint32_t)bytes;
		}
	}

	/* The parameter heap is what the DPM bins into, and it is not the
	 * scene: sizing it to scene_size gave two pages, which
	 * sgx_ta_mem_info() refuses outright. */
	/* The parameter heap is the kernel's, not this context's. The DPM takes
	 * one heap load per boot, so the heap it describes has to be the same
	 * memory for every client - a per-context heap gave the second client
	 * different pages behind the same address and a page table the load
	 * never filled. The kernel binds its own into this address space. */
	ret = ctx_alloc(ctx, SGX_CTX_BO_HEAP, sgx_ctx_size[SGX_CTX_BO_HEAP]);
	if (ret)
		return ret;
	ret = ctx_alloc(ctx, SGX_CTX_BO_RASTGEOM,
			sgx_ctx_size[SGX_CTX_BO_RASTGEOM]);
	if (ret)
		return ret;
	ret = ctx_alloc(ctx, SGX_CTX_BO_USSE, sgx_ctx_size[SGX_CTX_BO_USSE]);
	if (ret)
		return ret;
	ret = ctx_alloc(ctx, SGX_CTX_BO_VTX, sgx_ctx_size[SGX_CTX_BO_VTX]);
	if (ret)
		return ret;
	/* Also when what is already there is too small for the largest extent
	 * a record can name at the address - ctx_alloc() replaces it. Only
	 * while the context's own object is the one bound: a caller's texture
	 * holds the address itself, and allocating over that is refused. */
	if (!ctx->tex_bo[0] ||
	    ctx->bo[SGX_CTX_BO_TEX].size < ctx_tex_fallback_size(ctx, 0)) {
		ret = ctx_alloc(ctx, SGX_CTX_BO_TEX,
				ctx_tex_fallback_size(ctx, 0));
		if (ret && !ctx->tex_bo[0])
			return ret;
	}
	/* The second unit's descriptor is read whether or not anything samples
	 * it, so it needs something mapped behind it - and two units no longer
	 * imply hardware transform now that they can share one coordinate
	 * set, so it is allocated either way. Unless a caller's texture is
	 * already bound there: the unit's address is fixed, so allocating over
	 * it was refused with EEXIST, the framebuffer went with it, and every
	 * draw that bound a second texture was dropped. That is every masked
	 * composite the X server makes - each glyph and each list row. */
	/* Skipping this whenever any texture is on unit 1 is right only while
	 * that texture holds the unit's fixed address. With SGX_TEX_KEEP_VA a
	 * texture keeps an address of its own, so nothing is mapped there, the
	 * frame's unit-1 descriptor resolves to zero and a record carrying no
	 * second texture reads address zero - the texture-cache fault that
	 * ends a level after about a minute. Only in that mode: on the fixed
	 * address path the caller's texture is the unit's address and
	 * allocating over it is refused. */
	if (!ctx->tex_bo[1] ||
	    ctx->bo[SGX_CTX_BO_TEX2].size < ctx_tex_fallback_size(ctx, 1) ||
	    (sgx_tex_keep_va() &&
	     ctx->tex_bo[1]->gpu_va != sgx_ctx_va[SGX_CTX_BO_TEX2])) {
		ret = ctx_alloc(ctx, SGX_CTX_BO_TEX2,
				ctx_tex_fallback_size(ctx, 1));
		if (ret && !ctx->tex_bo[1])
			return ret;
	}

	/* The raster pass writes a surface wider than the framebuffer, so the
	 * target and the depth buffer carry the same padding sgxtri gives
	 * them: stride rounded to 32, and 32 rows beyond the height. */
	ctx->stride = ctx->target_is_scanout ? ctx->scanout_pitch / 4
					     : ((ctx->fb.width + 31u) & ~31u);
	if (SGX_ENV("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: stride %u for %ux%u (scanout %d, "
			"scanout_pitch %u)\n", ctx->stride, ctx->fb.width,
			ctx->fb.height, ctx->target_is_scanout,
			ctx->scanout_pitch);
	target_size = (uint64_t)ctx->stride * (ctx->fb.height + 32u) * 4;
	/* Depth holds a value per sample and colour does not: the pixel back
	 * end downscales colour on store, so the target stays the size the
	 * caller asked for while the depth surface grows by the sample
	 * count. */
	depth_size = (uint64_t)ctx->stride * axis *
		     ((uint64_t)ctx->fb.height + 32u) * axis * 4;
	/* Not over the caller's own depth attachment, which holds the slot
	 * the way a caller's colour buffer holds the target's. */
	if (!ctx->depth_bo) {
		ret = ctx_alloc(ctx, SGX_CTX_BO_DEPTH, depth_size);
		if (ret)
			return ret;
	} else if (ctx->bo[SGX_CTX_BO_DEPTH].size < depth_size) {
		/* It was big enough for the framebuffer it was attached to
		 * and is not for this one; the frame would write past it. */
		sgx_release_depth(ctx);
		ret = ctx_alloc(ctx, SGX_CTX_BO_DEPTH, depth_size);
		if (ret)
			return ret;
	}
	if (!ctx->target_is_scanout && !ctx->target_bo) {
		ret = ctx_alloc(ctx, SGX_CTX_BO_TARGET, target_size);
		if (ret)
			return ret;
	}
	return ctx_build_frame(ctx);
}

static void ctx_update_state(struct sgx_context *ctx);

void sgx_bind_blend(struct sgx_context *ctx, const struct sgx_blend_state *b)
{
	if (!ctx)
		return;
	ctx->blend_op = b ? b->op : SGX_BLEND_NONE;
	/* The instruction the factors compiled to, when they could be. It is
	 * what the program's final instruction becomes; the named operator is
	 * only the fallback for what the encoder cannot express. */
	if (b && b->have_insn)
		ctx->blend_desc = b->desc;
	else
		memset(&ctx->blend_desc, 0, sizeof ctx->blend_desc);
	ctx->blend_insn = b ? b->have_insn : 0;
	/* SRC is the identity - source straight through - so it is no blend at
	 * all whichever way it was expressed. */
	/* A built instruction is enough on its own: it may be a write mask
	 * rather than a blend, and a masked draw still has to read the
	 * destination back for the channels it does not write. */
	/* A logic op is not a blend equation but it wants the same thing from
	 * the frame: the destination read back, so the program's last
	 * instruction can have it as an operand. COPY is the identity and
	 * needs none of that. */
	ctx->logicop = b ? b->logicop : 0;
	ctx->logicop_func = b ? b->logicop_func : 0;
	if (ctx->logicop && ctx->logicop_func == SGX_LOGICOP_COPY)
		ctx->logicop = 0;
	ctx->blend_on = ctx->blend_insn || ctx->logicop ||
			(ctx->blend_op != SGX_BLEND_NONE &&
			 ctx->blend_op != SGX_BLEND_SRC);
	/* Blending and translucency are different questions - see
	 * sgx_blend_translucent(). A named operator the factors could not be
	 * read from is taken as translucent, which is the safe way round. */
	ctx->blend_translucent = b ? (b->have_insn ? b->translucent :
				      ctx->blend_on) : 0;
	/* The write mask is ISP word B's pass key, so it is state-word input
	 * like the depth test. */
	ctx->colormask = b ? b->colormask & 0xfu : 0xfu;
	ctx->isp_dirty = 1;
	ctx_update_state(ctx);
}

void sgx_set_blend_color(struct sgx_context *ctx, uint32_t packed)
{
	if (ctx)
		ctx->blend_const = packed;
}

void sgx_bind_dsa(struct sgx_context *ctx, const struct sgx_dsa_state *dsa)
{
	if (!ctx || !dsa)
		return;
	ctx->dsa = *dsa;
	ctx->isp_dirty = 1;
	ctx_update_state(ctx);
}

void sgx_bind_rasterizer(struct sgx_context *ctx,
			 const struct sgx_rasterizer_state *r)
{
	if (!ctx || !r)
		return;
	ctx->rast = *r;
	ctx->isp_dirty = 1;
	ctx_update_state(ctx);
}

/* Recompute the words the state objects produce. Gallium binds state far less
 * often than it draws, so this is where the translation belongs rather than in
 * the draw path. */
static void ctx_update_state(struct sgx_context *ctx)
{
	if (!ctx->isp_dirty)
		return;
	sgx_isp_sets(&ctx->dsa, &ctx->rast, ctx->hwtcl, ctx->colormask,
		     &ctx->isp_ff, &ctx->isp_bf);
	ctx->raster_word = sgx_raster_word(&ctx->rast);
	ctx->isp_dirty = 0;
}

/* The task's temporary-register count, low five bits. The rest is in
 * sgx_temp_field_hi(), so 31 is not the ceiling.
 * The unit is one register per count, not a quad of them: the closed driver's
 * packed-YUV blit uses r0..r5 and writes 6 (XPSB_VID_TEMPS), its composite
 * programs use none and write 0, and its hardware-transform vertex program
 * writes 28 - every one of them the register count, none of them a quarter of
 * it. SGX_TEMP_UNIT=quad exists only to re-run that comparison; it would
 * under-allocate fourfold and is contradicted by the evidence above.
 *
 * What a fragment program pays before its own values is the scratch it
 * actually reaches plus the output stand-in, in alloc_regs(); that used to be
 * a flat twenty registers, which is where the headroom for the X server's
 * shaders came from. */
unsigned sgx_temp_field(unsigned ntemps)
{
	return ntemps & 0x1fu;
}

/* The high part. The closed driver writes the count in two places - the low
 * five bits as count << 27 in ds0[1], and 0x20 | (count >> 5) in ds0[8] - and
 * the captured frame agrees: its ds0[8] is 0x20, which is that expression for
 * a program using none. Writing only the low bits capped us at thirty-one and
 * refused the X server's glyph composite; the closed driver's own colour count
 * is ninety-six. */
unsigned sgx_temp_field_hi(unsigned ntemps)
{
	return 0x20u | (ntemps >> 5);
}

/* How many temporaries a task may be told about: the closed driver's own
 * budget of ninety-six, programmed across two PDS data dwords as reversed in
 * gl-re/usse-register-pressure/.
 *
 * The feature suite's hitemp case settles that the pair is honoured. It needs
 * exactly 32, so the low five bits are zero and the whole count rides in the
 * high word, and it renders its expected colour to the byte - which it could
 * not do if that word were ignored. Capping at 31 refused such a program
 * instead, and that is what took X down: glamor's composite needs 40, its link
 * failed, and the block handler then ran against a torn-down GL context. */
/* SGX_SA_MAX raises the bank size the driver believes in, so a program that
 * overflows it can be run anyway - which says whether fitting a shader into
 * the bank would help a caller, before the work of making it fit. */
unsigned sgx_sa_max(void)
{
	static int n = -1;

	if (n < 0) {
		const char *e = SGX_ENVS("SGX_SA_MAX");

		n = (e && *e) ? atoi(e) : (int)SGX_SA_MAX;
		if (n < 4)
			n = (int)SGX_SA_MAX;
	}
	return (unsigned)n;
}

unsigned sgx_temp_max(void)
{
	return SGX_TEMP_FIELD_MAX;
}

int sgx_temp_ok(unsigned ntemps)
{
	return ntemps <= sgx_temp_max();
}

/* Where a fragment program too long for the captured slot goes: above the
 * captured USSE image, which ends near 0x2060, and below the per-record group
 * region at 0x8000. Sixteen kilobytes is two thousand instructions. */
#define SGX_USSE_FRAG_LONG	0x4000u
#define SGX_USSE_FRAG_LONG_END	0x8000u

static void ctx_pt_feedback(const struct sgx_isp_set *ff,
			    const struct sgx_isp_set *bf, uint32_t out[2]);
static int ctx_use_word(struct sgx_context *ctx, uint32_t usse_off,
			uint32_t *out);
static void ctx_set_mte_viewport(struct sgx_context *ctx);

/* What the bound programs need in the sa bank. Each program's nsecattr is its
 * own requirement counted from sa0, so the bank has to satisfy the larger of
 * the two rather than their sum - they are not concatenated, they overlap. */
static void ctx_update_sa(struct sgx_context *ctx)
{
	unsigned v = ctx->vs ? ctx->vs->nsecattr : 0;
	unsigned f = ctx->fs ? ctx->fs->nsecattr : 0;

	ctx->sa_dwords = v > f ? v : f;
}

/* The colour buffer as a binary PPM, so a frame can be looked at rather than
 * sampled. The target is A8R8G8B8 and the file is RGB. */
void sgx_dump_target(struct sgx_context *ctx, const char *path)
{
	const uint32_t *px;
	unsigned w, h, y, x;
	FILE *f;

	if (!ctx || !path)
		return;
	/* The pixels are only there once the render has ended, and with a
	 * deferred wait the flush that produced them has already returned. */
	sgx_wait_idle(ctx->ws);
	/* The colour buffer is not mapped for the CPU in normal use. */
	if (!ctx->bo[SGX_CTX_BO_TARGET].map &&
	    sgx_bo_map(ctx->ws, &ctx->bo[SGX_CTX_BO_TARGET])) {
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: dump: the target would not map\n");
		return;
	}
	w = ctx->fb.width;
	h = ctx->fb.height;
	if (!w || !h)
		return;
	{
		/* One file per frame: a scene's frames differ, and comparing
		 * the wrong one against what a test sampled is its own kind
		 * of wrong answer. */
		static unsigned seq;
		char name[512];

		snprintf(name, sizeof name, "%s.%03u", path, seq++);
		f = fopen(name, "wb");
	}
	if (!f)
		return;
	px = ctx->bo[SGX_CTX_BO_TARGET].map;
	fprintf(f, "P6\n%u %u\n255\n", w, h);
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++) {
			/* The target's own stride. scanout_pitch is set once
			 * when a scanout is taken and never cleared, so under
			 * X every dump of an off-screen pixmap walked rows at
			 * the screen's pitch and read past the object - which
			 * made the dump of a 86 wide pixmap pure noise after
			 * about row twenty. */
			uint32_t v = px[y * (ctx->stride ? ctx->stride : w) + x];
			unsigned char rgb[3];

			rgb[0] = (unsigned char)(v >> 16);
			rgb[1] = (unsigned char)(v >> 8);
			rgb[2] = (unsigned char)v;
			fwrite(rgb, 1, 3, f);
		}
	fclose(f);
}

unsigned sgx_fs_tex_inputs(const struct sgx_context *ctx)
{
	return (ctx && ctx->fs) ? ctx->fs->tex_inputs : 0;
}

/* The bound fragment program's inputs, by the semantic each one carries. The
 * record is filled from the vertex program's outputs and this is what says
 * which output belongs to which input. */
unsigned sgx_fs_inputs(const struct sgx_context *ctx,
		       const unsigned char **sem, const unsigned char **idx)
{
	if (!ctx || !ctx->fs)
		return 0;
	if (sem)
		*sem = ctx->fs->in_sem;
	if (idx)
		*idx = ctx->fs->in_sem_idx;
	return ctx->fs->nin;
}

/* What the bound fragment program needs iterated, or NULL when it reads the
 * packed colour and nothing else. */
static void sgx_ctx_dbg(const char *fmt, ...)
{
	va_list ap;

	if (!SGX_ENV("SGX_DEBUG"))
		return;
	va_start(ap, fmt);
	fprintf(sgx_log(), "sgx: ");
	vfprintf(sgx_log(), fmt, ap);
	va_end(ap);
}

/* The bound fragment program, so a caller can tell whether the one it laid
 * the record out for is the one the draw ran. */
const struct sgx_shader *sgx_ctx_fs(const struct sgx_context *ctx)
{
	return ctx ? ctx->fs : NULL;
}

const struct xpsb_attribs *sgx_fs_attribs(const struct sgx_context *ctx)
{
	if (!ctx || !ctx->fs || !ctx->fs->attribs.nset)
		return NULL;
	return &ctx->fs->attribs;
}

/* The split the bound fragment program was compiled with, so the record can
 * carry both sets. Returns the input that was split, or -1. */
/* Which fragment input feeds a coordinate set. The sets are numbered with the
 * sampled ones first, so this is not the identity, and a record laid out by
 * set position fed the wrong varying to the wrong set. */
/* Which two components of that set's varying carry its coordinate. */
int sgx_fs_set_coord(const struct sgx_context *ctx, unsigned set,
		     unsigned char *c0, unsigned char *c1)
{
	if (!ctx || !ctx->fs || set >= ctx->fs->attribs.nset ||
	    set >= XPSB_NSET_MAX)
		return -1;
	*c0 = ctx->fs->set_c0[set];
	*c1 = ctx->fs->set_c1[set];
	return 0;
}

int sgx_fs_set_varying(const struct sgx_context *ctx, unsigned set)
{
	if (!ctx || !ctx->fs || set >= ctx->fs->attribs.nset ||
	    set >= XPSB_NSET_MAX)
		return -1;
	return (int)ctx->fs->set_varying[set];
}

/* Which fragment input is handed over as the packed colour, so the record can
 * carry that one in the colour slot. */
/* Sampled sets are numbered first and each takes as many units as sample
 * it, so a set's first unit is the sampled count of the sets before it. */
unsigned sgx_fs_set_depth(const struct sgx_context *ctx, unsigned set)
{
	unsigned i, u = 0;

	if (!ctx || !ctx->fs || set >= ctx->fs->attribs.nset ||
	    set >= XPSB_NSET_MAX)
		return 0;
	for (i = 0; i < set; i++)
		u += ctx->fs->attribs.set[i].sampled;
	if (u >= SGX_MAX_SAMPLERS || !(ctx->view_bound & (1u << u)))
		return 0;
	return ctx->views[u].depth > 1 ? ctx->views[u].depth : 0u;
}

int sgx_fs_packed_in(const struct sgx_context *ctx)
{
	return (ctx && ctx->fs) ? ctx->fs->packed_in : -1;
}

int sgx_set_vs_sampler_words(struct sgx_context *ctx, const uint32_t *w,
			     unsigned n)
{
	if (!ctx || n > SGX_MAX_VS_SMP_DW)
		return -EINVAL;
	if (n == ctx->vs_smp_dwords &&
	    (!n || !memcmp(ctx->vs_smp, w, n * sizeof *w)))
		return 0;
	if (n)
		memcpy(ctx->vs_smp, w, n * sizeof *w);
	ctx->vs_smp_dwords = n;
	return 1;
}

int sgx_fs_colour_u8(const struct sgx_context *ctx)
{
	return ctx && ctx->fs && ctx->fs->colour_u8;
}

int sgx_fs_sets_swapped(const struct sgx_context *ctx)
{
	return (ctx && ctx->fs) ? ctx->fs->sets_swapped : 0;
}

int sgx_fs_coord_split(const struct sgx_context *ctx, int *set,
		       unsigned char *c)
{
	if (!ctx || !ctx->fs || ctx->fs->coord_split_in < 0)
		return -1;
	if (set)
		*set = ctx->fs->coord_split_set;
	if (c) {
		c[0] = ctx->fs->coord_c[0];
		c[1] = ctx->fs->coord_c[1];
	}
	return ctx->fs->coord_split_in;
}

/* Which coordinate set carries gl_FragCoord, or -1 when the program does not
 * read it. */
int sgx_fs_fragcoord_set(const struct sgx_context *ctx)
{
	return (ctx && ctx->fs) ? ctx->fs->fragcoord_set : -1;
}

/* Floats the record must carry for the bound program's first iterated
 * coordinate set, or zero when it reads the packed colour instead. */
/* The record the bound programs need. A program handed a varying as floats
 * carries it at its own width, so the record is wider than the captured
 * eleven - and the element list is checked against this before the frame is
 * built, so it has to follow the binding rather than the flush. */
/* The dword a point size adds to the record, if one is riding in it. The
 * width the frame declares has to include it or the fetch walks the buffer at
 * the wrong stride - measured: the vertices went over 48 bytes wide while the
 * frame said 44, and the size the point needed was never read. */
unsigned sgx_record_extra_dwords(const struct sgx_context *ctx)
{
	return ctx && ctx->point_size_in_record ? 1u : 0u;
}

/* Every point object this part has is a "UV" form, so the ISP produces a
 * coordinate whether or not the program reads one, and ctx_emit_samplers()
 * declares a set for it ahead of the program's. Asked in one place because
 * three of them have to give the same answer: the frame that declares the
 * set, the record's width, and the layout the vbuf emits. */
int sgx_sprite_uv_set(const struct sgx_context *ctx)
{
	return ctx && ctx->prim_objtype != SGX_ISP_OBJ_TRI &&
	       ctx->prim_objtype != SGX_ISP_OBJ_LINE &&
	       !SGX_ENVS("SGX_NO_SPRITE_UV");
}

/* The sets a point object's frame declares: the ISP's own UV ahead of the
 * program's own. One function because the frame and the record's width have
 * to describe the same list - computed apart, they differed by this set and
 * the frame forced the wrong width onto the records. */
static const struct xpsb_attribs *
ctx_sprite_attribs(const struct xpsb_attribs *a, struct xpsb_attribs *spr)
{
	unsigned q, n = a ? a->nset : 0u;

	memset(spr, 0, sizeof *spr);
	if (n + 1u > XPSB_NCOORD_MAX)
		n = XPSB_NCOORD_MAX - 1u;
	spr->set[0].width = 2;
	/* Sampled, not iterated: a texture unit reads it, which is the issue
	 * the vendor points at TC0. Declared as an iterated varying instead -
	 * the program reading it as floats - the point rasterises nothing at
	 * all. That one bit is the difference between a native point and no
	 * native point. */
	spr->set[0].sampled = 1;
	spr->set[0].iterated = 0;
	for (q = 0; q < n; q++)
		spr->set[q + 1u] = a->set[q];
	spr->nset = n + 1u;
	return spr;
}

void sgx_update_vtx_floats(struct sgx_context *ctx)
{
	if (!ctx || ctx->hwtcl)
		return;
	/* The sprite's set counts, or this width and the one
	 * ctx_emit_samplers() computes from the same sets differ by it - and
	 * the frame then forces the wrong one of the two onto the records.
	 * That is what kept a sized native point behind SGX_NO_FRAME_STRIDE. */
	if (sgx_sprite_uv_set(ctx)) {
		struct xpsb_attribs spr;

		ctx->vtx_floats = xpsb_record_floats(xpsb_attrib_stride(
			ctx_sprite_attribs(ctx->fs ? &ctx->fs->attribs : NULL,
					   &spr)) +
			sgx_record_extra_dwords(ctx));
		return;
	}
	ctx->vtx_floats = xpsb_record_floats(((ctx->fs &&
					       ctx->fs->attribs.nset) ?
			   xpsb_attrib_stride(&ctx->fs->attribs) :
			   SGX_VTX_FLOATS) + sgx_record_extra_dwords(ctx));
}

unsigned sgx_fs_vary_floats(const struct sgx_context *ctx)
{
	if (!ctx || !ctx->fs || !ctx->fs->attribs.nset)
		return 0;
	if (!ctx->fs->attribs.set[0].iterated || ctx->fs->attribs.set[0].sampled)
		return 0;
	return ctx->fs->attribs.set[0].width;
}

const struct sgx_shader *sgx_passthrough_vs(void)
{
	/* Nothing of it is uploaded - the frame carries the program already -
	 * so it is the empty shader of the right stage, which is what says
	 * "the frame's own". */
	static const struct sgx_shader vs = {
		.stage = UIR_STAGE_VERTEX,
		.compiled = 1,
	};

	return &vs;
}

int sgx_bind_vs(struct sgx_context *ctx, const struct sgx_shader *vs)
{
	if (!ctx)
		return -EINVAL;
	if (vs && !vs->compiled)
		return -EINVAL;
	if (vs && vs->stage != UIR_STAGE_VERTEX)
		return -EINVAL;
	if (SGX_ENV("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: bind vs %p nlimm %u ninsns %u\n",
			(const void *)vs, vs ? vs->nlimm : 0u,
			vs ? vs->ninsns : 0u);
	ctx->vs = vs;
	ctx_update_sa(ctx);
	return 0;
}

static void ctx_refresh_sampler_state(struct sgx_context *ctx);

int sgx_bind_fs(struct sgx_context *ctx, const struct sgx_shader *fs)
{
	if (!ctx)
		return -EINVAL;
	if (fs && !fs->compiled)
		return -EINVAL;
	if (fs && fs->stage != UIR_STAGE_FRAGMENT)
		return -EINVAL;
	ctx->fs = fs;
	ctx_update_sa(ctx);
	sgx_update_vtx_floats(ctx);
	ctx_refresh_sampler_state(ctx);
	return 0;
}

int sgx_set_sampler_view(struct sgx_context *ctx, unsigned unit,
			 const struct sgx_sampler_view *v)
{
	enum sgx_sampler_status st;

	if (!ctx || unit >= SGX_MAX_SAMPLERS)
		return -EINVAL;
	if (!v) {
		ctx->view_bound &= ~(1u << unit);
		memset(&ctx->views[unit], 0, sizeof(ctx->views[unit]));
	} else {
		st = sgx_sampler_view_check(v);
		if (st != SGX_SAMPLER_OK)
			return -EINVAL;
		ctx->views[unit] = *v;
		ctx->view_bound |= 1u << unit;
		/* The two units have a fixed address, and a draw record keeps
		 * the descriptor it was built with. So a record can still name
		 * a caller texture's extent at that address after the
		 * caller's object has gone and the context's own is mapped
		 * there again - and the sample then reads past it and faults
		 * the texture cache. Remember the largest extent described
		 * here so the fallback object can cover it. */
		if (unit < SGX_MAX_TEX_UNITS) {
			/* The whole object, not the base level: a descriptor
			 * names a mip chain, six cube faces or a volume's
			 * slices at this address and the unit reads all of
			 * them. The chain runs to one texel however many
			 * levels the view reports, because that count is what
			 * it exposes rather than what the resource holds.
			 * height * stride alone left the object a third
			 * short and the cache faulted at 0x82555000, the
			 * base plus the tail of a 512x512 chain. Erring
			 * large here costs a third of one texture. */
			uint64_t need = 0;
			uint32_t h = v->height, w = v->stride;
			for (;;) {
				need += (uint64_t)(h ? h : 1u) * (w ? w : 1u);
				if (h <= 1u && w <= 1u)
					break;
				h >>= 1;
				w >>= 1;
			}
			if (v->cube)
				need *= 6u;
			if (v->depth > 1u)
				need *= v->depth;
			need += v->border_map;
			if (need > ctx->tex_need[unit])
				ctx->tex_need[unit] = need;
		}
	}
	/* Recount rather than track: unbinding the highest unit has to shrink
	 * it, and a stale count submits a unit with no view. */
	ctx->nviews = 0;
	for (unsigned i = 0; i < SGX_MAX_SAMPLERS; i++)
		if (ctx->view_bound & (1u << i))
			ctx->nviews = i + 1;
	/* The address a shader-issued sample reads changes when the view is
	 * bound, not when the frame is built. */
	ctx_refresh_sampler_state(ctx);
	return 0;
}

int sgx_bind_sampler_state(struct sgx_context *ctx, unsigned unit,
			   const struct sgx_sampler_state *st)
{
	if (!ctx || unit >= SGX_MAX_SAMPLERS)
		return -EINVAL;
	if (st)
		ctx->samplers[unit] = *st;
	else
		memset(&ctx->samplers[unit], 0, sizeof(ctx->samplers[unit]));
	/* The wrap and filter a shader-issued sample uses are in the block
	 * too, so a filter bound after the view has to reach it - without
	 * this, nearest and linear rendered identically. */
	ctx_refresh_sampler_state(ctx);
	return 0;
}

/* Write each bound unit's pair of words into the heap. They are the primary
 * PDS program's own ds0 slots, which are not a fixed stride apart past the
 * third unit, so xpsb_texctl_dw() computes them. */
/* The depth and stencil state, into the frame's per-draw ISP word. It was
 * being computed on every bind and then not written anywhere, so the depth
 * test was whatever the captured frame had - on, with LESS - however the
 * caller had set it. */
/* ISP word A [27:25] is a three-bit object type, not a flag: 0 opaque, 1
 * read-modify-write, and the vendor uses 4 for punch-through. XPSB_ISP_BLEND
 * is that field's low bit, so it has to be written as a field - or-ing a
 * constant in is only correct while the value cannot exceed one. */
/* Bits [27:25] are the ISP's PASS type - how it schedules the object - not
 * its object type, which is [18:15] and says what shape it is. The DDK names
 * them EURASIA_ISPA_PASSTYPE_* and EURASIA_ISPA_OBJTYPE_*; this was called
 * the object type until the second one was needed for points and lines, and
 * the two are unrelated fields. */
#define XPSB_ISP_PASSTYPE_MASK	(7u << 25)
#define SGX_ISP_TAGWRITEDIS	(1u << 21)
#define SGX_ISP_PASS_OPAQUE	0u
#define SGX_ISP_PASS_TRANS	1u
#define SGX_ISP_PASS_TRANSPT	2u
#define SGX_ISP_PASS_FASTPT	4u

/* The VDM command word for a draw of n indices. The primitive type has to
 * match the ISP object type the same frame carries: the VDM decides how many
 * indices make a primitive, the ISP what shape to rasterise from them, and a
 * disagreement between the two is geometry read at the wrong stride. */
/* Whether one frame may rasterise more than one shape.
 *
 * It can: a record carries its own ISP object type and its own VDM command,
 * so the two agree per block rather than per frame. Off by default until it
 * has been measured against the suite. */
int sgx_mix_prim(void)
{
	const char *e = SGX_ENVS("SGX_MIX_PRIM");

	return e && *e != '0';
}

static uint32_t sgx_ctx_draw_cmd_for(const struct sgx_context *ctx,
				     unsigned objtype, uint32_t n)
{
	uint32_t t = objtype == SGX_ISP_OBJ_LINE ? XPSB_VDM_LINES :
		     objtype == SGX_ISP_OBJ_TRI ? XPSB_VDM_TRIS :
						  XPSB_VDM_POINTS;
	uint32_t cmd = XPSB_DRAW_CMD_TAG | XPSB_VDM_TYPE(t) | n;
	const char *e = SGX_ENVS("SGX_VDM_IDXPRES");

	/* The index presence bits, [25:22], which the captured tag carries set
	 * for the triangle it was capturing. They say how many indices the VDM
	 * takes for a primitive, so a point - which takes one - has no business
	 * asking for a third. SGX_VDM_IDXPRES replaces them to find out which
	 * the part wants. */
	if (e && *e) {
		cmd &= ~XPSB_VDM_IDXPRES_MASK;
		cmd |= ((uint32_t)strtoul(e, NULL, 0) << 22) &
		       XPSB_VDM_IDXPRES_MASK;
	}
	return cmd;
}

/* The frame's own, for the geometry that is not a record's: the built-in
 * triangle and the clearing quad both take whatever shape the frame is on. */
static uint32_t sgx_ctx_draw_cmd(const struct sgx_context *ctx, uint32_t n)
{
	return sgx_ctx_draw_cmd_for(ctx, ctx->prim_objtype, n);
}

/* What width the ISP should draw a line at, in pixels.
 *
 * This field sizes lines and nothing else. The vendor writes it from
 * sState.sLine.fWidth alone - validate.c:3511, the non-545 branch, as
 * (width + 0.5) - 1 in four bits - and a point's size never reaches the ISP
 * at all: it is a vertex program output, FFGEN_OUTPUT_POINTSIZE, which the
 * MTE reads at EURASIA_MTE_OUTPUT_OFFSET_POINTSIZE. So a sized point needs
 * the vertex stage to emit it, which this driver does not do yet, and
 * widening a point here would only write a field the part ignores. */
static unsigned sgx_ctx_prim_width(const struct sgx_context *ctx)
{
	float w = ctx->line_width;

	/* SGX_POINT_WIDTH asks the same field for a sprite, which the vendor
	 * never does. It is here to tell a point that rasterises nothing
	 * because it has no size from one that rasterises nothing for another
	 * reason - a sprite may want the reserved coordinate hole before it
	 * draws at all. */
	if (ctx->prim_objtype == SGX_ISP_OBJ_SPRITEUV) {
		const char *e = SGX_ENVS("SGX_POINT_WIDTH");

		return e && *e ? (unsigned)strtoul(e, NULL, 0) : 1u;
	}
	if (ctx->prim_objtype != SGX_ISP_OBJ_LINE || !(w >= 1.0f))
		return 1u;
	return (unsigned)(w + 0.5f);
}

static uint32_t sgx_isp_passtype(uint32_t w, unsigned type)
{
	return (w & ~XPSB_ISP_PASSTYPE_MASK) | ((type & 7u) << 25);
}

/* The pass type the ISP sorts an object by, which is what decides whether the
 * part may remove it before shading. The vendor picks it in validate.c: a
 * translucent blend is TRANS, and a program that can discard is punch-through
 * - TRANSPT when it also blends, FASTPT when it does not. Discard was being
 * sent as TRANS here, which asks for no hidden surface removal at all and
 * shades every covered fragment of every alpha-tested surface. */
static unsigned ctx_isp_passtype(const struct sgx_context *ctx)
{
	/* SGX_KILL_OPAQUE: measure what punch-through costs hidden surface
	 * removal; wrong wherever a discard fires */
	int kill = ctx->fs && ctx->fs->uses_kill && !SGX_ENV("SGX_KILL_OPAQUE");
	int trans = ctx->blend_translucent;

	if (kill)
		return trans ? SGX_ISP_PASS_TRANSPT : SGX_ISP_PASS_FASTPT;
	return trans ? SGX_ISP_PASS_TRANS : SGX_ISP_PASS_OPAQUE;
}

/* Both ISP fields at once: the pass type says how the object is scheduled,
 * the object type what shape is rasterised from its vertices. */
static uint32_t ctx_isp_word_a(const struct sgx_context *ctx, uint32_t a)
{
	unsigned type = ctx_isp_passtype(ctx);
	uint32_t w = sgx_isp_objtype(sgx_isp_passtype(a, type),
				     ctx->prim_objtype,
				     sgx_ctx_prim_width(ctx));

	/* No channel written is no pixel shaded: the vendor's ColorMask of
	 * zero (validate.c:3624-3631). Punch-through still has to reach the
	 * TSP to resolve its own coverage, so it wins below. */
	if (!ctx->colormask)
		w |= SGX_ISP_TAGWRITEDIS;
	if (type == SGX_ISP_PASS_TRANSPT || type == SGX_ISP_PASS_FASTPT)
		w &= ~SGX_ISP_TAGWRITEDIS;
	return w;
}

/* The ISP state a draw opens its record with. */
static void ctx_isp_words(const struct sgx_context *ctx,
			  struct sgx_isp_set *ff, struct sgx_isp_set *bf)
{
	*ff = ctx->isp_ff;
	*bf = ctx->isp_bf;
	ff->a = ctx_isp_word_a(ctx, ff->a);
	if (ff->a & SGX_ISP_2SIDED)
		bf->a = ctx_isp_word_a(ctx, bf->a);
	/* Per record, not per frame: a query's draws carry the counter and the
	 * ones around them do not. */
	(void)sgx_isp_set_vistest(ff, bf, ctx->vis_reg);
}

/* The vendor sends word B with every object - "HW doesn't have default for
 * colormask" (validate.c:3884-3885) - so a frame in which any record carries
 * one gives every record one, the default for those that had nothing to say.
 * A frame with none keeps the captured block, which never had it. */
static int ctx_frame_has_b(const struct sgx_context *ctx)
{
	unsigned k;

	for (k = 0; k < ctx->nrange; k++)
		if (ctx->range[k].isp.a & SGX_ISP_BPRES)
			return 1;
	return 0;
}

static void ctx_isp_for_record(const struct sgx_context *ctx, unsigned k,
			       struct sgx_isp_set *ff, struct sgx_isp_set *bf)
{
	*ff = ctx->range[k].isp;
	*bf = ctx->range[k].isp_bf;
	if (ctx_frame_has_b(ctx) && !(ff->a & SGX_ISP_BPRES)) {
		ff->a |= SGX_ISP_BPRES;
		ff->b = SGX_ISPB_DEFAULT;
	}
}

/* The MTE control word a draw opens its record with, and whether the group
 * goes in at all. It used to be the frame's, written once at flush from
 * whatever rasterizer state was bound last - so a frame whose draws culled
 * different faces culled them all by the last one's: stencilcull's
 * front-facing quad, drawn under glCullFace(GL_BACK), vanished because the
 * draw after it culled the front. */
static void ctx_cull_word(const struct sgx_context *ctx, uint32_t *rw, int *on)
{
	*rw = ctx->raster_word;
	/* The MTE flattens the base colour, which may carry a generic varying:
	 * the shade model stays only for a program with a flat input */
	if (ctx->fs && !ctx->fs->attribs.flatshade) {
		*rw &= ~SGX_MTE_SHADE_MASK;
		if (*rw == 1u << 16)
			*rw = 0;
	}
	*on = *rw != 0;
	/* Under hardware transform the vertices have NOT been transformed on
	 * the CPU, so bit 16 has to go - and the group has to be there at
	 * all, because its presence is what puts the MTE's viewport in
	 * circuit. A word of zero would otherwise leave the group out and the
	 * transform undone. */
	if (ctx->hwtcl && sgx_mte_viewport()) {
		*rw &= ~(1u << 16);
		*on = 1;
	}
	/* SGX_MTE_GROUP=word: the group present with this word when absent */
	if (!*on && SGX_ENVS("SGX_MTE_GROUP")) {
		*rw = (uint32_t)strtoul(SGX_ENVS("SGX_MTE_GROUP"), NULL, 0);
		*on = 1;
	}
}

static int ctx_emit_state(struct sgx_context *ctx)
{
	uint32_t *heap;
	struct sgx_isp_set ff, bf;
	int ret;

	if (!ctx->bo[SGX_CTX_BO_HEAP].map)
		return -EINVAL;
	heap = ctx->bo[SGX_CTX_BO_HEAP].map;
	/* The block may move anywhere in its window. */
	if (XPSB_HEAP_STATE_END * 4 > ctx->bo[SGX_CTX_BO_HEAP].size)
		return -ENOSPC;
	/* The frame's own, which the first record uses; the rest carry theirs
	 * in a block of their own. */
	if (ctx->nrange && ctx->range)
		ctx_isp_for_record(ctx, 0, &ff, &bf);
	else
		ctx_isp_words(ctx, &ff, &bf);
	ret = xpsb_heap_set_isp(heap, &ff.a, &bf.a);
	if (ret)
		return ret;
	/* The cull and shade-model word was being computed and then dropped,
	 * so the frame rasterised with whatever the captured block held -
	 * which carries no cull group at all, meaning no culling whatever the
	 * caller asked for. */
	/* On by default now. The group's position in the block was right all
	 * along; what was missing was bit 16 of the word - the vertices
	 * arrived already transformed - without which every triangle was
	 * discarded whichever winding was selected. SGX_NO_CULL puts it back
	 * to ignoring glCullFace, which is what this did before. */
	ctx_set_mte_viewport(ctx);
	if (!SGX_ENV("SGX_NO_CULL")) {
		uint32_t rw;
		int on;

		/* Record 0's, like the ISP words: the frame's own block is
		 * what the first record copies. */
		if (ctx->nrange && ctx->range) {
			rw = ctx->range[0].cull;
			on = ctx->range[0].cull_on;
		} else {
			ctx_cull_word(ctx, &rw, &on);
		}
		ret = xpsb_heap_state_set(heap, XPSB_STATE_CULL, on, &rw);
		if (ret)
			return ret;
	}
	/* Where the block ended up, for the descriptor that DMAs it. The
	 * relocation writes the same address from cfg.state_off. */
	heap[XPSB_HEAP_STATE_DESC] =
		(uint32_t)(ctx->bo[SGX_CTX_BO_HEAP].gpu_va +
			   xpsb_heap_state_base(heap) * 4u);
	if (SGX_ENV("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: state block at %04x, mask %08x, %u "
			"dwords, ctl %08x; isp %08x/%08x/%08x bf %08x/%08x/%08x\n",
			xpsb_heap_state_base(heap),
			heap[xpsb_heap_state_base(heap)],
			xpsb_state_dwords(heap[xpsb_heap_state_base(heap)]),
			heap[XPSB_HEAP_STATE_DESC + 1],
			ff.a, ff.b, ff.c, bf.a, bf.b, bf.c);
	return 0;
}

/* The program the frame itself runs. Records past the first carry their own,
 * built by ctx_put_program(); everything the frame configures - the iterator,
 * the texture issues, the code in the slot and the secondary program that
 * feeds it - has to describe this one. */
static const struct sgx_shader *sgx_frame_fs(const struct sgx_context *ctx)
{
	if (ctx->nrange && ctx->range[0].fs)
		return ctx->range[0].fs;
	return ctx->fs;
}

/* Which issue of the primary program a texture unit rides on, times the two
 * dwords each issue takes in the PDS data.
 *
 * The unit is issue u only while every issue samples. A frame that iterates a
 * varying has an issue that does not, so the unit sits one further along and
 * its control, format and address live two dwords further into the block.
 * Patching the fixed offsets left the sample reading the template's address -
 * the context's own texture, ninety-six kilobytes, described as the caller's
 * 512x512 - and the render faulted just past the end of it. */
/* Which dwords of a primary PDS program carry a unit's texture state. The
 * issue list decides it, so it has to be read off the program that record
 * actually runs - a record carries its own now, and taking the frame's here
 * patched the descriptor into another program's slots. */
/* A unit the program samples through no issue: it has no slots to fill */
#define SGX_TEX_NO_DS	0xffu

static unsigned ctx_tex_ds_fs(const struct sgx_shader *fs, unsigned unit)
{
	unsigned char issue_of[XPSB_MAX_TEX];
	unsigned nissue = 0, nu;

	/* The issue itself. Its three slots are ds0[2 + 2i], ds0[3 + 2i] and
	 * ds1[2 + 2i], and the data segment's banks alternate every eight
	 * dwords, so they are not a fixed stride apart once the fourth issue
	 * is reached - ds1[8] is memory dword 24, not 16. Each caller asks
	 * for the one it wants rather than stepping from a base. */
	int t;

	if (!fs || !fs->attribs.nset)
		return unit;
	memset(issue_of, 0, sizeof issue_of);
	nu = xpsb_attrib_issues(&fs->attribs, &nissue, issue_of);
	if (!nu || unit >= XPSB_MAX_TEX)
		return unit;
	/* By the issue that samples the unit, not by the unit's number */
	t = xpsb_attrib_unit_issue(&fs->attribs, unit, nu);
	if (t < 0)
		return SGX_TEX_NO_DS;
	return (unsigned)issue_of[t];
}

static unsigned ctx_tex_ds(const struct sgx_context *ctx, unsigned unit)
{
	return ctx_tex_ds_fs(sgx_frame_fs(ctx), unit);
}

/* Group 8 of the MTE state block: six floats, offset then scale per axis.
 * xpsb_gen_heap() fills them from the render size, which is only right when
 * the viewport covers the whole target. */

int sgx_set_viewport(struct sgx_context *ctx, const float *scale,
		     const float *translate)
{
	unsigned i;

	if (!ctx || !scale || !translate)
		return -EINVAL;
	for (i = 0; i < 3; i++) {
		ctx->vp_scale[i] = scale[i];
		ctx->vp_translate[i] = translate[i];
	}
	ctx->vp_set = 1;
	return 0;
}

/* Write the caller's viewport into group 8. Only under the MTE scheme: on the
 * epilogue path the group is inert and the vertex program reads the viewport
 * out of the record instead. */
/* Into one state block, with one answer about who transformed the geometry:
 * a frame may hold records of both kinds and group 8 belongs to the record,
 * not to the frame. */
static void ctx_mte_viewport_into(struct sgx_context *ctx, uint32_t *heap,
				  int hwtcl)
{
	uint32_t *g8;
	unsigned i;

	if (!heap || !ctx->vp_set || !sgx_mte_viewport())
		return;
	g8 = heap + xpsb_heap_state_off(heap, XPSB_STATE_VIEWPORT);
	for (i = 0; i < 3; i++) {
		float t = ctx->vp_translate[i], sc = ctx->vp_scale[i];

		/* Identity when the part is not running the transform. The
		 * draw module applies the viewport itself and hands over
		 * window coordinates, so leaving the caller's viewport in
		 * group 8 applies it a second time and the geometry lands off
		 * the target. twm's menu showed it exactly: the background
		 * quads went to the part and appeared, every glyph went to
		 * the draw module as points - the X server draws core-font
		 * text that way - and vanished, as did the separator lines.
		 * The damage shift below is already gated this way; group 8
		 * itself was not. */
		if (!hwtcl) {
			t = 0.0f;
			sc = 1.0f;
		}
		/* A damaged render draws the damage rectangle at the target's
		 * origin, so the window coordinate the MTE produces has to
		 * move with it - which on this scheme is the translate, the
		 * last thing applied, rather than the record dword the
		 * epilogue scheme shifts (ctx_upload_vertices). */
		if (hwtcl && ctx->dmg_on > 0 && i == 0)
			t -= (float)ctx->dmg_x0;
		if (hwtcl && ctx->dmg_on > 0 && i == 1)
			t -= (float)ctx->dmg_y0;
		memcpy(&g8[i * 2u], &t, 4);
		memcpy(&g8[i * 2u + 1u], &sc, 4);
	}
	/* What was written, not what was asked for: the two differ on the
	 * draw module's path and reporting the caller's numbers hid that. */
	if (SGX_ENV("SGX_DEBUG")) {
		float w[6];

		for (i = 0; i < 6; i++)
			memcpy(&w[i], &g8[i], 4);
		fprintf(sgx_log(), "sgx: mte viewport: %g+%g %g+%g %g+%g "
			"(hwtcl %d)\n", w[0], w[1], w[2], w[3], w[4], w[5],
			hwtcl);
	}
}

static void ctx_set_mte_viewport(struct sgx_context *ctx)
{
	uint32_t *heap = ctx->bo[SGX_CTX_BO_HEAP].map;

	if (!heap || XPSB_HEAP_STATE_END * 4u > ctx->bo[SGX_CTX_BO_HEAP].size)
		return;
	ctx_mte_viewport_into(ctx, heap, ctx->hwtcl);
}

/* The record the part's transform writes and the frame's iterator reads.
 *
 * sgx_hwtcl_record_dwords() sizes it at three floats a set, which is what a
 * sampled set carries, but the vertex program writes its outputs into o[] four
 * apart - sgx_vs_out_slots() puts slot k at 4 * k - so a second set was written
 * at the fourth float and read at the third. Off by one register, which is a
 * varying arriving with the neighbouring set's value or with its own fourth
 * component zero. The fragment program's own stride is the one both agree on. */
static unsigned ctx_hwtcl_record_floats(const struct sgx_context *ctx,
					unsigned uni_dwords)
{
	unsigned w = sgx_hwtcl_record_dwords(uni_dwords);
	const struct sgx_shader *fs = sgx_frame_fs(ctx);
	unsigned need;

	/* input i is fetched into pa[4 * i] */
	if (ctx->vs_inputs * 4u > w)
		w = ctx->vs_inputs * 4u;
	if (fs && fs->attribs.nset) {
		need = xpsb_attrib_stride(&fs->attribs);
		if (need > w)
			w = need;
	}
	/* A width no single fetch describes is padded at the end */
	need = xpsb_record_floats(w);
	return need ? need : w;
}

static int ctx_emit_samplers(struct sgx_context *ctx,
			     const struct sgx_shader *fs)
{
	uint32_t *heap;
	/* The captured slot, always: the builder copies these into whatever
	 * region it lays the program out in, so this stays one fixed place
	 * rather than a second guess at which one that will be. */
	unsigned base = XPSB_PRI_PDS_OFF;
	unsigned i;

	/* Not only when something is sampled: an untextured program that reads
	 * a varying still needs the frame's iterator configured for it, and
	 * this is where that is written. Returning early when neither applied
	 * left every unit as a descriptor of zeros, which is the address-zero
	 * fault the loop below exists to prevent - so describe the units
	 * first and only then decide there is nothing more to do. */
	if (!ctx->bo[SGX_CTX_BO_HEAP].map)
		return -EINVAL;
	heap = ctx->bo[SGX_CTX_BO_HEAP].map;
	if (SGX_ENV("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: emit samplers: fs %p nset %u nprimattr "
			"%u preiter %u hwtcl %d\n", (const void *)fs,
			fs ? fs->attribs.nset : 0, fs ? fs->nprimattr : 0,
			fs ? fs->tex_preiterated : 0, ctx->hwtcl);

	/* Every unit, not only the bound ones. xpsb_heap_set_attribs() clears
	 * this region and reads these two words back to build the primary PDS
	 * data, so a unit left undescribed goes to the hardware as a
	 * descriptor of zeros - which the render reads at address zero, and
	 * the core stops with the texture cache named as the requestor. A unit
	 * with no caller texture describes the context's own, which is
	 * allocated at a fixed address for exactly this. */
	for (i = 0; i < SGX_MAX_TEX_UNITS; i++) {
		/* The context keeps its own buffer for the two units the
		 * captured frame carries. A unit past those has none and falls
		 * through to the caller's object or to the heap below, which
		 * is all a descriptor nothing samples needs - "i ? TEX2 : TEX"
		 * gave every unit above the first the second one's buffer. */
		int slot = i == 0 ? (int)SGX_CTX_BO_TEX :
			   i == 1 ? (int)SGX_CTX_BO_TEX2 : -1;
		const struct sgx_sampler_view *v = &ctx->views[i];
		const struct sgx_sampler_state *st = &ctx->samplers[i];
		struct sgx_sampler_state dst;
		struct sgx_sampler_view dv;
		uint32_t w0 = 0, w1 = 0;
		uint64_t at = xpsb_texctl_dw_at(xpsb_tex_unit_base(i), i);

		if (i >= ctx->nviews || !(ctx->view_bound & (1u << i)) ||
		    !ctx->views[i].gpu_va) {
			uint64_t va = slot >= 0 ? ctx->bo[slot].gpu_va : 0;
			unsigned dim = SGX_CTX_TEX_DIM;

			/* The context's own buffer is not there while a
			 * caller's texture holds the unit's address, and the
			 * unit still has to be described: leaving it at zeros
			 * is what made the render read address zero and the
			 * core stop with the texture cache as the requestor.
			 * Describe what is mapped there instead, at a size
			 * that fits inside it - nothing samples it. */
			if (!va && ctx->tex_bo[i]) {
				va = ctx->tex_bo[i]->gpu_va;
				dim = 32u;
			}
			/* Last resort: the heap is always mapped. Skipping
			 * instead left the unit as a descriptor of zeros,
			 * which is the address-zero fault with the texture
			 * cache as the requestor - and with a texture kept at
			 * its own address the context's own buffer is not
			 * bound, so this is the ordinary case there. */
			if (!va) {
				va = ctx->bo[SGX_CTX_BO_HEAP].gpu_va;
				dim = 32u;
			}
			if (!va)
				continue;
			memset(&dv, 0, sizeof dv);
			memset(&dst, 0, sizeof dst);
			dv.gpu_va = (uint32_t)va;
			dv.width = dim;
			dv.height = dim == SGX_CTX_TEX_DIM ? dim : 1u;
			dv.stride = dim * 4u;
			dv.format = SGX_FMT_A8R8G8B8;
			dv.nlevels = 1;
			v = &dv;
			st = &dst;
		}
		if (sgx_sampler_words(v, st, &w0, &w1) != SGX_SAMPLER_OK)
			return -EINVAL;
		if ((at + 2) * 4 > ctx->bo[SGX_CTX_BO_HEAP].size)
			return -ENOSPC;
		heap[at] = w0;
		heap[at + 1] = w1;
		ctx->tex_emitted++;
		/* What the hardware will actually fetch, read back through the
		 * object's own map: a descriptor that names the right address
		 * says nothing about what is in the memory at it. */
		if (SGX_ENV("SGX_DUMP_TEXELS") && i == 0 &&
		    ctx->bo[SGX_CTX_BO_TEX].map)
			fprintf(sgx_log(), "sgx: ctx own TEX at 0x%llx: "
				"%08x %08x %08x %08x\n",
				(unsigned long long)ctx->bo[SGX_CTX_BO_TEX].gpu_va,
				((const uint32_t *)ctx->bo[SGX_CTX_BO_TEX].map)[0],
				((const uint32_t *)ctx->bo[SGX_CTX_BO_TEX].map)[1],
				((const uint32_t *)ctx->bo[SGX_CTX_BO_TEX].map)[2],
				((const uint32_t *)ctx->bo[SGX_CTX_BO_TEX].map)[3]);
		if (SGX_ENV("SGX_DUMP_TEXELS") && ctx->tex_bo[i] &&
		    ctx->tex_bo[i]->map)
			fprintf(sgx_log(), "sgx: unit %u texels at 0x%llx: "
				"%08x %08x %08x %08x\n", i,
				(unsigned long long)ctx->tex_bo[i]->gpu_va,
				((const uint32_t *)ctx->tex_bo[i]->map)[0],
				((const uint32_t *)ctx->tex_bo[i]->map)[1],
				((const uint32_t *)ctx->tex_bo[i]->map)[2],
				((const uint32_t *)ctx->tex_bo[i]->map)[3]);
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: unit %u descriptor %08x %08x "
				"(va 0x%08x, %s)\n", i, w0, w1,
				(unsigned)v->gpu_va,
				v == &dv ? "the context's own" : "a view");
	}

	if (SGX_ENV("SGX_DUMP_PDS")) {
		const uint32_t *d = (const uint32_t *)((const char *)heap +
						       XPSB_PRI_PDS_OFF);
		unsigned q;

		fprintf(sgx_log(), "sgx: frame pds:");
		for (q = 0; q < 32; q++)
			fprintf(sgx_log(), " %s%08x", q % 4 ? "" : "| ", d[q]);
		fprintf(sgx_log(), "\n");
	}

	/* The words above are not what the hardware reads. The primary PDS
	 * program carries a copy of them, baked in when it is generated, and
	 * the texture unit is fed from that - so a descriptor written into the
	 * heap and left there is inert, which is exactly what it looked like:
	 * the size, the wrap mode and the filter all changed and not one pixel
	 * moved. Rebuilding the program is what makes them take. */
	/* The bound fragment program says what has to be iterated: the packed
	 * colour and one texel per sampled unit as before, or - for a program
	 * that computes with a varying - the varying's own coordinate set,
	 * delivered as floats.
	 *
	 * This describes what the vertex program emits and what the fragment
	 * task is fed, which is the same on both paths. What the hardware path
	 * changes is only the record it fetches: that carries the viewport on
	 * top of the attributes, so it is wider, and it is re-sized below.
	 * Driving both from a fixed two-unit shape left the fragment task
	 * waiting on texture issues its program never asked for. */
	ctx->pri_pds_dwords = 0;
	{
	struct xpsb_attribs hw;
	struct xpsb_attribs spr;
	const struct xpsb_attribs *a = fs ? &fs->attribs : NULL;

	/* The sprite's own coordinate, which the ISP produces and the shader
	 * never writes. Every point object type this part has is a "UV" form,
	 * so the coordinate is produced whether or not anything reads it, and
	 * the set has to be there for it. SGX_NO_SPRITE_UV drops it. */
	if (sgx_sprite_uv_set(ctx))
		a = ctx_sprite_attribs(a, &spr);

	/* Under the part's transform the varyings are the vertex program's
	 * outputs past the position, four dwords each, whatever coordinate
	 * sets the fragment program declared - a program reading only an
	 * interpolated colour declares none, so the frame kept the template's
	 * iterators and the fragment task waited on ones its program never
	 * asked for. Only when the program reads primary attributes at all: a
	 * flat-colour program reads none, and describing sets for it stopped
	 * the fans and the mat4 cases rendering anything. */
	/* Slot 1 is the record's colour quad, not a coordinate set:
	 * sgx_vs_out_slots() puts a colour at SGX_VTX_COLOUR_DW and the sets
	 * begin at SGX_VTX_SET_DW behind it, so the sets are the outputs above
	 * slot 1 and nvtxout counts from slot 0. Taking nvtxout - 1 counted
	 * the colour as a set: a fixed-function transform, which writes
	 * position and a colour and nothing else, declared one iterated set at
	 * dword eight and emitted only dwords nought to seven, and the
	 * fragment task waited for an iteration the vertex stage never sent -
	 * every such frame lost with the tiling engine stopped and no MMU
	 * fault. That is glxgears, and any lit or per-vertex-coloured
	 * fixed-function draw. */
	if (ctx->hwtcl && fs && fs->nprimattr && ctx->vs &&
	    ctx->vs->nvtxout > 2 && (!a || !a->nset)) {
		unsigned n = ctx->vs->nvtxout - 2u;

		if (n > XPSB_NCOORD_MAX)
			n = XPSB_NCOORD_MAX;
		memset(&hw, 0, sizeof hw);
		hw.nset = n;
		for (i = 0; i < n; i++) {
			hw.set[i].width = 4;
			hw.set[i].iterated = 1;
		}
		a = &hw;
	}
	/* Under the part's transform every set is four floats, because that is
	 * what the transform writes: sgx_vs_out_slots() gives each output a
	 * slot and the backend emits it at QUAD * slot. The frame declares the
	 * widths in group 14 - attrib_tcset_word() - and derives the record
	 * stride and the iterator's bases from the same numbers, so declaring
	 * a sampled set at three floats where the transform wrote four left
	 * every one of them disagreeing with the vertex. Normalising here
	 * rather than at each of those four means none of them needs to know
	 * which stage filled the record. */
	/* That reason is gone. The vertex program is given the iterator's own
	 * packed offsets now - sgx_shader_vtx_layout_dw() - so it writes each
	 * set where the set actually is, and widening them all to four makes
	 * the frame describe something the transform did not write. Measured
	 * on ioquake3: the same draw came out as group 14 0x3f and a sixteen
	 * dword record under the transform against 0x3d and fifteen without
	 * it, which is one set described a float wider than it is.
	 *
	 * SGX_NO_PACKED_VSOUT puts both halves back together. */
	if (ctx->hwtcl && a && a->nset && SGX_ENVS("SGX_NO_PACKED_VSOUT")) {
		unsigned q;

		if (a != &hw)
			hw = *a;
		for (q = 0; q < hw.nset && q < XPSB_NSET_MAX; q++)
			hw.set[q].width = 4;
		a = &hw;
	}
	/* A program whose issue list will not fit the primary PDS region left
	 * this block unentered and said nothing: the frame kept the captured
	 * template's iterators, which describe a different program, and the
	 * draw rendered black. The region is XPSB_PRI_PDS_OFF to
	 * XPSB_PDS_VTXDESC_OFF - twenty-four dwords for the data and the code
	 * together - and three texture issues do not fit in it, which is what
	 * caps this driver at two texture units. Said once, with the shape
	 * that did not fit. */
	/* Every program, including one with no coordinate set: the frame
	 * carries one configuration and it used to be left as the previous
	 * program installed it when this one had no sets to install. A plain
	 * quad after the polygon stipple's variant then ran with that
	 * program's set, its texture issue and its punch-through dependency
	 * in the primary PDS, against an opaque ISP word and an eleven-float
	 * record - and the core stalled on it. attrib_issues() gives a setless
	 * program the TAG issue a textureless task needs and nothing else. */
	if (a && xpsb_heap_set_attribs(heap, a, &ctx->pri_pds_dwords)) {
		static int said;

		if (!said) {
			unsigned q, nsamp = 0;

			said = 1;
			for (q = 0; q < a->nset && q < XPSB_NSET_MAX; q++)
				nsamp += a->set[q].sampled;
			fprintf(sgx_log(), "sgx: the primary PDS program for %u "
				"set(s) and %u sampled unit(s) does not fit "
				"the frame's region - the frame keeps the "
				"template's iterators and the draw will not "
				"match what was asked for\n", a->nset, nsamp);
		}
	}
	ctx->pri_pds_off = a ? xpsb_pri_pds_off(a) : XPSB_PRI_PDS_OFF;
	if (a && !xpsb_heap_set_attribs(heap, a, &ctx->pri_pds_dwords)) {
		/* A setless program's record is not the sets' stride: it is
		 * the eleven floats the vbuf always writes (sgx_update_vtx_
		 * floats), so that width goes back over the eight the sets
		 * alone add up to. */
		if (a->nset)
			ctx->vtx_floats = xpsb_record_floats(
				xpsb_attrib_stride(a) +
				sgx_record_extra_dwords(ctx));
		else
			xpsb_heap_set_record_width(heap, ctx->vtx_floats, 0);
		/* xpsb_heap_set_attribs() programs the stride from the sets
		 * alone, which know nothing about a point size riding at the
		 * end. Without this the heap says eleven floats while the
		 * records are twelve, and the fetch walks the buffer at the
		 * wrong stride - the widened point came out in the corner of
		 * the target rather than where it was drawn. */
		if (sgx_record_extra_dwords(ctx))
			xpsb_heap_set_record_width(heap, ctx->vtx_floats, 0);
		/* The width the records were actually written at wins. This
		 * is computed from whatever program is bound when the frame
		 * is flushed, which is the last one the caller happened to
		 * bind - and the vertices already in the buffer were written
		 * at the width their own program asked for. Programming the
		 * other one makes the fetch walk the buffer at the wrong
		 * stride, so every vertex after the first comes out further
		 * from where it belongs and the triangles rasterise as long
		 * thin wedges: a scrolled list drawn as streaks. */
		/* Not under hardware transform: there the record is the wider
		 * of this stride and what the transform emits, so the stride
		 * alone is provisional and comparing it reported a mismatch
		 * on every glmark2 build frame that was rendering correctly.
		 * The branch below owns the width on that path. */
		/* The record width is three fields outside the per-record
		 * window, so it is the one thing a per-record vertex PDS copy
		 * does not carry - and it belongs to the vertices in the
		 * buffer, not to whatever program happens to be bound now.
		 * Binding the next operation's program lays it out and moves
		 * vtx_floats before the frame is flushed, so a frame holding
		 * eleven-float records was fetched at twelve: X's first fill
		 * of every client after the first went missing. The hardware
		 * transform branch below has always had this rule; the
		 * software path had it behind an environment variable. */
		if (!ctx->hwtcl && ctx->frame_vtx_floats &&
		    ctx->frame_vtx_floats != ctx->vtx_floats &&
		    !SGX_ENV("SGX_NO_FRAME_STRIDE")) {
			/* Behind SGX_DEBUG now that this is the rule rather
			 * than the exception: any bind after the frame's last
			 * draw reaches it, which under glamor is most frames. */
			if (SGX_ENV("SGX_DEBUG"))
				fprintf(sgx_log(), "sgx: attribs: the records are "
					"%u floats, not the %u this program "
					"asks for\n", ctx->frame_vtx_floats,
					ctx->vtx_floats);
			ctx->vtx_floats = ctx->frame_vtx_floats;
			xpsb_heap_set_record_width(heap, ctx->vtx_floats, 0);
		}
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: attribs: %u set(s), stride %u, "
				"regs %u, g10 %08x, g14 %08x, itr %08x\n",
				a->nset, ctx->vtx_floats,
				heap[xpsb_heap_pds_dw(heap, XPSB_PDS_W_CTL)] &
				XPSB_VARYING_MASK,
				heap[xpsb_heap_state_off(heap, XPSB_STATE_OUTSEL)],
				heap[xpsb_heap_state_off(heap, XPSB_STATE_TEXSIZE)],
				heap[(ctx->pri_pds_off ? ctx->pri_pds_off :
				      XPSB_PRI_PDS_OFF) / 4 + 8 + 1]);
		if (SGX_ENV("SGX_DEBUG") && a) {
			unsigned q;

			for (q = 0; q < a->nset; q++)
				fprintf(sgx_log(), "sgx:   set %u: width %u "
					"sampled %u values %u colour %u "
					"proj %u f16 %u iterated %u\n", q,
					a->set[q].width, a->set[q].sampled,
					a->set[q].values, a->set[q].on_colour,
					a->set[q].projected, a->set[q].f16,
					a->set[q].iterated);
		}
	} else {
		/* Silent until now, and a refused set is not the same as a
		 * program with none: the frame then keeps the template's
		 * iterators and the fragment task waits on issues its program
		 * never asks for. */
		unsigned n = ctx->hwtcl ? (unsigned)sgx_hwtcl_ntex() :
					  ctx->nviews;

		if (fs && fs->attribs.nset && SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: attribs: %u set(s) refused; the "
				"frame keeps the template's iterators\n",
				fs->attribs.nset);
		xpsb_heap_set_ntex(heap, n);
	}
	}
	/* Whether the MTE should look for a point size at the end of the
	 * record. Out here rather than beside the sets: a program with no
	 * varyings at all - a point drawn in one flat colour is exactly that -
	 * never reaches that branch, so the bit was never set for the one kind
	 * of draw that needs it. Cleared as well as set, or it outlives the
	 * frame that wanted it and every later record is read a dword long. */
	if (ctx->point_size_in_record) {
		heap[xpsb_heap_state_off(heap, XPSB_STATE_OUTSEL)] |=
			XPSB_STATE_G10_SIZE;
		xpsb_heap_set_record_width(heap, ctx->vtx_floats, 0);
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: point size in record: g10 "
				"%08x, width %u, objtype %u\n",
				heap[xpsb_heap_state_off(heap, XPSB_STATE_OUTSEL)],
				ctx->vtx_floats, ctx->prim_objtype);
	} else {
		heap[xpsb_heap_state_off(heap, XPSB_STATE_OUTSEL)] &=
			~XPSB_STATE_G10_SIZE;
	}
	/* The fetch, last, because both branches above sized it for what the
	 * program emits rather than for what the record holds. */
	if (ctx->hwtcl) {
		int r;

		ctx->vtx_floats = ctx_hwtcl_record_floats(ctx, ctx->vs_const_dwords);
		/* And here too the width the records were written at wins.
		 * This branch sizes the fetch from the transform that is
		 * bound when the frame is flushed, while the vertices in the
		 * buffer were written by whatever was bound as each draw came
		 * in - and sgx_update_vtx_floats() leaves vtx_floats alone
		 * while hardware transform is on, so the draw-time check
		 * cannot see the difference either. Reading a frame at a
		 * stride its vertices were not written at walks the buffer
		 * askew, and the triangles come out as long thin wedges. */
		if (ctx->frame_vtx_floats &&
		    ctx->frame_vtx_floats != ctx->vtx_floats &&
		    !SGX_ENV("SGX_NO_FRAME_STRIDE")) {
			if (SGX_ENV("SGX_DEBUG"))
				fprintf(sgx_log(), "sgx: hwtcl: the records are "
					"%u floats, not the %u the transform "
					"asks for\n", ctx->frame_vtx_floats,
					ctx->vtx_floats);
			ctx->vtx_floats = ctx->frame_vtx_floats;
		}
		r = sgx_hwtcl_set_record(heap, ctx->vtx_floats);
		if (r)
			return r;
		/* Group 10 keeps the record's width here. Naming what the
		 * vertex program writes instead (nvtxout * 4) is the shape the
		 * field's name suggests, but it stops the flat-colour fans and
		 * the mat4 cases rendering, so it is not what the field means
		 * on this path. SGX_MTE_OUT_DW sets it to measure. */
		/* Written here rather than left to the width-mismatch path
		 * above, which reached it only through set_record_width() and
		 * only when the two widths happened to differ. */
		r = sgx_hwtcl_set_out_dwords(heap, ctx->vtx_floats);
		if (r)
			return r;
		if (ctx->vs && ctx->vs->nvtxout && SGX_ENV("SGX_MTE_OUT_DW")) {
			r = sgx_hwtcl_set_out_dwords(heap,
						     ctx->vs->nvtxout * 4u);
			if (r)
				return r;
		}
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: hwtcl: record %u dword(s), the "
				"vertex program writes %u\n", ctx->vtx_floats,
				ctx->vs ? ctx->vs->nvtxout * 4u : 0);
	}
	/* A frame with no record draws the built-in triangle, laid out when
	 * the frame was built at the width then; it reads the one settled here */
	if (!ctx->draws && !ctx->frame_vtx_floats) {
		uint16_t idx[6];
		int r = ctx_lay_builtin_tri(ctx, ctx->vtx_floats, idx);

		if (r)
			return r;
	}
	{
		const char *e = SGX_ENVS("SGX_HEAP_POKE_OFF");

		if (e && *e) {
			unsigned off = (unsigned)strtoul(e, NULL, 0);
			const char *v = SGX_ENVS("SGX_HEAP_POKE_VAL");

			heap[off / 4] ^= v ? (uint32_t)strtoul(v, NULL, 0) : 1u;
			fprintf(sgx_log(), "sgx: poked heap[0x%x] -> %08x\n",
				off, heap[off / 4]);
		}
	}
	return 0;
}

int sgx_use_target(struct sgx_context *ctx, struct sgx_bo *bo)
{
	int ret;
	struct sgx_bo *prev = NULL;
	uint64_t prev_va = 0;
	unsigned u;
	int alias = 0;

	if (!ctx || !bo)
		return -EINVAL;
	if (SGX_ENV("SGX_DUMP_CMD"))
		fprintf(sgx_log(), "sgx: target bo %p size %llu (was %p)\n",
			(void *)bo, (unsigned long long)bo->size,
			(void *)ctx->target_bo);
	if (ctx->target_bo == bo)
		return 0;
	/* If the incoming target already has an address in the target window,
	 * take it as it stands rather than moving it to the fixed one. The
	 * frame's relocations read the address out of the object below, so the
	 * fixed address is a convention rather than a requirement - and moving
	 * a screen-sized pixmap costs a page table entry and a clflush for
	 * every one of its pages (mmu.c, psb_mmu_clflush per entry), which a
	 * display server pays several times a frame as it ping-pongs between
	 * a window and the screen.
	 *
	 * Off by default, and not ready to be on: leaving every pixmap bound
	 * consumes the target window, and once it is full the binding thrashes.
	 * Measured over four menu posts on one server, in ms: 342, 3916, 3378,
	 * 3396 with it, against 824, 1876, 1853, 1860 without. Two and a half
	 * times quicker on a fresh server and twice as slow once it has been
	 * used, which is the wrong trade until the window is recycled - the
	 * first post alone would have sold it. SGX_TARGET_IN_PLACE asks for
	 * it. */
	if (SGX_ENVS("SGX_TARGET_IN_PLACE") && bo->gpu_va &&
	    bo->window == sgx_ctx_window[SGX_CTX_BO_TARGET]) {
		if (ctx->bound[SGX_CTX_BO_TARGET]) {
			sgx_bo_free(ctx->ws, &ctx->bo[SGX_CTX_BO_TARGET]);
			ctx->bound[SGX_CTX_BO_TARGET] = 0;
		}
		ctx->target_prev_va = bo->gpu_va;
		ctx->target_bo = bo;
		ctx->target_is_scanout = 0;
		ctx->bo[SGX_CTX_BO_TARGET] = *bo;
		return 0;
	}
	/* Under SGX_TARGET_SLOTS a target already in a slot is used where it
	 * is, and the outgoing one is left in its own, so a swap neither moves
	 * nor waits for anything. Decided before anything is unbound - the
	 * outgoing target's address is what says it holds a slot. */
	uint64_t base = sgx_ctx_va[SGX_CTX_BO_TARGET], want = base;
	uint64_t slot = (bo->size + SGX_CTX_TARGET_ALIGN - 1) &
			~(SGX_CTX_TARGET_ALIGN - 1);
	unsigned nslot = slot ? (unsigned)(SGX_CTX_TARGET_REGION / slot) : 0u;
	int slots = sgx_target_slots() && !ctx->bound[SGX_CTX_BO_TARGET] &&
		    nslot >= 2;
	unsigned i;

	if (slots && bo->window == sgx_ctx_window[SGX_CTX_BO_TARGET] &&
	    bo->gpu_va >= base && bo->gpu_va < base + nslot * slot &&
	    (bo->gpu_va - base) % slot == 0) {
		ctx->target_prev_va = bo->gpu_va;
		ctx->target_bo = bo;
		ctx->target_is_scanout = 0;
		ctx->bo[SGX_CTX_BO_TARGET] = *bo;
		return 0;
	}
	/* Not the outgoing target's slot: that one stays */
	if (slots && ctx->target_bo && ctx->target_bo != bo &&
	    ctx->target_bo->gpu_va == want)
		want = base + slot;

	/* Whatever holds the target address gives it up first: the context's
	 * own allocation, or the object bound last time. The one bound last
	 * time goes back where it was, because a resource that was a render
	 * target is usually about to be a texture - that is what rendering to
	 * a texture means - and a sampler descriptor names its address. */
	if (ctx->bound[SGX_CTX_BO_TARGET]) {
		sgx_bo_free(ctx->ws, &ctx->bo[SGX_CTX_BO_TARGET]);
		ctx->bound[SGX_CTX_BO_TARGET] = 0;
	} else if (want == sgx_ctx_va[SGX_CTX_BO_TARGET] && ctx->target_bo &&
		   ctx->target_bo->gpu_va == sgx_ctx_va[SGX_CTX_BO_TARGET]) {
		/* Only if it is still here. A pixmap that was the target and
		 * has since become a texture sits at the unit's address now,
		 * and unbinding it from there took the texture's mapping with
		 * it - the render then faulted on the address the frame
		 * samples every draw. */
		sgx_bo_unbind(ctx->ws, ctx->target_bo);
		prev = ctx->target_bo;
		prev_va = ctx->target_prev_va;
	}
	/* glamor copies a pixmap onto itself when a window moves, so the
	 * incoming target can be the object a texture unit is already reading.
	 * Evicting it and putting the context's own texture back made the copy
	 * source the fallback checkerboard, which is what a moved window came
	 * out as. One buffer can only be at one address, so instead the unit
	 * follows it to the target's - the same buffer read and written, which
	 * is what a self-copy is. */
	for (u = 0; u < 2; u++)
		if (ctx->tex_bo[u] == bo)
			alias = 1;
	ctx->target_prev_va = bo->gpu_va;
	/* The outgoing target is about to be unbound and rebound elsewhere,
	 * and a deferred submit means the render into it may still be
	 * running: moving its mapping out from under the core loses whatever
	 * had not been written yet. That is a window's content when a display
	 * server moves a window and copies the old pixels out of what was the
	 * target a moment ago - without this the copy came back black.
	 *
	 * It used to be unconditional, and it cost: ioquake3 went from about
	 * 13 fps to 10, and a display server pays it on every pixmap it draws
	 * into - one twm menu switches target dozens of times, and each switch
	 * drained the core.
	 *
	 * Narrowing it to targets a texture unit already names does not work,
	 * because the view that will sample it is not bound until after the
	 * switch. So it is narrowed by buffer instead, which is the per-buffer
	 * busy flag this asked for: a frame marks what it names when it is
	 * submitted, and only a buffer that a fired render may still be using
	 * makes this wait. Everything else moves without one.
	 */
	/* Only what moves has to be idle: the incoming target, and the
	 * outgoing one when it gives up the address. */
	if (sgx_bo_is_busy(ctx->ws, bo) || sgx_bo_is_busy(ctx->ws, prev)) {
		if (SGX_ENV("SGX_WAIT_STATS"))
			fprintf(sgx_log(), "sgx: target wait: in %p %llu busy %d, "
				"out %p %llu busy %d at %llx, prev busy %d, "
				"slots %d want %llx\n", (void *)bo,
				(unsigned long long)bo->size,
				sgx_bo_is_busy(ctx->ws, bo),
				(void *)ctx->target_bo,
				ctx->target_bo ? (unsigned long long)
				ctx->target_bo->size : 0ull,
				sgx_bo_is_busy(ctx->ws, ctx->target_bo),
				ctx->target_bo ? (unsigned long long)
				ctx->target_bo->gpu_va : 0ull,
				sgx_bo_is_busy(ctx->ws, prev), slots,
				(unsigned long long)want);
		sgx_wait_idle(ctx->ws);
	}
	if (bo->gpu_va)
		sgx_bo_unbind(ctx->ws, bo);
	ret = sgx_bo_bind_at(ctx->ws, bo, sgx_ctx_window[SGX_CTX_BO_TARGET],
			     want);
	/* The other slots, while another buffer holds that one */
	for (i = 0; ret && slots && i < nslot; i++) {
		uint64_t a = base + i * slot;

		if (a == want || (ctx->target_bo && ctx->target_bo != bo &&
				  ctx->target_bo->gpu_va == a))
			continue;
		ret = sgx_bo_bind_at(ctx->ws, bo,
				     sgx_ctx_window[SGX_CTX_BO_TARGET], a);
	}
	/* The fixed address is a convention, not a requirement: the frame's
	 * relocations read the target out of the object below, so anywhere in
	 * the window serves. Refusing the framebuffer when something else
	 * still holds 0x80000000 is what left glmark2's refract scene black -
	 * its render-to-texture pass was never installed and every draw went
	 * to the target before it. */
	if (ret) {
		int any = sgx_bo_bind(ctx->ws, bo,
				      sgx_ctx_window[SGX_CTX_BO_TARGET]);

		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: target: 0x%llx refused (%d), "
				"anywhere %d -> 0x%llx\n",
				(unsigned long long)want, ret, any,
				(unsigned long long)bo->gpu_va);
		ret = any;
	}
	/* Back where it was if that address is still free, and anywhere if it
	 * is not - but only after the incoming target holds the fixed address,
	 * because "anywhere" is free to take that one otherwise. Ignoring the
	 * failure left the object with no address at all, and the next draw
	 * that named it faulted the vertex fetch at zero. */
	if (prev &&
	    (!prev_va || sgx_bo_bind_at(ctx->ws, prev,
					sgx_ctx_window[SGX_CTX_BO_TARGET],
					prev_va)) &&
	    sgx_bo_bind(ctx->ws, prev, sgx_ctx_window[SGX_CTX_BO_TARGET]) &&
	    SGX_ENV("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: the previous target kept no address; "
			"a draw naming it will be refused\n");
	/* A view of the object that just stopped being the target still names
	 * the target's fixed address, which the incoming target now holds -
	 * so the sample read the surface being drawn into rather than the one
	 * drawn earlier. A display server that renders a menu into a pixmap
	 * and then copies it to the screen does exactly this, and copied the
	 * screen onto itself. The object has moved; the view has to follow. */
	if (prev && prev->gpu_va != sgx_ctx_va[SGX_CTX_BO_TARGET]) {
		unsigned u;

		for (u = 0; u < SGX_MAX_TEX_UNITS; u++) {
			enum sgx_ctx_bo sl = u ? SGX_CTX_BO_TEX2 :
						 SGX_CTX_BO_TEX;

			if ((ctx->tex_bo[u] == prev ||
			     ctx->views[u].gpu_va ==
			     (uint32_t)sgx_ctx_va[SGX_CTX_BO_TARGET]) &&
			    ctx->views[u].gpu_va) {
				ctx->views[u].gpu_va = (uint32_t)prev->gpu_va;
				if (SGX_ENV("SGX_DEBUG"))
					fprintf(sgx_log(), "sgx: unit %u follows "
						"the old target to 0x%llx\n", u,
						(unsigned long long)prev->gpu_va);
			}
			/* And the unit's own copy of the object. It is a copy
			 * by value, so it keeps the address the object had
			 * when it was taken; left behind, the unit describes
			 * and unbinds an address the object no longer has. */
			if (ctx->tex_bo[u] == prev && !ctx->bound[sl] &&
			    ctx->bo[sl].handle == prev->handle)
				ctx->bo[sl].gpu_va = prev->gpu_va;
		}
	}
	if (ret)
		return ret;
	if (SGX_ENV("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: bind target bo %p -> 0x%llx (tex0 bo %p "
			"at 0x%llx)\n", (void *)bo,
			(unsigned long long)bo->gpu_va,
			(void *)ctx->tex_bo[0],
			(unsigned long long)ctx->bo[SGX_CTX_BO_TEX].gpu_va);
	if (alias) {
		enum sgx_ctx_bo slot;

		for (u = 0; u < 2; u++) {
			if (ctx->tex_bo[u] != bo)
				continue;
			slot = u ? SGX_CTX_BO_TEX2 : SGX_CTX_BO_TEX;
			/* The slot stops being the context's own here, so the
			 * allocation it held has to go before the caller's
			 * buffer overwrites it - and the ownership flag with
			 * it. Left set, the context believed it owned the
			 * caller's pixmap: the next sgx_use_texture freed it,
			 * closing glamor's handle, and every later submit
			 * naming that pixmap was refused with ENOENT. That is
			 * the repaint of the area a menu or a moved window
			 * uncovered. */
			if (ctx->bound[slot]) {
				sgx_bo_free(ctx->ws, &ctx->bo[slot]);
				ctx->bound[slot] = 0;
			}
			ctx->bo[slot] = *bo;
			ctx->tex_prev_va[u] = 0;
			if (ctx->view_bound & (1u << u)) {
				ctx->views[u].gpu_va = (uint32_t)bo->gpu_va;
				ctx_refresh_sampler_state(ctx);
			}
		}
	}
	ctx->target_bo = bo;
	ctx->target_is_scanout = 0;
	/* The relocations read the target's address out of the frame's own
	 * object, so it carries the caller's. */
	ctx->bo[SGX_CTX_BO_TARGET] = *bo;
	return 0;
}

/* Give the target address back, so the next framebuffer is rendered into an
 * allocation sized for it.
 *
 * sgx_set_framebuffer() allocates the context's own colour target only when no
 * caller buffer holds the address, so a framebuffer with no colour attachment
 * kept whatever was bound last. glmark2's shadow scene binds a 2048x1151
 * depth-only target over a 1280x720 window and the pixel back end then wrote
 * colour past the end of it: an MMU fault named at the PBE, the frame lost and
 * the core recovered, forty times in a five second run. */
/* The frame's depth buffer is the caller's object. The relocations read the
 * address out of ctx->bo[SGX_CTX_BO_DEPTH], the same way the target's is
 * read out of its slot, so taking the slot is all this has to do.
 *
 * Rendering into a depth texture had no path at all before: set_framebuffer
 * recorded that a depth attachment existed and nothing else, so the render
 * wrote the context's own buffer at the depth window's address while the
 * sample read the caller's resource somewhere else entirely. The measured
 * shape of that is a depth texture that reads as zero everywhere - a shadow
 * compare that answers the same thing for every pixel, whatever the
 * comparison. */
int sgx_use_depth(struct sgx_context *ctx, struct sgx_bo *bo, uint64_t need)
{
	struct sgx_bo *prev = NULL;
	uint64_t prev_va = 0;
	int ret;

	if (!ctx || !bo)
		return -EINVAL;
	if (ctx->depth_bo == bo)
		return 0;
	/* The raster pass writes the padded surface, so an object that only
	 * covers the visible rows is not one the frame may be pointed at. */
	if (bo->size < need)
		return -ENOSPC;
	if (ctx->bound[SGX_CTX_BO_DEPTH]) {
		sgx_bo_free(ctx->ws, &ctx->bo[SGX_CTX_BO_DEPTH]);
		ctx->bound[SGX_CTX_BO_DEPTH] = 0;
	} else if (ctx->depth_bo &&
		   ctx->depth_bo->gpu_va == sgx_ctx_va[SGX_CTX_BO_DEPTH]) {
		prev = ctx->depth_bo;
		prev_va = ctx->depth_prev_va;
		if (sgx_bo_is_busy(ctx->ws, prev))
			sgx_wait_idle(ctx->ws);
		sgx_bo_unbind(ctx->ws, prev);
	}
	if (sgx_bo_is_busy(ctx->ws, bo))
		sgx_wait_idle(ctx->ws);
	ctx->depth_prev_va = bo->gpu_va;
	if (bo->gpu_va)
		sgx_bo_unbind(ctx->ws, bo);
	ret = sgx_bo_bind_at(ctx->ws, bo, sgx_ctx_window[SGX_CTX_BO_DEPTH],
			     sgx_ctx_va[SGX_CTX_BO_DEPTH]);
	/* The one it displaced goes back where it was, because a buffer that
	 * was a depth attachment is usually about to be sampled. */
	if (prev &&
	    (!prev_va || sgx_bo_bind_at(ctx->ws, prev,
					sgx_ctx_window[SGX_CTX_BO_DEPTH],
					prev_va)))
		sgx_bo_bind(ctx->ws, prev, sgx_ctx_window[SGX_CTX_BO_DEPTH]);
	if (prev && SGX_ENV("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: depth: displaced bo %p wanted 0x%llx, "
			"now at 0x%llx\n", (void *)prev,
			(unsigned long long)prev_va,
			(unsigned long long)prev->gpu_va);
	if (ret) {
		ctx->depth_prev_va = 0;
		return ret;
	}
	ctx->depth_bo = bo;
	ctx->bo[SGX_CTX_BO_DEPTH] = *bo;
	/* Whether there is depth to load is the surface's, not the context's */
	if (!SGX_ENV("SGX_NO_ZS_VALID"))
		ctx->depth_stored = (int)bo->zs_valid;
	if (SGX_ENV("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: bind depth bo %p -> 0x%llx, %llu "
			"byte(s) for %llu\n", (void *)bo,
			(unsigned long long)bo->gpu_va,
			(unsigned long long)bo->size,
			(unsigned long long)need);
	return 0;
}

int sgx_release_depth(struct sgx_context *ctx)
{
	struct sgx_bo *prev;
	uint64_t prev_va;

	if (!ctx || !ctx->depth_bo)
		return 0;
	prev = ctx->depth_bo;
	prev_va = ctx->depth_prev_va;
	if (prev->gpu_va == sgx_ctx_va[SGX_CTX_BO_DEPTH]) {
		if (sgx_bo_is_busy(ctx->ws, prev))
			sgx_wait_idle(ctx->ws);
		sgx_bo_unbind(ctx->ws, prev);
		if (prev_va &&
		    sgx_bo_bind_at(ctx->ws, prev,
				   sgx_ctx_window[SGX_CTX_BO_DEPTH], prev_va))
			sgx_bo_bind(ctx->ws, prev,
				    sgx_ctx_window[SGX_CTX_BO_DEPTH]);
	}
	ctx->bound[SGX_CTX_BO_DEPTH] = 0;
	memset(&ctx->bo[SGX_CTX_BO_DEPTH], 0,
	       sizeof ctx->bo[SGX_CTX_BO_DEPTH]);
	ctx->depth_bo = NULL;
	ctx->depth_prev_va = 0;
	/* The depth the frame had is not this object's, so nothing may be
	 * loaded back into the next pass from it. */
	ctx->depth_stored = 0;
	return 0;
}

int sgx_release_target(struct sgx_context *ctx)
{
	struct sgx_bo *prev;
	uint64_t prev_va;

	if (!ctx)
		return -EINVAL;
	if (ctx->target_is_scanout || !ctx->target_bo)
		return 0;
	prev = ctx->target_bo;
	prev_va = ctx->target_prev_va;
	if (ctx->bound[SGX_CTX_BO_TARGET]) {
		sgx_bo_free(ctx->ws, &ctx->bo[SGX_CTX_BO_TARGET]);
	} else if (prev->gpu_va == sgx_ctx_va[SGX_CTX_BO_TARGET]) {
		/* A deferred render may still be writing it, so it cannot be
		 * moved out from under the core - the same rule sgx_use_target()
		 * follows when it swaps one target for another. */
		if (sgx_bo_is_busy(ctx->ws, prev))
			sgx_wait_idle(ctx->ws);
		sgx_bo_unbind(ctx->ws, prev);
		/* Back where it was, because a buffer that was a render target
		 * is usually about to be sampled - and anywhere at all if it
		 * had no address to go back to.
		 *
		 * That second half was missing: with prev_va zero the test
		 * short-circuited and neither bind ran, so the buffer came out
		 * of here with no address while the caller still held it. The
		 * frame that named it next passed the address check further
		 * up - the winsys still believed the address it had - and the
		 * part faulted inside the target's own slot with nothing bound
		 * there. sgx_use_target() spells the same thing !prev_va ||
		 * bind_at(), and this is now the same sentence. */
		if ((!prev_va ||
		     sgx_bo_bind_at(ctx->ws, prev,
				    sgx_ctx_window[SGX_CTX_BO_TARGET], prev_va)) &&
		    sgx_bo_bind(ctx->ws, prev,
				sgx_ctx_window[SGX_CTX_BO_TARGET]))
			fprintf(sgx_log(), "sgx: the released target kept no "
				"address; a frame naming it will be refused\n");
	}
	ctx->bound[SGX_CTX_BO_TARGET] = 0;
	memset(&ctx->bo[SGX_CTX_BO_TARGET], 0,
	       sizeof ctx->bo[SGX_CTX_BO_TARGET]);
	ctx->target_bo = NULL;
	ctx->target_prev_va = 0;
	return 0;
}

int sgx_use_texture(struct sgx_context *ctx, unsigned unit, struct sgx_bo *bo)
{
	int ret;
	struct sgx_bo *prev = NULL;
	uint64_t prev_va = 0;
	int alias;

	enum sgx_ctx_bo slot;

	if (!ctx || !bo)
		return -EINVAL;
	/* One buffer per unit the frame's relocations name an address for -
	 * the captured frame reserves two.
	 *
	 * A unit past those needs no fixed address at all: a record carries
	 * the texture's own base, which is what let a texture change cost a
	 * draw record rather than a whole submit. So it is bound wherever the
	 * texture window has room and noted, rather than refused - refusing
	 * left the view unbound and the draw was rejected whole. */
	if (unit >= SGX_MAX_TEX_UNITS)
		return -ENOTSUP;
	if (unit == 0)
		slot = SGX_CTX_BO_TEX;
	else if (unit == 1)
		slot = SGX_CTX_BO_TEX2;
	else {
		if (!bo->gpu_va) {
			ret = sgx_bo_bind(ctx->ws, bo,
					  sgx_ctx_window[SGX_CTX_BO_TEX]);
			if (ret)
				return ret;
		}
		ctx->tex_bo[unit] = bo;
		ctx->tex_prev_va[unit] = bo->gpu_va;
		return 0;
	}
	if (ctx->tex_bo[unit] == bo)
		return 0;
	/* The buffer arriving at this unit can be the one the frame renders
	 * into. sgx_use_target() has handled that from its side since a moved
	 * window came out as the fallback checkerboard - the incoming target
	 * can be a bound texture, and the unit follows it rather than the
	 * buffer being evicted - and this is the same case seen from the
	 * other end, which was never handled at all.
	 *
	 * Unhandled, it unbinds the buffer from the target's fixed address
	 * and rebinds it at this unit's. ctx->target_bo still points at it,
	 * but ctx->bo[SGX_CTX_BO_TARGET] is a copy by value and still holds
	 * the address it no longer has - so the next frame is built against
	 * an address nothing is bound at, and the part faults inside the
	 * target's own slot. The state tracker does not have to be asking
	 * for anything illegal for this to happen: it sets sampler views and
	 * the framebuffer in separate calls, this driver moves buffers on
	 * each of them, and a legal end state can pass through an
	 * intermediate one where the new texture is still the old target.
	 *
	 * So the target keeps its address and the unit reads it there. */
	alias = ctx->target_bo == bo;
	if (ctx->bound[slot]) {
		sgx_bo_free(ctx->ws, &ctx->bo[slot]);
		ctx->bound[slot] = 0;
	} else if (ctx->tex_bo[unit] &&
		   ctx->tex_bo[unit]->gpu_va == sgx_ctx_va[slot]) {
		/* The mirror of the same rule: a texture that has since become
		 * the render target is no longer this unit's to move. */
		sgx_bo_unbind(ctx->ws, ctx->tex_bo[unit]);
		prev = ctx->tex_bo[unit];
		prev_va = ctx->tex_prev_va[unit];
	}
	if (alias) {
		/* The outgoing texture goes back first: this unit is not
		 * taking the fixed address, so nothing is waiting for it. */
		if (prev &&
		    (!prev_va || sgx_bo_bind_at(ctx->ws, prev,
						sgx_ctx_window[slot], prev_va)))
			sgx_bo_bind(ctx->ws, prev, sgx_ctx_window[slot]);
		ctx->tex_bo[unit] = bo;
		ctx->bo[slot] = *bo;
		ctx->tex_prev_va[unit] = 0;
		if (ctx->view_bound & (1u << unit)) {
			ctx->views[unit].gpu_va = (uint32_t)bo->gpu_va;
			ctx_refresh_sampler_state(ctx);
		}
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: tex%u is the render target; "
				"the unit follows it to 0x%llx\n", unit,
				(unsigned long long)bo->gpu_va);
		return 0;
	}
	ctx->tex_prev_va[unit] = bo->gpu_va;
	if (bo->gpu_va)
		sgx_bo_unbind(ctx->ws, bo);
	ret = sgx_bo_bind_at(ctx->ws, bo, sgx_ctx_window[slot],
			     sgx_ctx_va[slot]);
	/* The outgoing texture gets an address back only once the incoming one
	 * holds the fixed address the frame names. Rehoming it first let
	 * "anywhere" take that address, which made this bind fail and left the
	 * unit unmapped - a render that faulted on the texture fetch. */
	if (prev &&
	    (!prev_va || sgx_bo_bind_at(ctx->ws, prev, sgx_ctx_window[slot],
					prev_va)))
		sgx_bo_bind(ctx->ws, prev, sgx_ctx_window[slot]);
	if (ret) {
		/* The unit has to keep something mapped behind it. The frame
		 * names this slot's address in a relocation whether or not
		 * anything samples it, so a slot left empty - which is what
		 * this path did, having already freed the context's own
		 * buffer above - put a zero there, and the render read it:
		 * "MMU fault at 0x00000000, requestors: cache". Put the
		 * context's own texture back and drop the view, so the draw
		 * comes out untextured rather than stopping the core. */
		ctx->tex_bo[unit] = NULL;
		ctx->view_bound &= ~(1u << unit);
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: tex%u would not bind at "
				"0x%llx (%d); the unit keeps its own\n", unit,
				(unsigned long long)sgx_ctx_va[slot], ret);
		if (ctx_alloc(ctx, slot, sgx_ctx_size[slot]))
			return ret;
		return ret;
	}
	ctx->tex_bo[unit] = bo;
	ctx->bo[slot] = *bo;
	if (SGX_ENV("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: bind tex%u bo %p -> 0x%llx size %llu\n",
			unit, (void *)bo, (unsigned long long)bo->gpu_va,
			(unsigned long long)bo->size);
	return 0;
}

/* Give a unit's address back to the context's own texture. The frame samples
 * one unit whatever the program does, so an address a caller's object has
 * vacated has to have something mapped behind it again. */
/* Whether a draw record in the frame being built names this buffer.
 *
 * A record captures the texture's address when the draw is made and the frame
 * is submitted later, so the buffer has to outlive the frame. A client that
 * drops a texture between drawing with it and the flush - which is ordinary
 * for one that reuses its texture objects - left the record naming memory
 * that had gone, and the render read it. */
/* Adopt a caller's texture for a unit without moving it. The unit's fixed
 * address is only needed when the frame relocates from it; a record that
 * names the texture's own address needs nothing but this. */
/* Forget a texture the frame was going to name, because it is being freed. */
void sgx_frame_drop_tex(struct sgx_context *ctx, const struct sgx_bo *bo)
{
	unsigned i, n = 0;

	if (!ctx)
		return;
	for (i = 0; i < ctx->nframe_tex; i++)
		if (ctx->frame_tex[i] != bo)
			ctx->frame_tex[n++] = ctx->frame_tex[i];
	ctx->nframe_tex = n;
}

/* Make a texture's most recent contents visible to the part. The kernel
 * flushes an object's pages when it binds them, and a texture is bound once,
 * when it is created - long before anything is uploaded into it. Moving it
 * onto the unit's address was carrying that flush by accident; a texture left
 * where it is needs it asked for. Rebinding at the address it already has
 * costs a page-table write, not a frame. */
int sgx_refresh_texture(struct sgx_context *ctx, struct sgx_bo *bo)
{
	uint64_t va;

	if (!ctx || !bo || !bo->gpu_va)
		return -EINVAL;
	/* what the part rendered needs no flush, only what the CPU wrote */
	if (!bo->cpu_dirty && !SGX_ENV("SGX_ALWAYS_REFRESH"))
		return 0;
	bo->cpu_dirty = 0;
	va = bo->gpu_va;
	sgx_bo_unbind(ctx->ws, bo);
	return sgx_bo_bind_at(ctx->ws, bo, sgx_ctx_window[SGX_CTX_BO_TEX], va);
}

int sgx_bind_texture_bo(struct sgx_context *ctx, struct sgx_bo *bo)
{
	if (!ctx || !bo)
		return -EINVAL;
	if (bo->gpu_va)
		return 0;
	return sgx_bo_bind(ctx->ws, bo, sgx_ctx_window[SGX_CTX_BO_TEX]);
}

int sgx_note_texture(struct sgx_context *ctx, unsigned unit, struct sgx_bo *bo)
{
	if (!ctx || unit >= SGX_MAX_TEX_UNITS)
		return -EINVAL;
	ctx->tex_bo[unit] = bo;
	return 0;
}

/* Note a texture this frame samples. Returns -ENOSPC when the submit has no
 * room left for another, which is the caller's cue to end the frame. */
int sgx_frame_add_tex(struct sgx_context *ctx, struct sgx_bo *bo)
{
	unsigned i;

	if (!ctx || !bo)
		return 0;
	for (i = 0; i < ctx->nframe_tex; i++)
		if (ctx->frame_tex[i] == bo)
			return 0;
	if (ctx->nframe_tex >= SGX_FRAME_MAX_TEX)
		return -ENOSPC;
	ctx->frame_tex[ctx->nframe_tex++] = bo;
	return 0;
}

int sgx_context_frame_uses(const struct sgx_context *ctx,
			   const struct sgx_bo *bo)
{
	unsigned k;

	if (!ctx || !bo || !bo->gpu_va || !ctx->draws)
		return 0;
	/* Both units. Checking only the first let a texture sampled solely by
	 * the second be freed while a record still carried its address, so the
	 * frame sampled memory that had gone back to the allocator. */
	for (k = 0; k < ctx->nrange; k++) {
		if (ctx->range[k].tex[0].bound &&
		    ctx->range[k].tex[0].va == (uint32_t)bo->gpu_va)
			return 1;
		if (ctx->range[k].tex[1].bound &&
		    ctx->range[k].tex[1].va == (uint32_t)bo->gpu_va)
			return 1;
	}
	return 0;
}

int sgx_release_texture(struct sgx_context *ctx, unsigned unit)
{
	enum sgx_ctx_bo slot;
	int ret;

	if (!ctx || unit >= SGX_MAX_TEX_UNITS)
		return -EINVAL;
	slot = unit ? SGX_CTX_BO_TEX2 : SGX_CTX_BO_TEX;
	if (!ctx->tex_bo[unit])
		return 0;		/* already the context's own */
	/* The caller's buffer is going, so stop naming it whatever else is
	 * true. A texture that was never moved onto the unit's address leaves
	 * the context's own buffer bound there, and returning early on that
	 * kept a pointer to memory the caller had freed - which the next
	 * frame described, and nothing drew from then on. */
	if (ctx->bound[slot]) {
		ctx->tex_bo[unit] = NULL;
		ctx->tex_prev_va[unit] = 0;
		sgx_set_sampler_view(ctx, unit, NULL);
		return ctx->cookie_valid ? ctx_build_frame(ctx) : 0;
	}
	if (ctx->tex_bo[unit]->gpu_va == sgx_ctx_va[slot])
		sgx_bo_unbind(ctx->ws, ctx->tex_bo[unit]);
	ctx->tex_bo[unit] = NULL;
	ctx->tex_prev_va[unit] = 0;
	/* The descriptor is written from the bound view, so the view has to go
	 * with the buffer - otherwise the frame keeps describing the object
	 * that left. Sampling what is now the render target is undefined in
	 * any case. */
	sgx_set_sampler_view(ctx, unit, NULL);
	ret = ctx_alloc(ctx, slot, sgx_ctx_size[slot]);
	if (ret)
		return ret;
	/* The heap still describes the object that left - its width, height
	 * and format - so the frame kept sampling those dimensions out of the
	 * context's much smaller one and ran off the end of it. Rebuilding the
	 * frame puts the descriptor back with the buffer. */
	return ctx->cookie_valid ? ctx_build_frame(ctx) : 0;
}

int sgx_set_clear_enable(struct sgx_context *ctx, int on)
{
	if (!ctx)
		return -EINVAL;
	on = !!on;
	/* Turning the clear off ends the frame's clear entirely, depth
	 * included - every caller that does it means "the next frame continues
	 * this picture". Turning it on clears both, as it always has. */
	if (ctx->clear_on == on && (on || !ctx->zclear_on))
		return 0;
	ctx->clear_on = on;
	if (!on)
		ctx->zclear_on = 0;
	/* The clearing draws are part of the frame's records and relocations,
	 * so the frame has to be built again without them. */
	return ctx->cookie_valid ? ctx_build_frame(ctx) : 0;
}

/* Mesa invalidates a window's depth at the swap, before the flush that ends
 * the frame: that frame need not store it. A draw or a depth clear after the
 * invalidate makes the depth wanted again. */
void sgx_invalidate_depth(struct sgx_context *ctx)
{
	if (ctx && ctx->fb.has_zsbuf)
		ctx->depth_discard = 1;
}

int sgx_set_zclear_enable(struct sgx_context *ctx, int on)
{
	if (!ctx)
		return -EINVAL;
	on = !!on;
	if (on)
		ctx->depth_discard = 0;
	if (ctx->zclear_on == on)
		return 0;
	ctx->zclear_on = on;
	return ctx->cookie_valid ? ctx_build_frame(ctx) : 0;
}

void sgx_request_clear(struct sgx_context *ctx)
{
	if (ctx)
		ctx->clear_pending = 1;
}

/* Copy the caller's fragment uniforms into the heap block the secondary PDS
 * program DMAs into the sa bank. Bounded by what the program actually declares
 * and by what the caller supplied, exactly as ctx_sec_pds() does when it
 * builds the block in the first place. */
/* A shader-issued sample names three consecutive secondary attributes holding
 * the unit's state - control, format, address - and the backend reserves a
 * quad per sampler behind the uniforms for exactly that. Nothing wrote them,
 * so the sampler read whatever the bank last held. The address is the bound
 * one: the frame's relocation puts a pre-iterated unit's address in the PDS
 * data segment, which a program sampling for itself never reads. */
/* Into a given block, laid out for a given program: which program decides
 * where the slots sit, so a record running its own reads its own offsets. */
/* Which state block a unit's sample reads first, and how many planes the
 * program was built to sample there. The backend reports the map for the
 * units the program names; a unit past them - a bound view the program
 * never reads - gets a block of its own behind the last, so that writing
 * its descriptor lands nowhere the code reads from. */
static unsigned fs_unit_slot(const struct sgx_shader *fs, unsigned u,
			     unsigned *nchunks)
{
	/* The slot, as the register the shader's rule names less the base. */
	return (sgx_shader_smp_reg(fs, u, 0, 0, nchunks) -
		sgx_shader_smp_reg(fs, 0, 0, 0, NULL)) / SGX_SMP_SLOT +
	       (fs && fs->smp_slot && fs->nsamp ? fs->smp_slot[0] : 0u);
}

/* How many sampler slots the backend laid out for a program: every unit it
 * samples, and every view the caller bound, whichever is more. */
static unsigned ctx_smp_units(const struct sgx_context *ctx,
			      const struct sgx_shader *fs)
{
	unsigned u, nu, ntex = 0;

	if (!ctx || !fs)
		return 0;
	nu = ctx->nviews;
	for (u = 0; u < sizeof fs->tex_units / sizeof fs->tex_units[0]; u++)
		ntex += fs->tex_units[u];
	if (ntex > nu)
		nu = ntex;
	/* A program that samples for itself needs a descriptor whatever the
	 * counts say - tex_units is keyed by the input the coordinate comes
	 * from, and one reaching the sample through a temporary leaves it
	 * empty. */
	if (!nu && !fs->tex_preiterated)
		nu = 1;
	/* Never hand back more units than the program reserved registers for.
	 * The literal pool starts right after the descriptors, so a unit the
	 * shader never samples - a fallback with the default address - is
	 * written straight over the constants. In blocks, since a unit whose
	 * texel is stored in planes takes one block a plane. */
	if (fs->pool_base > fs->smp_base) {
		unsigned room = (fs->pool_base - fs->smp_base) / SGX_SMP_SLOT;
		unsigned u;

		for (u = 0; u < nu; u++) {
			unsigned n;

			if (fs_unit_slot(fs, u, &n) + n > room) {
				nu = u;
				break;
			}
		}
	}
	if (nu > SGX_MAX_SAMPLERS)
		nu = SGX_MAX_SAMPLERS;
	return nu;
}

/* Where the backend actually put a program's sampler descriptors.
 *
 * They sit between the uniforms and the literal pool - the backend lays the
 * bank out as uniforms, then a quad per sampler, then the pool - so the pool's
 * base less a quad per sampler is where the first one is. nuniform is not that
 * number: it under-reports, four of twelve programs in a twm trace say zero
 * while carrying a colour, and a descriptor written at four times it lands
 * inside the uniforms, where the next constant upload overwrites it. The
 * render then sampled at whatever float it found - 0x3f800000, 0x41401000 -
 * with the texture cache as the requestor. */
/* Where the code reads sampler 0's first state block. One rule, in
 * sgx_shader.c, so this and the compiled SMP cannot disagree - they were
 * four registers apart on a program whose base is sa0, and the part read
 * the shifted words as an address and faulted at 0 and at the control
 * word itself. */
static unsigned fs_smp_base(const struct sgx_shader *fs, unsigned nu)
{
	return sgx_shader_smp_reg(fs, 0, 0, nu, NULL) -
	       SGX_SMP_SLOT * (fs && fs->smp_slot && fs->nsamp ?
			       fs->smp_slot[0] : 0u);
}

/* The record's own textures when it has them, the bound ones otherwise. The
 * iterated path already describes each record's textures separately, and this
 * one did not: it read ctx->views[] at flush, so every draw in a frame sampled
 * with the dimensions of whichever texture happened to be bound last. There is
 * no pitch in a descriptor - the address of a texel is computed from the
 * declared width - so a wrong width does not merely pick the wrong picture, it
 * repeats it. That is ioquake3's HUD and font drawn as grids of their whole
 * atlas over a correct 3D scene. */
static void ctx_write_sampler_slots(struct sgx_context *ctx,
				    const struct sgx_shader *fs,
				    const struct sgx_ctx_range *r,
				    uint32_t *blk, uint32_t blk_off)
{
	unsigned u, nu;

	if (!ctx || !fs || !blk)
		return;
	/* Every slot the backend laid out, not only the ones the caller
	 * bound: a program that samples a unit the caller left unbound read
	 * the slot as zero and faulted at address zero. */
	nu = ctx_smp_units(ctx, fs);
	for (u = 0; u < nu; u++) {
		unsigned nch, base = sgx_shader_smp_reg(fs, u, 0, nu, &nch);
		const struct sgx_sampler_view *v = &ctx->views[u];
		const struct sgx_sampler_state *st = &ctx->samplers[u];
		struct sgx_sampler_view dv;
		struct sgx_sampler_state dst;
		uint32_t w0 = 0, w1 = 0, vch = 1, vcs = 0;

		if (blk_off + (base + SGX_SMP_SLOT * nch) * 4u >
		    ctx->bo[SGX_CTX_BO_HEAP].size)
			return;
		/* Skipping an undescribed unit left the slot holding zero and
		 * the sample read address zero, which stopped the core with
		 * the texture cache as the requestor. Describe what is mapped
		 * instead, exactly as the iterated path does. */
		if (u >= ctx->nviews || !(ctx->view_bound & (1u << u)) ||
		    !v->gpu_va) {
			uint64_t va = ctx->bo[SGX_CTX_BO_TEX].gpu_va;

			/* One entry per texture unit, while the loop runs
			 * over every sampler the backend laid out - a third
			 * sampler read past the array and dereferenced a
			 * neighbouring address as a pointer. */
			if (!va && u < SGX_MAX_TEX_UNITS && ctx->tex_bo[u])
				va = ctx->tex_bo[u]->gpu_va;
			if (!va)
				va = ctx->bo[SGX_CTX_BO_HEAP].gpu_va;
			if (!va)
				continue;
			memset(&dv, 0, sizeof dv);
			memset(&dst, 0, sizeof dst);
			dv.gpu_va = (uint32_t)va;
			dv.width = 32u;
			dv.height = 1u;
			dv.stride = 32u * 4u;
			dv.format = SGX_FMT_A8R8G8B8;
			dv.nlevels = 1;
			v = &dv;
			st = &dst;
		}
		{
			uint32_t rva = 0, k;

			if (r && u < SGX_MAX_TEX_UNITS && r->tex[u].bound &&
			    r->tex[u].va) {
				w0 = r->tex[u].w0; w1 = r->tex[u].w1;
				rva = r->tex[u].va;
				vch = r->tex[u].nchunks;
				vcs = r->tex[u].chunk_size;
			} else if (sgx_sampler_words(v, st, &w0, &w1) !=
				   SGX_SAMPLER_OK) {
				continue;
			} else {
				vch = v->nchunks;
				vcs = v->chunk_size;
			}
			if (!vch)
				vch = 1;
			if (SGX_ENV("SGX_DEBUG"))
				fprintf(sgx_log(),
					"sgx: smp unit %u: %s va 0x%x (nviews %u, bound 0x%x, nu %u, base %u)\n",
					u, rva ? "record" :
					    v == &dv ? "FALLBACK" : "caller",
					rva ? rva : (uint32_t)v->gpu_va,
					ctx->nviews, ctx->view_bound, nu, base);
			/* One block a plane, the planes chunk_size apart -
			 * the vendor's aui32StateWord2[i] (texmgmt.c:1231) -
			 * from the map's base for a border mode, the texels
			 * else. A view with fewer planes than the program
			 * samples repeats its last, and a program built for
			 * fewer than the view holds reads only those: the
			 * class key rebuilds the program before either
			 * matters. */
			for (k = 0; k < nch; k++) {
				uint32_t va = rva ? rva :
					      sgx_sampler_view_base(v, st);
				uint32_t p = k < vch ? k : vch - 1u;

				blk[base + SGX_SMP_SLOT * k + 0] = w0;
				blk[base + SGX_SMP_SLOT * k + 1] = w1;
				blk[base + SGX_SMP_SLOT * k + 2] = va + p * vcs;
			}
		}
	}
}

static void ctx_refresh_sampler_state(struct sgx_context *ctx)
{
	uint32_t *heap;

	if (!ctx || !ctx->fs || ctx->fs->tex_preiterated)
		return;
	heap = ctx->bo[SGX_CTX_BO_HEAP].map;
	if (!heap)
		return;
	/* The sampler descriptors are in the block the render's secondary PDS
	 * program DMAs, so this cannot be written under a render that is still
	 * sampling. After the early returns above, so a bind that writes
	 * nothing costs nothing. */
	ctx_wait_framebufs(ctx);
	ctx_write_sampler_slots(ctx, ctx->fs, NULL, heap + SGX_FS_CONST_OFF / 4,
				SGX_FS_CONST_OFF);
}

/* Mesa lays a constant buffer out as one vec4 per uniform; the secondary
 * attribute bank holds each uniform at the width the program reads it through,
 * which is what keeps a shader with several scalar uniforms inside a
 * thirty-two register bank. So the upload gathers rather than copies, into the
 * layout the backend reported. Returns the registers written. */
static unsigned ctx_pack_uniforms(const struct sgx_shader *fs,
				  const uint32_t *src, unsigned src_dwords,
				  uint32_t *dst, unsigned dst_dwords)
{
	unsigned i, top = 0;

	if (!fs || !src || !dst)
		return 0;
	for (i = 0; i < fs->nuniform; i++) {
		unsigned b = fs->uni_base[i], k;
		unsigned w = fs->uni_width[i] ? fs->uni_width[i] : 4u;

		for (k = 0; k < w; k++) {
			if (4u * i + k >= src_dwords || b + k >= dst_dwords)
				break;
			dst[b + k] = src[4u * i + k];
		}
		if (b + w > top)
			top = b + w;
	}
	return top;
}

static void ctx_refresh_fs_constants(struct sgx_context *ctx)
{
	uint32_t *heap;
	unsigned nuni;

	if (!ctx || !ctx->fs || !ctx->fs_const_dwords)
		return;
	heap = ctx->bo[SGX_CTX_BO_HEAP].map;
	if (!heap)
		return;
	if (SGX_FS_CONST_OFF + ctx->fs_const_dwords * 4u >
	    ctx->bo[SGX_CTX_BO_HEAP].size)
		return;
	/* Same block, same reason as ctx_refresh_sampler_state(). */
	ctx_wait_framebufs(ctx);
	/* What the caller bound, not what the program declared: the secondary
	 * program DMAs pool_base + pool_dwords whatever this copies, so a
	 * program reporting no uniforms read the block's previous contents.
	 * nuniform under-reports - four of twelve programs in a twm trace say
	 * zero while carrying a colour. pool_base bounds it, the block being
	 * uniforms, then sampler slots, then the literal pool. */
	nuni = ctx->fs_const_dwords;
	if (nuni > ctx->fs->pool_base)
		nuni = ctx->fs->pool_base;
	/* pool_base spans the sampler slots as well, so bounding by it alone
	 * let a caller's constants run over the descriptor a self-sampling
	 * program reads. The sample then issued against constant data and
	 * never completed, and the tiler waited for a texel that never came:
	 * ioquake3's first textured frame stalled the core for it. The
	 * program's own uniform count is what the backend laid the bank out
	 * with, so that is the bound here. */
	/* Also when the program declares no uniforms at all: the clamp used to
	 * be skipped for nuniform == 0, so pool_base alone bounded the copy
	 * and the caller's constants landed on the sampler descriptor that
	 * follows. The sample then read address zero and the render stopped
	 * with the texture cache as the requestor. */
	if (!ctx->fs->tex_preiterated) {
		unsigned lim = fs_smp_base(ctx->fs, ctx_smp_units(ctx, ctx->fs));

		if (nuni > lim)
			nuni = lim;
	}
	if (nuni)
		ctx_pack_uniforms(ctx->fs, ctx->fs_const,
				  ctx->fs_const_dwords,
				  heap + SGX_FS_CONST_OFF / 4, nuni);
	/* Constants and sampler slots share the block, and the caller sets
	 * them in either order; the descriptor has to survive both. */
	ctx_refresh_sampler_state(ctx);
}

int sgx_set_fs_constants(struct sgx_context *ctx, const uint32_t *v,
			 unsigned n)
{
	if (!ctx)
		return -EINVAL;
	if (n > SGX_MAX_FS_CONST_DW) {
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: fragment uniforms: %u dwords "
				"truncated to %u\n", n, SGX_MAX_FS_CONST_DW);
		n = SGX_MAX_FS_CONST_DW;
	}
	if (n && v)
		memcpy(ctx->fs_const, v, n * sizeof(*v));
	ctx->fs_const_dwords = (n && v) ? n : 0;
	/* And put them where the secondary PDS program reads them. The block
	 * was only ever filled while the frame was being built - which happens
	 * on a framebuffer or clear-colour change, not on a uniform change -
	 * so every later glUniform call was kept in this struct and never
	 * reached the hardware. The shader went on using whatever the frame
	 * was built with, which is why a sequence of draws all came out the
	 * colour of the first one. */
	ctx_refresh_fs_constants(ctx);
	return 0;
}

int sgx_clear_pending(const struct sgx_context *ctx)
{
	return ctx && ctx->clear_pending;
}

int sgx_set_clear_color(struct sgx_context *ctx, uint32_t packed)
{
	if (!ctx)
		return -EINVAL;
	/* All thirty-two bits, alpha on top: the immediate is spread over
	 * three fields of the instruction and xpsb_gen_usse() writes all of
	 * them. */
	{
		const char *f = SGX_ENVS("SGX_FORCE_CLEAR");

		if (f)
			packed = 0xff000000u |
				 ((uint32_t)strtoul(f, NULL, 0) & 0x00ffffffu);
	}
	if (ctx->clear_color == packed)
		return 0;
	ctx->clear_color = packed;
	/* The colour is an immediate inside the frame's USSE programs, so the
	 * frame has to be built again to carry it. */
	return ctx->cookie_valid ? ctx_build_frame(ctx) : 0;
}

int sgx_set_clear_depth(struct sgx_context *ctx, float depth)
{
	union { float f; uint32_t u; } v;

	if (!ctx)
		return -EINVAL;
	v.f = depth < 0.0f ? 0.0f : depth > 1.0f ? 1.0f : depth;
	if (ctx->clear_depth == v.u)
		return 0;
	ctx->clear_depth = v.u;
	/* In the clearing records' vertices, so the frame is rebuilt. */
	return ctx->cookie_valid ? ctx_build_frame(ctx) : 0;
}

int sgx_set_clear_stencil(struct sgx_context *ctx, unsigned stencil)
{
	if (!ctx)
		return -EINVAL;
	/* A register in the submit, so nothing to rebuild. */
	ctx->clear_stencil = stencil & 0xffu;
	return 0;
}

int sgx_use_scanout(struct sgx_context *ctx)
{
	struct sgx_scanout so;
	int ret;

	if (!ctx)
		return -EINVAL;
	ret = sgx_get_scanout(ctx->ws, &so);
	if (ret)
		return ret;
	/* The kernel maps it where an allocated target would have gone, so the
	 * frame's relocations need no adjusting. */
	if (so.gpu_va != sgx_ctx_va[SGX_CTX_BO_TARGET])
		return -EINVAL;
	/* The relocations source the target's address from the object, so it
	 * has to carry the scanout's even though nothing was allocated for it
	 * and nothing is bound: the kernel already mapped it. */
	ctx->bo[SGX_CTX_BO_TARGET].gpu_va = so.gpu_va;
	ctx->bo[SGX_CTX_BO_TARGET].size = so.size;
	ctx->target_is_scanout = 1;
	ctx->scanout_pitch = so.pitch;
	ctx->scanout_w = so.width;
	ctx->scanout_h = so.height;
	return 0;
}

int sgx_set_max_prims(struct sgx_context *ctx, unsigned prims)
{
	if (!ctx || !prims)
		return -EINVAL;
	ctx->max_prims = prims;
	return 0;
}

int sgx_set_hwtcl(struct sgx_context *ctx, int on)
{
	if (!ctx)
		return -EINVAL;
	on = !!on;
	if (ctx->hwtcl == on)
		return 0;
	ctx->hwtcl = on;
	ctx->isp_dirty = 1;	/* word B's bias follows the transform */
	ctx->vtx_floats = on ? ctx_hwtcl_record_floats(ctx, ctx->vs_const_dwords) :
			 SGX_VTX_FLOATS;
	/* The record's width is built into the frame - the vertex DMA's
	 * control word and the fetch program's stride both carry it - so
	 * changing it after a framebuffer is bound means building the frame
	 * again. Leaving the old one is what drew nothing at all. */
	if (ctx->cookie_valid)
		return sgx_set_framebuffer(ctx, &ctx->fb);
	return 0;
}

int sgx_set_vs_fixed(struct sgx_context *ctx, int on)
{
	if (!ctx)
		return -EINVAL;
	ctx->vs_fixed = !!on;
	return 0;
}

int sgx_set_vs_constants(struct sgx_context *ctx, const float *v, unsigned n)
{
	if (!ctx || !v || !n)
		return -EINVAL;
	if (n > SGX_HWTCL_MAX_UNI_LIMM)
		return -EINVAL;
	if (!sgx_hwtcl_limm_uniforms() && n > SGX_HWTCL_MAX_UNI)
		return -EINVAL;
	memcpy(ctx->vs_const, v, n * sizeof *v);
	ctx->vs_const_dwords = n;
	if (ctx->hwtcl)
		ctx->vtx_floats = ctx_hwtcl_record_floats(ctx, n);
	return 0;
}

void sgx_set_vs_inputs(struct sgx_context *ctx, unsigned n)
{
	if (!ctx || ctx->vs_inputs == n)
		return;
	ctx->vs_inputs = n;
	if (ctx->hwtcl)
		ctx->vtx_floats = ctx_hwtcl_record_floats(ctx,
							  ctx->vs_const_dwords);
}

/* The set index for what is bound now, adding it if the frame has not seen it.
 * Returns SGX_HWTCL_MAX_UNI_SETS when the frame is full of them. */
/* Room for one more set in either store, growing it if there is not. The two
 * differ only in how wide an entry is, so the sizes come in as arguments. */
static int ctx_uni_grow(void **set, unsigned **dwords, unsigned *cap,
			unsigned n, unsigned entry, unsigned max)
{
	unsigned nc = *cap ? *cap * 2u : SGX_UNI_SETS_INITIAL;
	void *p, *q;

	if (n < *cap)
		return 0;
	if (n >= max)
		return -ENOSPC;
	if (nc > max)
		nc = max;
	p = realloc(*set, (size_t)nc * entry);
	if (!p)
		return -ENOMEM;
	*set = p;
	q = realloc(*dwords, (size_t)nc * sizeof **dwords);
	if (!q)
		return -ENOMEM;
	*dwords = q;
	*cap = nc;
	return 0;
}

static unsigned ctx_uni_set(struct sgx_context *ctx)
{
	unsigned i;

	for (i = 0; i < ctx->nuni_set; i++)
		if (ctx->uni_set_dwords[i] == ctx->vs_const_dwords &&
		    !memcmp(ctx->uni_set[i], ctx->vs_const,
			    ctx->vs_const_dwords * sizeof ctx->vs_const[0]))
			return i;
	if (ctx_uni_grow((void **)&ctx->uni_set, &ctx->uni_set_dwords,
			 &ctx->uni_set_cap, ctx->nuni_set,
			 sizeof *ctx->uni_set, SGX_HWTCL_MAX_UNI_SETS))
		return SGX_HWTCL_MAX_UNI_SETS;
	memcpy(ctx->uni_set[ctx->nuni_set], ctx->vs_const,
	       ctx->vs_const_dwords * sizeof ctx->vs_const[0]);
	ctx->uni_set_dwords[ctx->nuni_set] = ctx->vs_const_dwords;
	return ctx->nuni_set++;
}

/* Which fragment-uniform set the draw about to open a record would use,
 * adding it if it is new. Mirrors ctx_uni_set() on the vertex side: records
 * that share their uniforms share a set, so a frame that never changes them
 * carries exactly one. Returns SGX_FS_MAX_UNI_SETS when the frame is full,
 * which the caller turns into a refusal rather than the wrong colours. */
static unsigned ctx_fs_uni_set(struct sgx_context *ctx)
{
	unsigned i;

	if (!ctx->fs_const_dwords)
		return 0;
	/* The set this draw wants is nearly always the one the draw before
	 * it wanted, and the scan below is every set against a memcmp each -
	 * the hottest loop in sgx_draw() on a scene with many of them. */
	i = ctx->fs_uni_set_last;
	if (i < ctx->nfs_uni_set &&
	    ctx->fs_uni_set_dwords[i] == ctx->fs_const_dwords &&
	    !memcmp(ctx->fs_uni_set[i], ctx->fs_const,
		    ctx->fs_const_dwords * sizeof ctx->fs_const[0]))
		return i;
	for (i = 0; i < ctx->nfs_uni_set; i++)
		if (ctx->fs_uni_set_dwords[i] == ctx->fs_const_dwords &&
		    !memcmp(ctx->fs_uni_set[i], ctx->fs_const,
			    ctx->fs_const_dwords * sizeof ctx->fs_const[0])) {
			ctx->fs_uni_set_last = i;
			return i;
		}
	if (ctx_uni_grow((void **)&ctx->fs_uni_set, &ctx->fs_uni_set_dwords,
			 &ctx->fs_uni_set_cap, ctx->nfs_uni_set,
			 sizeof *ctx->fs_uni_set, SGX_FS_MAX_UNI_SETS))
		return SGX_FS_MAX_UNI_SETS;
	memcpy(ctx->fs_uni_set[ctx->nfs_uni_set], ctx->fs_const,
	       ctx->fs_const_dwords * sizeof ctx->fs_const[0]);
	ctx->fs_uni_set_dwords[ctx->nfs_uni_set] = ctx->fs_const_dwords;
	ctx->fs_uni_set_last = ctx->nfs_uni_set;
	return ctx->nfs_uni_set++;
}

/* Whether a draw with the uniforms bound now can join the open record. */
int sgx_vs_constants_changed(const struct sgx_context *ctx)
{
	unsigned k;

	if (!ctx || !ctx->hwtcl || !ctx->nrange)
		return 0;
	k = ctx->range[ctx->nrange - 1].uni;
	if (k >= ctx->nuni_set)
		return 1;
	return ctx->uni_set_dwords[k] != ctx->vs_const_dwords ||
	       memcmp(ctx->uni_set[k], ctx->vs_const,
		      ctx->vs_const_dwords * sizeof ctx->vs_const[0]) != 0;
}

int sgx_set_vs_matrix(struct sgx_context *ctx, const float *m)
{
	return sgx_set_vs_constants(ctx, m, SGX_HWTCL_MAT_N);
}

int sgx_set_vertex_buffers(struct sgx_context *ctx,
			   const struct sgx_vertex_buffer *vb, unsigned n)
{
	if (!ctx || n > SGX_MAX_VERTEX_ELEMENTS)
		return -EINVAL;
	if (n && !vb)
		return -EINVAL;
	memset(ctx->vb, 0, sizeof ctx->vb);
	if (n)
		memcpy(ctx->vb, vb, n * sizeof *vb);
	ctx->nvb = n;
	return 0;
}

int sgx_set_vertex_elements(struct sgx_context *ctx,
			    const struct sgx_vertex_element *ve, unsigned n)
{
	unsigned i;

	if (!ctx || n > SGX_MAX_VERTEX_ELEMENTS)
		return -EINVAL;
	if (n && !ve)
		return -EINVAL;
	for (i = 0; i < n; i++) {
		if (!ve[i].ncomp || ve[i].ncomp > 4)
			return -EINVAL;
		if (ve[i].vb_index >= SGX_MAX_VERTEX_ELEMENTS)
			return -EINVAL;
		/* the record is 11 floats and an element may not run off it */
		if (ve[i].slot + ve[i].ncomp > ctx->vtx_floats)
			return -EINVAL;
	}
	memset(ctx->ve, 0, sizeof ctx->ve);
	if (n)
		memcpy(ctx->ve, ve, n * sizeof *ve);
	ctx->nve = n;
	return 0;
}

/* Convert the caller's vertices into the hardware's record and put them where
 * the draw record already points, exactly as sgxtri's frame_set_mesh() does.
 * Positions are taken as they arrive: the frame's vertex program is a
 * pass-through, so they are screen space, not clip space. */
/* Room for one more draw record, grown as needed. Returns non-zero when there
 * is none - which is a refusal, not a silent drop: the vertices are already
 * written by the time this is asked. */
static int ctx_range_room(struct sgx_context *ctx)
{
	unsigned want;
	void *p;

	if (ctx->nrange < ctx->range_cap)
		return 0;
	want = ctx->range_cap ? ctx->range_cap * 2u : SGX_DRAWS_INITIAL;
	if (want > SGX_MAX_DRAWS)
		want = SGX_MAX_DRAWS;
	if (want <= ctx->nrange)
		return -ENOSPC;
	p = realloc(ctx->range, (size_t)want * sizeof *ctx->range);
	if (!p)
		return -ENOMEM;
	ctx->range = p;
	ctx->range_cap = want;
	return 0;
}

/* Why a frame ended early, tallied per reason. A split is not free: the next
 * pass starts against a far background with none of this one's depth, so
 * anything drawn after it is no longer occluded by anything drawn before.
 * SGX_SPLIT_STATS=1 reports the tally every 256 splits. */
static struct { const char *why; unsigned n; } sgx_split_reason[16];
static unsigned sgx_split_nreason, sgx_split_total;

/* Move the damage region's corner to (x0, y0), up and left of where it is,
 * by shifting every position this frame uploaded relative to the old one.
 * Returns 0 when it moved; the caller ends the frame otherwise. */
static int ctx_damage_rebase(struct sgx_context *ctx, unsigned x0, unsigned y0)
{
	float dx = (float)ctx->dmg_x0 - (float)x0;
	float dy = (float)ctx->dmg_y0 - (float)y0;
	float *v;
	unsigned q;

	if (ctx->dmg_span_bad || !ctx->bo[SGX_CTX_BO_VTX].map ||
	    x0 > ctx->dmg_x0 || y0 > ctx->dmg_y0 ||
	    SGX_ENV("SGX_NO_DAMAGE_REBASE"))
		return -1;
	v = (float *)((char *)ctx->bo[SGX_CTX_BO_VTX].map + XPSB_VTX_OFF);
	for (q = 0; q < ctx->ndmg_span; q++) {
		float *p = v + ctx->dmg_span[q * 3];
		uint32_t n = ctx->dmg_span[q * 3 + 1];
		uint32_t st = ctx->dmg_span[q * 3 + 2], i;

		for (i = 0; i < n; i++, p += st) {
			p[0] += dx;
			p[1] += dy;
		}
	}
	ctx->dmg_w += ctx->dmg_x0 - x0;
	ctx->dmg_h += ctx->dmg_y0 - y0;
	ctx->dmg_x0 = x0;
	ctx->dmg_y0 = y0;
	return 0;
}

static int ctx_split(const char *why)
{
	unsigned i;

	for (i = 0; i < sgx_split_nreason; i++)
		if (sgx_split_reason[i].why == why)
			break;
	if (i == sgx_split_nreason && i < 16) {
		sgx_split_reason[i].why = why;
		sgx_split_reason[i].n = 0;
		sgx_split_nreason++;
	}
	if (i < 16)
		sgx_split_reason[i].n++;
	sgx_perf_note(why);
	if ((++sgx_split_total == 1u || !(sgx_split_total % 32u)) &&
	    SGX_ENV("SGX_SPLIT_STATS")) {
		fprintf(sgx_log(), "sgx: %u frame split(s):", sgx_split_total);
		for (i = 0; i < sgx_split_nreason; i++)
			fprintf(sgx_log(), " %u x %s;", sgx_split_reason[i].n,
				sgx_split_reason[i].why);
		fputc('\n', stderr);
	}
	return -ENOSPC;
}

/* Records assembled in cached memory before one copy out. */
#define SGX_VTX_RUN	256u

/* Position, colour and the first coordinate set of an unsupplied record. */
static const float rec_default[11] = {
	0.0f, 0.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f,  0.0f, 0.0f, 1.0f
};

static int ctx_upload_vertices(struct sgx_context *ctx, unsigned count)
{
	char *b = ctx->bo[SGX_CTX_BO_VTX].map;
	float bx0 = 1e30f, by0 = 1e30f, bx1 = -1e30f, by1 = -1e30f;
	const int trace = SGX_ENV("SGX_DMG_TRACE");
	float *out;
	uint16_t *idx;
	unsigned k, e, base, u, max_vtx, nidx;
	struct {
		const unsigned char *p;
		unsigned stride, ncomp, slot;
		int half, is_pos, rhw;
	} src[SGX_MAX_VERTEX_ELEMENTS];
	size_t first_v = 0;

	if (!ctx->nve || !ctx->nvb)
		return 0;		/* keep the built-in triangle */
	if (!b)
		return -EINVAL;
	/* Against this draw's own record width, not the widest the frame could
	 * describe: at one coordinate set the record is twelve floats and a
	 * draw of 43044 fits, while the widest-record bound refused it and no
	 * number of splits could ever make a single draw smaller. */
	max_vtx = ctx->vtx_floats ? XPSB_MAX_VTX_AT(ctx->vtx_floats)
				  : XPSB_MAX_VTX;
	if (count > max_vtx) {
		sgx_ctx_dbg("upload: %u vertices at %u floats, past the %u a "
			    "frame holds\n", count, ctx->vtx_floats, max_vtx);
		return ctx_split("vertices past the frame's maximum");
	}
	/* Vertices and indices are separate counts once the caller supplies
	 * its own: a de-duplicated draw uploads fewer records than it names,
	 * and the index array is sized by the names. */
	nidx = ctx->draw_idx ? ctx->draw_nidx : count;
	if ((size_t)XPSB_IDX_OFF +
	    ((size_t)ctx->vtx_uploaded + nidx) * 2 > ctx->bo[SGX_CTX_BO_VTX].size)
		return ctx_split("the index array does not fit the buffer");

	/* Draws accumulate into one frame: the state tracker issues several
	 * per frame and each is appended, because a flush is a whole frame -
	 * clear included - so one per draw would clear away the last. */
	base = ctx->vtx_uploaded;
	if (base + nidx > max_vtx) {
		sgx_ctx_dbg("upload: %u + %u vertices, past the %u a frame "
			    "holds\n", base, count, max_vtx);
		return ctx_split("vertices past the frame's maximum");
	}
	/* XPSB_MAX_VTX is derived from an eleven-float record, but the write
	 * below strides by vtx_floats - fourteen under hardware transform, and
	 * more again with a second coordinate set in the record. Bounding one
	 * against the other let the vertex array run into the index array the
	 * tiler reads, which submits a malformed frame rather than failing. */
	/* Placed by float offset and aligned so that the record's own first
	 * vertex number times its own stride is exactly that offset - which is
	 * what lets the fetch reach it with the record's stride. */
	{
		size_t cur = ctx->vtx_float_cursor;
		size_t s = ctx->vtx_floats;

		cur = (cur + s - 1) / s * s;
		first_v = cur / s;
		if (first_v + count > 0xffffu) {
			sgx_ctx_dbg("upload: vertex %zu past what an index "
				    "holds\n", first_v + count);
			return ctx_split("the vertex index does not fit");
		}
		if ((size_t)XPSB_VTX_OFF + (cur + (size_t)count * s) * 4 >
		    (size_t)XPSB_IDX_OFF) {
			sgx_ctx_dbg("upload: %u vertices at %u floats runs "
				    "into the index array\n", count,
				    ctx->vtx_floats);
			return ctx_split("the vertex buffer is full");
		}
		out = (float *)(b + XPSB_VTX_OFF) + cur;
		ctx->vtx_float_cursor = cur + (size_t)count * s;
		/* the positions go in relative to the damage corner, which
		 * ctx_damage_rebase() may yet move */
		if (ctx->dmg_on > 0) {
			if (ctx->hwtcl) {
				ctx->dmg_span_bad = 1;
			} else {
				if (ctx->ndmg_span == ctx->admg_span) {
					unsigned na = ctx->admg_span ?
						      ctx->admg_span * 2u : 64u;
					uint32_t *ns = realloc(ctx->dmg_span,
							       na * 3u *
							       sizeof *ns);

					if (ns) {
						ctx->dmg_span = ns;
						ctx->admg_span = na;
					}
				}
				if (ctx->ndmg_span < ctx->admg_span) {
					uint32_t *sp = ctx->dmg_span +
						       ctx->ndmg_span * 3u;

					sp[0] = (uint32_t)cur;
					sp[1] = count;
					sp[2] = (uint32_t)s;
					ctx->ndmg_span++;
				} else {
					ctx->dmg_span_bad = 1;
				}
			}
		}
	}
	idx = (uint16_t *)(b + XPSB_IDX_OFF) + base;

	/* The loop below runs for every vertex of every draw, so what only
	 * depends on the element is resolved once here: the source base, the
	 * bounds at the last vertex, and whether the components can be taken
	 * in one copy instead of four bytes at a time. */
	for (e = 0; e < ctx->nve; e++) {
		const struct sgx_vertex_element *v = &ctx->ve[e];
		const struct sgx_vertex_buffer *vb = &ctx->vb[v->vb_index];
		unsigned stride = v->stride ? v->stride : vb->stride;
		uint64_t at;

		if (!vb->data || !stride)
			return -EINVAL;
		at = (uint64_t)vb->offset + (uint64_t)(count - 1) * stride +
		     v->src_offset;
		if (at + (uint64_t)v->ncomp * sgx_vertex_comp_size(v) >
		    vb->size)
			return -EINVAL;
		src[e].p = (const unsigned char *)vb->data + vb->offset +
			   v->src_offset;
		src[e].stride = stride;
		/* The staged row is the record's width exactly, so an element
		 * that reaches past it is clamped rather than written into
		 * whatever follows. */
		src[e].ncomp = v->slot >= ctx->vtx_floats ? 0 :
			       (v->slot + v->ncomp > ctx->vtx_floats ?
				ctx->vtx_floats - v->slot : v->ncomp);
		src[e].slot = v->slot >= ctx->vtx_floats ? 0 : v->slot;
		src[e].half = v->half;
		src[e].is_pos = v->slot == 0;
		src[e].rhw = v->slot == 0 && v->rhw && at + 16 <= vb->size &&
			     !SGX_ENV("SGX_NO_PERSP");
	}

	/* The vertex buffer is write-combined, and the loop below writes the
	 * defaults and then overwrites part of them with the attributes: read
	 * back and scattered, which write combining cannot merge. Each record
	 * is assembled in ordinary memory and goes out in one run. */
	/* Records are assembled a run at a time in cached memory and each run
	 * goes out in one copy: one per record left the write-combining buffer
	 * flushed short at every record boundary, and the per-attribute copies
	 * of eight or twelve bytes compiled to the string move, whose start-up
	 * outweighs the copy on this core. A run of 256 records stays in the
	 * first-level cache at any width. */
	{
		size_t need = (size_t)ctx->vtx_floats * SGX_VTX_RUN;

		if (need > ctx->vtx_row_cap) {
			float *n = realloc(ctx->vtx_row, need * sizeof *n);

			if (!n)
				return -ENOMEM;
			ctx->vtx_row = n;
			ctx->vtx_row_cap = (unsigned)need;
		}
	}
	/* What the caller does not supply, the record still needs - up to its
	 * own width: a ten-float record was written an eleventh default past
	 * its end. Those slots are the same for every record, so the staged
	 * rows take them once here; the attributes below rewrite the rest of
	 * each row for every record. */
	for (e = 0; e < ctx->vtx_floats; e++) {
		float def = e < 11u ? rec_default[e] : 0.0f;
		unsigned q, r;

		for (q = 0; q < ctx->nve; q++)
			if (e >= src[q].slot && e < src[q].slot + src[q].ncomp)
				break;
		if (q < ctx->nve)
			continue;
		for (r = 0; r < SGX_VTX_RUN && r < count; r++)
			ctx->vtx_row[(size_t)r * ctx->vtx_floats + e] = def;
	}
	for (k = 0; k < count; k++) {
		float *o = ctx->vtx_row +
			   (size_t)(k % SGX_VTX_RUN) * ctx->vtx_floats;
		float oow;

		for (e = 0; e < ctx->nve; e++) {
			const unsigned char *p = src[e].p +
						 (size_t)k * src[e].stride;
			float *d = &o[src[e].slot];

			if (!src[e].half) {
				/* Fixed sizes, which compile to moves */
				switch (src[e].ncomp) {
				case 4: memcpy(d, p, 16); break;
				case 3: memcpy(d, p, 12); break;
				case 2: memcpy(d, p, 8); break;
				case 1: memcpy(d, p, 4); break;
				default: break;
				}
			} else {
				unsigned i;

				for (i = 0; i < src[e].ncomp; i++) {
					uint16_t h;

					memcpy(&h, p + i * 2, 2);
					d[i] = sgx_half_to_float(h);
				}
			}
			/* The software path uploads window coordinates, so
			 * the damage origin comes straight off them. */
			if (src[e].is_pos && ctx->dmg_on > 0 && !ctx->hwtcl) {
				o[0] -= (float)ctx->dmg_x0;
				o[1] -= (float)ctx->dmg_y0;
			}
			if (src[e].is_pos) {
				if (o[0] < bx0) bx0 = o[0];
				if (o[1] < by0) by0 = o[1];
				if (o[0] > bx1) bx1 = o[0];
				if (o[1] > by1) by1 = o[1];
			}
			/* The record's fourth position float is the RHW plane:
			 * the part builds every iteration plane from it -
			 * texture coordinates through the TAG's projection,
			 * colours through the use-issue's perspective bit -
			 * and G10's bit 12 (the DDK's WPRESENT) has declared
			 * it present in every captured frame. The draw module
			 * leaves exactly this value, 1/w, in the position it
			 * emits, which is also what the vendor's own vertex
			 * emit writes there (Mesa vf_generic.c,
			 * insert_4f_viewport_4: out[3] = in[3]). With 1.0
			 * there instead every plane is affine, which was
			 * ioquake3's textures swimming across each oblique
			 * wall. The coordinate sets stay raw - premultiplying
			 * them by 1/w and dividing by the set's own third
			 * float also renders (a measured positive) but broke
			 * the sky, whose 1/w is small enough that the scaled
			 * coordinates lose their precision; the plane form is
			 * the vendor's and keeps every float in range.
			 * SGX_NO_PERSP restores the affine 1.0. */
			if (src[e].rhw) {
				memcpy(&oow, p + 12, 4);
				if (oow > 0.0f && oow <= 1e30f)
					o[3] = oow;
			}
		}
		/* The hardware path uploads pre-transform attributes, so the
		 * origin has to come off the viewport translate the vertex
		 * program applies last - taking it off the attribute shifts a
		 * coordinate that has not been transformed yet.
		 *
		 * Only while the viewport rides in the record: under the MTE
		 * scheme it is in group 8, ctx_set_mte_viewport() takes the
		 * origin off it there, and these dwords are a third
		 * attribute's. */
		if (ctx->hwtcl && ctx->dmg_on > 0 && !sgx_mte_viewport()) {
			o[SGX_HWTCL_VP_AO + 1] -= (float)ctx->dmg_x0;
			o[SGX_HWTCL_VP_AO + 3] -= (float)ctx->dmg_y0;
		}
		if (k % SGX_VTX_RUN == SGX_VTX_RUN - 1 || k + 1 == count) {
			unsigned r0 = k - k % SGX_VTX_RUN;

			memcpy(out + (size_t)r0 * ctx->vtx_floats, ctx->vtx_row,
			       (size_t)(k - r0 + 1) * ctx->vtx_floats *
			       sizeof(float));
		}
	}
	/* In one pass of their own: written between the record runs, the
	 * index stores broke the write-combining of both. */
	if (!ctx->draw_idx)
		for (k = 0; k < count; k++)
			idx[k] = (uint16_t)(first_v + k);
	/* The caller's own indices, moved onto this draw's vertices. Its
	 * values name records within the draw, so first_v is added to each -
	 * the same offset the sequential form applies. */
	if (ctx->draw_idx)
		for (k = 0; k < nidx; k++)
			idx[k] = (uint16_t)(first_v + ctx->draw_idx[k]);

	/* Which record the frame will read as degenerate. A vertex whose
	 * position is all zero reaches the rasteriser with w of zero and
	 * draws a sliver to the corner of the viewport; this says whether
	 * one is in the block and where, so the search is not by picture. */
	if (SGX_ENV("SGX_VTX_SCAN")) {
		unsigned q, nz = 0, first = 0, last = 0;

		for (q = 0; q < count; q++) {
			const float *o = out + (size_t)q * ctx->vtx_floats;

			if (o[0] != 0.0f || o[1] != 0.0f ||
			    o[2] != 0.0f || o[3] != 0.0f)
				continue;
			if (!nz)
				first = q;
			last = q;
			nz++;
		}
		if (nz)
			fprintf(sgx_log(), "sgx: vtx scan: %u of %u record(s) "
				"have a zero position, first %u last %u "
				"(base %u, first_v %u, floats %u)\n",
				nz, count, first, last, base,
				(unsigned)first_v, ctx->vtx_floats);
		else
			fprintf(sgx_log(), "sgx: vtx scan: none of %u\n",
				count);
	}

	/* The record as it was written, not as it arrived. Every dump this
	 * driver has of a draw-module vertex prints the draw module's own
	 * buffer - sgx_vbuf_emit_raw()'s raw[] and col() - and the elements
	 * are applied after it, so a value lost in the conversion looks
	 * exactly like one that was never there. SGX_DUMP_RECORD prints what
	 * the frame will actually be read from, which is the other end of
	 * that comparison. */
	/* SGX_REC_POKE=i=v,...: overwrite float i of every uploaded record */
	if (SGX_ENVS("SGX_REC_POKE")) {
		unsigned q;

		for (q = 0; q < count; q++) {
			const char *p = SGX_ENVS("SGX_REC_POKE");
			char *e;

			while (*p) {
				unsigned long i = strtoul(p, &e, 0);
				float v;

				if (*e != '=')
					break;
				v = strtof(e + 1, &e);
				if (i < ctx->vtx_floats)
					out[(size_t)q * ctx->vtx_floats + i] = v;
				p = *e ? e + 1 : e;
			}
		}
	}
	if (SGX_ENV("SGX_DUMP_RECORD")) {
		const char *rn = SGX_ENVS("SGX_DUMP_RECORD_N");
		unsigned lim = rn && *rn ? (unsigned)atoi(rn) : 6u;
		unsigned q, e;

		for (q = 0; q < count && q < lim; q++) {
			const float *o = out + (size_t)q * ctx->vtx_floats;

			fprintf(sgx_log(), "sgx: record vtx %u:", base + q);
			for (e = 0; e < ctx->vtx_floats; e++)
				fprintf(sgx_log(), " %g", o[e]);
			fputc('\n', sgx_log());
		}
	}

	if (bx1 >= bx0) {
		ctx->last_box[0] = bx0; ctx->last_box[1] = by0;
		ctx->last_box[2] = bx1; ctx->last_box[3] = by1;
	}
	if (trace && bx1 >= bx0)
		fprintf(sgx_log(), "sgx: dmg trace: box %.0f,%.0f..%.0f,%.0f "
			"dmg_on %d region %ux%u at %u,%u hwtcl %d n %u\n",
			bx0, by0, bx1, by1, ctx->dmg_on, ctx->dmg_w,
			ctx->dmg_h, ctx->dmg_x0, ctx->dmg_y0, ctx->hwtcl,
			count);
	ctx->vtx_uploaded = base + nidx;
	ctx->nidx = ctx->vtx_uploaded;
	/* Extend the open record rather than opening another: draws that share
	 * their state share a primitive block. */
	if (ctx->range_open && ctx->nrange &&
	    ctx->range[ctx->nrange - 1].vtx_floats == ctx->vtx_floats)
		ctx->range[ctx->nrange - 1].count += nidx;
	else if (ctx_range_room(ctx)) {
		/* The vertices are already written and the frame's records
		 * cannot describe them, so the frame is wrong whatever
		 * happens next. Saying so beats submitting it and losing the
		 * geometry silently. */
		ctx->range_dropped++;
		sgx_ctx_dbg("upload: no room for another record\n");
		return ctx_split("no room for another record");
	}
	else {
		ctx->range[ctx->nrange].first = base;
		ctx->range[ctx->nrange].count = nidx;
		ctx->range[ctx->nrange].uni = ctx->hwtcl ? ctx_uni_set(ctx) : 0;
		ctx->range[ctx->nrange].vpds_prog =
			(ctx->hwtcl && ctx->vs && ctx->vs->nlimm) ? 1 : 0;
		ctx->range[ctx->nrange].hwtcl = ctx->hwtcl ? 1 : 0;
		ctx->range[ctx->nrange].vtx_floats = ctx->vtx_floats;
		if (ctx->range[ctx->nrange].uni >= SGX_HWTCL_MAX_UNI_SETS) {
			sgx_ctx_dbg("upload: vertex uniform sets spent\n");
			return ctx_split("vertex uniform sets spent");
		}
		ctx->range[ctx->nrange].fs_uni = ctx_fs_uni_set(ctx);
		if (ctx->range[ctx->nrange].fs_uni >= SGX_FS_MAX_UNI_SETS) {
			sgx_ctx_dbg("upload: fragment uniform sets spent "
				    "(%u)\n", ctx->range[ctx->nrange].fs_uni);
			return ctx_split("fragment uniform sets spent");
		}
		/* The state as it is now: a record carries its own, so what
		 * matters is what was bound when the group opened. */
		ctx_update_state(ctx);
		ctx_isp_words(ctx, &ctx->range[ctx->nrange].isp,
			      &ctx->range[ctx->nrange].isp_bf);
		ctx_cull_word(ctx, &ctx->range[ctx->nrange].cull,
			      &ctx->range[ctx->nrange].cull_on);
		/* The shape this block rasterises, so a frame that changes
		 * shape opens another record instead of ending. */
		ctx->range[ctx->nrange].objtype = ctx->prim_objtype;
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: range %u isp %08x b %08x c %08x "
				"bf %08x/%08x/%08x (blend %d, "
				"kill %d, passtype %u)\n", ctx->nrange,
				ctx->range[ctx->nrange].isp.a,
				ctx->range[ctx->nrange].isp.b,
				ctx->range[ctx->nrange].isp.c,
				ctx->range[ctx->nrange].isp_bf.a,
				ctx->range[ctx->nrange].isp_bf.b,
				ctx->range[ctx->nrange].isp_bf.c,
				ctx->blend_translucent,
				ctx->fs ? (int)ctx->fs->uses_kill : -1,
				ctx_isp_passtype(ctx));
		ctx->range[ctx->nrange].fs = ctx->fs;
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: range %u opens with fs %p, "
				"%u set(s), gen %u of %p, %u insn(s), pa %u, "
				"temps %u, pool %u+%u, smp %u, preiter %u, "
				"nuniform %u\n", ctx->nrange,
				(const void *)ctx->fs,
				ctx->fs ? ctx->fs->attribs.nset : 0,
				ctx->fs ? ctx->fs->gen : 0,
				ctx->fs ? (const void *)ctx->fs->key_src : NULL,
				ctx->fs ? ctx->fs->ninsns : 0,
				ctx->fs ? ctx->fs->nprimattr : 0,
				ctx->fs ? ctx->fs->ntemps : 0,
				ctx->fs ? ctx->fs->pool_base : 0,
				ctx->fs ? ctx->fs->pool_dwords : 0,
				ctx->fs ? ctx->fs->smp_base : 0,
				ctx->fs ? ctx->fs->tex_preiterated : 0,
				ctx->fs ? ctx->fs->nuniform : 0);
		ctx->range[ctx->nrange].blend = ctx->blend_on ? ctx->blend_op :
							       SGX_BLEND_NONE;
		ctx->range[ctx->nrange].blend_desc = ctx->blend_desc;
		if (ctx->fb.cbuf_no_alpha)
			sgx_blend_dst_alpha_one(
				&ctx->range[ctx->nrange].blend_desc);
		ctx->range[ctx->nrange].blend_const = ctx->blend_const;
		ctx->range[ctx->nrange].blend_insn =
			ctx->blend_on ? ctx->blend_insn : 0;
		ctx->range[ctx->nrange].blended = ctx->blend_on;
		ctx->range[ctx->nrange].logicop = ctx->logicop;
		ctx->range[ctx->nrange].logicop_func = ctx->logicop_func;
		/* Every unit, described the same way. Cleared first: these
		 * are only ever set, so a stale one sent an untextured frame
		 * down the per-record path with a bogus descriptor.
		 *
		 * A bound view with no address is not a texture. The words
		 * describe the format and the size and say nothing about the
		 * base, so a view whose buffer never bound was issued as a
		 * descriptor pointing at zero - and the render faulted there
		 * with the texture cache as the requestor, which stopped the
		 * core and refused every submit after it. */
		for (u = 0; u < SGX_MAX_TEX_UNITS; u++) {
			struct sgx_bo *tbo = ctx->tex_bo[u];
			uint32_t w0 = 0, w1 = 0;
			enum sgx_sampler_status ss;

			memset(&ctx->range[ctx->nrange].tex[u], 0,
			       sizeof ctx->range[ctx->nrange].tex[u]);
			if (!(ctx->view_bound & (1u << u)) ||
			    !ctx->views[u].gpu_va) {
				if (u && SGX_ENV("SGX_DEBUG"))
					fprintf(sgx_log(), "sgx: unit %u not "
						"bound: view_bound 0x%x, va "
						"0x%x\n", u, ctx->view_bound,
						(unsigned)ctx->views[u].gpu_va);
				continue;
			}
			ss = sgx_sampler_words(&ctx->views[u],
					       &ctx->samplers[u], &w0, &w1);
			/* A unit the program samples but the record cannot
			 * describe reads an all-zero descriptor, which comes
			 * back black - so why it could not is said rather than
			 * left to the picture. */
			if (ss != SGX_SAMPLER_OK) {
				fprintf(sgx_log(), "sgx: unit %u: no descriptor "
					"(%d); the record samples it black\n",
					u, (int)ss);
				continue;
			}
			ctx->range[ctx->nrange].tex[u].w0 = w0;
			ctx->range[ctx->nrange].tex[u].w1 = w1;
			ctx->range[ctx->nrange].tex[u].va =
				sgx_sampler_view_base(&ctx->views[u],
						      &ctx->samplers[u]);
			ctx->range[ctx->nrange].tex[u].nchunks =
				ctx->views[u].nchunks;
			ctx->range[ctx->nrange].tex[u].chunk_size =
				ctx->views[u].chunk_size;
			ctx->range[ctx->nrange].tex[u].obj = tbo;
			ctx->range[ctx->nrange].tex[u].bound = 1;
			/* Its own cue to end the frame, which was dropped
			 * here: past the submit's texture budget the record
			 * still named an address whose object never entered
			 * the list, and the core faulted on it. The range is
			 * not committed yet, so the caller's flush and retry
			 * rebuilds it. */
			if (sgx_frame_add_tex(ctx, tbo) == -ENOSPC) {
				sgx_ctx_dbg("upload: texture budget spent on "
					    "unit %u\n", u);
				return ctx_split("texture budget spent");
			}
		}
		ctx->nrange++;
		ctx->range_open = 1;
	}
	*(uint32_t *)(b + ctx->draw_cmd_off) =
		sgx_ctx_draw_cmd(ctx, ctx->nidx);
	return 0;
}

void sgx_next_draw_record(struct sgx_context *ctx)
{
	if (ctx)
		ctx->range_open = 0;
}

int sgx_set_vistest(struct sgx_context *ctx, int reg)
{
	if (!ctx)
		return -EINVAL;
	if (reg >= 0 && (unsigned)reg >= SGX_ISP_VISTEST_REGS)
		return -EINVAL;
	if (ctx->vis_reg == reg)
		return 0;
	ctx->vis_reg = reg;
	/* The draws already in the open record were made under the old
	 * setting, and a record carries one ISP word for all of them. */
	sgx_next_draw_record(ctx);
	return 0;
}

int sgx_frame_has_vistest(const struct sgx_context *ctx)
{
	unsigned k;

	if (!ctx)
		return 0;
	for (k = 0; k < ctx->nrange; k++)
		if (ctx->range[k].isp.a & SGX_ISP_BPRES &&
		    ctx->range[k].isp.b & SGX_ISPB_VISTEST)
			return 1;
	return 0;
}

/* Whether the scissor actually clips anything. A box that covers the surface
 * is not a scissor: it removes no fragment, but taking it as one puts every
 * draw on the draw module - the part's transform is given up because only the
 * draw module clips - and clips every triangle against it on the CPU. A
 * fullscreen client that scissors to its own viewport paid both. */
int sgx_scissor_clips(const struct sgx_context *ctx)
{
	if (!ctx || !ctx->scissor_on || !ctx->scissor_enable)
		return 0;
	return ctx->scissor_x0 > 0.0f || ctx->scissor_y0 > 0.0f ||
	       ctx->scissor_x1 < (float)ctx->fb.width ||
	       ctx->scissor_y1 < (float)ctx->fb.height;
}

/* Whether the frame will really be built for its rectangle. The geometry is
 * moved into the rectangle as each draw is uploaded, so this has to answer the
 * same at the draw as at the flush: a frame that clears, or that loads depth
 * back, renders the whole surface, and moved geometry in it lands at the
 * origin instead of in the rectangle. */
static int ctx_damage_usable(const struct sgx_context *ctx)
{
	if (ctx->clear_on)
		return 0;
	return !ctx->depth_stored || ctx->zclear_on || SGX_ENV("SGX_NO_ZLOAD");
}

/* Triangle corners the frame can still take, rounded down to a whole
 * triangle. Zero means the frame has to go out first.
 *
 * A draw larger than a frame holds cannot be made smaller by splitting - the
 * retry offers the same call again and it is refused again, which is how
 * glmark2's refract scene, 69666 triangles in one call against a heap sized
 * for 25600, drew nothing at all. The caller uses this to hand the draw over
 * in pieces instead. The four bounds are the ones sgx_draw() and
 * ctx_upload_vertices() apply, so a piece this reports fits all of them. */
unsigned sgx_draw_room(const struct sgx_context *ctx)
{
	size_t room = (size_t)-1, s, cur, cap;

	if (!ctx)
		return 0;
	if (ctx->max_prims) {
		size_t used = ctx->nidx;

		room = (size_t)ctx->max_prims * 3u;
		room = room > used ? room - used : 0;
	}
	/* Where the vertices go, in floats, against where the indices start */
	s = ctx->vtx_floats ? ctx->vtx_floats : 1u;
	cur = (ctx->vtx_float_cursor + s - 1) / s * s;
	cap = ((size_t)XPSB_IDX_OFF - XPSB_VTX_OFF) / 4u;
	if (cur + s > cap)
		return 0;
	if ((cap - cur) / s < room)
		room = (cap - cur) / s;
	/* The index array behind them */
	cap = ctx->bo[SGX_CTX_BO_VTX].size > (size_t)XPSB_IDX_OFF ?
	      (ctx->bo[SGX_CTX_BO_VTX].size - XPSB_IDX_OFF) / 2u : 0;
	if (cap <= ctx->vtx_uploaded)
		return 0;
	if (cap - ctx->vtx_uploaded < room)
		room = cap - ctx->vtx_uploaded;
	/* And what a sixteen-bit index reaches */
	cur = cur / s;
	if (cur >= 0xffffu)
		return 0;
	if (0xffffu - cur < room)
		room = 0xffffu - cur;
	return (unsigned)(room - room % 3u);
}

int sgx_draw(struct sgx_context *ctx, unsigned vertex_count)
{
	int own_width;

	if (!ctx || !vertex_count)
		return -EINVAL;
	ctx->depth_discard = 0;
	if (!ctx->cookie_valid)
		return -EINVAL;		/* no framebuffer bound */
	/* The parameter heap is sized for max_prims triangles and the DPM is
	 * told that figure once per boot, so a frame that bins more than it
	 * runs the tiler off the end of the heap - which faults and stops the
	 * core rather than failing the frame. Refusing the draw is the only
	 * thing that keeps a client that draws too much from taking the
	 * machine with it. */
	/* Triangles are counted by index: an indexed draw names more corners
	 * than it uploads records */
	if (ctx->max_prims &&
	    (ctx->nidx + (ctx->draw_idx ? ctx->draw_nidx : vertex_count)) / 3u >
	    ctx->max_prims) {
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(),
				"sgx: draw refused: %u triangles is past the "
				"%u the parameter heap is sized for\n",
				(ctx->nidx + (ctx->draw_idx ? ctx->draw_nidx :
					      vertex_count)) / 3u,
				ctx->max_prims);
		return ctx_split("past the triangles the heap is sized for");
	}
	/* SGX_SPLIT_EVERY ends the frame at every draw that has one under it,
	 * with no damage involved. It is how the defect below was shown not to
	 * belong to the damage regions at all: with the regions off and this
	 * on, x_prims loses its fill in five clients of six, the same as with
	 * the regions on and this off. */
	if (ctx->draws && SGX_ENV("SGX_SPLIT_EVERY"))
		return ctx_split("forced every draw");
	/* The rectangle this frame is built for, taken from the first draw
	 * that has one. A later draw wanting a different one gives it up and
	 * the frame goes back to the whole surface, because the geometry
	 * already written was moved into the first. */
	/* On, now that it draws in the right place. It was off because a
	 * rectangle whose origin was not 0,0 drew its content at pos minus
	 * that origin - an xterm at +200+300 landed near the top-left corner
	 * - and that was the same defect as the ignored clip: the geometry is
	 * moved into the rectangle by sgx_vbuf_emit(), which is the draw
	 * module's path, and the part's own transform skipped the move
	 * whenever the MTE held the viewport. A damaged frame needs a scissor
	 * and a scissor now keeps the transform off, so the move always
	 * happens.
	 *
	 * Checked against a server with no acceleration: eighteen of the
	 * nineteen requests in x_prims match exactly with this on, and the
	 * nineteenth - a bitmap clip - is closer with it than without. Window
	 * Maker's desktop and its window buttons are right, and the corner
	 * that held the black bar has 305 black pixels against the
	 * unaccelerated server's 307.
	 *
	 * Worth having: the twm menu goes from 831 ms to 525, ioquake3 from
	 * 9.6 fps to 12.8, and the feature suite, glmark2-drm build, texture
	 * and shading do not move. SGX_NO_DAMAGE puts it back. */
	if (ctx->scissor_on && ctx->scissor_enable && ctx_damage_usable(ctx) &&
	    !SGX_ENV("SGX_NO_DAMAGE")) {
		unsigned x0 = (unsigned)(ctx->scissor_x0 < 0.0f ? 0.0f :
					 ctx->scissor_x0) / 16u * 16u;
		unsigned y0 = (unsigned)(ctx->scissor_y0 < 0.0f ? 0.0f :
					 ctx->scissor_y0) / 16u * 16u;
		float fx1 = ctx->scissor_x1, fy1 = ctx->scissor_y1;
		unsigned x1, y1;

		if (fx1 > (float)ctx->fb.width)  fx1 = (float)ctx->fb.width;
		if (fy1 > (float)ctx->fb.height) fy1 = (float)ctx->fb.height;
		x1 = (((unsigned)fx1 + 15u) / 16u) * 16u;
		y1 = (((unsigned)fy1 + 15u) / 16u) * 16u;
		if (x1 > ctx->fb.width)  x1 = ctx->fb.width;
		if (y1 > ctx->fb.height) y1 = ctx->fb.height;
		/* A rectangle that covers the surface is not a damage
		 * rectangle: it saves the pass nothing and it makes every
		 * unscissored draw after it end the frame, because the
		 * geometry already in went in moved. A fullscreen client that
		 * scissors to its own viewport hit that once a frame -
		 * ioquake3 submitted two frames per swap for it. */
		if (x1 > x0 && y1 > y0 &&
		    !(x0 == 0 && y0 == 0 &&
		      x1 >= ctx->fb.width && y1 >= ctx->fb.height)) {
			if (!ctx->dmg_on) {
				ctx->dmg_on = 1;
				ctx->dmg_x0 = x0;
				ctx->dmg_y0 = y0;
				ctx->dmg_w = x1 - x0;
				ctx->dmg_h = y1 - y0;
			} else if (ctx->dmg_on > 0 &&
				   (ctx->dmg_x0 != x0 || ctx->dmg_y0 != y0 ||
				    ctx->dmg_w != x1 - x0 ||
				    ctx->dmg_h != y1 - y0)) {
				/* Only a frame that is being built for a
				 * rectangle can have that rectangle move. One
				 * that gave rectangles up renders the whole
				 * surface and its geometry went in unmoved,
				 * so a scissor that differs from the stale
				 * corner is nothing to it - ending the frame
				 * there cost ioquake3 a second submit of
				 * every frame it drew. */
				/* One frame renders one region, and every
				 * vertex already in the buffer was written
				 * relative to its corner. Giving the region
				 * up here left those draws shifted by the old
				 * corner while everything after was written
				 * without one - half a frame displaced toward
				 * the origin, which rasterises as wedges
				 * running back to the top left. A scrolling
				 * list repaints through a succession of
				 * regions, so it met this every time.
				 *
				 * The frame ends instead; the continuation
				 * loads each tile back, so what is already
				 * drawn survives. */
				/* Or the region grows to hold both, its
				 * corner moving with what is already in */
				if (ctx->draws &&
				    !ctx_damage_rebase(ctx,
						       x0 < ctx->dmg_x0 ? x0 :
						       ctx->dmg_x0,
						       y0 < ctx->dmg_y0 ? y0 :
						       ctx->dmg_y0)) {
					unsigned ux1 = ctx->dmg_x0 + ctx->dmg_w,
						 uy1 = ctx->dmg_y0 + ctx->dmg_h;

					if (x1 > ux1)
						ux1 = x1;
					if (y1 > uy1)
						uy1 = y1;
					x0 = ctx->dmg_x0;
					y0 = ctx->dmg_y0;
					x1 = ux1;
					y1 = uy1;
				} else if (ctx->draws &&
				    !SGX_ENV("SGX_NO_DAMAGE_SPLIT")) {
					sgx_ctx_dbg("damage: the region moved "
						    "to %u,%u; the frame "
						    "ends\n", x0, y0);
					return ctx_split("the damage region moved");
				}
				ctx->dmg_x0 = x0;
				ctx->dmg_y0 = y0;
				ctx->dmg_w = x1 - x0;
				ctx->dmg_h = y1 - y0;
			}
		} else {
			if (ctx->dmg_on > 0 && ctx->draws &&
			    !SGX_ENV("SGX_NO_DAMAGE_SPLIT")) {
				if ((ctx->dmg_x0 || ctx->dmg_y0) &&
				    ctx_damage_rebase(ctx, 0, 0)) {
					sgx_ctx_dbg("damage: no region now; "
						    "the frame ends\n");
					return ctx_split("no damage region now");
				}
				ctx->dmg_w = ctx->fb.width;
				ctx->dmg_h = ctx->fb.height;
			} else
				ctx->dmg_on = -1;
		}
	} else {
		if (ctx->dmg_on > 0 && ctx->draws &&
		    !SGX_ENV("SGX_NO_DAMAGE_SPLIT")) {
			/* The draw reaches the whole surface. From the origin
			 * the extent can grow to it and the frame carries on;
			 * anywhere else the corner would have to move. */
			if ((ctx->dmg_x0 || ctx->dmg_y0) &&
			    ctx_damage_rebase(ctx, 0, 0)) {
				sgx_ctx_dbg("damage: unscissored draw; the "
					    "frame ends\n");
				return ctx_split("an unscissored draw");
			}
			ctx->dmg_w = ctx->fb.width;
			ctx->dmg_h = ctx->fb.height;
		} else
			/* Also when it is the frame's first draw. Its vertices
			 * go in at absolute coordinates, so a later scissored
			 * draw must not move the frame into a rectangle they
			 * were never written for - that dropped every glyph an
			 * xterm painted. */
			ctx->dmg_on = -1;
	}

	if (SGX_ENV("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: draw: %u vert(s), fs %p, %u set(s)\n",
			vertex_count, (const void *)ctx->fs,
			ctx->fs ? ctx->fs->attribs.nset : 0);
	/* No fixed-function path exists on this hardware, so a draw without
	 * both programs has nothing to run. */
	if (!ctx->vs || !ctx->fs)
		return -EINVAL;
	/* A buffer that lost its address reads as zero on the part, and the
	 * vertex fetch faults there and stops the core rather than failing the
	 * frame - which under X takes every later frame with it. */
	if (!ctx->bo[SGX_CTX_BO_TARGET].gpu_va) {
		/* Said every time, not only under SGX_DEBUG. A frame dropped
		 * for this reason is a window that stays blank, and the whole
		 * of what distinguishes it from every other blank window is
		 * this line. */
		static int said;

		if (!said) {
			said = 1;
			fprintf(sgx_log(), "sgx: draw refused: the render "
				"target has no address - what it would have "
				"drawn will not appear\n");
		}
		return -EFAULT;
	}
	/* The frame samples one unit whatever the program does, so the unit
	 * has to hold an address even when nothing is bound to it. */
	if (!ctx->bo[SGX_CTX_BO_TEX].gpu_va) {
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: draw refused: texture unit 0 has "
				"no address\n");
		return -EFAULT;
	}
	ctx_update_state(ctx);
	/* One frame, one record width. The vertex DMA's dword count, the byte
	 * stride the fetch walks and the group-10 field all sit outside the
	 * state block a record copies, so they cannot be made this record's
	 * own - and vertices already written at the old width would be read
	 * at the new one. A draw that needs a different width ends the frame
	 * instead; -ENOSPC is the caller's cue, and its continuation loads
	 * each tile back so the draws already in the frame survive. */
	/* A draw whose record is a different width joins the frame at the
	 * width the frame already has, rather than ending it. ctx_emit_samplers()
	 * already forces the frame's width onto whatever program is bound at
	 * flush, so ending the frame here was a second guard on a width that
	 * had been settled anyway - and it cost the draws already in the
	 * frame: gtk3-demo's list pane came out empty but for the last two
	 * rows, and renders in full without the split. The feature suite is
	 * identical either way, 60 of 67, so the split was buying nothing
	 * measurable. SGX_WIDTH_SPLIT restores it. */
	/* Only onto a wider frame. The floats past what this program reads are
	 * simply not read, but a frame narrower than the record the program
	 * asks for truncates its last attributes - measured as an iterated set
	 * arriving with its fourth component zero, and as a second set reading
	 * the first one's registers. That ends the frame below instead. */
	/* Each record now carries its width in all four places - the vertex
	 * PDS copy's DMA control and stride, the pass-through program that
	 * emits it, group 10 and the draw word - so records of any widths
	 * a copy program exists for share a frame at their own widths.
	 * SGX_WIDTH_SPLIT puts back one width per frame. */
	own_width = !ctx->hwtcl && !SGX_ENV("SGX_NO_VPDS_COPY") &&
		    !SGX_ENV("SGX_WIDTH_SPLIT") &&
		    ctx->vtx_floats <= XPSB_USSE_VTXCOPY_MAX &&
		    ctx->frame_vtx_floats <= XPSB_USSE_VTXCOPY_MAX;
	if (ctx->draws && ctx->frame_vtx_floats && !own_width &&
	    ctx->frame_vtx_floats > ctx->vtx_floats &&
	    !SGX_ENV("SGX_WIDTH_SPLIT"))
		ctx->vtx_floats = ctx->frame_vtx_floats;
	/* A wider record cannot join: the vertices already in the buffer were
	 * written at the frame's width and cannot be re-read at another, and
	 * the fetch's DMA control and byte stride are frame-global - a record
	 * carries its own only in its vertex PDS copy, and the frame's own
	 * fields end up holding whatever the last record set. So an eleven
	 * float record followed by a thirteen leaves the eleven fetched at
	 * thirteen: its w arrives as another vertex's data and the triangles
	 * land far from where they were drawn. That is the white rectangle
	 * beside an xterm's menu.
	 *
	 * Only wider. A narrower record is widened onto the frame above,
	 * which writes its vertices at the frame's width and is safe.
	 * SGX_NO_WIDTH_SPLIT keeps them in one frame for anyone working on
	 * making the per-record width actually carry. */
	if (ctx->draws && ctx->frame_vtx_floats && !own_width &&
	    ctx->frame_vtx_floats != ctx->vtx_floats &&
	    !SGX_ENV("SGX_NO_WIDTH_SPLIT")) {
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: draw: the record is %u floats "
				"and the frame is %u, so the frame ends\n",
				ctx->vtx_floats, ctx->frame_vtx_floats);
		sgx_perf_note("record width");
		return ctx_split("the record is another width");
	}
	{
		uint64_t tv = sgx_perf_mark();
		int ret = ctx_upload_vertices(ctx, vertex_count);

		sgx_perf_add(3, tv);

		if (ret)
			return ret;
		ctx->frame_vtx_floats = ctx->vtx_floats;
	}
	/* One draw's worth, whatever happened to it: a retry after a split
	 * re-enters through sgx_draw() and must not pick these up a second
	 * time, and neither must the draw after. */
	ctx->draw_idx = NULL;
	ctx->draw_nidx = 0;
	ctx->draws++;
	return 0;
}

unsigned sgx_context_ranges(const struct sgx_context *ctx)
{
	return ctx ? ctx->nrange : 0;
}

/* Everything a frame accumulates, put back. Used by both ends of a flush:
 * a frame that submitted is finished with, and a frame that was refused must
 * not be carried into the next one. */
/* Forget a shader that is about to be freed. The context keeps the bound
 * program, and each draw record opened this frame kept the one that was bound
 * when it opened - all as raw pointers - so a shader deleted mid-frame has to
 * be cleared out of every one of them or the upload reads freed memory. */
void sgx_forget_fs(struct sgx_context *ctx, const void *fs)
{
	unsigned k;

	if (!ctx || !fs)
		return;
	if (ctx->fs == fs)
		ctx->fs = NULL;
	for (k = 0; k < ctx->nrange; k++)
		if (ctx->range[k].fs == fs) {
			ctx->range[k].fs = NULL;
			/* The frame can no longer be built as described. */
			sgx_ctx_dbg("forget fs: record %u still names the "
				    "program being deleted; the frame is "
				    "dropped\n", k);
			ctx->frame_invalid = 1;
		}
}

void sgx_forget_vs(struct sgx_context *ctx, const void *vs)
{
	if (!ctx || !vs)
		return;
	if (ctx->vs == vs) {
		ctx->vs = NULL;
		ctx->frame_invalid = 1;
	}
}

void sgx_context_drop_frame(struct sgx_context *ctx)
{
	if (!ctx)
		return;
	ctx->draws = 0;
	ctx->clear_pending = 0;
	ctx->nrange = 0;
	ctx->nconst_copy = 0;
	ctx->frame_vtx_floats = 0;
	ctx->ndmg_span = 0;
	ctx->dmg_span_bad = 0;
	ctx->nframe_tex = 0;
	ctx->nuni_set = 0;
	ctx->nfs_uni_set = 0;
	ctx->range_dropped = 0;
	ctx->range_open = 0;
	ctx->vtx_uploaded = 0;	/* the next frame starts its own vertices */
	ctx->vtx_float_cursor = 0;
	ctx->nidx = 0;
	ctx->frame_invalid = 0;
	/* The clear belonged to the frame that just went out. GL's clear is a
	 * command, not state, so the frame after it loads the target back
	 * instead of clearing again - which is what every caller that flushes
	 * mid-frame already says by hand.
	 *
	 * Left set, a pass that draws into a target another pass had cleared
	 * cleared it again: glmark2's terrain blends a bloom over the terrain
	 * it just rendered, and wiped it instead. The overlay's own output was
	 * all that reached the screen. */
	ctx->clear_on = 0;
	ctx->zclear_on = 0;
}

unsigned sgx_context_dropped(const struct sgx_context *ctx)
{
	return ctx ? ctx->range_dropped : 0;
}

/* What the frame is actually going to draw: one line per primitive block, so
 * a record that covers one triangle where it should cover a strip is visible
 * rather than inferred. */
void sgx_context_dump_ranges(const struct sgx_context *ctx)
{
	unsigned k, tot = 0;

	if (!ctx || !SGX_ENV("SGX_DEBUG"))
		return;
	for (k = 0; k < ctx->nrange; k++)
		tot += ctx->range[k].count;
	fprintf(sgx_log(), "sgx: %u record(s), %u vertices total\n",
		ctx->nrange, tot);
	for (k = 0; k < ctx->nrange && k < 8; k++)
		fprintf(sgx_log(), "sgx:   record %u: first %u count %u isp %08x\n",
			k, ctx->range[k].first, ctx->range[k].count,
			ctx->range[k].isp.a);
	/* And where the geometry actually is. Every other field of a record
	 * can be right while its vertices are somewhere the tile never sees,
	 * and nothing printed them - so a draw that produces no pixels looked
	 * identical to one that produces them. The first vertex of each
	 * record, as the floats the hardware will read. */
	if (SGX_ENV("SGX_DUMP_VTX")) {
		const char *vb = ctx->bo[SGX_CTX_BO_VTX].map;
		const float *v = vb ? (const float *)(vb + XPSB_VTX_OFF) :
				 NULL;
		unsigned stride = ctx->vtx_floats;

		for (k = 0; v && stride && k < ctx->nrange && k < 8; k++) {
			const float *p = v + (size_t)ctx->range[k].first *
					 stride;
			unsigned q;

			const uint16_t *ix = (const uint16_t *)
				(vb + XPSB_IDX_OFF);

			fprintf(sgx_log(), "sgx:   vtx %u (stride %u):", k,
				stride);
			for (q = 0; q < stride && q < 8; q++)
				fprintf(sgx_log(), " %.3f", p[q]);
			/* And the indices the record actually draws through:
			 * correct vertices reached by a wrong index list
			 * rasterise nothing, and look identical to every
			 * other field being right. */
			fprintf(sgx_log(), "  idx:");
			for (q = 0; q < 6 && q < ctx->range[k].count; q++)
				fprintf(sgx_log(), " %u",
					ix[ctx->range[k].first + q]);
			fputc('\n', stderr);
		}
	}
}

/* Where the fragment program's constants sit in the heap before the secondary
 * PDS program moves them into the secondary attribute bank. The heap has
 * nothing between 0x400 and 0x43e4 that any relocation names; 0x400 is the
 * secondary program itself and 0x480 and 0x500 are the hardware-transform
 * path's, so this is the next free block. */
/* movs doutd, ds0[0], ds0[1], .. - the same instruction the vertex constant
 * loader uses, reading the two data dwords written below it. */
#define SGX_PDS_DOUTD_0		0x07030223u

/* Copy each bound program's literal pool into the heap object. The secondary
 * PDS program DMAs it from there into the sa bank; see work/uniform-abi/. */
/* Put the compiled fragment program where the frame's binding words already
 * point. The captured frame carries its own program in that slot; sgxtri
 * replaces it the same way for its Gouraud path, so a compiled one that fits
 * the slot runs in its place. */
static int ctx_blend_program(const struct sgx_shader *fs, enum sgx_blend_op op,
			     const struct sgx_blend_desc *d, uint32_t constant,
			     int have_insn, uint64_t *out, unsigned cap,
			     unsigned *n, unsigned *ntemps, unsigned logicop,
			     unsigned logicop_func);

/* Write a fragment program into the USSE buffer, in the inline slot when it
 * fits and in the long region when it does not.
 *
 * The captured frame's fragment slot ends where the vertex program begins,
 * which leaves room for eight instructions. A blended program was written
 * there unconditionally and without a length check, so a program of any real
 * size ran off the end of the slot and over the vertex program behind it - and
 * a blended draw whose fragment program also sampled did exactly that. */
static int ctx_write_fs_code(struct sgx_context *ctx, const uint64_t *code,
			     unsigned n)
{
	unsigned small = (XPSB_USSE_VTX_OFF - XPSB_USSE_FRAG_OFF) / 4;
	uint32_t uo = XPSB_USSE_FRAG_OFF;
	unsigned room = small, i;
	uint32_t *slot;

	if (n * 2u > small || SGX_ENV("SGX_FS_FORCE_LONG")) {
		uo = SGX_USSE_FRAG_LONG;
		room = (SGX_USSE_FRAG_LONG_END - SGX_USSE_FRAG_LONG) / 4;
		if (n * 2u > room)
			return -ENOSPC;
	}
	if (uo + room * 4u > ctx->bo[SGX_CTX_BO_USSE].size)
		return -ENOSPC;
	slot = (uint32_t *)((char *)ctx->bo[SGX_CTX_BO_USSE].map + uo);
	memset(slot, 0, room * 4);
	for (i = 0; i < n; i++) {
		slot[i * 2]     = (uint32_t)(code[i] & 0xffffffffu);
		slot[i * 2 + 1] = (uint32_t)(code[i] >> 32);
	}
	/* Where it ended up, for the relocation to name it by.
	 *
	 * ctx_apply_relocs() runs after this and rebuilds the dword for offset
	 * 0x100 unconditionally, so patching the word here achieved nothing
	 * and the frame went on executing the captured program - which is why
	 * a shader too long for the inline slot came back as a texel of the
	 * default texture. The frame generator relocates the fragment program
	 * from frag_use_off; it was simply never given a value. */
	ctx->fs_use_off = (uo != XPSB_USSE_FRAG_OFF) ? uo : 0u;
	ctx->fs_use_size = ctx->fs_use_off ? n * 8u : 0u;
	return 0;
}

static int ctx_upload_fs(struct sgx_context *ctx)
{
	uint32_t *slot;
	unsigned i;
	/* The first group's, not the last state bound: the groups after it
	 * carry their own program, and this one is theirs. Held locally -
	 * assigning it to ctx->fs left the caller's bound program replaced by
	 * record 0's for every frame that followed. */
	const struct sgx_shader *fs = sgx_frame_fs(ctx);

	if (!ctx->bo[SGX_CTX_BO_USSE].map)
		return -EINVAL;

	{
		enum sgx_blend_op op = ctx->nrange ? ctx->range[0].blend :
				       (ctx->blend_on ? ctx->blend_op :
							SGX_BLEND_NONE);
		int blended = ctx->nrange ? ctx->range[0].blended :
			      (op != SGX_BLEND_NONE && op != SGX_BLEND_SRC);

		/* The blend is appended to the bound program, so with no
		 * program there is nothing to append to and nothing to
		 * upload - blended or not. Testing only the unblended case
		 * dereferenced a null shader whenever a program was refused
		 * while blending was on. */
		if (!fs || !fs->compiled)
			return 0;
		if (blended) {
			/* Heap, not stack: the code buffer grows with the
			 * program now, and SGX_SHADER_MAX_CODE entries of
			 * eight bytes is far past what a frame is worth
			 * putting on the stack. */
			/* Past the program: a blend whose source came from
			 * an attribute keeps the move and adds its list
			 * behind it. */
			unsigned cap = fs->ninsns + 1u + SGX_BLEND_MAX_INSNS;
			uint64_t *code = malloc((size_t)cap * sizeof *code);
			unsigned n = 0, nt = 0, i;
			/* Record 0's blend, like its operator: the state bound
			 * now may be a later draw's, or none at all. */
			struct sgx_blend_desc bd = ctx->nrange ?
				ctx->range[0].blend_desc : ctx->blend_desc;
			uint32_t bc = ctx->nrange ? ctx->range[0].blend_const :
				      ctx->blend_const;
			int bi = ctx->nrange ? ctx->range[0].blend_insn :
				 ctx->blend_insn;
			unsigned lo = ctx->nrange ? ctx->range[0].logicop :
				      ctx->logicop;
			unsigned lf = ctx->nrange ?
				ctx->range[0].logicop_func : ctx->logicop_func;
			int r;

			if (!code)
				return -ENOMEM;
			if (ctx->fb.cbuf_no_alpha && !ctx->nrange)
				sgx_blend_dst_alpha_one(&bd);
			r = ctx_blend_program(fs, op, &bd, bc, bi, code, cap,
					      &n, &nt, lo, lf);
			/* An operator this cannot build draws unblended -
			 * visibly wrong, but the geometry is there. Failing
			 * here fails the flush instead, and the whole frame
			 * goes with it: ioquake3's intro lost 261 frames that
			 * way and showed nothing at all. The per-record path
			 * further down already degrades exactly like this. */
			if (r) {
				sgx_ctx_dbg("blend: this program cannot carry "
					    "the operator (%d), so the draw is "
					    "unblended rather than lost\n", r);
				free(code);
			} else {
				r = ctx_write_fs_code(ctx, code, n);
				free(code);
				if (r)
					return r;
				ctx->fs_uploaded = n;
				ctx->fs_ntemps = nt;
				goto temps;
			}
		}
	}

	if (0) {
		struct xpsb_shader_flags fl;
		uint32_t w[4];

		memset(&fl, 0, sizeof fl);
		fl.scalar_mask = 1;	/* no mask picture: the source alone */
		if (xpsb_composite_shader((int)ctx->blend_op, &fl, w))
			return -EINVAL;
		slot = (uint32_t *)((char *)ctx->bo[SGX_CTX_BO_USSE].map +
				    XPSB_USSE_FRAG_OFF);
		memset(slot, 0, XPSB_USSE_SLOT_DW * 4);
		memcpy(slot, w, sizeof w);
		ctx->fs_uploaded = 2;
		return 0;
	}

	if (!fs || !fs->compiled)
		return 0;
	/* The captured frame's fragment slot ends where the vertex program
	 * begins, which leaves room for eight instructions. That is enough for
	 * the programs this driver started with and nowhere near enough for a
	 * real one, so a longer program goes into the space above the captured
	 * image instead and the PDS word that names it is rewritten to point
	 * there. The short case keeps the captured layout untouched. */
	{
		int r = ctx_write_fs_code(ctx, fs->code, fs->ninsns);

		if (r)
			return r;
		if (SGX_ENV("SGX_DEBUG")) {
			uint32_t *heap = ctx->bo[SGX_CTX_BO_HEAP].map;
			uint32_t w0 = 0, w1 = 0;

			ctx_use_word(ctx, XPSB_USSE_FRAG_OFF, &w0);
			ctx_use_word(ctx, SGX_USSE_FRAG_LONG, &w1);
			fprintf(sgx_log(), "sgx: use word: frame has 0x%08x, "
				"computed for 0x%x is 0x%08x, for 0x%x is "
				"0x%08x\n", heap ? heap[XPSB_PRI_PDS_DW] : 0,
				XPSB_USSE_FRAG_OFF, w0, SGX_USSE_FRAG_LONG, w1);
		}
	}
	ctx->fs_uploaded = fs->ninsns;
	/* Nothing was appended, so what the codegen counted is what runs. */
	ctx->fs_ntemps = fs->ntemps;
temps:
	{
		uint32_t *heap = ctx->bo[SGX_CTX_BO_HEAP].map;
		/* The task is given what the code in the slot references,
		 * counted while it was generated. Adding one for a blend
		 * whether or not the blend appended anything, and adding it
		 * again to a program that was never blended, was a guess in
		 * both directions. */
		unsigned t = fs ? ctx->fs_ntemps : 0;
		unsigned n, hi;
		const char *e = SGX_ENVS("SGX_TEMPS");

		if (!sgx_temp_ok(t))
			return -ENOSPC;
		if (e && *e)
			t = (unsigned)atoi(e);
		n = sgx_temp_field(t);
		hi = sgx_temp_field_hi(t);
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: fs temps %u -> field %u, %u "
				"insn(s), preiter %u, nuniform %u, pool_base "
				"%u, smp_base %u\n", t, n,
				fs ? fs->ninsns : 0,
				fs ? fs->tex_preiterated : 0,
				fs ? fs->nuniform : 0,
				fs ? fs->pool_base : 0,
				fs ? fs->smp_base : 0);
		if (heap) {
			heap[XPSB_HEAP_USE_TEMPS] =
				(heap[XPSB_HEAP_USE_TEMPS] & ~0xf8000000u) |
				((uint32_t)n << 27);
			heap[XPSB_HEAP_USE_TEMPS_HI] =
				(heap[XPSB_HEAP_USE_TEMPS_HI] & ~0x3fu) | hi;
		}
	}
	return 0;
}

/* Build the secondary PDS program that loads the fragment program's constants.
 * The frame carries a bare HALT there, so without this a program that reads a
 * secondary attribute reads whatever the bank last held - which is why a
 * shader with constants rendered wrongly and then stalled the hardware, while
 * the same shader without them ran at any length. Returns the data size in
 * dwords, or zero when there is nothing to load. */
static unsigned ctx_sec_pds(struct sgx_context *ctx)
{
	uint32_t *heap = ctx->bo[SGX_CTX_BO_HEAP].map;
	const struct sgx_shader *fs = sgx_frame_fs(ctx);
	uint32_t ctl, *dms;
	unsigned n, min_quad;

	/* Not only uniforms and constants: a program that samples for itself
	 * reads the unit's state out of this bank too, and pool_base already
	 * counts the quad the backend reserves for each sampler. */
	ctx->sec_sa_dwords = 0;
	/* A program iterating a set with nothing in the bank still gets a
	 * secondary program of one quad: with its dummy texture issue and no
	 * secondary data the core stopped, without the issue its varyings
	 * read zero (bfe5f53); the same list with a literal renders. */
	min_quad = 0;
	if (!SGX_ENV("SGX_NO_MIN_SEC")) {
		unsigned q;

		min_quad = fs && fs->attribs.nset;
		for (q = 0; !min_quad && q < ctx->nrange; q++)
			min_quad = ctx->range[q].fs &&
				   ctx->range[q].fs->attribs.nset;
	}
	if (!heap || !fs || (!fs->pool_dwords && !fs->nuniform &&
			     !fs->pool_base && !min_quad))
		return 0;
	/* One transfer for the whole block, from sa0: the uniforms the caller
	 * set, whatever the frame writes over the sampler slots, and the
	 * pool. Rounded to a quad so the descriptor's block count has a
	 * divisor - a prime dword count has none. */
	{
		unsigned nuni = fs->nuniform * 4u;
		uint32_t *heap2 = heap + SGX_FS_CONST_OFF / 4;
		const uint32_t *src = ctx->fs_const;
		unsigned ndw = ctx->fs_const_dwords;

		/* Record 0's uniforms, not whatever the caller has bound now.
		 * The frame serves record 0 and the records behind it get
		 * copies of their own, so loading this block from the current
		 * binding gave the first record the last draw's uniforms -
		 * two quads of different colours both came out the second
		 * colour, and a client that draws thousands of records left
		 * every one of them reading the final state. */
		if (ctx->nrange && ctx->fs_uni_set &&
		    ctx->range[0].fs_uni < ctx->nfs_uni_set) {
			unsigned set = ctx->range[0].fs_uni;

			if (ctx->fs_uni_set_dwords[set]) {
				src = ctx->fs_uni_set[set];
				ndw = ctx->fs_uni_set_dwords[set];
			}
		}
		if (nuni > ndw)
			nuni = ndw;
		/* Gathered, not copied: the uniforms are packed to the widths
		 * the program reads them through, so a flat quad-per-uniform
		 * write lands on whatever follows - with one scalar uniform
		 * the literal pool starts at sa1 and the copy took three
		 * registers of it, which drew the discard test's magenta as
		 * black. */
		if (nuni)
			ctx_pack_uniforms(fs, src, ndw, heap2,
					  fs->smp_base ? fs->smp_base :
					  fs->pool_base);
		n = fs->pool_base + fs->pool_dwords;
		/* And every other record's, not only the frame's. The
		 * transfer size is one per frame while each record writes its
		 * own literal pool at its own base, so a record whose pool
		 * reaches further than record 0's had the tail of it never
		 * loaded - it read whatever the bank last held.
		 * ctx_check_record_fits() counted that and nothing acted on
		 * it. Sizing to the longest costs a larger transfer for the
		 * frame and makes every record's constants arrive. */
		if (SGX_ENV("SGX_SEC_TRACE"))
			fprintf(sgx_log(), "sgx: sec pds: frame program wants "
				"%u dword(s), %u range(s) to consider\n", n,
				ctx->nrange);
		if (ctx->range && !SGX_ENV("SGX_NO_SEC_MAX")) {
			unsigned q;

			for (q = 0; q < ctx->nrange; q++) {
				const struct sgx_shader *rfs = ctx->range[q].fs;
				unsigned want;

				if (!rfs)
					continue;
				want = rfs->pool_base + rfs->pool_dwords;
				if (want > n) {
					n = want;
					if (SGX_ENV("SGX_SEC_TRACE"))
						fprintf(sgx_log(), "sgx: sec "
							"pds: record %u wants "
							"%u\n", q, want);
				}
			}
		}
		if (!n && min_quad)
			n = 4u;
		/* Rounded to a quad so the descriptor's block count has a
		 * divisor - a prime dword count has none. */
		n = (n + 3u) & ~3u;
		/* A quad is not always enough: the DMA carries at most fifteen
		 * lines of at most sixteen dwords, and 68, 76, 92 and many
		 * other multiples of four factor into no such pair - the
		 * control word could not be built, this returned 0, and the
		 * frame kept the captured bare HALT, so the program's uniforms
		 * and literal pool were never loaded and it read whatever the
		 * bank last held, silently. Every multiple of sixteen up to
		 * the 240 the encoding reaches does factor, so grow to one
		 * only when the exact size cannot be expressed - rounding
		 * every transfer up made the four-dword one the commonest
		 * programs use into a sixteen-dword one. */
		if (!sgx_hwtcl_dma_ctl(n, 0))
			n = (n + 15u) & ~15u;
		if (n > SGX_SEC_PDS_MAX_DW || n > SGX_MAX_FS_CONST_DW) {
			if (SGX_ENV("SGX_DEBUG"))
				fprintf(sgx_log(), "sgx: sec pds: %u dwords is "
					"past what one transfer describes\n", n);
			return 0;
		}
	}
	ctl = sgx_hwtcl_dma_ctl(n, 0);
	if (!ctl)
		return 0;
	ctx->sec_sa_dwords = n;
	/* A four-dword data segment, then the code. The binding's size field
	 * is EURASIA_PDS_DATASIZE, bits 31:26 in sixteen-byte units, so a data
	 * segment is a whole unit: two dwords encoded as 2 << 24 declared a
	 * size of zero with bit 25 - EURASIA_PDS_DEBUG - set, and the code was
	 * taken to start on the DMA descriptor itself. The vendor's
	 * PDSGeneratePixelShaderSAProgram() rounds this segment to sixteen
	 * bytes. Dword 0 is the source address and is a placeholder the
	 * relocation fills. */
	heap[XPSB_SEC_PDS_OFF / 4 + 0] = 0;
	heap[XPSB_SEC_PDS_OFF / 4 + 1] = ctl;
	heap[XPSB_SEC_PDS_OFF / 4 + 2] = 0;
	heap[XPSB_SEC_PDS_OFF / 4 + 3] = 0;
	heap[XPSB_SEC_PDS_OFF / 4 + 4] = SGX_PDS_DOUTD_0;
	heap[XPSB_SEC_PDS_OFF / 4 + 5] = XPSB_PDS_HALT;
	if (SGX_ENV("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: sec pds: %u dwords from sa0 (%u uniform "
			"quads, pool at sa%u, %u dwords), ctl 0x%08x, "
			"uni %g %g %g %g\n", n, fs->nuniform, fs->pool_base,
			fs->pool_dwords, ctl,
			ctx->fs_const_dwords > 0 ? *(float *)&ctx->fs_const[0] : 0.0,
			ctx->fs_const_dwords > 1 ? *(float *)&ctx->fs_const[1] : 0.0,
			ctx->fs_const_dwords > 2 ? *(float *)&ctx->fs_const[2] : 0.0,
			ctx->fs_const_dwords > 3 ? *(float *)&ctx->fs_const[3] : 0.0);
	/* The bank allocation is in blocks of 128 bytes - thirty-two registers
	 * - and has to cover what the program reads, not what the captured one
	 * did. n is a dword count, so it becomes bytes first: rounding the
	 * dword count itself gave every program under 128 dwords exactly one
	 * block, which is the thirty-two registers past which the bank was
	 * measured to corrupt run to run. */
	dms = heap + xpsb_heap_pds_dw(heap, XPSB_PDS_W_CTL);
	*dms = (*dms & ~XPSB_SA_BLOCK_MASK) |
	       ((((n * 4u + 0x7fu) >> 7) << 18) & XPSB_SA_BLOCK_MASK);
	/* The two task-size fields beside it. They used to be a division of a
	 * guessed register pool by the program's own register count, clamped
	 * to the captured 24 - two numbers with no hardware meaning, and the
	 * clamp meant the captured value survived for every shader that did
	 * not blow past the guess.
	 *
	 * They are xpsb_pds_dms_word()'s to compute, from the DDK's own
	 * arithmetic. The per-pixel cost it needs is the primary attribute
	 * footprint the iterators actually deliver, which is what
	 * xpsb_heap_set_attribs() has already put in the pixel size field -
	 * not the program's register count, which counts only the registers
	 * the code names and so misses everything a MOE repeat walks into.
	 *
	 * This is also the write that used to land on top of the one in
	 * xpsb_heap_set_attribs(): two places set the same field and the
	 * later, cruder one won. */
	{
		const char *e = SGX_ENVS("SGX_PART_COUNT");
		unsigned pixel = *dms & XPSB_DMS_PIXELSIZE_MASK;

		/* n is a dword count and the calculation wants one: the
		 * vendor hands CalculatePixelDMSInfo() its
		 * ui32USESecAttribDataSizeInDwords. Bytes here counted four
		 * secondary chunks for every real one. */
		*dms = xpsb_pds_dms_word(*dms, pixel, fs ? ctx->fs_ntemps : 0u, n);
		if (e && *e)
			*dms = (*dms & ~0x3e000000u) |
			       ((strtoul(e, NULL, 0) << 25) & 0x3e000000u);
		e = SGX_ENVS("SGX_TMP_COUNT");
		if (e && *e)
			*dms = (*dms & ~0x00030000u) |
			       (((strtoul(e, NULL, 0) - 1u) << 16) &
				0x00030000u);
	}
	return 4;
}

static int ctx_upload_pools(struct sgx_context *ctx)
{
	const struct sgx_shader *sh[2];
	unsigned i, base;
	uint32_t *dst;

	if (!ctx->bound[SGX_CTX_BO_HEAP])
		return -EINVAL;
	if (!ctx->bo[SGX_CTX_BO_HEAP].map) {
		int ret = sgx_bo_map(ctx->ws, &ctx->bo[SGX_CTX_BO_HEAP]);

		if (ret)
			return ret;
	}
	dst = ctx->bo[SGX_CTX_BO_HEAP].map;

	sh[0] = ctx->vs;
	sh[1] = ctx->fs;
	for (i = 0; i < 2; i++) {
		uint64_t end;

		if (!sh[i] || !sh[i]->pool_dwords)
			continue;
		/* The fragment program's block mirrors the secondary attribute
		 * bank: its uniforms at offset zero, the sampler state blocks
		 * after them - left alone, the frame's own PDS writes those -
		 * and the literal pool at the offset the compiler chose. The
		 * vertex stage keeps the placement it already had. */
		base = (i == 1) ? SGX_FS_CONST_OFF / 4 : sh[i]->pool_base;
		if (i == 1)
			base += sh[i]->pool_base;
		/* The vertex stage has no block of its own, so its pool_base
		 * is an sa register number and lands on the frame's own heap
		 * header - dword 0 is the render target's descriptor. The
		 * driver asks for no vertex literal pool, so this cannot
		 * happen; refuse rather than overwrite the frame silently if
		 * that ever changes. */
		else if (base * 4u < XPSB_PRI_PDS_OFF)
			return -EINVAL;
		end = (uint64_t)(base + sh[i]->pool_dwords) * 4;
		if (end > ctx->bo[SGX_CTX_BO_HEAP].size)
			return -ENOSPC;
		memcpy(dst + base, sh[i]->pool,
		       sh[i]->pool_dwords * sizeof(uint32_t));
		if (i == 1 && sh[i]->pt_phase1 && ctx->nrange)
			ctx_pt_feedback(&ctx->range[0].isp,
					&ctx->range[0].isp_bf,
					dst + base + sh[i]->pt_pool_dw);
		if (SGX_ENV("SGX_DEBUG") && i == 1) {
			unsigned q;

			fprintf(sgx_log(), "sgx: pool: %u dword(s) at sa%u:",
				sh[i]->pool_dwords, sh[i]->pool_base);
			for (q = 0; q < sh[i]->pool_dwords && q < 12; q++)
				fprintf(sgx_log(), " %08x", sh[i]->pool[q]);
			fputc('\n', sgx_log());
		}
		ctx->uploads++;
	}
	return 0;
}

/* sgxtri's apply_relocs(). A relocation names a source buffer whose GPU
 * address the value is built from and a destination buffer the dword is
 * written into; USE records go through the kernel, which owns the base
 * registers. */
#define SGX_RELOC_SHIFT_MASK	0x0000ffffu
#define SGX_RELOC_ALSHIFT_MASK	0xffff0000u
#define SGX_RELOC_ALSHIFT_SHIFT	16

static int ctx_apply_relocs(struct sgx_context *ctx,
			    const struct xpsb_reloc *rel, unsigned n,
			    const int *list, unsigned nlist, uint32_t **dstv,
			    const unsigned *dstn)
{
	unsigned i;

	for (i = 0; i < n; i++) {
		const struct xpsb_reloc *r = &rel[i];
		uint32_t val, shift, align_shift, background;
		uint32_t *dst;
		uint64_t src;

		if (r->buffer >= nlist || r->dst_buffer >= nlist)
			return -EINVAL;
		src = ctx->bo[list[r->buffer]].gpu_va;
		if (!src)
			return -EINVAL;
		if (!dstv[r->dst_buffer] || r->where >= dstn[r->dst_buffer])
			return -EINVAL;
		dst = dstv[r->dst_buffer] + r->where;
		background = r->background;

		if (r->reloc_op == XPSB_RELOC_OP_OFFSET) {
			val = (uint32_t)src + r->pre_add;
		} else if (r->reloc_op == XPSB_RELOC_OP_USE_REG ||
			   r->reloc_op == XPSB_RELOC_OP_USE_OFFSET) {
			uint32_t reg = 0, off = 0;
			int ret = sgx_use_base(ctx->ws, src + r->pre_add,
					       r->arg0, r->arg1, &reg, &off);

			if (ret)
				return ret;
			val = (r->reloc_op == XPSB_RELOC_OP_USE_REG) ? reg : off;
			/* psb_sgx.c:758-766 - a USE_OFFSET record takes its
			 * background from the dword the USE_REG record before
			 * it just wrote, not from the table. */
			if (r->reloc_op == XPSB_RELOC_OP_USE_OFFSET)
				background = *dst;
		} else {
			return -EINVAL;
		}

		shift = r->shift & SGX_RELOC_SHIFT_MASK;
		align_shift = (r->shift & SGX_RELOC_ALSHIFT_MASK) >>
			      SGX_RELOC_ALSHIFT_SHIFT;
		val = (val >> align_shift) << shift;
		*dst = (background & ~r->mask) | (val & r->mask);
	}
	return 0;
}

/* Which context object stands in for each of the captured frame's buffers.
 * The command buffer has no GPU address here - the streams are passed to the
 * kernel by the submit - so it maps to the heap, which no relocation sources
 * through it. */
static const int ctx_ta_list[XPSB_FRAME_NBUF + 1] = {
	SGX_CTX_BO_HEAP, SGX_CTX_BO_TARGET, SGX_CTX_BO_USSE,
	SGX_CTX_BO_RASTGEOM, SGX_CTX_BO_HEAP, SGX_CTX_BO_VTX,
	SGX_CTX_BO_DEPTH, SGX_CTX_BO_TEX, SGX_CTX_BO_TEX2
};

/* xpsb_raster_list is { 0, -1, 2, 1, 3, 4 }; the -1 is the X-owned
 * destination, which here is the render target. */
static const int ctx_ras_list[XPSB_RAS_LIST_LEN] = {
	SGX_CTX_BO_HEAP, SGX_CTX_BO_TARGET, SGX_CTX_BO_USSE,
	SGX_CTX_BO_TARGET, SGX_CTX_BO_RASTGEOM, SGX_CTX_BO_HEAP
};

/* Copy the template user record once per group, patch the index range into
 * each, and put the terminator after the last. The frame is generated with a
 * single user record and the relocations have just filled in its addresses, so
 * it is the template: what differs between records is the index count and
 * where the indices start, and both are in the record. */
/* The primary PDS data the pixel state names: twelve dwords at heap+0x340,
 * with unit 0's texture control, format and address at the indices
 * xpsb_pds_gen_primary() puts them at. A record after the first gets a copy so
 * that the texture it samples is its own. */
#define SGX_PDS_DATA_OFF	XPSB_PRI_PDS_OFF
/* Where this frame's primary program actually is: a list too wide for the
 * captured slot is built in the spare block, and the per-record copies have
 * to be taken from wherever it landed. */
/* Where a record's own program was built. Each record rebuilds the primary
 * PDS from its own attributes, so a record whose list needs the spare block
 * sits there while one that fits stays in the captured slot - and its copy has
 * to be taken from whichever it is. Taking the frame's base for every record
 * copied one record's data over another's program and stalled the core. */
static unsigned ctx_rec_pri_pds_off(const struct sgx_context *ctx, unsigned k)
{
	if (k < ctx->nrange && ctx->range[k].fs &&
	    !SGX_ENV("SGX_NO_PER_RECORD_ATTRIBS"))
		return xpsb_pri_pds_off(&ctx->range[k].fs->attribs);
	return ctx->pri_pds_off ? ctx->pri_pds_off : XPSB_PRI_PDS_OFF;
}

static unsigned ctx_pri_pds_off(const struct sgx_context *ctx)
{
	/* What the builder actually chose - it may lay the frame out from
	 * attributes it synthesised rather than the program's own, so this
	 * is recorded there rather than derived again here. */
	return ctx->pri_pds_off ? ctx->pri_pds_off : XPSB_PRI_PDS_OFF;
}
#define SGX_PDS_DATA_DWORDS	12u
#define SGX_PDS_COPY_OFF	(SGX_STATE_COPY_OFF + \
				 SGX_MAX_DRAWS * SGX_STATE_WINDOW)
/* Where a group after the first puts its fragment program, and the three
 * fields of the PDS data word that names it. The fields and their shifts are
 * the relocation table's, for the record at heap dword 0xd0 with pre_add
 * 0x100: the register in [3:0], then the offset twice, and each write after
 * the first takes what the one before it left as its background. */
/* Moved up from 0x10000 to leave room for the wider vertex program copies
 * below it - see SGX_HWTCL_PROG_STRIDE. The object is two megabytes and the
 * programs are packed from here, so the space this costs is not scarce. */
#define SGX_USSE_GROUP_OFF	0x20000u
/* The records' programs are packed from SGX_USSE_GROUP_OFF, each taking only
 * what it needs rounded to the sixteen bytes the USE word can name. A fixed
 * kilobyte per record held a hundred and twenty-eight instructions and refused
 * every longer program with -ENOSPC - gtk3-demo's compositing shaders are
 * longer than that, so every frame of ninety draws or more was dropped and the
 * window stayed empty. It also bounded a frame at 1984 records regardless of
 * how short the programs were. */
#define SGX_USSE_GROUP_ALIGN	16u
#define SGX_USE_REG_BG		0x180000u
#define SGX_USE_SIZE		0x8u
#define SGX_USE_DM		1u
/* The copy has to carry the code as well as the data: the descriptor names the
 * data segment and the code begins at data + 4 * size, so a copy of the data
 * alone leaves the program running whatever follows it - which faulted the
 * vertex data master at address zero. */
/* The step is the widest region a program can be built in, so a record's copy
 * never runs into the next one's; the length copied is the region the frame's
 * program actually occupies. */
#define SGX_PDS_COPY_BYTES	0x80u
/* A spare-block program is copied whole, 0x100 bytes, into the same slots */
#define SGX_PDS_COPY_STEP	(XPSB_PRI_PDS_ALT_END - XPSB_PRI_PDS_ALT > \
				 SGX_PDS_COPY_BYTES ? \
				 XPSB_PRI_PDS_ALT_END - XPSB_PRI_PDS_ALT : \
				 SGX_PDS_COPY_BYTES)

static unsigned ctx_rec_pri_pds_off(const struct sgx_context *ctx, unsigned k);

static unsigned ctx_pri_pds_bytes(const struct sgx_context *ctx, unsigned k)
{
	return ctx_rec_pri_pds_off(ctx, k) == XPSB_PRI_PDS_OFF ?
	       SGX_PDS_COPY_BYTES :
	       XPSB_PRI_PDS_ALT_END - XPSB_PRI_PDS_ALT;
}

/* The window of heap a draw's state block lives in, and where in it the record
 * points. The captured user draw's block is at 0x4560 and the ISP word it uses
 * is at 0x4520, so the window is taken from below the one to above the other. */
#define SGX_STATE_WINDOW_OFF	0x4500u
#define SGX_STATE_WINDOW	0x100u
#define SGX_STATE_IN_WINDOW	(0x4560u - SGX_STATE_WINDOW_OFF)
/* The per-record copy regions, laid out one after another from the record
 * count rather than at round offsets. Each is indexed by record, so a region
 * is SGX_MAX_DRAWS entries wide; spacing them 0x20000 apart put every one of
 * them inside the next once a frame carried more than a few hundred records,
 * and a record's state block was then overwritten by another record's
 * constants. Derived so they cannot overlap, and checked below. */
#define SGX_STATE_COPY_OFF	0x100000u	/* well past the captured heap */
/* A record with its own uniforms needs its own secondary program, because
 * that program is what names the block the uniforms are read from; its
 * binding is the first of the state block's PDS words. A record's copy of the
 * window is addressed as if it were the heap - the same dwords, one window
 * over - so the layout functions read the copy's own mask. */
#define SGX_STATE_WINDOW_HEAP(heap, off) \
	((heap) + ((off) - SGX_STATE_WINDOW_OFF) / 4u)
/* Per-record copies of the secondary program and of the uniform block it
 * reads. Four dwords of program, and one block of constants each. */
#define SGX_SEC_PDS_COPY_STEP	0x20u
/* How many records may take a constant copy in one frame. These two regions
 * are handed out in order rather than indexed by record, because only a record
 * with uniforms needs them: at one kilobyte a record the constant region alone
 * was four megabytes of the five and a half the per-record regions have, which
 * is what stopped SGX_MAX_DRAWS rising. A frame with more than this many such
 * records splits, the same as any other budget. */
#define SGX_MAX_CONST_COPIES	1024u
#define SGX_SEC_PDS_COPY_OFF	(SGX_PDS_COPY_OFF + \
				 SGX_MAX_DRAWS * SGX_PDS_COPY_STEP)
#define SGX_FS_CONST_COPY_STEP	(SGX_MAX_FS_CONST_DW * 4u)
#define SGX_FS_CONST_COPY_OFF	(SGX_SEC_PDS_COPY_OFF + \
				 SGX_MAX_CONST_COPIES * SGX_SEC_PDS_COPY_STEP)
/* The end of the last per-record region: everything the heap keeps above the
 * captured template has to fit below the object's size. */
#define SGX_COPY_REGIONS_END	(SGX_FS_CONST_COPY_OFF + \
				 SGX_MAX_CONST_COPIES * SGX_FS_CONST_COPY_STEP)
_Static_assert(SGX_HWTCL_VPDS_COPY_OFF >= SGX_COPY_REGIONS_END,
	       "the vertex PDS copies sit inside a per-record copy region");
_Static_assert(SGX_VPDS_REC_COPY_OFF >= SGX_HWTCL_VPDS_COPY_OFF +
	       SGX_HWTCL_MAX_UNI_SETS * SGX_HWTCL_VPDS_COPY_STRIDE,
	       "the per-record vertex PDS copies overlap the per-uniform ones");
_Static_assert(SGX_VPDS_REC_COPY_OFF +
	       (uint64_t)SGX_MAX_DRAWS * SGX_HWTCL_VPDS_COPY_STRIDE <= 7864320u,
	       "the per-record vertex PDS copies do not fit the heap object");
_Static_assert(SGX_HWTCL_VPDS_COPY_OFF +
	       SGX_HWTCL_MAX_UNI_SETS * SGX_HWTCL_VPDS_COPY_STRIDE <= 7864320u,
	       "the per-record copy regions do not fit the heap object");

/* The PDS data word that names a fragment program, built the way the frame's
 * relocations build it. */
static int ctx_use_word_for(struct sgx_context *ctx, uint32_t usse_off,
			    unsigned size, unsigned dm, uint32_t background,
			    uint32_t *out)
{
	uint32_t reg = 0, off = 0, w;
	int ret = sgx_use_base(ctx->ws,
			       ctx->bo[SGX_CTX_BO_USSE].gpu_va + usse_off,
			       size, dm, &reg, &off);

	if (ret)
		return ret;
	/* The word names the program by USE base register and offset:
	 * [3:0] the CR_USE_CODE_BASE register the kernel handed out, [7:4] the
	 * offset's bits 18:15 and [18:8] its bits 14:4 - one rotated 19-bit
	 * byte offset, sixteen-byte granular, inside that register's 512 KiB
	 * window. The high bits are the iterator, texture and DMA dependency
	 * flags. All three address fields are recomputed together, because
	 * they describe one address. */
	w = background;
	w = (w & ~0x0000000fu) | (reg & 0x0000000fu);
	w = (w & ~0x000000f0u) | (((off >> 0xf) << 4) & 0x000000f0u);
	w = (w & ~0x0007ff00u) | (((off >> 4) << 8) & 0x0007ff00u);
	*out = w;
	return 0;
}

static int ctx_use_word(struct sgx_context *ctx, uint32_t usse_off, uint32_t *out)
{
	return ctx_use_word_for(ctx, usse_off, SGX_USE_SIZE, SGX_USE_DM,
				SGX_USE_REG_BG, out);
}

/* The DOUTU at the state descriptor names the USE program that copies the
 * block to the MTE, and that program is the block's size: one that copies
 * fifteen hands a longer block over short. The frame's own is relocated
 * from cfg.state_use_off; a record's copy is built here, on the vertex data
 * master (the relocation's arg1), keeping the word's dependency bits. */
static int ctx_state_use_word(struct sgx_context *ctx, uint32_t *win)
{
	unsigned n = xpsb_state_dwords(win[xpsb_heap_state_base(win)]);
	uint32_t w;
	int ret;

	if (!n || n > XPSB_USSE_STATE_MAX)
		return -EINVAL;
	ret = ctx_use_word_for(ctx, xpsb_usse_state_copy_off(n),
			       xpsb_usse_state_copy_size(n), 0u,
			       win[XPSB_HEAP_STATE_USE], &w);
	if (ret)
		return ret;
	win[XPSB_HEAP_STATE_USE] = w;
	return 0;
}

/* Blending is the caller's own program with its last instruction replaced.
 *
 * The compositing shader's second instruction is the operator itself -
 * "sop2.end o0, i0, o0, zero.comp, s1a.comp, add", which is o0 = src + o0 *
 * (1 - src.alpha), reading the destination out of o0 - and its first source is
 * whatever holds the source colour. In the X frame that is i0, the modulate of
 * a source picture by a mask; here it is the register the caller's program
 * wrote its result into, so the two fit together with one word changed.
 *
 * The register sits in bits [14:7] of the low word, the same field a move's
 * source uses: assembling the instruction for r0, r1 and r16 gives 0x10000000,
 * 0x10000080 and 0x10000800, and the compiled program's final "mov.end o0, rN"
 * carries N in the same place.
 */
#define SGX_SRC_REG(w0)		(((w0) >> 7) & 0xffu)
#define SGX_SRC_FIELD(r)	(((uint32_t)(r) & 0xffu) << 7)

/* Replace the program's closing move with the blend instructions.
 *
 * sgx_blend_build() makes them from the factors, given the register the
 * caller's program wrote its result into - read out of the move - and the
 * temporaries past the program's own for what a form has to stage: the
 * constant, a pre-scaled destination, a masked result. The captured
 * premultiplied-over operator is the fallback for a state the factors could
 * not be read from. */
/* Is this the closing "mov o0, rN" - the one instruction a blend may replace?
 * Opcode group 0 with the output bank as destination and a temporary as the
 * source; the pack instructions that write o0 directly are group 0x10. */
static int sgx_insn_is_pixel_move(uint64_t insn)
{
	uint32_t w1 = (uint32_t)(insn >> 32);

	return ((w1 >> 27) & 0x1fu) == 0x05u;
}

#define SGX_INSN_END_HI		(1u << 18)
#define SGX_INSN_PRED_HI	(7u << 24)

/* Where the program writes its pixel. That is the last instruction only in a
 * straight-line program: one that can discard ends "p1 mov o0, rN" with a
 * nop.end behind it, so testing the last instruction alone refused every
 * program with more than one exit - which is every glyph alacritty draws. */
static int sgx_pixel_move_at(const struct sgx_shader *fs)
{
	unsigned last;

	if (!fs || !fs->ninsns)
		return -1;
	last = fs->ninsns - 1u;
	if (sgx_insn_is_pixel_move(fs->code[last]))
		return (int)last;
	if (last && sgx_insn_is_pixel_move(fs->code[last - 1u]))
		return (int)(last - 1u);
	return -1;
}

/* What replaces the move takes its predicate - a pixel the program discarded
 * must not be blended into the target either - and leaves ending the program
 * to the terminator, when the move had one behind it. */
static uint64_t sgx_insn_take_pred(uint64_t insn, uint64_t from, unsigned tail)
{
	uint32_t w1 = (uint32_t)(insn >> 32);

	/* Not the predicate: hi[24] is the blend's own CMOD1, so [26:24] is
	 * not a predicate field in this group and writing one destroyed the
	 * equation - every glyph came out black. Where the group keeps its
	 * predicate is not established. */
	(void)from;
	if (tail)
		w1 &= ~SGX_INSN_END_HI;
	return ((uint64_t)w1 << 32) | (insn & 0xffffffffu);
}

struct f16_bl {
	uint64_t *out;
	unsigned n, cap;
	int err;
};

static void f16_put(struct f16_bl *b, const struct usse_insn *in)
{
	struct usse_insn i = *in;

	if (b->err)
		return;
	/* An instance this primitive does not cover must not write */
	i.skipinv = 1;
	if (b->n >= b->cap)
		b->err = -ENOSPC;
	else if (usse_encode(&i, &b->out[b->n], NULL))
		b->err = -EINVAL;
	else
		b->n++;
}

static struct usse_operand f16_reg(unsigned bank, unsigned num, int neg)
{
	struct usse_operand o;

	memset(&o, 0, sizeof o);
	o.bank = (uint8_t)bank;
	o.num = (uint8_t)num;
	o.neg = (uint8_t)neg;
	return o;
}

/* dst = a * m + c */
static void f16_mad(struct f16_bl *b, unsigned dst, struct usse_operand a,
		    struct usse_operand m, struct usse_operand c)
{
	struct usse_insn in;

	memset(&in, 0, sizeof in);
	in.op = USSE_MAD;
	in.mask = 1;
	in.dst = f16_reg(USSE_TEMP, dst, 0);
	in.src[0] = a;
	in.src[1] = m;
	in.src[2] = c;
	f16_put(b, &in);
}

/* A blend factor for channel ch of a half-float pass as an operand, computed
 * into scratch when it has to be. The destination's alpha is in the second
 * plane, so only that pass can read it (dalpha). */
static int f16_factor(struct f16_bl *b, unsigned f, unsigned ch,
		      struct usse_operand s, struct usse_operand dc,
		      struct usse_operand sa, const struct usse_operand *dalpha,
		      uint32_t constant, unsigned scratch,
		      struct usse_operand *out)
{
	struct usse_operand one = f16_reg(USSE_CONST, USSE_C_ONE, 0);
	struct usse_operand x;
	unsigned inv = (f & 0x10u) != 0;
	struct usse_insn in;

	switch (f & 0xfu) {
	case 0x1:	/* ONE, or ZERO complemented */
		*out = inv ? f16_reg(USSE_CONST, USSE_C_ZERO, 0) : one;
		return 0;
	case 0x2:
		x = s;
		break;
	case 0x3:
		x = sa;
		break;
	case 0x4:
		if (!dalpha)
			return -ENOTSUP;
		x = *dalpha;
		break;
	case 0x5:
		x = dc;
		break;
	case 0x6:	/* min(As, 1 - Ad), one for alpha */
		if (inv || !dalpha)
			return -ENOTSUP;
		if (ch == 3) {
			*out = one;
			return 0;
		}
		x = *dalpha;
		x.neg = 1;
		f16_mad(b, scratch, x, one, one);
		memset(&in, 0, sizeof in);
		in.op = USSE_MIN;
		in.mask = 1;
		in.dst = f16_reg(USSE_TEMP, scratch, 0);
		in.src[1] = f16_reg(USSE_TEMP, scratch, 0);
		in.src[2] = sa;
		f16_put(b, &in);
		*out = f16_reg(USSE_TEMP, scratch, 0);
		return 0;
	case 0x7:
	case 0x8: {
		/* The blend colour, as the packed ARGB8888 the state keeps */
		static const unsigned shift[4] = { 16, 8, 0, 24 };
		unsigned c = (f & 0xfu) == 0x8 ? 3u : ch;
		float v = (float)((constant >> shift[c]) & 0xffu) / 255.0f;

		memset(&in, 0, sizeof in);
		in.op = USSE_LIMM;
		in.dst = f16_reg(USSE_TEMP, scratch, 0);
		memcpy(&in.imm, &v, 4);
		f16_put(b, &in);
		x = f16_reg(USSE_TEMP, scratch, 0);
		break;
	}
	default:
		return -ENOTSUP;
	}
	if (!inv) {
		*out = x;
		return 0;
	}
	x.neg = 1;
	f16_mad(b, scratch, x, one, one);
	*out = f16_reg(USSE_TEMP, scratch, 0);
	return 0;
}

/* The blend into one pass of a half-float target, in floats: the pair the
 * program packed into src and the pair the tile holds in o0, unpacked, each
 * channel blended as GL says with the source alpha still in src + 3, then
 * packed back and written. */
static int ctx_blend_f16(const struct sgx_blend_desc *d, uint32_t constant,
			 unsigned pass, unsigned src, unsigned tmp,
			 uint64_t *out, unsigned cap, unsigned *n,
			 unsigned *used)
{
	struct f16_bl b = { out, 0, cap, 0 };
	struct usse_operand sa = f16_reg(USSE_TEMP, src + 3u, 0);
	struct usse_operand da = f16_reg(USSE_TEMP, tmp + 3u, 0);
	struct usse_operand zero = f16_reg(USSE_CONST, USSE_C_ZERO, 0);
	struct usse_insn in;
	unsigned k;

	if (tmp + 7u > SGX_TEMP_FIELD_MAX)
		return -ENOSPC;
	/* s0 s1 at tmp, d0 d1 at tmp + 2, scratch from tmp + 4 */
	for (k = 0; k < 4; k++) {
		memset(&in, 0, sizeof in);
		in.op = USSE_UNPCKF32F16;
		in.mask = 1;
		in.bytemask = 0xF;
		in.dst = f16_reg(USSE_TEMP, tmp + k, 0);
		in.src[1] = k < 2 ? f16_reg(USSE_TEMP, src, 0) :
				    f16_reg(USSE_OUT, 0, 0);
		in.src[1].comp = (uint8_t)((k & 1u) * 2u);
		in.src[2] = in.src[1];
		f16_put(&b, &in);
	}
	for (k = 0; k < 2; k++) {
		unsigned ch = pass * 2u + k;
		struct usse_operand s = f16_reg(USSE_TEMP, tmp + k, 0);
		struct usse_operand dc = f16_reg(USSE_TEMP, tmp + 2u + k, 0);
		struct usse_operand fs, fd;
		unsigned sf = ch < 3 ? d->rgb_src : d->alpha_src;
		unsigned df = ch < 3 ? d->rgb_dst : d->alpha_dst;
		unsigned func = ch < 3 ? d->rgb_func : d->alpha_func;
		int r;

		if (!(d->mask & (1u << ch))) {
			memset(&in, 0, sizeof in);
			in.op = USSE_MOV;
			in.mask = 1;
			in.dst = s;
			in.src[1] = dc;
			f16_put(&b, &in);
			continue;
		}
		if (!d->enable)
			continue;
		if (func == 3u || func == 4u) {	/* MIN, MAX */
			memset(&in, 0, sizeof in);
			in.op = func == 3u ? USSE_MIN : USSE_MAX;
			in.mask = 1;
			in.dst = s;
			in.src[1] = s;
			in.src[2] = dc;
			f16_put(&b, &in);
			continue;
		}
		if (func > 2u)
			return -ENOTSUP;
		r = f16_factor(&b, sf, ch, s, dc, sa, pass ? &da : NULL,
			       constant, tmp + 4u, &fs);
		if (!r)
			r = f16_factor(&b, df, ch, s, dc, sa,
				       pass ? &da : NULL, constant, tmp + 5u,
				       &fd);
		if (r)
			return r;
		/* one term into scratch, the other onto it */
		if (func == 2u) {		/* REVERSE_SUBTRACT: D - S */
			f16_mad(&b, tmp + 6u, s, fs, zero);
			f16_mad(&b, tmp + k, dc, fd,
				f16_reg(USSE_TEMP, tmp + 6u, 1));
		} else {			/* ADD, SUBTRACT: S +- D */
			f16_mad(&b, tmp + 6u, dc, fd, zero);
			f16_mad(&b, tmp + k, s, fs,
				f16_reg(USSE_TEMP, tmp + 6u, func == 1u));
		}
	}
	memset(&in, 0, sizeof in);
	in.op = USSE_PCKF16F32;
	in.mask = 1;
	in.bytemask = 0xF;
	in.dst = f16_reg(USSE_TEMP, src, 0);
	in.src[1] = f16_reg(USSE_TEMP, tmp, 0);
	in.src[2] = f16_reg(USSE_TEMP, tmp + 1u, 0);
	f16_put(&b, &in);
	memset(&in, 0, sizeof in);
	in.op = USSE_MOV;
	in.mask = 1;
	in.end = 1;
	in.dst = f16_reg(USSE_OUT, 0, 0);
	in.src[1] = f16_reg(USSE_TEMP, src, 0);
	f16_put(&b, &in);
	*n = b.n;
	*used = 7u;
	return b.err;
}

static int ctx_blend_program_body(const struct sgx_shader *fs,
				  enum sgx_blend_op op,
				  const struct sgx_blend_desc *d, uint32_t constant,
				  int have_insn, uint64_t *out, unsigned cap,
				  unsigned *n, unsigned *ntemps, unsigned logicop,
				  unsigned logicop_func)
{
	struct sgx_blend_desc over;
	uint64_t ins[SGX_BLEND_MAX_INSNS];
	unsigned i, reg, tail, tmp, ln = 0, used = 0, q;
	unsigned flags = SGX_ENV("SGX_BLEND_SPLIT") ? SGX_BLEND_F_SPLIT : 0u;
	int pm, r;

	if (!have_insn && !logicop) {
		if (op != SGX_BLEND_OVER) {
			if (SGX_ENV("SGX_DEBUG"))
				fprintf(sgx_log(), "sgx: notsup: blend op %d "
					"without an insn, %u insn(s)\n",
					(int)op, fs ? fs->ninsns : 0);
			return -ENOTSUP;
		}
		/* The one named operator: over, premultiplied. */
		memset(&over, 0, sizeof over);
		over.rgb_src = over.alpha_src = 0x1;		/* ONE */
		over.rgb_dst = over.alpha_dst = 0x13;		/* INV_SRC_ALPHA */
		over.mask = 0xf;
		over.enable = 1;
		d = &over;
	}
	if (!fs || !fs->compiled || !fs->ninsns || fs->ninsns > cap)
		return -EINVAL;
	/* A state that names the second colour needs a program that wrote one.
	 * The two are settled separately - the blend state is bound and the
	 * program compiled without either knowing the other - so a mismatch is
	 * refused here rather than reading a register nothing filled. */
	if (sgx_blend_uses_src1(d) && !fs->has_src1) {
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: notsup: the blend wants a "
				"second colour and the program wrote none\n");
		return -ENOTSUP;
	}
	/* Only a program whose last instruction is the move that writes the
	 * pixel can have that move replaced.
	 *
	 * A program that computes its colour ends with two pcku8f32 packing
	 * straight into o0, and replacing only the last of them left the first
	 * writing o0 one instruction before the blend reads it - so the
	 * destination the blend was meant to read was whatever the pack had
	 * just put there, and the register the blend was aimed at was a raw
	 * float temp. That is the shape the vendor never allows: turning
	 * blending on, its first act is to stop the program writing o0.
	 * Refusing here degrades to an unblended draw, which is visibly wrong
	 * rather than quietly corrupt. */
	pm = sgx_pixel_move_at(fs);
	if (pm < 0) {
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: notsup: no pixel move: %u "
				"insn(s), last %016llx\n", fs->ninsns,
				(unsigned long long)fs->code[fs->ninsns - 1]);
		return -ENOTSUP;
	}
	tail = fs->ninsns - 1u - (unsigned)pm;
	for (i = 0; i < fs->ninsns; i++)
		out[i] = fs->code[i];
	reg = SGX_SRC_REG((uint32_t)(out[pm] & 0xffffffffu));
	tmp = fs->ntemps;

	/* The blend reads its source from a register, and the field it is
	 * given carries a number without a bank - so it is only the right
	 * register when the move it replaced took its source from a
	 * temporary. A program that hands the iterated colour straight to the
	 * pixel ends "mov o0, pa0", and the blend then read r0: whatever
	 * happened to be there, which for a passthrough program is nothing.
	 * That is a blended draw come out black.
	 *
	 * So the move is kept, aimed at a temporary one past the program's
	 * own, and the blend reads that. The caller widens the task's
	 * temporary count to cover it. */
	{
		uint32_t w0 = (uint32_t)(out[pm] & 0xffffffffu);
		uint32_t w1 = (uint32_t)(out[pm] >> 32);
		unsigned bank = ((w0 >> 30) & 3u) | (((w1 >> 17) & 1u) << 2);

		if (bank != 0u) {		/* not the temporary bank */
			if (fs->ntemps + 1u > SGX_TEMP_FIELD_MAX)
				return -ENOSPC;
			reg = fs->ntemps;
			tmp = reg + 1u;
			/* the same move, into that temporary: destination
			 * bank becomes 0 and its register number `reg` */
			w1 &= ~0x00080003u;
			/* The blend behind it ends the program now */
			w1 &= ~SGX_INSN_END_HI;
			w0 = (w0 & ~0x0fe00000u) | ((reg & 0x7fu) << 21);
			out[pm] = ((uint64_t)w1 << 32) | w0;
			if (logicop) {
				if (sgx_logicop_insn(logicop_func, reg, ins,
						     &ln))
					return -ENOTSUP;
			} else {
				r = sgx_blend_build(d, constant, reg,
						    fs->src1_reg, tmp,
						    SGX_TEMP_FIELD_MAX - tmp,
						    flags, ins,
						    SGX_BLEND_MAX_INSNS, &ln,
						    &used);
				if (r)
					return r;
			}
			if (fs->ninsns + ln > cap)
				return -ENOSPC;
			/* Behind the move, ahead of the terminator that the
			 * program's other exits reach. */
			memmove(&out[(unsigned)pm + 1u + ln],
				&out[(unsigned)pm + 1u],
				(size_t)tail * sizeof *out);
			for (q = 0; q < ln; q++)
				out[(unsigned)pm + 1u + q] =
					sgx_insn_take_pred(ins[q], out[pm],
							   tail);
			*n = fs->ninsns + ln;
			/* The registers just written are the highest the
			 * code touches, so the program needs one past them. */
			*ntemps = tmp + used;
			return 0;
		}
	}
	if (logicop) {
		/* The move that wrote the pixel is replaced: the logic op
		 * writes o0 itself, out of the register that move read. */
		if (fs->ninsns + 1u > cap ||
		    sgx_logicop_insn(logicop_func, reg, ins, &ln))
			return -ENOTSUP;
		if (fs->ninsns - 1u + ln + tail > cap)
			return -ENOTSUP;
		memmove(&out[(unsigned)pm + ln], &out[(unsigned)pm + 1u],
			(size_t)tail * sizeof *out);
		for (q = 0; q < ln; q++)
			out[(unsigned)pm + q] =
				sgx_insn_take_pred(ins[q], fs->code[pm], tail);
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: logicop %u: %u insn(s) from "
				"reg %u, first %016llx\n", logicop_func, ln,
				reg, (unsigned long long)out[pm]);
		*n = fs->ninsns - 1u + ln;
		*ntemps = fs->ntemps;
		return 0;
	}
	r = fs->f16_key ?
	    ctx_blend_f16(d, constant, fs->f16_key - 1u, reg, tmp, ins,
			  SGX_BLEND_MAX_INSNS, &ln, &used) :
	    sgx_blend_build(d, constant, reg, fs->src1_reg, tmp,
			    SGX_TEMP_FIELD_MAX - tmp,
			    flags, ins, SGX_BLEND_MAX_INSNS, &ln, &used);
	if (r)
		return r;
	if (fs->ninsns - 1u + ln > cap)
		return -ENOSPC;
	/* A program that can discard ends on a *predicated* move, and the blend
	 * cannot take that predicate: hi[24] is its own CMOD1, so this group
	 * keeps no predicate where every other one does.
	 *
	 * Three ways were measured. Replacing the move outright blends the
	 * fragments the shader discarded. Aiming the blend at a temporary
	 * fails because SOP2 reads its own destination as the "dst" its
	 * factors select, so it reads an uninitialised register. Saving o0 and
	 * putting it back for the discarded fragments fails too - o0 is not
	 * readable as a source, so the restore wrote a constant over every
	 * discarded fragment, which erased alacritty's glyphs the moment its
	 * background pass started discarding as it should.
	 *
	 * What is left is to leave the blend unpredicated and make it a no-op
	 * for the fragments that did not survive: with a source of zero, a
	 * destination factor of ONE, 1 - src or 1 - src.a is one, and the
	 * pixel keeps what it found. So the source is zeroed under the inverse
	 * predicate, and a blend whose destination factor is anything else is
	 * refused rather than drawn wrongly. Only a single SOP2 is analysed
	 * that way; a list (a constant, a mask) is refused. */
	if (tail && ((uint32_t)(fs->code[pm] >> 32) >> 24 & 7u)) {
		static const unsigned char inv[5] = { 0, 5, 6, 0, 0 };
		unsigned pred = (uint32_t)(fs->code[pm] >> 32) >> 24 & 7u;
		uint32_t hi = (uint32_t)(ins[0] >> 32), lo = (uint32_t)ins[0];
		unsigned csel2 = (hi >> 3) & 7u, asel2 = (hi >> 9) & 3u;
		uint32_t w0, w1;

		if (ln != 1u || ((hi >> 27) & 0x1fu) != 0x10u)
			return -ENOTSUP;
		if (pred > 2u || !inv[pred])
			return -ENOTSUP;	/* no inverse for p2 and p3 */
		/* The zeroed source is operand 1 below; under the swap it
		 * is operand 2 and the factor test is the other field's. */
		if (SGX_BLEND_LO_SWAPPED(lo))
			return -ENOTSUP;
		if (!(hi & (1u << 15)) ||	/* CMOD2, the invert */
		    (csel2 != 0u && csel2 != 1u && csel2 != 3u) ||
		    !(hi & (1u << 2)) ||	/* AMOD2 */
		    (asel2 != 0u && asel2 != 1u))
			return -ENOTSUP;
		if (fs->ninsns + 1u > cap)
			return -ENOSPC;
		memmove(&out[(unsigned)pm + 1u], &out[pm],
			(size_t)(tail + 1u) * sizeof *out);

		/* !P mov rS, c48 - the zero this part keeps in the constant
		 * bank, bank 4 register 48. */
		w0 = (uint32_t)(fs->code[pm] & 0xffffffffu);
		w1 = (uint32_t)(fs->code[pm] >> 32);
		w1 &= ~(0x00080003u | SGX_INSN_PRED_HI | SGX_INSN_END_HI);
		w1 |= 0x00020000u;		/* source bank bit 2 */
		w1 |= (uint32_t)inv[pred] << 24;
		w0 = (w0 & ~0x0fe00000u) | ((reg & 0x7fu) << 21);
		w0 = (w0 & ~0x00007f80u & ~0xc0000000u) | SGX_SRC_FIELD(48u);
		out[pm] = ((uint64_t)w1 << 32) | w0;

		/* and the blend, in the move's place, writing o0 */
		out[(unsigned)pm + 1u] =
			sgx_insn_take_pred(ins[0], fs->code[pm], 1u);
		*n = fs->ninsns + 1u;
		*ntemps = fs->ntemps;
		return 0;
	}
	/* The list in the move's place; the last of it ends the program
	 * unless the terminator behind the move does. */
	memmove(&out[(unsigned)pm + ln], &out[(unsigned)pm + 1u],
		(size_t)tail * sizeof *out);
	for (q = 0; q < ln; q++)
		out[(unsigned)pm + q] =
			sgx_insn_take_pred(ins[q], fs->code[pm], tail);
	*n = fs->ninsns - 1u + ln;
	/* The blend reads the register the move already read, plus whatever
	 * the list staged past the program's own temporaries. */
	*ntemps = tmp + used;
	return 0;
}

/* A program whose closing move was folded into the instruction before it is
 * handed over unfolded: that instruction as compiled, then the move. */
static int ctx_blend_program(const struct sgx_shader *fs, enum sgx_blend_op op,
			     const struct sgx_blend_desc *d, uint32_t constant,
			     int have_insn, uint64_t *out, unsigned cap,
			     unsigned *n, unsigned *ntemps, unsigned logicop,
			     unsigned logicop_func)
{
	struct sgx_shader unf;
	struct usse_insn mv;
	uint64_t *code;
	int r;

	if (!fs || !fs->end_fold || !fs->ninsns ||
	    sgx_insn_is_pixel_move(fs->code[fs->ninsns - 1u]))
		return ctx_blend_program_body(fs, op, d, constant, have_insn,
					      out, cap, n, ntemps, logicop,
					      logicop_func);
	code = malloc((fs->ninsns + 1u) * sizeof *code);
	if (!code)
		return -ENOMEM;
	memcpy(code, fs->code, fs->ninsns * sizeof *code);
	code[fs->ninsns - 1u] = fs->end_fold_word;
	memset(&mv, 0, sizeof mv);
	mv.op = USSE_MOV;
	mv.mask = 1;
	mv.skipinv = 1;
	mv.end = 1;
	mv.dst.bank = USSE_OUT;
	mv.src[1].bank = USSE_TEMP;
	mv.src[1].num = (uint8_t)fs->end_fold_reg;
	if (usse_encode(&mv, &code[fs->ninsns], NULL)) {
		free(code);
		return -EINVAL;
	}
	unf = *fs;
	unf.code = code;
	unf.ninsns = fs->ninsns + 1u;
	/* the fold dropped the output register from the count */
	if (unf.ntemps < fs->end_fold_reg + 1u)
		unf.ntemps = fs->end_fold_reg + 1u;
	r = ctx_blend_program_body(&unf, op, d, constant, have_insn, out, cap,
				   n, ntemps, logicop, logicop_func);
	free(code);
	return r;
}

/* Put one group's fragment program in the slot it will be named at. */
static int ctx_put_program(struct sgx_context *ctx, unsigned k, uint32_t off,
			   unsigned *ntemps, uint32_t *bytes)
{
	uint32_t *slot;
	unsigned i;

	{
		/* Heap rather than stack, for the same reason as above. */
		uint64_t *code = NULL;
		const uint64_t *src = ctx->range[k].fs ? ctx->range[k].fs->code : NULL;
		unsigned n = ctx->range[k].fs ? ctx->range[k].fs->ninsns : 0;
		unsigned nt = ctx->range[k].fs ? ctx->range[k].fs->ntemps : 0;
		uint32_t need;
		int rc = 0;

		/* Gated on whether the record blends, not on whether its
		 * factors happened to match a named operator. sgx_blend_insn()
		 * builds the instruction for any ordinary factor pair, and
		 * testing the enum threw all of those away - SRC_ALPHA with
		 * ONE_MINUS_SRC_ALPHA, the commonest blend in GL, was simply
		 * drawn unblended. */
		if (ctx->range[k].blended) {
			if (!n)
				return -EINVAL;
			code = malloc((size_t)(n + 1u + SGX_BLEND_MAX_INSNS) *
				      sizeof *code);
			if (!code)
				return -ENOMEM;
			rc = ctx_blend_program(ctx->range[k].fs,
					       ctx->range[k].blend,
					       &ctx->range[k].blend_desc,
					       ctx->range[k].blend_const,
					       ctx->range[k].blend_insn,
					       code, n + 1u + SGX_BLEND_MAX_INSNS,
					       &n, &nt,
					       ctx->range[k].logicop,
					       ctx->range[k].logicop_func);
			if (rc) {
				/* Only one operator is built this way so far.
				 * An operator that is not draws unblended -
				 * wrong, and visibly so - rather than failing
				 * the frame, which would drop the geometry
				 * entirely and show nothing at all. */
				free(code);
				code = NULL;
				n = ctx->range[k].fs->ninsns;
				nt = ctx->range[k].fs->ntemps;
				src = ctx->range[k].fs->code;
				if (SGX_ENV("SGX_DEBUG"))
					fprintf(sgx_log(), "sgx: blend operator %d "
						"is not built; drawing "
						"unblended\n",
						(int)ctx->range[k].blend);
			} else {
				src = code;
			}
		}
		if (!src || !n) {
			free(code);
			return -EINVAL;
		}
		/* Only now is the length known: a blend appends an
		 * instruction, and an operator that will not build falls back
		 * to the caller's own program. */
		need = ((uint32_t)n * 8u + SGX_USSE_GROUP_ALIGN - 1u) &
		       ~(SGX_USSE_GROUP_ALIGN - 1u);
		if (off + need > ctx->bo[SGX_CTX_BO_USSE].size) {
			free(code);
			return -ENOSPC;
		}
		slot = (uint32_t *)((char *)ctx->bo[SGX_CTX_BO_USSE].map + off);
		memset(slot, 0, need);
		for (i = 0; i < n; i++) {
			slot[i * 2]     = (uint32_t)(src[i] & 0xffffffffu);
			slot[i * 2 + 1] = (uint32_t)(src[i] >> 32);
		}
		/* What the code written into the slot references, not the
		 * program's count with one added for a blend that may not
		 * have appended anything. */
		*ntemps = nt;
		*bytes = need;
		free(code);
	}
	return 0;
}

/* Whether the bound fragment program samples for itself, so its sampler
 * descriptors live in the constant block behind its uniforms. */
/* A program that samples for itself keeps its sampler descriptors in the
 * constant block behind its uniforms; one fed by the iterator has none. */
static int fs_samples(const struct sgx_shader *fs)
{
	return fs && !fs->tex_preiterated;
}

/* Whether record k's program fits the two things the frame decided for it.
 *
 * ctx_sec_pds() sizes one transfer from record 0's program and every record
 * copies that program verbatim; the same word carries the USE partition
 * split, sized from record 0's register demand. Both are silent when they are
 * too small: the first leaves the top of the bank holding whatever the last
 * program left there, the second gives a task less of the register file than
 * its program names. Counted rather than printed per record, because a frame
 * carries hundreds. */
static unsigned nfit_said;

/* Where a record's own program expects the frame to have put its attributes,
 * against where the frame actually put them. The iterator is configured once
 * per frame from record 0's program, while each record's code was compiled
 * against its own - so a record whose program lays its issues out differently
 * reads its colour, or a coordinate set, at the wrong register. */
static int ctx_record_bases_differ(const struct sgx_shader *fs,
				   const struct sgx_shader *r0,
				   unsigned *mine, unsigned *frames)
{
	unsigned c0 = 0, c1 = 0, sb0[XPSB_NSET_MAX], sb1[XPSB_NSET_MAX];
	unsigned tb0[XPSB_MAX_TEX], tb1[XPSB_MAX_TEX], q;

	if (!fs || !r0 || fs == r0)
		return 0;
	memset(sb0, 0, sizeof sb0); memset(sb1, 0, sizeof sb1);
	memset(tb0, 0, sizeof tb0); memset(tb1, 0, sizeof tb1);
	xpsb_attrib_bases(&fs->attribs, &c0, sb0, tb0);
	xpsb_attrib_bases(&r0->attribs, &c1, sb1, tb1);
	*mine = c0;
	*frames = c1;
	if (fs->attribs.colour && r0->attribs.colour && c0 != c1)
		return 1;
	for (q = 0; q < fs->attribs.nset && q < XPSB_NSET_MAX; q++)
		if (q < r0->attribs.nset && sb0[q] != sb1[q]) {
			*mine = sb0[q];
			*frames = sb1[q];
			return 1;
		}
	return 0;
}

static void ctx_check_record_fits(const struct sgx_context *ctx, unsigned k,
				  unsigned *nsa, unsigned *nsplit)
{
	const struct sgx_shader *fs = ctx->range[k].fs ? ctx->range[k].fs :
							 ctx->fs;
	const uint32_t *heap = ctx->bo[SGX_CTX_BO_HEAP].map;
	unsigned split, want;

	if (!fs)
		return;
	/* Zero included: a frame whose first program has no constants keeps
	 * the captured bare HALT, and then no record's constants are loaded
	 * at all. */
	if (fs->pool_base + fs->pool_dwords > ctx->sec_sa_dwords)
		(*nsa)++;
	if (!heap)
		return;
	split = (heap[xpsb_heap_pds_dw(heap, XPSB_PDS_W_CTL)] >> 25) & 0x1fu;
	want = fs->ntemps + fs->nprimattr;
	if (split && want && want > SGX_USE_REG_POOL / split)
		(*nsplit)++;
}

/* The two words ATST8 hands the ISP with a punch-through pixel's visibility,
 * the depth and stencil test to apply to it - validate.c:3836-3868, the
 * non-AUTO_COEFF branch - packed from the record's own ISP words A and C.
 * The alpha compare is ALWAYS: the test is the program's discard. */
static void ctx_pt_feedback(const struct sgx_isp_set *ff,
			    const struct sgx_isp_set *bf, uint32_t out[2])
{
	uint32_t a = ff->a, c = ff->c;
	uint32_t cc = (a & SGX_ISP_2SIDED) ? bf->c : c;

	out[0] = ((c >> 8) & 0xffu) << 24 | (a & 0xffu) << 16 |
		 ((c >> 25) & 7u) << 13 | ((c >> 22) & 7u) << 10 |
		 ((c >> 19) & 7u) << 7 | ((c >> 16) & 7u) << 4 |
		 ((a >> 20) & 1u) << 3 | ((a >> 22) & 7u);
	out[1] = (c & 0xffu) << 16 | 7u << 13 |
		 ((cc >> 25) & 7u) << 9 | ((cc >> 22) & 7u) << 6 |
		 ((cc >> 19) & 7u) << 3 | ((cc >> 16) & 7u);
}

/* Sets the iterator hands the program as values. The frame's own block
 * delivers only the first of several: every later one reads NaN, whatever the
 * record carries and whichever vertex path wrote it, while the same frame
 * through a record's own copy is correct. The cause is not found, so such a
 * frame takes that path. */
static unsigned ctx_iterated_sets(const struct xpsb_attribs *a)
{
	unsigned q, n = 0;

	for (q = 0; q < a->nset; q++)
		if (a->set[q].iterated)
			n++;
	return n;
}

/* Give every texture issue of a program a mapped address and a descriptor.
 *
 * Described as well as addressed. A mapped address alone left the issue's own
 * control words naming whatever extent the data was built with, and the fetch
 * then ran off the end of this object: the cache faulted at 0x82555000, more
 * than a megabyte past a buffer of 256 KiB, on every glmark2 terrain frame. A
 * 32x1 texture fits inside whatever is mapped and nothing reads the texel.
 * The frame's own block needs it as much as a record's copy: its unit words
 * live in the data the attribute builder clears, so a rebuild handed the
 * dummy issue of a textureless program a descriptor of zeros, and the fetch
 * behind the last iterated set left that set NaN. only_empty spares issues a
 * bound unit already describes. */
static void ctx_describe_tex_issues(uint32_t *d, const struct xpsb_attribs *a,
				    int only_empty)
{
	unsigned char iof[XPSB_MAX_TEX];
	unsigned ni = 0, nu, u;
	struct sgx_sampler_state dst;
	struct sgx_sampler_view dv;
	uint32_t dw0 = 0, dw1 = 0;
	int dok;

	memset(&dv, 0, sizeof dv);
	memset(&dst, 0, sizeof dst);
	dv.gpu_va = (uint32_t)sgx_ctx_va[SGX_CTX_BO_TEX];
	dv.width = 32u;
	dv.height = 1u;
	dv.stride = 32u * 4u;
	dv.format = SGX_FMT_A8R8G8B8;
	dv.nlevels = 1;
	dok = sgx_sampler_words(&dv, &dst, &dw0, &dw1) == SGX_SAMPLER_OK;
	nu = a ? xpsb_attrib_issues(a, &ni, iof) : 0;
	for (u = 0; u < nu && u < XPSB_MAX_TEX; u++) {
		unsigned ds = (unsigned)iof[u];

		if (only_empty && d[xpsb_texctl_dw_at(0, ds)])
			continue;
		if (!only_empty || !d[xpsb_texaddr_dw_at(0, ds)])
			d[xpsb_texaddr_dw_at(0, ds)] =
				(uint32_t)sgx_ctx_va[SGX_CTX_BO_TEX];
		if (!dok || SGX_ENV("SGX_NO_DUMMY_DESC"))
			continue;
		d[xpsb_texctl_dw_at(0, ds)] = dw0;
		d[xpsb_texstate_dw_at(0, ds)] = dw1;
	}
}

/* Whether a record's textures are still the ones bound: the one-record
 * shortcut describes them from the views bound at the flush, and a view
 * rebound since the draw - the same object at the next mip level, as a chain
 * generated level by level binds it - is not what the record sampled. */
static int ctx_range_tex_current(const struct sgx_context *ctx,
				 const struct sgx_ctx_range *r)
{
	unsigned u;

	for (u = 0; u < SGX_MAX_TEX_UNITS; u++) {
		uint32_t w0 = 0, w1 = 0;

		if (!r->tex[u].bound)
			continue;
		if (!(ctx->view_bound & (1u << u)) ||
		    sgx_sampler_words(&ctx->views[u], &ctx->samplers[u],
				      &w0, &w1) != SGX_SAMPLER_OK ||
		    w0 != r->tex[u].w0 || w1 != r->tex[u].w1 ||
		    sgx_sampler_view_base(&ctx->views[u], &ctx->samplers[u]) !=
		    r->tex[u].va)
			return 0;
	}
	return 1;
}

static int ctx_emit_draw_records(struct sgx_context *ctx)
{
	uint32_t pri_mir[XPSB_PRI_PDS_ALT_END / 4 - XPSB_PRI_PDS_ALT / 4];
	unsigned pri_mir_off = ~0u, pri_mir_len = 0;
	uint32_t win_mir[SGX_STATE_WINDOW / 4];
	int win_mir_ok = 0;
	/* What the template held when the mirrors were taken */
	struct xpsb_attribs mir_attribs;
	unsigned mir_width = 0;
	int mir_attribs_ok = 0;

	uint32_t *v = ctx->bo[SGX_CTX_BO_VTX].map;
	unsigned first = 0u;
	unsigned at = XPSB_USER_DRAW - first;	/* the template's index */
	uint32_t tmpl[XPSB_DRAW_STRIDE], term[XPSB_DRAW_STRIDE];
	uint32_t swin[SGX_STATE_WINDOW / 4u];
	uint32_t ssec[SGX_SEC_PDS_COPY_STEP / 4u];
	uint32_t scon[SGX_FS_CONST_COPY_STEP / 4u];
	uint32_t idx_base;
	uint32_t usse_next;
	unsigned k, nrec = 0;
	unsigned nsa_short = 0, nsplit_short = 0, nbase_off = 0;
	unsigned base_mine = 0, base_frame = 0, bm = 0, bf = 0;
	int bdiff;
	int only, upto, skip;

	/* One record still needs writing when it is bound to a copy of the
	 * vertex PDS program rather than to the frame's own. */
	if (!v || !ctx->nrange)
		return 0;
	/* Dword 4 of the user record is the DDK's index list word 2, and
	 * [26:25] of it is the vertex data master's own flat-shade selector.
	 * It has to name the corner the record's MTE shade model does - the
	 * vendor writes the two from one model
	 * (opengles1/validate.c:5013-5025) - and it stayed at the template's
	 * VERTEX0 for every draw this driver has ever made. Written on the
	 * frame's own record here so the single-record shortcut below carries
	 * it as well as the per-record path. */
	{
		uint32_t *iw = (uint32_t *)((char *)v + ctx->draw_cmd_off) + 2;

		*iw = xpsb_vdm_idx_word(*iw,
			sgx_raster_flat_corner(ctx->range[0].cull));
	}
	/* One record can still need the treatment: the frame's own state block
	 * names its texture through the captured relocation, which points at
	 * the context's own buffer. A record whose texture is somewhere else
	 * has to carry its own copy or it samples that empty buffer - which
	 * is a black texture, with everything else about the draw correct. */
	if (SGX_ENV("SGX_DEBUG"))
		fprintf(sgx_log(),
			"sgx: records: nrange %u, hwtcl %d, nlimm %u, tex %d va 0x%x/0x%x, tex1 %d va 0x%x/0x%x\n",
			ctx->nrange, ctx->hwtcl,
			ctx->vs ? ctx->vs->nlimm : 0,
			ctx->nrange ? ctx->range[0].tex[0].bound : 0,
			ctx->nrange ? ctx->range[0].tex[0].va : 0,
			(uint32_t)ctx->bo[SGX_CTX_BO_TEX].gpu_va,
			ctx->nrange ? ctx->range[0].tex[1].bound : 0,
			ctx->nrange ? ctx->range[0].tex[1].va : 0,
			(uint32_t)ctx->bo[SGX_CTX_BO_TEX2].gpu_va);
	/* SGX_FORCE_PER_RECORD takes the per-record path even when the frame
	 * could serve the one record itself, which separates that path from
	 * the addressing change that normally selects it. */
	/* And only when this record actually samples the textures the frame's
	 * template was built around. A texture stays bound after the draw that
	 * used it, so a solid record following a textured one has a unit bound
	 * at the frame's own address while sampling nothing - the va check
	 * above passes, but the template's state block and primary PDS still
	 * describe the textured draw, and the shortcut hands the solid record
	 * that state. That is twm's menu: three records paint it, then its
	 * border alone in the next frame takes the shortcut and runs the
	 * fill's state over its own geometry, half the pixmap in the wrong
	 * colour. When a texture is bound but the record's program reads no
	 * sampled set, take the per-record path, which rebuilds both. */
	if (!SGX_ENV("SGX_FORCE_PER_RECORD") &&
	    ctx->nrange < 2 && !(ctx->hwtcl && ctx->vs && ctx->vs->nlimm) &&
	    !(ctx->nrange && ctx->range[0].tex[0].bound &&
	      ctx->range[0].tex[0].va != (uint32_t)ctx->bo[SGX_CTX_BO_TEX].gpu_va) &&
	    !(ctx->nrange && ctx->range[0].tex[1].bound &&
	      ctx->range[0].tex[1].va != (uint32_t)ctx->bo[SGX_CTX_BO_TEX2].gpu_va) &&
	    !(ctx->nrange && ctx->range[0].fs &&
	      ctx->range[0].fs->attribs.nset == 0 &&
	      (ctx->range[0].tex[0].bound || ctx->range[0].tex[1].bound)) &&
	    !(ctx->nrange && ctx->range[0].fs &&
	      ctx_iterated_sets(&ctx->range[0].fs->attribs) > 1) &&
	    !(ctx->nrange && !ctx_range_tex_current(ctx, &ctx->range[0])))
		return 0;		/* the frame already holds the one */
	if ((ctx_ta_prefix(ctx) + (at + ctx->nrange + 1) * XPSB_DRAW_STRIDE) * 4 >
	    XPSB_VTX_OFF)
		return -ENOSPC;

	v += ctx_ta_prefix(ctx);
	/* Record zero keeps the frame's own state block, so its uniforms are
	 * the frame's block - which ctx_refresh_fs_constants() has been
	 * overwriting with whatever was bound last. Put the set this record
	 * actually opened with back, or the first record of a frame renders
	 * with the last draw's values. */
	{
		uint32_t *heap = ctx->bo[SGX_CTX_BO_HEAP].map;
		unsigned set = ctx->range[0].fs_uni;

		const struct sgx_shader *r0 = ctx->range[0].fs ?
					      ctx->range[0].fs : ctx->fs;
		unsigned nu = ctx->fs_uni_set_dwords ?
			      ctx->fs_uni_set_dwords[set] : 0;

		/* Bounded like ctx_refresh_fs_constants() bounds its own copy.
		 * Unbounded, a set wider than the program's uniforms wrote
		 * over the sampler descriptors that sit behind them, and a
		 * record reading the frame's block sampled at the float it
		 * found there - the render faulted at 0x3f800000 with the
		 * texture cache as the requestor. */
		if (r0 && nu > r0->pool_base)
			nu = r0->pool_base;
		if (r0 && !r0->tex_preiterated) {
			unsigned lim = fs_smp_base(r0, ctx_smp_units(ctx, r0));

			if (nu > lim)
				nu = lim;
		}
		if (heap && ctx->fs_uni_set && set < ctx->nfs_uni_set && nu &&
		    SGX_FS_CONST_OFF + nu * 4u <=
		    ctx->bo[SGX_CTX_BO_HEAP].size)
			ctx_pack_uniforms(r0, ctx->fs_uni_set[set],
					  ctx->fs_uni_set_dwords[set],
					  heap + SGX_FS_CONST_OFF / 4, nu);
		/* And the descriptors back, in case the copy reached them. */
		if (heap && r0 && !r0->tex_preiterated)
			ctx_write_sampler_slots(ctx, r0,
						ctx->nrange ? &ctx->range[0] :
							      NULL,
						heap + SGX_FS_CONST_OFF / 4,
						SGX_FS_CONST_OFF);
	}
	memcpy(tmpl, v + at * XPSB_DRAW_STRIDE, sizeof tmpl);
	memcpy(term, v + (at + 1) * XPSB_DRAW_STRIDE, sizeof term);
	/* A runaway stream stops the core rather than failing the frame, so a
	 * terminator that is not one refuses the frame instead. */
	if (term[2] != XPSB_DRAW_TERM_CMD)
		return -EINVAL;
	idx_base = tmpl[3];
	usse_next = SGX_USSE_GROUP_OFF;
	upto = -1;
	skip = -1;

	/* SGX_ONLY_RECORD=n emits just that one record of the frame. A record
	 * that renders alone but not beside another says the defect is in
	 * carrying several primitive blocks, not in the record itself. */
	{
		const char *e = SGX_ENVS("SGX_ONLY_RECORD");

		only = (e && *e) ? (int)strtol(e, NULL, 0) : -1;
		/* SGX_MAX_RECORD=n keeps records 0..n, so a defect that needs
		 * several records together can be bisected where SGX_ONLY_-
		 * RECORD, which keeps one, shows nothing. */
		e = SGX_ENVS("SGX_MAX_RECORD");
		upto = (e && *e) ? (int)strtol(e, NULL, 0) : -1;
		/* And SGX_SKIP_RECORD=n drops just that one, which is what
		 * bisects a defect that only appears once several records are
		 * drawn together. */
		e = SGX_ENVS("SGX_SKIP_RECORD");
		skip = (e && *e) ? (int)strtol(e, NULL, 0) : -1;
	}
	/* Every record copies the frame's state window. Reading it out of the
	 * heap once leaves the per-record copy a write: the heap is
	 * write-combined, and reads from it are uncached. */
	memcpy(swin, (const char *)ctx->bo[SGX_CTX_BO_HEAP].map +
	       SGX_STATE_WINDOW_OFF, SGX_STATE_WINDOW);
	memcpy(ssec, (const char *)ctx->bo[SGX_CTX_BO_HEAP].map +
	       XPSB_SEC_PDS_OFF, SGX_SEC_PDS_COPY_STEP);
	memcpy(scon, (const char *)ctx->bo[SGX_CTX_BO_HEAP].map +
	       SGX_FS_CONST_OFF, SGX_FS_CONST_COPY_STEP);

	for (k = 0; k < ctx->nrange; k++) {
		uint32_t *r = v + (at + nrec) * XPSB_DRAW_STRIDE;
		/* Dwords in this record's own primary PDS program, when it
		 * carries one rather than the frame's. */
		unsigned rec_pri_dwords = 0;

		if (upto >= 0 && (int)k > upto)
			continue;
		if (skip >= 0 && (int)k == skip)
			continue;
		if (only >= 0 && (int)k != only)
			continue;
		nrec++;
		/* Two of the fields a record copies are built once per frame
		 * from record 0's program: the secondary program's transfer
		 * size and the USE partition split. A record whose own
		 * program reaches further than either gets no diagnostic
		 * otherwise - its constants come from whatever the bank held,
		 * or its task cannot fit its share of the register file. */
		ctx_check_record_fits(ctx, k, &nsa_short, &nsplit_short);
		bdiff = ctx_record_bases_differ(ctx->range[k].fs,
						sgx_frame_fs(ctx), &bm, &bf);
		memcpy(r, tmpl, sizeof tmpl);
		r[2] = sgx_ctx_draw_cmd_for(ctx, ctx->range[k].objtype,
					     ctx->range[k].count);
		r[3] = idx_base + ctx->range[k].first * 2u;
		/* Word 6 counts the vertex record in four-dword granules. The
		 * template carries the count the frame was built with, which
		 * is fixed before any fragment program is bound, while the
		 * record's real width is settled at flush - so a program
		 * whose attributes widened the record left every draw
		 * describing the narrower one. */
		r[6] = XPSB_DRAW_KIND(((ctx->range[k].vtx_floats ?
					ctx->range[k].vtx_floats :
					ctx->vtx_floats) + 3u) / 4u);
		/* And this record's own corner, which a frame of several
		 * rasterizer states does not share. */
		r[XPSB_DRAW_IDX_WORD] = xpsb_vdm_idx_word(
			tmpl[XPSB_DRAW_IDX_WORD],
			sgx_raster_flat_corner(ctx->range[k].cull));

		/* SGX_VTX_COPY0 binds every record, the first included, to a
		 * copy of the vertex PDS program rather than to the frame's
		 * own. On a frame with one record that is the narrowest test
		 * of whether a copy runs at all. */
		/* SGX_NO_VPDS_COPY leaves the record on the frame's own vertex
		 * PDS program, which tells a defect in the per-record copy
		 * from one in the uniforms it was made to carry. */
		/* Its own copy, and with it its own vertex width: the fetch's
		 * DMA control and byte stride are that program's data, so
		 * records of different widths no longer have to be separate
		 * frames. Under hardware transform the copy also carries the
		 * uniform set's execution address, which is why it is keyed
		 * by record and not by either one alone. */
		if (!SGX_ENV("SGX_NO_VPDS_COPY")) {
			uint32_t *heap = ctx->bo[SGX_CTX_BO_HEAP].map;
			uint64_t end = (uint64_t)SGX_VPDS_REC_COPY_OFF +
				(uint64_t)(k + 1) * SGX_HWTCL_VPDS_COPY_STRIDE;
			uint32_t exe = 0;
			int has_exe = 0;

			if (!heap || end > ctx->bo[SGX_CTX_BO_HEAP].size)
				return -EINVAL;
			/* Named the way the frame's own vertex DOUTU is
			 * relocated: the vertex data master's code base. */
			if (ctx->range[k].vpds_prog) {
				int ret = ctx_use_word_for(ctx,
					sgx_hwtcl_prog_off(ctx->range[k].uni),
					SGX_HWTCL_PROG_STRIDE, 0u, 0u, &exe);

				if (ret)
					return ret;
				has_exe = 1;
			} else if (ctx->range[k].vtx_floats &&
				   ctx->range[k].vtx_floats <=
				   XPSB_USSE_VTXCOPY_MAX) {
				/* the pass-through program of its own width */
				int ret = ctx_use_word_for(ctx,
					xpsb_usse_vtx_copy_off(
						ctx->range[k].vtx_floats),
					XPSB_USSE_VTXCOPY_SLOT, 0u, 0u, &exe);

				if (ret)
					return ret;
				has_exe = 1;
			}
			r[5] = sgx_vpds_rec_copy(heap,
						 ctx->bo[SGX_CTX_BO_HEAP].gpu_va,
						 k, ctx->range[k].vtx_floats,
						 has_exe ? &exe : NULL);
		}

		/* Every record gets a copy of the state block, so that what it
		 * says about itself is its own. The block is copied whole,
		 * window and all, and the record points at the same place
		 * inside the copy that it pointed at inside the original.
		 *
		 * The first record used to keep the frame's own block, and
		 * that block names its texture through the captured frame's
		 * relocation - which is why every texture had to be moved to
		 * one fixed address and the frame ended whenever a draw
		 * wanted a different one. The vendor has no such address:
		 * each record's PDS data carries the texture's own base, and
		 * a scene holds as many textures as the parameter heap has
		 * room for (gl-re/textures.md, work on the PDS primary
		 * program). Giving record zero the same copy as the rest is
		 * what lets us do the same. */
		{
			uint32_t *heap = ctx->bo[SGX_CTX_BO_HEAP].map;
			uint32_t off = SGX_STATE_COPY_OFF + k * SGX_STATE_WINDOW;
			uint64_t va = ctx->bo[SGX_CTX_BO_HEAP].gpu_va;
			uint32_t *win;

			if (!heap || off + SGX_STATE_WINDOW >
			    ctx->bo[SGX_CTX_BO_HEAP].size)
				return -ENOSPC;
			/* This record's own attribute configuration, put in
			 * place before the window and the PDS data below are
			 * copied out of it. The frame installs one, from
			 * whatever program happened to be bound when it was
			 * flushed - so a record whose program describes its
			 * varyings differently read registers the iterator
			 * never filled, which is a draw that renders flat.
			 * The group-14 word, the group-10 width and the
			 * primary program's pointer all live in the window,
			 * so each record can carry its own.
			 *
			 * The record width does not: it is three fields
			 * outside the window and one frame names one width,
			 * which is what set_record_width puts back. Draws
			 * that need different widths are kept out of one
			 * frame by the stride check in sgx_draw(). */
			if (SGX_ENV("SGX_DEBUG") && !ctx->range[k].fs)
				fprintf(sgx_log(), "sgx: record %u: no program, "
					"so it keeps the frame's attribs\n", k);
			if (ctx->range[k].fs &&
			    !SGX_ENV("SGX_NO_PER_RECORD_ATTRIBS")) {
				unsigned dw = 0;

				if (!xpsb_heap_set_attribs(heap,
						&ctx->range[k].fs->attribs,
						&dw)) {
					rec_pri_dwords = dw;
					/* The record's width, not the
					 * frame's: group 10 is written into
					 * the template and copied into this
					 * record's own window below, and the
					 * fetch's DMA control and stride ride
					 * in the record's vertex PDS copy,
					 * which sgx_vpds_rec_copy() already
					 * patches with range[k].vtx_floats. */
					unsigned rw = ctx->range[k].vtx_floats ?
						ctx->range[k].vtx_floats :
						ctx->vtx_floats;

					xpsb_heap_set_record_width(heap, rw, 0);
					/* Both calls rewrite the template, so a
					 * record that changed it drops the mirrors. */
					if (!mir_attribs_ok || mir_width != rw ||
					    memcmp(&mir_attribs,
						   &ctx->range[k].fs->attribs,
						   sizeof mir_attribs)) {
						mir_attribs =
							ctx->range[k].fs->attribs;
						mir_width = rw;
						mir_attribs_ok = 1;
						win_mir_ok = 0;
						pri_mir_off = ~0u;
					}
					if (SGX_ENV("SGX_DEBUG"))
						fprintf(sgx_log(), "sgx: record "
							"%u: own attribs, %u "
							"set(s), pri %u dw\n",
							k, ctx->range[k].fs->
							attribs.nset, dw);
				} else if (SGX_ENV("SGX_DEBUG"))
					fprintf(sgx_log(), "sgx: record %u: "
						"%u set(s) REFUSED\n", k,
						ctx->range[k].fs->attribs.nset);
			}
			/* Only a record left on the frame's iterators reads
			 * them; one with its own program is laid out for it */
			if (bdiff && !rec_pri_dwords && !nbase_off++) {
				base_mine = bm;
				base_frame = bf;
			}
			/* The frame's window is the same 256 bytes for every
			 * record, and the heap is write-combining: reading it
			 * back is uncached, and this read it once per record.
			 * Taken once into cached memory instead, and again
			 * whenever a record's own attribs rewrote the template. */
			if (!win_mir_ok) {
				memcpy(win_mir, (const char *)heap +
				       SGX_STATE_WINDOW_OFF,
				       SGX_STATE_WINDOW);
				win_mir_ok = 1;
			}
			memcpy((char *)heap + off, win_mir, SGX_STATE_WINDOW);
			/* This record's own ISP words, laid out in the copy -
			 * which may move its block, so the copy's descriptor
			 * is pointed at the block afterwards rather than
			 * inheriting the original's. */
			{
				struct sgx_isp_set ff, bf;
				int ret;

				win = SGX_STATE_WINDOW_HEAP(heap, off);
				/* Group 8 is the record's: the draw module
				 * already applied the viewport and hands over
				 * window coordinates, so a frame holding both
				 * kinds cannot answer for both at once. */
				ctx_mte_viewport_into(ctx, win,
						      ctx->range[k].hwtcl);
				ctx_isp_for_record(ctx, k, &ff, &bf);
				ret = xpsb_heap_set_isp(win, &ff.a, &bf.a);
				if (ret)
					return ret;
				/* And its own cull word, per record like the
				 * ISP words. */
				if (!SGX_ENV("SGX_NO_CULL")) {
					ret = xpsb_heap_state_set(win,
						XPSB_STATE_CULL,
						ctx->range[k].cull_on,
						&ctx->range[k].cull);
					if (ret)
						return ret;
				}
				win[XPSB_HEAP_STATE_DESC] =
					(uint32_t)(va + off - SGX_STATE_WINDOW_OFF +
						   xpsb_heap_state_base(win) * 4u);
				ret = ctx_state_use_word(ctx, win);
				if (ret)
					return ret;
				/* The state task's primary attributes, word 1
				 * [7:0] in blocks of four: the template's four
				 * covered the captured fifteen and no more. */
				r[1] = (r[1] & ~0xffu) |
				       (xpsb_heap_state_regs(win) & 0xffu);
				if (SGX_ENV("SGX_DEBUG"))
					fprintf(sgx_log(), "sgx: record %u: state "
						"block at %04x (heap +0x%x), mask "
						"%08x, %u dwords, desc %08x ctl "
						"%08x, doutu %08x, regs %u, cull %08x/%d\n", k,
						xpsb_heap_state_base(win),
						off - SGX_STATE_WINDOW_OFF +
						xpsb_heap_state_base(win) * 4u,
						win[xpsb_heap_state_base(win)],
						xpsb_state_dwords(
							win[xpsb_heap_state_base(win)]),
						win[XPSB_HEAP_STATE_DESC],
						win[XPSB_HEAP_STATE_DESC + 1],
						win[XPSB_HEAP_STATE_USE],
						r[1] & 0xffu, ctx->range[k].cull,
						ctx->range[k].cull_on);
			}

			/* And its own copy of the PDS data, so the texture the
			 * unit samples and the program it runs are this
			 * record's rather than the frame's. */
			{
				uint32_t pds = SGX_PDS_COPY_OFF +
					       k * SGX_PDS_COPY_STEP;
				uint32_t *d = (uint32_t *)((char *)heap + pds);
				uint32_t *w;
				unsigned t;

				if (pds + SGX_PDS_COPY_STEP >
				    ctx->bo[SGX_CTX_BO_HEAP].size)
					return -ENOSPC;
				{
					unsigned so = ctx_rec_pri_pds_off(ctx, k);
					unsigned sl = ctx_pri_pds_bytes(ctx, k);

					/* The block is read out of the heap,
					 * which is write-combining, so the
					 * read is uncached - and it ran once
					 * per record. A frame has at most two
					 * of these blocks, so each is taken
					 * once into cached memory and every
					 * record copies from there. */
					if (sl <= sizeof pri_mir) {
						if (so != pri_mir_off ||
						    sl != pri_mir_len) {
							memcpy(pri_mir,
							       (char *)heap + so,
							       sl);
							pri_mir_off = so;
							pri_mir_len = sl;
						}
						memcpy(d, pri_mir, sl);
					} else {
						memcpy(d, (char *)heap + so, sl);
					}
				}
				/* Every unit the record samples, rather than
				 * unit 0 and then unit 1 spelled out again:
				 * the PDS data carries a descriptor triple per
				 * issue, and which dwords a unit's triple
				 * lands on comes from the record's own
				 * program. Two units was never a hardware
				 * limit - the part has eight and the vendor
				 * compiler fills a format record for each -
				 * and every place that named the second one
				 * by hand was a place the third had to be
				 * added to. */
				/* Every texture issue of the record's own
				 * program gets a mapped address before the
				 * bound units overwrite theirs: the copy was
				 * taken before the frame's relocations ran, so
				 * an issue no unit patches - the dummy a
				 * textureless program carries so the pixel
				 * pipeline batches - would fetch the captured
				 * placeholder, which is unmapped, and the
				 * render faulted on it with the cache as the
				 * requestor. The context's own texture is
				 * always bound and nothing reads the texel. */
				ctx_describe_tex_issues(d, ctx->range[k].fs ?
					&ctx->range[k].fs->attribs : NULL, 0);
				for (t = 0; t < SGX_MAX_TEX_UNITS; t++) {
					unsigned ds;

					if (!ctx->range[k].tex[t].bound)
						continue;
					ds = ctx_tex_ds_fs(ctx->range[k].fs,
							   t);
					if (ds == SGX_TEX_NO_DS)
						continue;
					d[xpsb_texctl_dw_at(0, ds)] =
						ctx->range[k].tex[t].w0;
					d[xpsb_texstate_dw_at(0, ds)] =
						ctx->range[k].tex[t].w1;
					d[xpsb_texaddr_dw_at(0, ds)] =
						ctx->range[k].tex[t].va;
					/* SGX_TEX1_ADDR points the second unit
					 * at an address of the caller's
					 * choosing. A fetch that never runs
					 * cannot fault, so an unmapped address
					 * there tells a second DOUTT that
					 * executes and loses its texel from one
					 * that never executes at all. */
					if (t == 1) {
						const char *e =
						  SGX_ENVS("SGX_TEX1_ADDR");

						if (e && *e)
							d[ds] =
							  (uint32_t)strtoul(e,
								NULL, 0);
					}
				}
				if (SGX_ENV("SGX_DUMP_PDS")) {
					const uint32_t *fr = (const uint32_t *)
						((const char *)heap +
						 ctx_rec_pri_pds_off(ctx, k));
					unsigned z;

					/* The frame's own program beside the
					 * record's copy of it: on this path the
					 * record runs the copy, so anything
					 * that differs beyond the patched
					 * address is a divergence. */
					fprintf(sgx_log(), "sgx: pds frame :");
					for (z = 0; z < 32; z++)
						fprintf(sgx_log(), " %s%08x",
							z % 4 ? "" : "| ",
							fr[z]);
					fprintf(sgx_log(), "\n");
				}
				if (SGX_ENV("SGX_DUMP_PDS")) {
					unsigned q;

					fprintf(sgx_log(), "sgx: pds data k=%u:", k);
					for (q = 0; q < 32; q++)
						fprintf(sgx_log(), " %s%08x",
							q % 4 ? "" : "| ",
							d[q]);
					fprintf(sgx_log(), " (want tex va %08x)\n",
						ctx->range[k].tex[0].va);
				}
				/* Whatever the record ends up naming, a zero
				 * here is the address the texture cache reads
				 * when the core stops. Say which record it
				 * was rather than leaving the fault report to
				 * name only the address. */
				if (SGX_ENV("SGX_CHECK_TEX") &&
				    ctx_tex_ds_fs(ctx->range[k].fs, 0) !=
				    SGX_TEX_NO_DS &&
				    !d[xpsb_texaddr_dw_at(0,
				       ctx_tex_ds_fs(ctx->range[k].fs, 0))])
					fprintf(sgx_log(),
						"sgx: record %u: zero texture address (has_tex %d, tex_va %08x, nviews %u)\n",
						k, ctx->range[k].tex[0].bound,
						ctx->range[k].tex[0].va,
						ctx->nviews);
				/* The second unit's slots sit two dwords past
				 * the first's, which is measured rather than
				 * assumed: with both units bound the frame's
				 * PDS data reads
				 *   ds0 | .. .. 03fe0000 6c09f04f |
				 *       | 43fe0000 6009f04f .. .. |
				 *   ds1 | .. .. 82400000 .. |
				 *       | 83a00000 .. .. .. |
				 * so unit 0 is {2,3,10} and unit 1 {4,5,12},
				 * the two addresses being the units' own.
				 * Patched only when the frame does not already
				 * name it, which keeps the common path exactly
				 * as it was. */
				/* Whenever the record has one, not only when it
				 * differs from the frame's: the frame is no
				 * longer where this program's texture state
				 * comes from. Each record builds its own
				 * primary program now, out of heap state that
				 * is zero for unit 1 - so skipping the patch
				 * left the unit sampling an all-zero
				 * descriptor, which reads back black. Unit 0
				 * is patched unconditionally, which is why it
				 * was the one that worked. */
				if (SGX_ENV("SGX_DEBUG") &&
				    ctx->range[k].fs &&
				    ctx->range[k].fs->attribs.nset > 2)
					fprintf(sgx_log(), "sgx: record %u: 3-set, "
						"has_tex %d has_tex1 %d t1 %u "
						"va1 0x%x\n", k,
						ctx->range[k].tex[0].bound,
						ctx->range[k].tex[1].bound,
						ctx_tex_ds_fs(ctx->range[k].fs,
							      1),
						ctx->range[k].tex[1].va);
				{
					uint32_t uo = usse_next;
					uint32_t uw = 0, ub = 0;
					unsigned nt = 0, tf;
					const struct sgx_shader *pfs =
						ctx->range[k].fs;
					int r2;

					/* A program runs inside the DOUTU's code
					 * base and 32 KiB page, both phases of a
					 * punch-through one too: one straddling
					 * the page ran on into the page's start. */
					if (pfs && !SGX_ENVS("SGX_CODE_STRADDLE")) {
						uint32_t need = (pfs->ninsns +
							SGX_BLEND_MAX_INSNS + 4u) * 8u;
						uint32_t u0 = 0, u1 = 0;

						r2 = ctx_use_word(ctx, uo, &u0);
						if (!r2)
							r2 = ctx_use_word(ctx,
								uo + need, &u1);
						if (r2)
							return r2;
						if ((u0 & 0xffu) != (u1 & 0xffu))
							uo += 0x8000u -
							      (((u0 >> 8) &
								0x7ffu) << 4);
					}
					r2 = ctx_put_program(ctx, k, uo, &nt,
							     &ub);
					if (r2)
						return r2;
					usse_next = uo + ub;
					r2 = ctx_use_word(ctx, uo, &uw);
					if (r2)
						return r2;
					d[0] = uw;
					/* Phase 1, which runs for the pixels
					 * the ISP kept after the feedback: the
					 * program's own pair-aligned tail. */
					if (pfs && pfs->pt_phase1) {
						uint32_t p1 = uo +
							pfs->pt_phase1 * 8u;
						uint32_t uw1 = 0;

						r2 = ctx_use_word(ctx, p1, &uw1);
						if (r2)
							return r2;
						if ((uw1 & 0xffu) != (uw & 0xffu))
							return -ENOSPC;
						d[1] = (d[1] & ~XPSB_DOUTU1_EXE1) |
						       ((uw1 >> 8) & 0x7ffu) << 1 |
						       1u;
						sgx_ctx_dbg("record %u: punch-"
							    "through phase 1 at "
							    "usse +0x%x, doutu "
							    "%08x %08x\n", k, p1,
							    d[0], d[1]);
					}
					/* The count spans two dwords, the low
					 * five bits here and the rest in
					 * ds0[8]; masking it to this one
					 * wrapped a program needing 32 to
					 * none at all. */
					if (!sgx_temp_ok(nt))
						return -ENOSPC;
					/* The task sizes beside the record's
					 * pixel size follow its own registers,
					 * blend included: computed for another
					 * program a record costing more asked
					 * for tasks that cannot be allocated,
					 * and one with a blend's temporaries
					 * unaccounted shared them between
					 * pixels. */
					if (ctx->sec_sa_dwords &&
					    !SGX_ENVS("SGX_PART_COUNT") &&
					    !SGX_ENVS("SGX_TMP_COUNT")) {
						uint32_t *w = SGX_STATE_WINDOW_HEAP(
							(uint32_t *)ctx->bo[
							SGX_CTX_BO_HEAP].map,
							SGX_STATE_COPY_OFF + k *
							SGX_STATE_WINDOW);
						uint32_t *dms = w +
							xpsb_heap_pds_dw(w,
								XPSB_PDS_W_CTL);

						*dms = xpsb_pds_dms_word(*dms,
							*dms &
							XPSB_DMS_PIXELSIZE_MASK,
							nt, ctx->sec_sa_dwords);
					}
					tf = sgx_temp_field(nt);
					d[1] = (d[1] & ~0xf8000000u) |
					       (tf << 27);
					d[8] = (d[8] & ~0x3fu) |
					       sgx_temp_field_hi(nt);
				}

				/* The copy is what this record's texture unit
				 * reads, so a zero address here is the render
				 * reading address zero - the fault the frame's
				 * own check cannot see, because it looks at
				 * the frame's data and bounds itself by the
				 * views the caller bound. */
				if (SGX_ENV("SGX_DEBUG")) {
					unsigned uq;

					for (uq = 0; uq < SGX_MAX_TEX_UNITS;
					     uq++) {
						unsigned tq = ctx_tex_ds_fs(
							ctx->range[k].fs, uq);

						if (tq == SGX_TEX_NO_DS ||
						    d[xpsb_texaddr_dw_at(0, tq)])
							continue;
						fprintf(sgx_log(), "sgx: record "
							"%u unit %u: zero "
							"texture address "
							"(has_tex %d/%d, ds %u, "
							"preiter %d)\n", k, uq,
							ctx->range[k].tex[0].bound,
							ctx->range[k].tex[1].bound,
							tq, ctx->range[k].fs ?
							(int)ctx->range[k].fs->tex_preiterated
							: -1);
					}
				}
				if (SGX_ENV("SGX_DUMP_PDS")) {
					unsigned q0 = ctx_tex_ds_fs(
						ctx->range[k].fs, 0);
					unsigned q1 = ctx_tex_ds_fs(
						ctx->range[k].fs, 1);

					if (q0 == SGX_TEX_NO_DS)
						q0 = 0;
					if (q1 == SGX_TEX_NO_DS)
						q1 = 0;

					fprintf(sgx_log(), "sgx: pds after k=%u: "
						"u0 ctl %08x fmt %08x addr "
						"%08x | u1 ctl %08x fmt %08x "
						"addr %08x (has_tex %d/%d)\n",
						k,
						d[xpsb_texctl_dw_at(0, q0)],
						d[xpsb_texstate_dw_at(0, q0)],
						d[xpsb_texaddr_dw_at(0, q0)],
						d[xpsb_texctl_dw_at(0, q1)],
						d[xpsb_texstate_dw_at(0, q1)],
						d[xpsb_texaddr_dw_at(0, q1)],
						ctx->range[k].tex[0].bound,
						ctx->range[k].tex[1].bound);
				}
				w = win + xpsb_heap_pds_dw(win, XPSB_PDS_W_PRI);
				*w = (*w & 0xff000000u) |
				     (uint32_t)(((va + pds) >> 4) & 0x00ffffffu);
				/* And its size, which the frame's program set
				 * and this record's own may not share: an
				 * issue list of a different length runs short
				 * or runs on. */
				if (rec_pri_dwords)
					*w = (*w & 0x00ffffffu) |
					     ((rec_pri_dwords & 0xffu) << 24);
				if (SGX_ENV("SGX_PDS_WROTE")) {
					unsigned q;

					fprintf(sgx_log(), "sgx: record %u pds:",
						k);
					for (q = 0; q < 24; q++)
						fprintf(sgx_log(), "%s %08x",
							q % 8 ? "" : " |", d[q]);
					fprintf(sgx_log(), "\n");
				}
			}

			/* And its own uniforms. The secondary program names
			 * the block it reads from in its first data dword, so
			 * a record that renders with different uniforms needs
			 * a copy of both. Sharing one block made every record
			 * of a frame render with the values the last draw
			 * happened to leave. */
			/* Only for a record that has fragment uniforms at all.
			 * A program with none - gears computes its colour in
			 * the vertex stage and passes it as a varying - must
			 * keep the frame's own secondary program: repointing
			 * it at a copy naming an empty block cost two of the
			 * three gears. */
			/* A literal pool counts as much as a uniform does. The
			 * pool shares the block the secondary program loads,
			 * so a record left on the frame's program never gets
			 * its constants - it reads whatever the bank last
			 * held. glmark2's ideas logo is exactly that: its
			 * colour is the literal vec4(0.5,0.4,0.7,1) in
			 * ideas-logo.frag and nothing else, its uniform is
			 * unused and optimised away, and it rendered white.
			 * Cutting the shader down to that one constant showed
			 * it plainly - softpipe drew 128,102,178 and this
			 * driver drew 255,255,255 - while the same shader
			 * offscreen, in a frame of its own, was right. */
			{
			const struct sgx_shader *rfs0 = ctx->range[k].fs ?
							ctx->range[k].fs :
							ctx->fs;
			unsigned uni_dw = (ctx->range[k].fs_uni <
					   ctx->nfs_uni_set && ctx->fs_uni_set) ?
					  ctx->fs_uni_set_dwords[ctx->range[k].fs_uni] : 0u;

			if ((uni_dw || (rfs0 && rfs0->pool_dwords)) &&
			    !SGX_ENV("SGX_NO_PER_RECORD_UNI")) {
				unsigned set = ctx->range[k].fs_uni;
				/* The record's own program. The frame's is a
				 * different one with a different uniform count
				 * and its own sampling mode, and a frame of
				 * ninety draws holds many. */
				const struct sgx_shader *rfs = rfs0;
				/* Taken in order, not by record number: most
				 * records have no uniforms and reserving a
				 * kilobyte for each of them is what kept
				 * SGX_MAX_DRAWS at 4096. */
				unsigned ci = ctx->nconst_copy;
				uint32_t cb = SGX_FS_CONST_COPY_OFF +
					      ci * SGX_FS_CONST_COPY_STEP;
				uint32_t sp = SGX_SEC_PDS_COPY_OFF +
					      ci * SGX_SEC_PDS_COPY_STEP;

				if (ci >= SGX_MAX_CONST_COPIES) {
					sgx_ctx_dbg("record %u wants the "
						    "%uth constant copy and "
						    "the frame holds %u\n",
						    k, ci + 1u,
						    SGX_MAX_CONST_COPIES);
					return -ENOSPC;
				}
				ctx->nconst_copy++;
				uint32_t *d, *ws;

				if (cb + SGX_FS_CONST_COPY_STEP >
				    ctx->bo[SGX_CTX_BO_HEAP].size ||
				    sp + SGX_SEC_PDS_COPY_STEP >
				    ctx->bo[SGX_CTX_BO_HEAP].size)
					return -ENOSPC;
				/* The whole block first, then this record's
				 * uniforms over the front of it. Copying only
				 * the uniforms left the rest of the block -
				 * the sampler slots and the literal pool -
				 * zero, so a program that had both a uniform
				 * and a constant read its constants as zero
				 * and drew black. */
				memcpy((char *)heap + cb, scon,
				       SGX_FS_CONST_COPY_STEP);
				if (uni_dw) {
					unsigned nu = uni_dw;

					/* The same bound ctx_refresh_fs_constants()
					 * applies to the frame's block: a program
					 * that samples for itself keeps its
					 * sampler descriptors right behind its
					 * uniforms, and for one declaring none
					 * they start at dword zero - which this
					 * copy wrote the caller's constants over,
					 * so the sample read constant data. */
					/* Bounded by the record's own program,
					 * the same two bounds the frame's
					 * block gets: the pool sits behind the
					 * uniforms and the sampler slots
					 * behind those, and this copy is read
					 * with that program's offsets. */
					if (nu > rfs->pool_base)
						nu = rfs->pool_base;
					if (fs_samples(rfs)) {
						unsigned lim = fs_smp_base(rfs,
							ctx_smp_units(ctx, rfs));

						if (nu > lim)
							nu = lim;
					}
					if (nu)
						ctx_pack_uniforms(rfs,
							ctx->fs_uni_set[set],
							ctx->fs_uni_set_dwords[set],
							(uint32_t *)((char *)
							 heap + cb), nu);
				}
				/* And its own literal pool, where its own
				 * program put it. The block above is a copy of
				 * the frame's, which ctx_upload_pools() laid
				 * out for the frame's program - that program's
				 * pool at that program's pool_base. A record
				 * whose program chose a different base read
				 * its constants from wherever the frame's
				 * layout happens to have something, and one
				 * frame carries programs with bases 3, 7 and
				 * 16. Laid out by the record's own program,
				 * which is the same rule the frame's block
				 * follows rather than a second one.
				 *
				 * Skipped, not refused, when the pool would
				 * run past the block: failing here drops the
				 * whole frame, and a frame that renders with
				 * one record's constants stale beats no frame
				 * at all. Said once so it is not invisible. */
				if (rfs->pool_dwords) {
					unsigned pend = rfs->pool_base +
							rfs->pool_dwords;

					if (pend * 4u <= SGX_FS_CONST_COPY_STEP) {
						memcpy((uint32_t *)((char *)
						       heap + cb) +
						       rfs->pool_base,
						       rfs->pool,
						       rfs->pool_dwords *
						       sizeof(uint32_t));
						if (rfs->pt_phase1)
							ctx_pt_feedback(
							  &ctx->range[k].isp,
							  &ctx->range[k].isp_bf,
							  (uint32_t *)((char *)
							  heap + cb) +
							  rfs->pool_base +
							  rfs->pt_pool_dw);
					}
					else if (nfit_said++ < 16u)
						fprintf(sgx_log(), "sgx: record "
							"%u: its literal pool "
							"ends at dword %u, "
							"past the %u its block "
							"holds - it reads the "
							"frame's constants\n",
							k, pend,
							(unsigned)(SGX_FS_CONST_COPY_STEP / 4u));
				}
				/* The copy carries the frame's layout, so its
				 * sampler slots sit behind the frame program's
				 * uniforms. A record running a different
				 * program reads them behind its own, where
				 * that layout has constants - the texture
				 * address came out as the float 1.0 and the
				 * sample faulted on it. Written after the
				 * uniforms, which may cover the same dwords. */
				if (fs_samples(rfs))
					ctx_write_sampler_slots(ctx, rfs,
						&ctx->range[k],
						(uint32_t *)((char *)heap + cb),
						cb);
				d = (uint32_t *)((char *)heap + sp);
				memcpy(d, ssec, SGX_SEC_PDS_COPY_STEP);
				/* The relocation writes this dword as a plain
				 * heap address, so the copy is built the same
				 * way rather than shifted. */
				d[0] = (uint32_t)(va + cb);
				/* The size field comes from what ctx_sec_pds()
				 * laid out, not from the block being copied:
				 * these copies are made before the frame's
				 * relocations run, so the descriptor still
				 * holds the captured template - which names a
				 * secondary program of size zero. Preserving
				 * that gave every copied record a zero-length
				 * secondary program, so its uniforms were
				 * never fetched and two of the three gears
				 * stopped rendering. */
				ws = win + xpsb_heap_pds_dw(win, XPSB_PDS_W_SEC);
				*ws = ((ctx->sec_pds_dwords & 0xffu) << 24) |
				      (uint32_t)(((va + sp) >> 4) & 0x00ffffffu);
				if (SGX_ENV("SGX_DEBUG")) {
					const uint32_t *rb =
						(const uint32_t *)
						((const char *)heap + cb);

					/* Read the copy back rather than the
					 * array it came from: that tells a
					 * copy holding the wrong values from
					 * one the hardware never reads. */
					fprintf(sgx_log(), "sgx: record %u: uni "
						"set %u, %u dword(s), first "
						"%08x, sec pds at 0x%x size "
						"%u, block at 0x%x holds "
						"%08x %08x %08x %08x, "
						"smp slot %08x %08x %08x, "
						"frame slot %08x %08x %08x, "
						"nuniform %u, preiter %u, "
						"secpds[0] %08x\n", k, set,
						uni_dw,
						uni_dw ?
						ctx->fs_uni_set[set][0] : 0u,
						sp,
						ctx->sec_pds_dwords, cb,
						rb[0], rb[1], rb[2], rb[3],
						rb[4u * rfs->nuniform + 0],
						rb[4u * rfs->nuniform + 1],
						rb[4u * rfs->nuniform + 2],
						((const uint32_t *)((const char *)heap +
						 SGX_FS_CONST_OFF))[4u * rfs->nuniform + 0],
						((const uint32_t *)((const char *)heap +
						 SGX_FS_CONST_OFF))[4u * rfs->nuniform + 1],
						((const uint32_t *)((const char *)heap +
						 SGX_FS_CONST_OFF))[4u * rfs->nuniform + 2],
						rfs->nuniform,
						rfs->tex_preiterated,
						d[0]);
					{
						const uint32_t *fo = (const uint32_t *)
							((const char *)heap +
							 XPSB_SEC_PDS_OFF);
						unsigned z;

						/* The frame's secondary program
						 * beside the record's copy: the
						 * copy is what loads this
						 * record's sa bank. */
						fprintf(sgx_log(), "sgx: sec frame:");
						for (z = 0; z < 8; z++)
							fprintf(sgx_log(), " %08x", fo[z]);
						fprintf(sgx_log(), "\nsgx: sec copy :");
						for (z = 0; z < 8; z++)
							fprintf(sgx_log(), " %08x", d[z]);
						fprintf(sgx_log(), "\n");
					}
				}
			} else if (SGX_ENV("SGX_DEBUG")) {
				fprintf(sgx_log(), "sgx: record %u: no uniforms "
					"of its own (set %u of %u, %u dword(s))"
					"\n", k, ctx->range[k].fs_uni,
					ctx->nfs_uni_set,
					ctx->range[k].fs_uni < ctx->nfs_uni_set &&
					ctx->fs_uni_set_dwords ?
					ctx->fs_uni_set_dwords[ctx->range[k].fs_uni] : 0);
			}
			}
			if (SGX_ENV("SGX_DUMP_STATEBLK") && k < 8) {
				const uint32_t *o = (const uint32_t *)
					((const char *)heap +
					 SGX_STATE_WINDOW_OFF);
				const uint32_t *c = (const uint32_t *)
					((const char *)heap + off);
				unsigned q;

				/* The copy against what it was copied from:
				 * the two paths differ only in which of these
				 * the record points at. */
				fprintf(sgx_log(), "sgx: state orig k=%u:", k);
				for (q = 0; q < 24; q++)
					fprintf(sgx_log(), " %08x", o[q]);
				fprintf(sgx_log(), "\nsgx: state copy k=%u:", k);
				for (q = 0; q < 24; q++)
					fprintf(sgx_log(), " %08x", c[q]);
				fprintf(sgx_log(), "\n");
			}
			r[0] = (tmpl[0] & ~0x0fffffffu) |
			       (uint32_t)(((va + off + SGX_STATE_IN_WINDOW) >> 4) &
					  0x0fffffffu);
		}
	}
	/* Rate limited: the condition holds for every frame of a client that
	 * meets it, and this is a diagnostic, not a log. */
	if (nbase_off && nfit_said++ < 16u)
		fprintf(sgx_log(), "sgx: frame: %u of %u record(s) run a program "
			"whose attribute bases differ from the frame's - reg "
			"%u against %u\n", nbase_off, ctx->nrange, base_mine,
			base_frame);
	if ((nsa_short || nsplit_short) && nfit_said++ < 16u)
		fprintf(sgx_log(), "sgx: frame: %u of %u record(s) reach past the "
			"%u sa dword(s) the frame's secondary program loads, "
			"%u past its register split - those draws render with "
			"the bank's leftovers\n", nsa_short, ctx->nrange,
			ctx->sec_sa_dwords, nsplit_short);
	memcpy(v + (at + nrec) * XPSB_DRAW_STRIDE, term, sizeof term);
	ctx->ndraw = at + nrec + 1;
	/* The stream as the tiler will read it: the captured prefix, our
	 * records, then the terminator. A record the hardware is never told
	 * about looks exactly like one that rasterised nothing. */
	if (SGX_ENV("SGX_DUMP_RECORDS")) {
		unsigned r, q;

		fprintf(sgx_log(), "sgx: records: prefix %u, at %u, nrange %u, "
			"ndraw %u, cmd_off %u\n", ctx_ta_prefix(ctx), at,
			ctx->nrange, ctx->ndraw, ctx->draw_cmd_off);
		for (r = 0; r < ctx->ndraw; r++) {
			fprintf(sgx_log(), "sgx:   draw %u:", r);
			for (q = 0; q < XPSB_DRAW_STRIDE; q++)
				fprintf(sgx_log(), " %08x",
					v[r * XPSB_DRAW_STRIDE + q]);
			fprintf(sgx_log(), "\n");
		}
	}
	return 0;
}

/* The vertex program and the uniforms it reads. The program goes where the
 * retargeted USE records point; the uniforms into the hole the vertex PDS
 * DMAs from. A caller whose vertex shader did not compile still gets a frame:
 * the built-in transform runs in its place, which is what the frame was built
 * with. */
static int ctx_upload_vs(struct sgx_context *ctx)
{
	uint32_t *heap = ctx->bo[SGX_CTX_BO_HEAP].map;
	uint32_t *use = ctx->bo[SGX_CTX_BO_USSE].map;
	int ret;

	if (!heap || !use)
		return -EINVAL;
	if (SGX_ENV("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: upload vs: hwtcl %d, vs %p compiled %d, "
			"fixed %d, nlimm %u, const %u\n", ctx->hwtcl,
			(const void *)ctx->vs, ctx->vs ? ctx->vs->compiled : 0,
			ctx->vs_fixed, ctx->vs ? ctx->vs->nlimm : 0,
			ctx->vs_const_dwords);
	/* SGX_NO_VS_UPLOAD leaves the frame's built-in transform in place, to
	 * tell a compiled program the frame runs from one it only stores. */
	static int novs = -1;

	if (novs < 0)
		novs = SGX_ENVS("SGX_NO_VS_UPLOAD") != NULL;
	if (novs) {
		/* Neither program is written, so the USSE object keeps
		 * whatever the frame put there. */
	} else if (!ctx->vs_fixed && ctx->vs && ctx->vs->compiled &&
	    ctx->vs != sgx_passthrough_vs()) {
		ret = sgx_hwtcl_set_program(use, ctx->bo[SGX_CTX_BO_USSE].size,
					    ctx->vs->code, ctx->vs->ninsns);
		if (ret) {
			if (SGX_ENV("SGX_DEBUG"))
				fprintf(sgx_log(), "sgx: upload vs: the program "
					"(%u insn) would not fit: %d\n",
					ctx->vs->ninsns, ret);
			return ret;
		}
		ret = sgx_hwtcl_set_temps(heap, ctx->vs->ntemps);
		if (ret) {
			if (SGX_ENV("SGX_DEBUG"))
				fprintf(sgx_log(), "sgx: upload vs: %u temp(s) "
					"refused: %d\n", ctx->vs->ntemps, ret);
			return ret;
		}
		/* One copy of the program per uniform set the frame asked
		 * for, each with those values compiled into it. The records
		 * are pointed at their own copy in ctx_emit_draw_records(). */
		if (ctx->vs->nlimm) {
			unsigned k, nset = ctx->nuni_set ? ctx->nuni_set : 1;

			/* One copy of the program per uniform set the frame
			 * asked for, each with those values compiled in, and
			 * each record bound to its own through a copy of the
			 * vertex PDS program. */
			for (k = 0; k < nset; k++) {
				unsigned off = sgx_hwtcl_prog_off(k);
				const float *v = ctx->nuni_set ?
						 ctx->uni_set[k] : ctx->vs_const;
				unsigned n = ctx->nuni_set ?
					     ctx->uni_set_dwords[k] :
					     ctx->vs_const_dwords;

				ret = sgx_hwtcl_set_program_at(
					use, ctx->bo[SGX_CTX_BO_USSE].size,
					off, ctx->vs->code, ctx->vs->ninsns);
				if (ret)
					return ret;
				ret = sgx_hwtcl_patch_uniforms(use, off,
							       ctx->vs->limm,
							       ctx->vs->nlimm,
							       v, n,
							       ctx->vs_smp,
							       ctx->vs_smp_dwords);
				if (ret)
					return ret;
			}
		}
	} else {
		sgx_hwtcl_default_program(use);
		sgx_hwtcl_set_temps(heap, 0);
	}
	if (SGX_ENV("SGX_DUMP_VPDS")) {
		const uint32_t *d = heap + SGX_HWTCL_VPDS_DATA_OFF / 4;
		unsigned q;

		/* The frame's own vertex PDS program: twelve data dwords then
		 * its code. A uniform DMA has to be added to this. */
		fprintf(sgx_log(), "sgx: vertex pds:");
		for (q = 0; q < 20; q++)
			fprintf(sgx_log(), " %s%08x", q % 4 ? "" : "| ", d[q]);
		fprintf(sgx_log(), "\n");
	}
	if (SGX_ENV("SGX_DEBUG")) {
		unsigned q;

		fprintf(sgx_log(), "sgx: vs uniforms: %u dwords, limm %u, %u "
			"insn(s), %u out, %u temps, prog %s:",
			ctx->vs_const_dwords, ctx->vs ? ctx->vs->nlimm : 0,
			ctx->vs ? ctx->vs->ninsns : 0,
			ctx->vs ? ctx->vs->nvtxout : 0,
			ctx->vs ? ctx->vs->ntemps : 0,
			(!ctx->vs_fixed && ctx->vs && ctx->vs->compiled &&
			 ctx->vs != sgx_passthrough_vs()) ? "caller" : "builtin");
		for (q = 0; q < ctx->vs_const_dwords && q < 8; q++)
			fprintf(sgx_log(), " %g", ctx->vs_const[q]);
		fprintf(sgx_log(), "\n");
	}
	/* A compiled vertex program with no uniforms is not an error: there is
	 * simply nothing to upload, and the MTE applies the viewport. This
	 * refused the whole frame instead, so every draw in it disappeared and
	 * the caller saw one -EINVAL from the flush with nothing to say which
	 * of a dozen steps produced it. A shader that only passes its
	 * attributes through is exactly this shape, and it is what three
	 * samplers on one coordinate set produce. */
	if (!ctx->vs_const_dwords)
		return 0;
	if (sgx_hwtcl_limm_uniforms())
		return 0;		/* the values are in the code */
	if (sgx_hwtcl_inrec_uniforms())
		return 0;		/* the values are in the record */
	return sgx_hwtcl_set_uniforms(heap, ctx->bo[SGX_CTX_BO_HEAP].gpu_va,
				      ctx->vs_const, ctx->vs_const_dwords);
}

/* A texture address of zero in the primary PDS is what the render reads at
 * address zero, with the texture cache named as the requestor. Nothing that
 * builds one should leave a zero behind, so say which slot did rather than
 * letting the core stop and the fault report name only the address. */
static void ctx_check_tex_addrs(struct sgx_context *ctx)
{
	const uint32_t *d;
	unsigned u, ntex;

	if (!ctx->bo[SGX_CTX_BO_HEAP].map)
		return;
	d = (const uint32_t *)ctx->bo[SGX_CTX_BO_HEAP].map +
	    ctx_pri_pds_off(ctx) / 4;
	/* Exactly what xpsb_heap_set_ntex() issued: a slot the frame does not
	 * issue may hold anything and that is not a fault. Bounding this by
	 * the coordinate sets instead reported an unused unit every frame. */
	ntex = ctx->hwtcl ? (unsigned)sgx_hwtcl_ntex() : ctx->nviews;
	if (ntex > SGX_MAX_TEX_UNITS)
		ntex = SGX_MAX_TEX_UNITS;
	for (u = 0; u < ntex; u++)
		if (ctx_tex_ds(ctx, u) != SGX_TEX_NO_DS &&
		    !d[xpsb_texaddr_dw_at(0, ctx_tex_ds(ctx, u))])
			fprintf(sgx_log(), "sgx: frame pds: unit %u has a zero "
				"texture address (nviews %u, bound 0x%x, "
				"ctx tex2 va 0x%llx bound %d, tex_bo1 %p va 0x%llx, "
				"pri_pds %u, nrange %u)\n",
				u, ctx->nviews, ctx->view_bound,
				(unsigned long long)ctx->bo[SGX_CTX_BO_TEX2].gpu_va,
				ctx->bound[SGX_CTX_BO_TEX2],
				(void *)ctx->tex_bo[1],
				(unsigned long long)(ctx->tex_bo[1] ?
						     ctx->tex_bo[1]->gpu_va : 0),
				ctx->pri_pds_dwords, ctx->nrange);
}

/* How many submits a displayed frame costs. Every split - a viewport change, a
 * different attribute layout, a switch of transform path - is a whole frame:
 * its own setup, its own tiler pass and a render that loads back and stores
 * every tile. So the submits-per-swap ratio is the first thing to know about
 * this driver's speed, and nothing reported it. SGX_PERF=1 prints it. */
static unsigned sgx_perf_submits;
/* Where a swap's wall time goes, in microseconds over the same 64 swaps as the
 * split tally. Splits and frame rate turned out not to be proportional -
 * removing a seventh of ioquake3's submits moved it five per cent - so the
 * report has to say what the time is actually spent on rather than leave it to
 * be inferred from a count. */
static int sgx_perf_on(void);
static unsigned long sgx_perf_us_build, sgx_perf_us_wait, sgx_perf_us_flush;
static unsigned long sgx_perf_us_vtx, sgx_perf_us_rec, sgx_perf_us_draw;
static unsigned long sgx_perf_ndraw;
static unsigned long sgx_perf_us_wall;
static uint64_t sgx_perf_t_swap;

static uint64_t sgx_perf_now(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return 0;
	return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

void sgx_perf_add(int which, uint64_t t0)
{
	uint64_t d;

	if (!sgx_perf_on() || !t0)
		return;
	d = sgx_perf_now() - t0;
	switch (which) {
	case 0: sgx_perf_us_build += d; break;
	case 1: sgx_perf_us_wait  += d; break;
	case 3: sgx_perf_us_vtx   += d; break;
	case 4: sgx_perf_us_rec   += d; break;
	case 5: sgx_perf_us_draw  += d; sgx_perf_ndraw++; break;
	default: sgx_perf_us_flush += d; break;
	}
}

uint64_t sgx_perf_mark(void)
{
	return sgx_perf_on() ? sgx_perf_now() : 0;
}
/* Grown with the number of distinct reasons rather than fixed: a reason that
 * did not fit would be a submit the report cannot account for, which is the
 * thing this is here to find. */
static struct { const char *why; unsigned n; } *sgx_perf_reason;
static unsigned sgx_perf_nreason, sgx_perf_reason_max;

static int sgx_perf_on(void)
{
	static int on = -1;

	if (on < 0)
		on = SGX_ENV("SGX_PERF");
	return on;
}

/* Which split ended the frame, so the submits-per-swap figure says what to
 * fix rather than only how bad it is. Keyed on the literal, like the split
 * tally, so a caller passes a string constant. */
void sgx_perf_note(const char *why)
{
	unsigned i;

	if (!sgx_perf_on())
		return;
	/* A client whose swap does not reach sgx_perf_swap() - the DRM
	 * platform's does not - never prints the tally, so SGX_PERF=2
	 * says each reason as it happens instead. */
	if (atoi(SGX_ENVS("SGX_PERF")) > 1)
		fprintf(sgx_log(), "sgx: split: %s\n", why);
	for (i = 0; i < sgx_perf_nreason; i++)
		if (sgx_perf_reason[i].why == why) {
			sgx_perf_reason[i].n++;
			return;
		}
	if (sgx_perf_nreason == sgx_perf_reason_max) {
		unsigned want = sgx_perf_reason_max ?
				sgx_perf_reason_max * 2u : 16u;
		void *p = realloc(sgx_perf_reason, want * sizeof *sgx_perf_reason);

		if (!p)
			return;
		sgx_perf_reason = p;
		sgx_perf_reason_max = want;
	}
	sgx_perf_reason[sgx_perf_nreason].why = why;
	sgx_perf_reason[sgx_perf_nreason].n = 1;
	sgx_perf_nreason++;
}

void sgx_perf_swap(void)
{
	static unsigned swaps;
	unsigned i;

	if (!sgx_perf_on())
		return;
	if (++swaps % 64u)
		return;
	{
		uint64_t now = sgx_perf_now();

		if (sgx_perf_t_swap)
			sgx_perf_us_wall = (unsigned long)(now - sgx_perf_t_swap);
		sgx_perf_t_swap = now;
	}
	fprintf(sgx_log(), "sgx: perf: %u submit(s) over 64 swap(s), %.1f per "
		"swap; wall %lu ms, draw %lu ms in %lu call(s) (vtx %lu), "
		"build %lu ms (rec %lu), wait %lu ms, flush %lu ms;",
		sgx_perf_submits, (double)sgx_perf_submits / 64.0,
		sgx_perf_us_wall / 1000ul, sgx_perf_us_draw / 1000ul,
		sgx_perf_ndraw,
		sgx_perf_us_vtx / 1000ul, sgx_perf_us_build / 1000ul,
		sgx_perf_us_rec / 1000ul,
		sgx_perf_us_wait / 1000ul, sgx_perf_us_flush / 1000ul);
	sgx_perf_us_build = sgx_perf_us_wait = sgx_perf_us_flush = 0;
	sgx_perf_us_vtx = sgx_perf_us_rec = sgx_perf_us_draw = 0;
	sgx_perf_ndraw = 0;
	for (i = 0; i < sgx_perf_nreason; i++) {
		fprintf(sgx_log(), " %u x %s;", sgx_perf_reason[i].n,
			sgx_perf_reason[i].why);
		sgx_perf_reason[i].n = 0;
	}
	fputc('\n', stderr);
	sgx_perf_submits = 0;
}

/* Put back what a damaged frame moved: the surface addresses and the extent
 * the pixel back end may write. Both belong to the objects, not to the frame,
 * so every way out of sgx_flush() has to run this. */
/* A frame with no draw stores no depth of its own, so a depth clear it
 * carried is written here as the I24ZI8S word the ISP stores. */
static void ctx_fill_depth(struct sgx_context *ctx)
{
	struct sgx_bo *bo = ctx->depth_bo;
	union { uint32_t u; float f; } d;
	uint32_t w, *p;
	size_t i, n;

	if (!bo || sgx_wait_idle(ctx->ws) || sgx_bo_map(ctx->ws, bo) || !bo->map)
		return;
	d.u = ctx->clear_depth;
	d.f = d.f < 0.0f ? 0.0f : d.f > 1.0f ? 1.0f : d.f;
	/* In float, which is what the ISP's EQUAL against a cleared 0.75
	 * agrees with; only 1.0 rounds to 2^24 and is clamped off the stencil */
	w = (uint32_t)(d.f * 16777215.0f + 0.5f);
	if (w > 0xffffffu)
		w = 0xffffffu;
	w |= (ctx->clear_stencil & 0xffu) << 24;
	p = bo->map;
	n = (size_t)(bo->size / 4u);
	for (i = 0; i < n; i++)
		p[i] = w;
	sgx_ctx_dbg("zclear fill: %zu dword(s) of %08x\n", n, w);
}

static void ctx_damage_restore(struct sgx_context *ctx, uint64_t dmg_off,
			       uint32_t dmg_extent)
{
	if (dmg_off) {
		ctx->bo[SGX_CTX_BO_TARGET].gpu_va -= dmg_off;
		ctx->bo[SGX_CTX_BO_DEPTH].gpu_va -= dmg_off;
	}
	if (dmg_extent && ctx->bo[SGX_CTX_BO_HEAP].map)
		((uint32_t *)ctx->bo[SGX_CTX_BO_HEAP].map)[XPSB_HEAP_EXTENT] =
			dmg_extent;
}

static int sgx_flush_inner(struct sgx_context *ctx);

/* The whole of ending a frame: the records, the submit and whatever wait goes
 * with it. Timed against the frame build so the report can say which of the
 * two a split actually costs. */
/* After a submit the next frame goes into the other set, which the render
 * just fired is not reading - the kernel drained the one that did before
 * firing it. The template is built into it afresh, and the two blocks that
 * are written only when a uniform or a sampler changes are written again. */
static void ctx_pipeline_next(struct sgx_context *ctx)
{
	if (!ctx->pipelined) {
		if (ctx->flushes < 2 || !sgx_pipeline_wanted())
			return;
		ctx_alloc_alt(ctx);
		if (!ctx->pipelined)
			return;
	}
	ctx_swap_framebufs(ctx);
	if (ctx_build_frame(ctx)) {
		/* The set that was built is still whole; stay on it. */
		ctx_swap_framebufs(ctx);
		ctx->pipelined = 0;
		fprintf(sgx_log(), "sgx: pipeline: the second set could not be "
			"built; back to one\n");
		return;
	}
	ctx_refresh_fs_constants(ctx);
	ctx_refresh_sampler_state(ctx);
}

void sgx_set_clear_planes(struct sgx_context *ctx, const uint32_t p[2])
{
	if (ctx && p)
		memcpy(ctx->clear_plane, p, sizeof ctx->clear_plane);
}

/* A half-float target stored as two planes is rendered one plane a pass: the
 * pixel back end writes 32 bits a pixel, so each pass runs the frame with
 * every program built to pack that plane's two channels, at that plane's
 * address, with its own clear. The first pass stores no depth, so the second
 * starts from the depth the first did. */
static int ctx_flush_planes(struct sgx_context *ctx)
{
	const struct sgx_shader **keep = NULL;
	const struct sgx_shader *keep_fs = ctx->fs;
	unsigned n = ctx->nrange, k, p;
	int ret = 0;

	if (!ctx->draws && !ctx->clear_pending)
		return 0;
	if (!ctx->fs_pass)
		return -EINVAL;
	if (n) {
		keep = malloc(n * sizeof *keep);
		if (!keep)
			return -ENOMEM;
		for (k = 0; k < n; k++)
			keep[k] = ctx->range[k].fs;
	}
	for (p = 0; p < ctx->fb.planes && !ret; p++) {
		for (k = 0; k < n; k++)
			if (keep[k] &&
			    !(ctx->range[k].fs = ctx->fs_pass(ctx, keep[k], p)))
				ret = -EINVAL;
		ctx->fs = keep_fs ? ctx->fs_pass(ctx, keep_fs, p) : NULL;
		if (ret || (keep_fs && !ctx->fs)) {
			sgx_ctx_dbg("planes: no pass %u build of a program, "
				    "the frame is dropped\n", p);
			sgx_context_drop_frame(ctx);
			ret = -EINVAL;
			break;
		}
		ctx->pass = p;
		ctx->pass_keep = p + 1u < ctx->fb.planes;
		ctx->bo[SGX_CTX_BO_TARGET].gpu_va += (uint64_t)p *
						     ctx->fb.plane_size;
		ret = sgx_flush_inner(ctx);
		ctx->bo[SGX_CTX_BO_TARGET].gpu_va -= (uint64_t)p *
						     ctx->fb.plane_size;
		if (ret)
			sgx_ctx_dbg("planes: pass %u failed: %d\n", p, ret);
	}
	ctx->pass = 0;
	ctx->pass_keep = 0;
	ctx->fs = keep_fs;
	free(keep);
	return ret;
}

int sgx_flush(struct sgx_context *ctx)
{
	uint64_t t = sgx_perf_mark();
	int r = ctx && ctx->fb.planes > 1 ? ctx_flush_planes(ctx) :
		sgx_flush_inner(ctx);

	sgx_perf_add(2, t);
	return r;
}

static int sgx_flush_inner(struct sgx_context *ctx)
{
	uint32_t *cmd;
	unsigned nta, nta_ras, nras, noom;
	unsigned sub_w, sub_h;
	uint64_t dmg_off = 0, tr;
	uint32_t dmg_extent = 0;
	struct sgx_bo *bos[SGX_SUBMIT_MAX_BO];
	const struct sgx_shader *frame_fs;
	const char *step = "building the frame";
	unsigned nh = 0, i;
	int fence = -1;
	int z_load = 0, zfill;
	int ret;

	if (ctx && SGX_ENV("SGX_CHECK_TEX"))
		ctx_check_tex_addrs(ctx);
	if (ctx && ctx->frame_invalid) {
		/* A draw was refused after some of this frame had already
		 * been built, so the records no longer describe the geometry.
		 * Drop it rather than hand the tiler a frame that disagrees
		 * with itself. */
		if (SGX_ENV("SGX_DEBUG") || SGX_ENV("SGX_HUD_TRACE"))
			fprintf(sgx_log(), "sgx: flush: the frame was marked "
				"invalid, dropping %u draw(s), %u range(s)\n",
				ctx->draws, ctx->nrange);
		sgx_context_drop_frame(ctx);
		return -ENOSPC;
	}
	if (!ctx)
		return -EINVAL;
	/* A pending clear is work even with no draws: the frame's first record
	 * is the clear itself, so the stream is well formed without a user
	 * draw behind it. */
	if (!ctx->draws && !ctx->clear_pending)
		return 0;		/* nothing to do, and not an error */
	if (!ctx->cookie_valid)
		return -EINVAL;

	/* The context holds the render target twice: by pointer, which the
	 * winsys keeps current through every bind, and by value, which is
	 * what the frame's relocations read. They must say the same address,
	 * and when they do not the frame is built against one and fired at
	 * the other - which the part reports as a fault inside the target's
	 * slot with nothing bound there, and which says nothing about the
	 * copy that went stale.
	 *
	 * The pointer is the one to believe. Corrected rather than refused,
	 * because a frame at the right address is worth more than a frame
	 * dropped - but said either way, because a copy that goes stale is a
	 * defect somewhere above this and the message is the only thread
	 * back to it. */
	if (ctx->target_bo &&
	    ctx->bo[SGX_CTX_BO_TARGET].gpu_va != ctx->target_bo->gpu_va +
	    ctx->fb.target_off + (uint64_t)ctx->pass * ctx->fb.plane_size) {
		fprintf(sgx_log(),
			"sgx: the frame's target address 0x%llx is not where "
			"the buffer is (0x%llx); using the buffer's\n",
			(unsigned long long)ctx->bo[SGX_CTX_BO_TARGET].gpu_va,
			(unsigned long long)ctx->target_bo->gpu_va);
		ctx->bo[SGX_CTX_BO_TARGET].gpu_va = ctx->target_bo->gpu_va +
			ctx->fb.target_off +
			(uint64_t)ctx->pass * ctx->fb.plane_size;
	}

	/* The frame before this one may still be on the core, and everything
	 * below overwrites what it reads: the state windows and the PDS
	 * programs in the heap, the fragment code in the USSE buffer, the
	 * shader constants. This is the wait the submit no longer does, put
	 * where it costs the least - the application's draw calls for this
	 * frame have already run against the GPU rather than after it. */
	ctx_wait_framebufs(ctx);

	ctx_update_state(ctx);

	/* The programs' constants have to be in the sa bank before the code
	 * runs. Uploading them at flush rather than at bind is what makes two
	 * draws with the same shaders cost one upload. */
	ret = ctx_upload_pools(ctx);
	if (ret) {
		step = "uploading the literal pools";
		goto drop;
	}
	ret = ctx_emit_state(ctx);
	if (ret) {
		step = "emitting the state block";
		goto drop;
	}
	/* One program for the whole frame build.
	 *
	 * The iterator and the texture issues were derived from the program
	 * last bound while the code in the slot, and the secondary program
	 * that feeds it, were the first record's - so a frame carrying two
	 * fragment programs configured the two from different shaders and the
	 * fragment task waited on an issue the PDS never made. The frame
	 * serves record 0; the records behind it carry their own. */
	frame_fs = sgx_frame_fs(ctx);
	ret = ctx_emit_samplers(ctx, frame_fs);
	if (ret) {
		step = "emitting the samplers";
		goto drop;
	}
	/* The vertex program emits the record, so its emit count is part of
	 * the record's width. The DMA, the byte stride and the group-10 field
	 * were all reprogrammed from the live width and this was not, so the
	 * captured program went on emitting eleven dwords into a record the
	 * hardware fetched at another stride. */
	if (ctx->bo[SGX_CTX_BO_USSE].map && ctx->vtx_floats)
		xpsb_usse_set_vtx_dwords(ctx->bo[SGX_CTX_BO_USSE].map,
					 ctx->vtx_floats);
	/* This pass's plane of a half-float clear */
	if (ctx->fb.planes > 1 && ctx->bo[SGX_CTX_BO_USSE].map)
		xpsb_usse_set_clear(ctx->bo[SGX_CTX_BO_USSE].map,
				    ctx->clear_plane[ctx->pass & 1u]);
	ret = ctx_upload_fs(ctx);
	if (ret) {
		step = "uploading the fragment program";
		goto drop;
	}

	/* The transform's uniforms. They sit in a hole in the heap template
	 * the vertex PDS program DMAs into the attribute bank, so they are
	 * written per frame like any other frame content. */
	if (ctx->hwtcl) {
		ret = ctx_upload_vs(ctx);
		if (ret) {
			step = "uploading the vertex program";
			goto drop;
		}
	}

	/* All four streams go into one command buffer at the offsets the
	 * captured frame used, because relocations address dwords within it.
	 * It stays on the host: the submit copies the two the kernel runs. */
	if (!ctx->cmd) {
		ctx->cmd = calloc(1, SGX_CMD_BYTES);
		step = "allocating the command buffer";
		if (!ctx->cmd)
			{ ret = -ENOMEM; goto drop; }
	}
	cmd = ctx->cmd;
	sub_w = ctx->fb.width;
	sub_h = ctx->fb.height;
	nta     = xpsb_gen_ta_stream(cmd + XPSB_TA_TA_OFF / 4);
	nta_ras = xpsb_gen_ta_raster_stream(cmd + XPSB_TA_CMD_OFF / 4,
					    (int)ctx->fb.width,
					    (int)ctx->fb.height);
	/* Multisampling, into both halves: the MTE has to iterate at the
	 * positions the ISP tested, so the two MULTISAMPLECTL registers carry
	 * the same word. Refused rather than ignored - a frame fired at a
	 * sample count only one half was built for renders at the wrong
	 * positions, which is a picture nobody can read as a fault. */
	{
		unsigned smp = ctx->fb.samples ? ctx->fb.samples : 1u;

		if (xpsb_ta_set_msaa(cmd + XPSB_TA_TA_OFF / 4, nta, smp) ||
		    xpsb_ta_raster_set_msaa(cmd + XPSB_TA_CMD_OFF / 4, nta_ras,
					    (int)ctx->fb.width,
					    (int)ctx->fb.height, smp)) {
			/* Unconditionally: this drops the whole frame, and
			 * "returned -22" on its own does not say which
			 * geometry it refused. */
			fprintf(sgx_log(), "sgx: msaa: %ux%u at %u sample(s) "
				"refused\n", ctx->fb.width, ctx->fb.height,
				smp);
			step = "programming the sample positions";
			ret = -EINVAL;
			goto drop;
		}
	}
	xpsb_ta_raster_set_bg(cmd + XPSB_TA_CMD_OFF / 4, nta_ras,
			      ctx->clear_depth, ctx->clear_stencil);
	/* Goes with the background object the RC_BG relocation names: a frame
	 * that draws over an existing picture loads each tile back instead of
	 * clearing it.
	 *
	 * The object's extent decides nothing: measured on the part, a
	 * triangle covering the surface four times over paints exactly what
	 * the captured one does, and collapsing it to a point changes the
	 * picture completely. Its presence is what matters, not its shape. */
	/* SGX_NO_BGLOAD leaves the tiles undefined instead: a cost probe */
	xpsb_ta_raster_set_bg_load(cmd + XPSB_TA_CMD_OFF / 4, nta_ras,
				   !ctx->clear_on && !SGX_ENV("SGX_NO_BGLOAD"));
	/* And the same for depth, or a pass that continues a frame starts every
	 * tile at the background depth and occludes nothing its predecessor
	 * drew - which is ioquake3's dynamic lights shining through walls,
	 * because their pass tests GL_EQUAL against depth a split left behind.
	 * Only over depth that is whole: a chain that never cleared has stored
	 * nothing to load.
	 *
	 * On over depth that is whole; SGX_NO_ZLOAD turns it off for comparison.
	 * xpsb_ta_raster_set_z_load emits the ZLSCTL load enable and clears the
	 * background object's mask plane, which together make the load survive -
	 * every case of driver/test/sgx_egl_depth.c renders. */
	/* A clear to anything but 1.0 under draws: the background object
	 * leaves those tiles at 1.0 (depthrange-clear), so the value is
	 * filled as a frame without draws has it and loaded */
	zfill = ctx->zclear_on && ctx->draws && ctx->depth_bo &&
		ctx->clear_depth != 0x3f800000u && !SGX_ENV("SGX_NO_ZFILL");
	if (zfill)
		ctx_fill_depth(ctx);
	z_load = (zfill || (ctx->depth_stored && !ctx->clear_on &&
			    !ctx->zclear_on)) && !SGX_ENV("SGX_NO_ZLOAD");
	xpsb_ta_raster_set_z_load(cmd + XPSB_TA_CMD_OFF / 4, nta_ras, z_load);
	xpsb_ta_raster_set_z_store(cmd + XPSB_TA_CMD_OFF / 4, nta_ras,
				   !ctx->depth_discard && !ctx->pass_keep);
	sgx_ctx_dbg("zload %d (stored %d, clear %d, zclear %d)\n", z_load,
		    ctx->depth_stored, ctx->clear_on, ctx->zclear_on);
	nras    = xpsb_gen_raster_stream(cmd + XPSB_RAS_CMD_OFF / 4,
					 (int)ctx->fb.width,
					 (int)ctx->fb.height);
	xpsb_ta_raster_set_bg(cmd + XPSB_RAS_CMD_OFF / 4, nras,
			      ctx->clear_depth, ctx->clear_stencil);
	/* A frame that only touches part of an existing picture is built for
	 * that rectangle rather than for the whole surface: the scene, the
	 * extent and the tile range all come from it, and the target and depth
	 * addresses move to its origin. The geometry was moved into it as the
	 * record was written.
	 *
	 * This is what the ten milliseconds a frame were: the cost follows the
	 * scene, not the drawing inside it - the same fills cost 973 us of
	 * tiler and 10198 us of render in a screen-sized scene, and 60 us and
	 * 31 us in one sized to the damage.
	 *
	 * Not when the pass loads depth back: the ZLS addresses memory from the
	 * base registers by the pass's own extent and origin, so a rectangle
	 * that differs from the one the store used reads another layout - the
	 * full frame keeps depth and damage coherent instead. */
	if (ctx->dmg_on > 0 && ctx_damage_usable(ctx)) {
		/* In sample tiles, which is what the render box counts when
		 * the frame is multisampled - the same rule
		 * xpsb_ta_raster_set_msaa() applies to the whole-surface box,
		 * and this rewrites that register, so it has to agree. */
		unsigned ax = xpsb_msaa_axis(ctx->fb.samples ?
					     ctx->fb.samples : 1u);
		unsigned tw = ((ctx->dmg_w + 15u) / 16u) * ax;
		unsigned th = ((ctx->dmg_h + 15u) / 16u) * ax;

		/* Only the tile range is in this stream. The pixel extent is
		 * SGX_S_TA_PIXEL_EXTENT, which the kernel programs from the
		 * scene cookie - so it follows sub_w/sub_h below, and the
		 * patcher that used to be called here scanned for an opcode
		 * the stream never carries and quietly did nothing. */
		/* Last tile, not tile count: 0x0410 is EUR_CR_ISP_RENDBOX2 and
		 * both ends of the box are inclusive. */
		xpsb_ta_raster_set_range(cmd + XPSB_TA_CMD_OFF / 4, nta_ras,
					 0, 0, tw - 1u, th - 1u);
		sub_w = ctx->dmg_w;
		sub_h = ctx->dmg_h;
		/* Both surfaces start at the rectangle's origin. Restored
		 * below, because the addresses belong to the objects. */
		dmg_off = ((uint64_t)ctx->dmg_y0 * ctx->stride +
			   ctx->dmg_x0) * 4u;
		ctx->bo[SGX_CTX_BO_TARGET].gpu_va += dmg_off;
		ctx->bo[SGX_CTX_BO_DEPTH].gpu_va += dmg_off;
		/* And so does the extent the pixel back end may write. It is
		 * the only word that bounds the render at its far edge, and
		 * with the address moved the surface's own extent bounds
		 * nothing: every pixel from the rectangle's origin to the end
		 * of the surface is inside it. A rectangle whose width or
		 * height is not a whole number of tiles has an edge tile that
		 * reaches past it, and that is what wrote outside the
		 * rectangle. The stride is left alone - the rows are still the
		 * surface's rows apart. */
		if (ctx->bo[SGX_CTX_BO_HEAP].map) {
			uint32_t *heap = ctx->bo[SGX_CTX_BO_HEAP].map;

			dmg_extent = xpsb_heap_extent(heap);
			xpsb_heap_set_extent(heap, ctx->dmg_w, ctx->dmg_h);
		}
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(),
				"sgx: damage: %ux%u at %u,%u of %ux%u\n",
				ctx->dmg_w, ctx->dmg_h, ctx->dmg_x0,
				ctx->dmg_y0, ctx->fb.width, ctx->fb.height);
	}
	noom = xpsb_gen_oom_stream(cmd + XPSB_TA_OOM_OFF / 4);
	xpsb_ta_raster_set_bg(cmd + XPSB_TA_OOM_OFF / 4, noom,
			      ctx->clear_depth, ctx->clear_stencil);
	if (!nta || !nta_ras || !nras)
		{ step = "generating the TA streams"; ret = -EINVAL; goto drop; }

	/* Every address in those streams is a placeholder until this runs. */
	{
		struct xpsb_reloc tarel[XPSB_MAX_TA_RELOCS];
		struct xpsb_reloc rasrel[XPSB_NUM_RAS_RELOCS];
		struct xpsb_reloc_cfg cfg;
		uint32_t *dstv[XPSB_FRAME_NBUF + 1];
		unsigned dstn[XPSB_FRAME_NBUF + 1];
		unsigned nrel, nrasrel;

		memset(&cfg, 0, sizeof cfg);
		cfg.first_draw = 0u;
		/* Without a clear the target has to survive, so the tiles the
		 * tiler did not bin load back instead of clearing. */
		cfg.bg_load = !ctx->clear_on && !SGX_ENV("SGX_NO_BGLOAD");
		if (SGX_ENV("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: frame: %ux%u bg_load %u "
				"(clear_on %u), %u draw(s), plane %u of %u\n",
				ctx->fb.width, ctx->fb.height, cfg.bg_load,
				ctx->clear_on, ctx->draws, ctx->pass,
				ctx->fb.planes);
		/* One unit unless the part runs the transform.
		 *
		 * The heap's own count follows nviews, but this one cannot yet:
		 * a second texture needs the wider vertex record - fourteen
		 * floats carrying a second coordinate set - and the software
		 * transform path emits eleven. Raising it alone makes the
		 * frame refuse to build. That record width is what a second
		 * texture unit is really waiting on. */
		/* The issue list says how many units there are and where each
		 * one's address slot sits: two units may share a coordinate
		 * set, and an iterated varying takes an issue of its own, so
		 * neither follows the record width the way this once assumed. */
		cfg.ntex = ctx->hwtcl ? 2u : 1u;
		cfg.nissue = 0;
		/* Whatever the builder chose, and unconditionally: the frame
		 * may be laid out from synthesised attributes, and a
		 * relocation left naming the captured slot would patch a
		 * program that is not the one running. Zero while it is where
		 * the capture had it, so that stream is unchanged. */
		if (ctx_pri_pds_off(ctx) != XPSB_PRI_PDS_OFF)
			cfg.pri_pds_off = ctx_pri_pds_off(ctx);
		/* The frame's program, the one whose code is in the slot -
		 * building the issue list from the program last bound named
		 * units the code never samples and left the frame's own
		 * texture slot unfilled, which the render then read at
		 * address zero. */
		/* A setless program's list too - the TAG issue attrib_issues()
		 * gives it - so the address slots follow what the primary
		 * program was actually built with. */
		/* Both transform paths, because xpsb_heap_set_attribs() lays
		 * the primary PDS out from this same issue list whichever one
		 * runs. Gating it on the software path left the hardware one
		 * relocating by unit index into a region addressed by issue,
		 * so the texture issue of a two-set frame kept its
		 * placeholder and the render faulted on 0x804ea000. */
		if (frame_fs) {
			unsigned nu = xpsb_attrib_issues(&frame_fs->attribs,
							 &cfg.nissue,
							 cfg.tex_issue);

			if (nu) {
				/* The generator binds at most the two units
				 * the capture sampled, so ntex stays clamped -
				 * refusing failed the whole frame the moment a
				 * program sampled a third unit. But every
				 * address slot still has to be relocated:
				 * a slot past the clamp kept the placeholder
				 * 0x804ea000, which is bound nowhere, and the
				 * render faulted on it with the cache as the
				 * requestor. ntexslot carries the real count
				 * so those slots get unit 0's mapped buffer.
				 * The first record reads the frame's own PDS
				 * data, so the per-record copies do not cover
				 * this. The hardware path binds the two units
				 * it declares whatever the program samples. */
				/* Each slot is relocated to the unit its issue
				 * samples, and the units bound run to the
				 * highest one sampled: one issue on unit 1
				 * needs unit 1's buffer. */
				unsigned tq, top = 0;

				for (tq = 0; tq < nu && tq < XPSB_MAX_TEX; tq++) {
					cfg.tex_unit[tq] = (unsigned char)
						xpsb_attrib_issue_unit(
							&frame_fs->attribs, tq);
					if (cfg.tex_unit[tq] + 1u > top)
						top = cfg.tex_unit[tq] + 1u;
				}
				cfg.tex_unit_set = 1;
				if (!ctx->hwtcl)
					cfg.ntex = top > XPSB_NTEX_MAX ?
						   XPSB_NTEX_MAX : top;
				cfg.ntexslot = nu;
				/* Zero while the program is where the capture
				 * had it, so the relocation stream for a
				 * frame that fits is unchanged. */
				cfg.pri_pds_dwords = ctx->pri_pds_dwords;
			} else {
				cfg.nissue = 0;
			}
		}
		if (SGX_ENV("SGX_DUMP_CMD")) {
			unsigned k;

			fprintf(sgx_log(),
				"sgx: ntex %u nissue %u pri_pds %u nset %u hwtcl %d fs_use_off %u\n",
				cfg.ntex, cfg.nissue, ctx->pri_pds_dwords,
				frame_fs ? frame_fs->attribs.nset : 0,
				ctx->hwtcl, ctx->fs_use_off);
			for (k = 0; k < cfg.nissue; k++)
				fprintf(sgx_log(), "sgx: issue[%u] %u\n",
					k, cfg.tex_issue[k]);
		}
		/* Where the fragment program is, so the relocation names it by
		 * the right base register and offset rather than by the
		 * captured 0x100. */
		cfg.frag_use_off = ctx->fs_use_off;
		cfg.frag_use_size = ctx->fs_use_size;
		/* The state block as ctx_emit_state() laid it out. */
		{
			const uint32_t *heap = ctx->bo[SGX_CTX_BO_HEAP].map;

			unsigned n = xpsb_state_dwords(heap[xpsb_heap_state_base(heap)]);

			cfg.state_off = xpsb_heap_state_base(heap) * 4u;
			cfg.pds_dw = xpsb_heap_pds_dw(heap, 0);
			if (!n || n > XPSB_USSE_STATE_MAX)
				{ step = "sizing the state block";
				  ret = -EINVAL; goto drop; }
			cfg.state_use_off = xpsb_usse_state_copy_off(n);
			cfg.state_use_size = xpsb_usse_state_copy_size(n);
		}
		cfg.sec_pds_dwords = ctx_sec_pds(ctx);
		ctx->sec_pds_dwords = cfg.sec_pds_dwords;
		if (cfg.sec_pds_dwords) {
			cfg.sec_pds_off = XPSB_SEC_PDS_OFF;
			cfg.sec_const_off = SGX_FS_CONST_OFF;
		}
		nrel = xpsb_gen_ta_relocs(tarel, &cfg);
		nrasrel = xpsb_gen_raster_relocs(rasrel, &cfg);
		if (!nrel || !nrasrel)
			{ step = "generating the relocations";
			  ret = -EINVAL; goto drop; }

		/* The indices do not fit the fourteen dwords the heap holds,
		 * so the one relocation that produces their address is
		 * retargeted into the vertex buffer, as xpsb_frame.c's
		 * write_relocs() does for the DRM path. */
		for (i = 0; i < nrel; i++)
			if (tarel[i].reloc_op == XPSB_RELOC_OP_OFFSET &&
			    tarel[i].buffer == XPSB_BUF_HEAP &&
			    tarel[i].pre_add == 0x3e4 &&
			    tarel[i].dst_buffer == XPSB_BUF_VTX) {
				tarel[i].buffer = XPSB_BUF_VTX;
				tarel[i].pre_add = XPSB_IDX_OFF;
			}

		/* The vertex task's entry point is three USE records against
		 * the frame's own pass-through program. A transforming one
		 * does not fit that 32-byte slot, so they are pointed at the
		 * program sgx_hwtcl_install() wrote instead.
		 *
		 * Frame-wide, out of the relocation table, and this is what
		 * stops a frame holding records of both kinds: every record's
		 * vertex task is aimed at the transforming program, so a
		 * record the draw module already transformed is transformed
		 * twice. The record's own vertex PDS copy can name no program
		 * of its own, but the entry point it runs comes from
		 * here. Letting a mixed frame stand renders the scene as a
		 * texture atlas; the settle path above is safe only because
		 * the whole frame agrees. */
		if (ctx->hwtcl) {
			unsigned patched = 0;

			for (i = 0; i < nrel; i++)
				if ((tarel[i].reloc_op == XPSB_RELOC_OP_USE_REG ||
				     tarel[i].reloc_op == XPSB_RELOC_OP_USE_OFFSET) &&
				    tarel[i].buffer == XPSB_BUF_USSE &&
				    tarel[i].pre_add == XPSB_USSE_VTX_OFF) {
					tarel[i].pre_add = SGX_HWTCL_USSE_OFF;
					patched++;
				}
			if (patched != 3)
				{ step = "patching the texture relocations";
				  ret = -EINVAL; goto drop; }
		}

		/* The draw records moved, so every relocation that writes
		 * into them moves with them: its destination is a dword
		 * index into the vertex buffer and the prefix is in front. */
		if (ctx_ta_prefix(ctx))
			for (i = 0; i < nrel; i++)
				if (tarel[i].dst_buffer == XPSB_BUF_VTX &&
				    tarel[i].where * 4u < XPSB_VTX_OFF)
					tarel[i].where += ctx_ta_prefix(ctx);

		/* The draw records are the relocations' destination, and
		 * ctx_emit_draw_records() reads its template and its
		 * terminator back out of them - so a frame of two or more
		 * overwrites the slot the terminator comes from, and the next
		 * frame took a draw record for its terminator, never ended the
		 * stream, and walked the vertex fetch into page zero. A short
		 * frame after a long one inherited the long one's trailing
		 * records the same way. Rebuild them before they are patched,
		 * twenty-eight dwords a frame, and both go away. */
		if (ctx->bo[SGX_CTX_BO_VTX].map) {
			uint32_t *dv = (uint32_t *)ctx->bo[SGX_CTX_BO_VTX].map +
				       ctx_ta_prefix(ctx);
			/* Zeroed: put_draw_record() writes four of the
			 * terminator's seven dwords, and the copy below took
			 * the other three from the stack - three
			 * nondeterministic dwords per frame into the record
			 * the tiler stops on. */
			uint32_t fresh[(XPSB_NUM_DRAW + 1) *
				       XPSB_DRAW_STRIDE] = { 0 };

			/* The terminator slot alone. The records ahead of it
			 * are the frame's own clearing pair and the caller's
			 * relocated record, and resetting those took the clear
			 * from 56% coverage down to 12%. */
			if (xpsb_gen_draw_records_n(fresh, 0u, 1u))
				memcpy(dv + (XPSB_USER_DRAW + 1) *
					    XPSB_DRAW_STRIDE,
				       fresh + (XPSB_USER_DRAW + 1) *
					       XPSB_DRAW_STRIDE,
				       XPSB_DRAW_STRIDE * 4u);
		}
		memset(dstv, 0, sizeof dstv);
		memset(dstn, 0, sizeof dstn);
		dstv[XPSB_BUF_HEAP] = ctx->bo[SGX_CTX_BO_HEAP].map;
		dstn[XPSB_BUF_HEAP] =
			(unsigned)(ctx->bo[SGX_CTX_BO_HEAP].size / 4);
		dstv[XPSB_BUF_VTX] = ctx->bo[SGX_CTX_BO_VTX].map;
		dstn[XPSB_BUF_VTX] =
			(unsigned)(ctx->bo[SGX_CTX_BO_VTX].size / 4);
		dstv[XPSB_BUF_RASTGEOM] = ctx->bo[SGX_CTX_BO_RASTGEOM].map;
		dstn[XPSB_BUF_RASTGEOM] =
			(unsigned)(ctx->bo[SGX_CTX_BO_RASTGEOM].size / 4);
		dstv[XPSB_BUF_CMD] = cmd;
		dstn[XPSB_BUF_CMD] = SGX_CMD_BYTES / 4;

		ret = ctx_apply_relocs(ctx, tarel, nrel, ctx_ta_list,
				       XPSB_FRAME_NBUF + 1, dstv, dstn);
		if (ret)
			goto drop;
		ret = ctx_apply_relocs(ctx, rasrel, nrasrel, ctx_ras_list,
				       XPSB_RAS_LIST_LEN, dstv, dstn);
		if (ret) {
			step = "applying the raster relocations";
			goto drop;
		}
		/* The frame's own program's phase 1, for the records that run
		 * it: its DOUTU0 was just relocated, and phase 1 shares that
		 * word's code base and page. */
		{
			const struct sgx_shader *ffs = sgx_frame_fs(ctx);
			uint32_t *hp = ctx->bo[SGX_CTX_BO_HEAP].map;
			/* The block the frame runs: temps are set in the
			 * captured one, which a spare-block program never reads */
			uint32_t *pb = hp ? hp + ctx_pri_pds_off(ctx) / 4 : NULL;

			/* SGX_HEAP_POKE=dw=val,...: heap dwords as submitted */
			if (hp && SGX_ENVS("SGX_HEAP_POKE")) {
				const char *p = SGX_ENVS("SGX_HEAP_POKE");
				char *e;

				while (*p) {
					unsigned long i = strtoul(p, &e, 0);
					uint32_t val;

					if (*e != '=')
						break;
					val = (uint32_t)strtoul(e + 1, &e, 0);
					if (i < ctx->bo[SGX_CTX_BO_HEAP].size / 4)
						hp[i] = val;
					p = *e ? e + 1 : e;
				}
			}
			if (pb && ffs && !SGX_ENV("SGX_NO_FRAME_DUMMY_DESC"))
				ctx_describe_tex_issues(pb, &ffs->attribs, 1);
			if (pb && pb != hp + XPSB_PRI_PDS_DW) {
				uint32_t *t1 = &pb[xpsb_pds_ds_dword(0, 1)];
				uint32_t *t2 = &pb[xpsb_pds_ds_dword(1, 0)];

				*t1 = (*t1 & ~0xf8000000u) |
				      (hp[XPSB_HEAP_USE_TEMPS] & 0xf8000000u);
				*t2 = (*t2 & ~0x3fu) |
				      (hp[XPSB_HEAP_USE_TEMPS_HI] & 0x3fu);
			}
			if (ffs && ffs->pt_phase1 && hp) {
				uint32_t fo = ctx->fs_use_off ? ctx->fs_use_off :
					      XPSB_USSE_FRAG_OFF;
				uint32_t w0 = 0, w1 = 0;
				uint32_t *u1 = &pb[xpsb_pds_ds_dword(0, 1)];

				ret = ctx_use_word(ctx, fo, &w0);
				if (!ret)
					ret = ctx_use_word(ctx, fo +
						ffs->pt_phase1 * 8u, &w1);
				if (!ret && (w0 & 0xffu) != (w1 & 0xffu))
					ret = -ENOSPC;
				if (ret) {
					step = "placing punch-through phase 1";
					goto drop;
				}
				*u1 = (*u1 & ~XPSB_DOUTU1_EXE1) |
				      ((w1 >> 8) & 0x7ffu) << 1 | 1u;
			} else if (hp) {
				/* The word outlives the frame: no stale phase 1 */
				pb[xpsb_pds_ds_dword(0, 1)] &= ~XPSB_DOUTU1_EXE1;
			}
		}
		/* The background objects as they now stand in memory, after
		 * every relocation that could have rewritten them. A region
		 * the load-back does not reach is either the record's or it is
		 * not, and this is what says which without guessing. */
		if (SGX_ENV("SGX_BG_DUMP")) {
			fprintf(sgx_log(), "sgx: frame %ux%u, clear %d, "
				"bg_load %d\n", ctx->fb.width, ctx->fb.height,
				ctx->clear_on, !ctx->clear_on);
			xpsb_rastgeom_dump(sgx_log(),
					   ctx->bo[SGX_CTX_BO_RASTGEOM].map);
		}

		/* Two sampled units make the primary PDS program long enough
		 * to run into the secondary null program that sits right
		 * behind it, so the null one moves out of the way. It has to
		 * happen here: the binding word is relocated, so writing it
		 * when the frame was built would be undone, and the HALT has
		 * to be in place before the binding points at it. */
		/* After the relocations, because the program copies this
		 * frame's DOUTU words and the first of them carries an
		 * address the kernel writes. */
		/* Inside the block: splice the pair in after the first two
		 * words of the user record, once the relocations have written
		 * their addresses, so the move carries the patched words with
		 * it. Everything past the splice slides up two dwords. */
		if (ctx->hwtcl && sgx_hwtcl_ta_record() && ctx_ta_inblock() &&
		    ctx->bo[SGX_CTX_BO_VTX].map) {
			uint32_t *dv = ctx->bo[SGX_CTX_BO_VTX].map;
			unsigned at = XPSB_USER_DRAW * XPSB_DRAW_STRIDE + 2u;
			unsigned end = (ctx->ndraw + 1u) * XPSB_DRAW_STRIDE;

			if ((end + 2u) * 4u <= XPSB_VTX_OFF) {
				memmove(dv + at + 2u, dv + at,
					(end - at) * 4u);
				ret = sgx_hwtcl_input_const_state(
					ctx->bo[SGX_CTX_BO_HEAP].map,
					ctx->bo[SGX_CTX_BO_HEAP].gpu_va,
					ctx->bo[SGX_CTX_BO_USSE].map,
					ctx->bo[SGX_CTX_BO_USSE].gpu_va,
					dv + at, ctx->vs_const,
					ctx->vs_const_dwords);
				if (ret)
					goto drop;
				if (ctx->draw_cmd_off >= at * 4u)
					ctx->draw_cmd_off += 2u * 4u;
				if (SGX_ENV("SGX_DUMP_RECORDS")) {
					unsigned z;

					fprintf(sgx_log(), "sgx: spliced at %u:",
						at);
					for (z = 12; z < 24; z++)
						fprintf(sgx_log(), " %08x", dv[z]);
					fprintf(sgx_log(), "\n");
				}
			}
		}
		if (ctx_ta_prefix(ctx)) {
			ret = sgx_hwtcl_input_const_state(
				ctx->bo[SGX_CTX_BO_HEAP].map,
				ctx->bo[SGX_CTX_BO_HEAP].gpu_va,
				ctx->bo[SGX_CTX_BO_USSE].map,
				ctx->bo[SGX_CTX_BO_USSE].gpu_va,
				ctx->bo[SGX_CTX_BO_VTX].map,
				ctx->vs_const, ctx->vs_const_dwords);
			if (ret)
				goto drop;
			if (SGX_ENV("SGX_DUMP_VPDS")) {
				const uint32_t *ip = (const uint32_t *)
					ctx->bo[SGX_CTX_BO_HEAP].map +
					SGX_HWTCL_SEC_PDS_OFF / 4;
				unsigned q;

				fprintf(sgx_log(), "sgx: input-state pds:");
				for (q = 0; q < 20; q++)
					fprintf(sgx_log(), " %s%08x",
						q % 4 ? "" : "| ", ip[q]);
				fprintf(sgx_log(), "\n");
			}
		}

		if (ctx->hwtcl) {
			uint32_t *heap = ctx->bo[SGX_CTX_BO_HEAP].map;

			/* Bind the secondary program at heap+0x400, where the
			 * primary cannot reach it: at two coordinate sets the
			 * primary's code runs to 0x394 and would otherwise
			 * overwrite the null program the template keeps at
			 * 0x380.
			 *
			 * Only the binding. sgxtri writes a bare HALT here as
			 * well, because on bare metal nothing else is at
			 * 0x400 - but in this driver that is where
			 * ctx_sec_pds() has already built the real secondary
			 * program, whose DOUTD feeds the fragment task its
			 * constants. Stamping a HALT over its first word cost
			 * three quarters of every primitive's pixels. */
			heap[xpsb_heap_pds_dw(heap, XPSB_PDS_W_SEC)] =
				(uint32_t)(((ctx->bo[SGX_CTX_BO_HEAP].gpu_va +
					     XPSB_SEC_PDS_OFF) >> 4) &
					   0x00ffffffu);
		}
	}

	tr = sgx_perf_mark();
	ret = ctx_emit_draw_records(ctx);
	sgx_perf_add(4, tr);
	/* The primary PDS region as the hardware will read it, not as it was
	 * built: the two are not the same if anything patches it later. */
	if (SGX_ENV("SGX_PDS_WROTE")) {
		const uint32_t *h = ctx->bo[SGX_CTX_BO_HEAP].map;
		unsigned q;

		if (h) {
			fprintf(sgx_log(), "sgx: pds at submit:");
			for (q = 0; q < 24; q++)
				fprintf(sgx_log(), "%s %08x",
					q % 8 ? "" : " |",
					h[(ctx->pri_pds_off ? ctx->pri_pds_off :
					   XPSB_PRI_PDS_OFF) / 4 + q]);
			fprintf(sgx_log(), "\n");
			/* The data-master word as submitted, so a forced
			 * pixel size can be seen to have survived. */
			fprintf(sgx_log(), "sgx: dms at submit: %08x "
				"(pixelsize %u, usetask %u, pdstask %u)\n",
				h[xpsb_heap_pds_dw(h, XPSB_PDS_W_CTL)],
				h[xpsb_heap_pds_dw(h, XPSB_PDS_W_CTL)] & 0x7fu,
				(h[xpsb_heap_pds_dw(h, XPSB_PDS_W_CTL)] >> 16)
				& 3u,
				(h[xpsb_heap_pds_dw(h, XPSB_PDS_W_CTL)] >> 25)
				& 0x1fu);
			/* The vertex side of a record the CPU transformed */
			if (ctx->bo[SGX_CTX_BO_USSE].map) {
				const uint32_t *u = ctx->bo[SGX_CTX_BO_USSE].map;

				fprintf(sgx_log(), "sgx: vtx at submit: dma %08x "
					"stride %u copy", h[XPSB_VTXDMA_DW],
					h[XPSB_VTXSTRIDE_DW]);
				for (q = 0; q < 8; q++)
					fprintf(sgx_log(), " %08x",
						u[XPSB_USSE_VTX_OFF / 4 + q]);
				fprintf(sgx_log(), "\n");
			}
		}
	}
	if (!ret && SGX_ENV("SGX_DUMP_RECORDS")) {
		const uint32_t *dv = ctx->bo[SGX_CTX_BO_VTX].map;
		unsigned r, q;

		/* At submit, so the shortcut path shows the frame's own
		 * records and the per-record path shows the synthesised
		 * ones - the two are otherwise never comparable. */
		if (dv) {
			fprintf(sgx_log(), "sgx: submit records: ndraw %u, "
				"prefix %u, raw:", ctx->ndraw,
				ctx_ta_prefix(ctx));
			for (q = 0; q < 8; q++)
				fprintf(sgx_log(), " %08x", dv[q]);
			fprintf(sgx_log(), "\n");
			for (r = 0; r < ctx->ndraw && r < 6; r++) {
				fprintf(sgx_log(), "sgx:   rec %u:", r);
				for (q = 0; q < XPSB_DRAW_STRIDE; q++)
					fprintf(sgx_log(), " %08x",
						dv[r * XPSB_DRAW_STRIDE + q]);
				fprintf(sgx_log(), "\n");
			}
		}
	}
	if (!ret && SGX_ENV("SGX_DUMP_DRAW")) {
		const uint32_t *v = ctx->bo[SGX_CTX_BO_VTX].map;
		unsigned pre = ctx_ta_prefix(ctx), r, w;

		fprintf(sgx_log(), "sgx: tex0 va 0x%llx bound %d, target va 0x%llx\n",
			(unsigned long long)ctx->bo[SGX_CTX_BO_TEX].gpu_va,
			ctx->bound[SGX_CTX_BO_TEX],
			(unsigned long long)ctx->bo[SGX_CTX_BO_TARGET].gpu_va);
		fprintf(sgx_log(), "sgx: clear_on %d, prefix %u, ndraw %u, "
			"cmd_off 0x%x, ranges %u\n", ctx->clear_on, pre,
			ctx->ndraw, ctx->draw_cmd_off, ctx->nrange);
		for (r = 0; v && r < ctx->ndraw && r < 5; r++) {
			fprintf(sgx_log(), "sgx:  rec %u:", r);
			for (w = 0; w < XPSB_DRAW_STRIDE; w++)
				fprintf(sgx_log(), " %08x",
					v[pre + r * XPSB_DRAW_STRIDE + w]);
			fputc('\n', stderr);
		}
	}
	if (!ret && SGX_ENV("SGX_DUMP_STATE") && ctx->nrange > 1) {
		const uint32_t *heap = ctx->bo[SGX_CTX_BO_HEAP].map;
		const uint32_t *a = heap + SGX_STATE_WINDOW_OFF / 4;
		const uint32_t *b = heap + (SGX_STATE_COPY_OFF +
					    SGX_STATE_WINDOW) / 4;
		unsigned w, n = SGX_STATE_WINDOW / 4, diff = 0;

		/* The records point at the right addresses; this is whether
		 * what is at them is right. Record 1's window against the
		 * frame's own, dword for dword. */
		for (w = 0; w < n; w++)
			if (a[w] != b[w]) {
				if (diff < 12)
					fprintf(sgx_log(),
						"sgx: state[%03x] %08x -> %08x\n",
						w * 4, a[w], b[w]);
				diff++;
			}
		fprintf(sgx_log(), "sgx: state window: %u of %u dwords differ\n",
			diff, n);
	}
	if (!ret && SGX_ENV("SGX_DUMP_RECORDS")) {
		const uint32_t *v = ctx->bo[SGX_CTX_BO_VTX].map;
		unsigned r, w;

		/* The parameter stream is the only thing left that differs
		 * between a frame that renders and one that stalls, so this
		 * prints it rather than reasoning about it. */
		for (r = 0; v && r < 6; r++) {
			fprintf(sgx_log(), "sgx: rec %u:", r);
			for (w = 0; w < XPSB_DRAW_STRIDE; w++)
				fprintf(sgx_log(), " %08x",
					v[r * XPSB_DRAW_STRIDE + w]);
			fprintf(sgx_log(), "\n");
		}
	}
	if (ret)
		return ret;
	/* One frame's worth of what actually reaches the kernel, to diff a
	 * case that renders against one that does not. */
	/* One settled frame's worth of what actually reaches the kernel, to
	 * diff a case that renders against one that does not. */
	if (SGX_ENV("SGX_DUMP_CMD") && ctx->dumped_cmd++ == 3) {
		unsigned k;

		for (k = 0; k + 1 < nta; k += 2)
			fprintf(sgx_log(), "sgx: ta   %04x %08x\n",
				cmd[XPSB_TA_TA_OFF / 4 + k],
				cmd[XPSB_TA_TA_OFF / 4 + k + 1]);
		for (k = 0; k + 1 < nta_ras; k += 2)
			fprintf(sgx_log(), "sgx: tras %04x %08x\n",
				cmd[XPSB_TA_CMD_OFF / 4 + k],
				cmd[XPSB_TA_CMD_OFF / 4 + k + 1]);
		for (k = 0; k < SGX_CTX_BO_COUNT; k++)
			fprintf(sgx_log(), "sgx: bo %u bound %d va %08x size %llu\n",
				k, ctx->bound[k], (unsigned)ctx->bo[k].gpu_va,
				(unsigned long long)ctx->bo[k].size);
		for (k = 0; k < 16; k++)
			fprintf(sgx_log(), "sgx: cookie[%u] %u\n", k,
				ctx->cookie[k]);
	}
	for (i = 0; i < SGX_CTX_BO_COUNT; i++)
		if (ctx->bound[i])
			bos[nh++] = &ctx->bo[i];
	/* The texture slots whether or not the context owns them. The frame's
	 * relocation names them by buffer index, and a buffer the submit does
	 * not carry cannot be resolved - the address is left at the captured
	 * placeholder or written as zero, and the render faults on it with the
	 * texture cache as the requestor. A caller's texture in the slot is
	 * not context-owned, so the loop above skips it, and a frame whose
	 * records happen to sample nothing never adds it either. */
	for (i = 0; i < SGX_CTX_BO_COUNT && nh < SGX_SUBMIT_MAX_BO; i++) {
		unsigned q;

		if ((i != SGX_CTX_BO_TEX && i != SGX_CTX_BO_TEX2) ||
		    !ctx->bo[i].gpu_va || !ctx->bo[i].handle)
			continue;
		for (q = 0; q < nh; q++)
			if (bos[q] == &ctx->bo[i] ||
			    bos[q]->handle == ctx->bo[i].handle)
				break;
		if (q == nh)
			bos[nh++] = &ctx->bo[i];
	}
	/* And every texture the frame samples that is not one of those. The
	 * render reads them after the whole scene is binned, so they have to
	 * stay mapped until then. */
	for (i = 0; i < ctx->nframe_tex && nh < SGX_SUBMIT_MAX_BO; i++) {
		unsigned q;

		for (q = 0; q < nh; q++)
			if (bos[q] == ctx->frame_tex[i])
				break;
		if (q == nh)
			bos[nh++] = ctx->frame_tex[i];
	}

	/* Everything the frame is built from - the heap, the vertex records,
	 * the shader code - is written through write-combining mappings, and
	 * a write-combining buffer is drained by a store fence on the CPU that
	 * filled it. The kernel fences before it fires, but by then the thread
	 * may be on another CPU and the buffer that holds the last of the
	 * frame is on the one it left. Fencing here, on the CPU that wrote it,
	 * is what makes the frame whole before the ioctl. */
	__builtin_ia32_sfence();
	/* The kernel's "raster" stream is the TA-raster one: it programs the
	 * ISP and the pixel back end for the render the tiler feeds. */
	sgx_perf_submits++;
	/* What this frame names, so a later move of any of them knows to wait
	 * for it and everything else does not. */
	{
		unsigned u;

		sgx_bo_mark_busy(ctx->ws, ctx->target_bo);
		sgx_bo_mark_busy(ctx->ws, &ctx->bo[SGX_CTX_BO_TARGET]);
		for (u = 0; u < SGX_MAX_TEX_UNITS; u++)
			sgx_bo_mark_busy(ctx->ws, ctx->tex_bo[u]);
		for (u = 0; u < SGX_CTX_NFRAMEBUF; u++)
			sgx_bo_mark_busy(ctx->ws,
					 &ctx->bo[sgx_ctx_framebufs[u]]);
		/* Every buffer the kernel is handed, each texture the records
		 * sample among them. */
		for (u = 0; u < nh; u++)
			sgx_bo_mark_busy(ctx->ws, bos[u]);
	}
	/* Only a frame that actually carries an armed object asks the kernel
	 * to read the counters back, so a frame with no query outstanding
	 * costs it nothing. */
	if (sgx_frame_has_vistest(ctx))
		sgx_vistest_arm(ctx->ws);
	ret = sgx_submit_oom(ctx->ws, cmd + XPSB_TA_TA_OFF / 4, nta,
			     cmd + XPSB_TA_CMD_OFF / 4, nta_ras,
			     cmd + XPSB_TA_OOM_OFF / 4, noom, bos, nh,
			     sub_w, sub_h, &fence);
	/* Timed against dmesg, to tie a kernel stall report to its frame. */
	if (SGX_ENV("SGX_DEBUG")) {
		const struct sgx_shader *ffs = sgx_frame_fs(ctx);
		struct timespec ts;
		unsigned q, npt = 0;

		for (q = 0; q < ctx->nrange; q++)
			npt += ctx->range[q].fs && ctx->range[q].fs->pt_phase1;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		fprintf(sgx_log(), "sgx: submit at %ld.%06ld: %u range(s), "
			"%u punch-through, frame program %s, ret %d\n",
			(long)ts.tv_sec, ts.tv_nsec / 1000l, ctx->nrange, npt,
			ffs && ffs->pt_phase1 ? "punch-through" : "plain", ret);
	}
	if (ret) {
		/* The frame is gone either way, so it must not stay in the
		 * context. Leaving it there meant the next frame appended to
		 * a frame that was never submitted, and the one after that to
		 * both - so a single refusal grew without bound until
		 * something malformed reached the hardware. */
		ctx_damage_restore(ctx, dmg_off, dmg_extent);
		ctx->dmg_on = 0;
		ctx->ndmg_span = 0;
		ctx->dmg_span_bad = 0;
		/* The frame is gone and the next one is built from scratch,
		 * which is the whole of what a failed submit means here.
		 * Refusing every draw after it turned one bad frame into a
		 * client that stayed black for the rest of its life. */
		/* Reported before the frame is dropped, because dropping it is
		 * what zeroes the counts. */
		if (SGX_ENV("SGX_DEBUG") || SGX_ENV("SGX_HUD_TRACE"))
			fprintf(sgx_log(), "sgx: submit failed with %d; %u draw(s)"
				" in %u record(s) are lost and the next frame "
				"is built from scratch\n", ret, ctx->draws,
				ctx->nrange);
		sgx_context_drop_frame(ctx);
		return ret;
	}
	if (0) {
		/* Anything that failed while the frame was being built leaves
		 * records that no longer describe the geometry, and the next
		 * flush used to append to them - the submit-failure path above
		 * already drops the frame for exactly that reason. */
drop:
		/* The rectangle's origin and extent belong to the frame, not
		 * to the objects. A step that fails after they were applied
		 * used to leave the bias on the addresses and the narrowed
		 * extent in the heap, so every later frame rendered into the
		 * dead rectangle. */
		ctx_damage_restore(ctx, dmg_off, dmg_extent);
		/* Which step, not only that one did: a frame that fails to
		 * build reaches the caller as one number at the flush, and
		 * every step below returns the same -EINVAL. */
		{
			static int said;

			if (!said) {
				said = 1;
				fprintf(sgx_log(), "sgx: the frame was not built: "
					"%s returned %d - nothing it drew will "
					"appear\n", step, ret);
			}
		}
		sgx_context_drop_frame(ctx);
		return ret;
	}

	/* Whether the ISP wrote the depth surface at all: how many dwords of it
	 * are not the value the buffer was allocated with, after the render. */
	if (SGX_ENV("SGX_DEPTH_DUMP")) {
		const uint32_t *d = ctx->bo[SGX_CTX_BO_DEPTH].map;
		uint64_t n = ctx->bo[SGX_CTX_BO_DEPTH].size / 4u, q, nz = 0;

		for (q = 0; d && q < n; q++)
			if (d[q])
				nz++;
		fprintf(sgx_log(), "sgx: depth buffer %llu of %llu dwords set,"
			" [0..3] %08x %08x %08x %08x\n",
			(unsigned long long)nz, (unsigned long long)n,
			d ? d[0] : 0, d ? d[1] : 0, d ? d[2] : 0,
			d ? d[3] : 0);
	}

	if (SGX_ENV("SGX_DUMP_STATE")) {
		const uint32_t *h = ctx->bo[SGX_CTX_BO_HEAP].map;
		static const unsigned g[] = { XPSB_STATE_ISP_A, XPSB_STATE_ISP_B,
					      XPSB_STATE_ISP_C, XPSB_STATE_PDS,
					      XPSB_STATE_OUTSEL,
					      XPSB_STATE_CULL,
					      XPSB_STATE_TEXSIZE };
		unsigned q;

		/* After the submit, so the kernel's relocations are in - which
		 * is what the hardware ran, not what the driver wrote. */
		if (h)
			fprintf(sgx_log(), "sgx: state %04x %08x (mask)\n",
				xpsb_heap_state_base(h),
				h[xpsb_heap_state_base(h)]);
		for (q = 0; h && q < sizeof g / sizeof g[0]; q++) {
			int at = xpsb_heap_state_off(h, g[q]);

			if (at >= 0)
				fprintf(sgx_log(), "sgx: state %04x %08x\n",
					at, h[at]);
		}
		/* SGX_DUMP_STATE=<hex byte off>:<count> dumps any heap window
		 * after the submit; the default is the vertex PDS data
		 * segment. */
		{
			unsigned off = 0x3a0u, cnt = 24u;

			sscanf(SGX_ENVS("SGX_DUMP_STATE"), "%x:%u", &off, &cnt);
			if (cnt > 256u)
				cnt = 256u;
			for (q = 0; h && q < cnt; q++)
				fprintf(sgx_log(), "sgx: heap +0x%03x %08x\n",
					off + q * 4u, h[off / 4u + q]);
		}
	}
	ctx->last_fence = fence;
	/* The streams as they were submitted, next to the picture the submit
	 * produced, so a frame that renders its draw and one that does not can
	 * be diffed rather than guessed at. Register/value pairs, which is how
	 * both streams are built. */
	{
		const char *sp = SGX_ENVS("SGX_DUMP_STREAMS");

		if (sp && *sp) {
			static unsigned sn;
			char nm[256];
			FILE *f;

			snprintf(nm, sizeof nm, "%s-%03u.txt", sp, sn++);
			f = fopen(nm, "we");
			if (f) {
				const uint32_t *ta = cmd + XPSB_TA_TA_OFF / 4;
				const uint32_t *ra = cmd + XPSB_TA_CMD_OFF / 4;
				unsigned q;

				fprintf(f, "box %.0f,%.0f..%.0f,%.0f "
					"draws %u nidx %u nrange %u "
					"vtx_floats %u hwtcl %d dmg %d "
					"%ux%u+%u+%u sub %ux%u\n",
					ctx->last_box[0], ctx->last_box[1],
					ctx->last_box[2], ctx->last_box[3],
					ctx->draws, ctx->nidx, ctx->nrange,
					ctx->vtx_floats, ctx->hwtcl,
					ctx->dmg_on, ctx->dmg_w, ctx->dmg_h,
					ctx->dmg_x0, ctx->dmg_y0, sub_w, sub_h);
				for (q = 0; q + 1 < nta; q += 2)
					fprintf(f, "ta   %04x %08x\n",
						ta[q], ta[q + 1]);
				for (q = 0; q + 1 < nta_ras; q += 2)
					fprintf(f, "ras  %04x %08x\n",
						ra[q], ra[q + 1]);
				/* What the part will actually fetch. Written
				 * here rather than logged per vertex: a line
				 * per vertex slows the client enough to change
				 * what the caller draws. */
				if (ctx->bo[SGX_CTX_BO_VTX].map &&
				    ctx->vtx_floats) {
					const char *vb =
						ctx->bo[SGX_CTX_BO_VTX].map;
					const float *v = (const float *)
						(vb + XPSB_VTX_OFF);
					const uint16_t *ix = (const uint16_t *)
						(vb + XPSB_IDX_OFF);
					unsigned n = ctx->vtx_float_cursor /
						ctx->vtx_floats, e;

					for (q = 0; q < n; q++) {
						fprintf(f, "vtx %u:", q);
						for (e = 0; e < ctx->vtx_floats;
						     e++)
							fprintf(f, " %g",
								v[(size_t)q *
								  ctx->vtx_floats
								  + e]);
						fputc('\n', f);
					}
					fprintf(f, "idx");
					for (q = 0; q < ctx->nidx; q++)
						fprintf(f, " %u", ix[q]);
					fputc('\n', f);
					for (q = 0; q < ctx->nrange; q++)
						fprintf(f, "range %u: first %u "
							"count %u vtx_floats "
							"%u objtype %u\n", q,
							ctx->range[q].first,
							ctx->range[q].count,
							ctx->range[q].vtx_floats,
							ctx->range[q].objtype);
				}
				if (ctx->bo[SGX_CTX_BO_HEAP].map) {
					const uint32_t *h =
						ctx->bo[SGX_CTX_BO_HEAP].map;

					for (q = 0; q < 0x1400; q++)
						if (h[q])
							fprintf(f, "heap %03x "
								"%08x\n", q,
								h[q]);
				}
				fclose(f);
			}
		}
	}
	/* Every submit, including the ones a split makes - SGX_DUMP_RT is on
	 * the pipe flush and never sees those. */
	{
		const char *dp = SGX_ENVS("SGX_DUMP_SUBMIT");
		const char *df = SGX_ENVS("SGX_DUMP_SUBMIT_FROM");
		const char *dt = SGX_ENVS("SGX_DUMP_SUBMIT_TO");
		static unsigned sq;

		/* A whole-target dump per submit fills the disk in one run, so
		 * a range keeps it to the submits under examination. */
		if (dp && *dp && (!df || !*df || sq >= (unsigned)atoi(df)) &&
		    (!dt || !*dt || sq <= (unsigned)atoi(dt))) {
			char nm[256];

			snprintf(nm, sizeof nm, "%s-%03u-%ux%u+%u+%u.ppm", dp,
				 sq, ctx->dmg_on > 0 ? ctx->dmg_w : ctx->fb.width,
				 ctx->dmg_on > 0 ? ctx->dmg_h : ctx->fb.height,
				 ctx->dmg_on > 0 ? ctx->dmg_x0 : 0u,
				 ctx->dmg_on > 0 ? ctx->dmg_y0 : 0u);
			ctx_damage_restore(ctx, dmg_off, dmg_extent);
			dmg_off = 0;
			dmg_extent = 0;
			sgx_dump_target(ctx, nm);
		}
		if (dp && *dp)
			sq++;
	}
	ctx_damage_restore(ctx, dmg_off, dmg_extent);
	/* A pass of a two-plane frame leaves the frame for the next; that
	 * one rewrites the template the render reads, so it waits. */
	if (ctx->pass_keep)
		return sgx_wait_idle(ctx->ws);
	if (!ctx->draws && ctx->zclear_on && !ctx->depth_discard &&
	    !SGX_ENV("SGX_NO_ZCLEAR_FILL"))
		ctx_fill_depth(ctx);
	ctx->dmg_on = 0;
	ctx->ndmg_span = 0;
	ctx->dmg_span_bad = 0;
	/* A clearing pass covered every region with its background object, so
	 * every region's depth was stored and the buffer is whole. A damage
	 * pass stored a different layout over part of it, so it is not. Any
	 * other pass leaves the answer as it was: what it touched it
	 * re-stored, what it left empty kept the depth already there. */
	if (ctx->depth_discard)
		ctx->depth_stored = 0;
	else if (ctx->clear_on || ctx->zclear_on || ctx->clear_object)
		ctx->depth_stored = 1;
	else if (dmg_off)
		ctx->depth_stored = 0;
	if (ctx->depth_bo)
		ctx->depth_bo->zs_valid = (unsigned)ctx->depth_stored;
	ctx->depth_discard = 0;
	ctx->clear_object = 0;
	sgx_context_drop_frame(ctx);
	ctx->flushes++;
	ctx_pipeline_next(ctx);
	return 0;
}
