/* The driver-side context - see sgx_context.h.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include "sgx_context.h"
#include "sgx_cookie.h"
#include "sgx_drm.h"
#include "xpsb_frame.h"
#include "sgx_sampler.h"

#include <string.h>
#include <errno.h>

/* SGX535 rev 1.2.1 enables neither workaround; see sgx_cookie.h. */
static const struct sgx_cookie_caps sgx_caps = { 0, 0 };

/* Which window each object belongs in. Not an allocator choice - the hardware
 * reaches them through different requestors. */
static const uint32_t sgx_ctx_window[SGX_CTX_BO_COUNT] = {
	[SGX_CTX_BO_PARAM]    = SGX_VM_PARAM,
	[SGX_CTX_BO_HEAP]     = SGX_VM_PDS,
	[SGX_CTX_BO_TARGET]   = SGX_VM_SURFACE,
	[SGX_CTX_BO_RASTGEOM] = SGX_VM_RASTGEOM,
};

int sgx_context_init(struct sgx_context *ctx, struct sgx_winsys *ws)
{
	if (!ctx || !ws)
		return -EINVAL;
	memset(ctx, 0, sizeof(*ctx));
	ctx->ws = ws;
	ctx->isp_dirty = 1;
	return 0;
}

void sgx_context_fini(struct sgx_context *ctx)
{
	unsigned i;

	if (!ctx)
		return;
	/* The context owns its four objects, so it releases them. Zeroing the
	 * struct without this leaves them bound in the kernel for the lifetime
	 * of the file descriptor. */
	for (i = 0; i < SGX_CTX_BO_COUNT; i++)
		if (ctx->bound[i])
			sgx_bo_free(ctx->ws, &ctx->bo[i]);
	memset(ctx, 0, sizeof(*ctx));
}

static int ctx_alloc(struct sgx_context *ctx, enum sgx_ctx_bo which,
		     uint64_t size)
{
	int ret;

	if (ctx->bound[which])
		return 0;
	ret = sgx_bo_new(ctx->ws, &ctx->bo[which], size, 0);
	if (ret)
		return ret;
	ret = sgx_bo_bind(ctx->ws, &ctx->bo[which], sgx_ctx_window[which]);
	if (ret)
		return ret;
	ctx->bound[which] = 1;
	return 0;
}

int sgx_set_framebuffer(struct sgx_context *ctx,
			const struct sgx_framebuffer *fb)
{
	uint64_t target_size;
	int ret;

	if (!ctx || !fb || !fb->width || !fb->height)
		return -EINVAL;
	/* 12-bit extent fields; beyond this the cookie cannot describe it */
	if (fb->width > 4096 || fb->height > 4096)
		return -EINVAL;

	ctx->fb = *fb;
	sgx_scene_info(&sgx_caps, fb->width, fb->height, ctx->cookie,
		       &ctx->scene_size, &ctx->clear_start, &ctx->clear_pages);
	ctx->cookie_valid = 1;

	/* The parameter heap has to hold the whole scene: cookie[7] through
	 * cookie[11] are offsets into one contiguous allocation, so this is a
	 * floor and not an estimate. */
	ret = ctx_alloc(ctx, SGX_CTX_BO_PARAM, ctx->scene_size);
	if (ret)
		return ret;
	ret = ctx_alloc(ctx, SGX_CTX_BO_HEAP, 0x20000);
	if (ret)
		return ret;
	ret = ctx_alloc(ctx, SGX_CTX_BO_RASTGEOM, 0x10000);
	if (ret)
		return ret;

	target_size = (uint64_t)fb->width * fb->height * 4;
	return ctx_alloc(ctx, SGX_CTX_BO_TARGET, target_size);
}

static void ctx_update_state(struct sgx_context *ctx);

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
	ctx->isp_word0 = sgx_isp_word0(&ctx->dsa);
	ctx->isp_word2 = sgx_isp_word2(&ctx->dsa.stencil[0]);
	ctx->raster_word = sgx_raster_word(&ctx->rast);
	ctx->isp_dirty = 0;
}

/* What the bound programs need in the sa bank. Each program's nsecattr is its
 * own requirement counted from sa0, so the bank has to satisfy the larger of
 * the two rather than their sum - they are not concatenated, they overlap. */
static void ctx_update_sa(struct sgx_context *ctx)
{
	unsigned v = ctx->vs ? ctx->vs->nsecattr : 0;
	unsigned f = ctx->fs ? ctx->fs->nsecattr : 0;

	ctx->sa_dwords = v > f ? v : f;
}

int sgx_bind_vs(struct sgx_context *ctx, const struct sgx_shader *vs)
{
	if (!ctx)
		return -EINVAL;
	if (vs && !vs->compiled)
		return -EINVAL;
	if (vs && vs->stage != UIR_STAGE_VERTEX)
		return -EINVAL;
	ctx->vs = vs;
	ctx_update_sa(ctx);
	return 0;
}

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
	}
	/* Recount rather than track: unbinding the highest unit has to shrink
	 * it, and a stale count submits a unit with no view. */
	ctx->nviews = 0;
	for (unsigned i = 0; i < SGX_MAX_SAMPLERS; i++)
		if (ctx->view_bound & (1u << i))
			ctx->nviews = i + 1;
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
	return 0;
}

/* Write each bound unit's pair of words into the heap. The captured layout
 * puts unit 0 at XPSB_TEXCTL_OFF and the units are two dwords apart. */
static int ctx_emit_samplers(struct sgx_context *ctx)
{
	uint32_t *heap;
	unsigned i;

	if (!ctx->nviews)
		return 0;
	if (!ctx->bo[SGX_CTX_BO_HEAP].map)
		return -EINVAL;
	heap = ctx->bo[SGX_CTX_BO_HEAP].map;

	for (i = 0; i < ctx->nviews; i++) {
		uint32_t w0 = 0, w1 = 0;
		uint64_t at = XPSB_TEXCTL_OFF / 4 + (uint64_t)i * 2;

		if (!(ctx->view_bound & (1u << i)))
			continue;
		if (sgx_sampler_words(&ctx->views[i], &ctx->samplers[i],
				      &w0, &w1) != SGX_SAMPLER_OK)
			return -EINVAL;
		if ((at + 2) * 4 > ctx->bo[SGX_CTX_BO_HEAP].size)
			return -ENOSPC;
		heap[at] = w0;
		heap[at + 1] = w1;
		ctx->tex_emitted++;
	}
	return 0;
}

int sgx_draw(struct sgx_context *ctx, unsigned vertex_count)
{
	if (!ctx || !vertex_count)
		return -EINVAL;
	if (!ctx->cookie_valid)
		return -EINVAL;		/* no framebuffer bound */
	/* No fixed-function path exists on this hardware, so a draw without
	 * both programs has nothing to run. */
	if (!ctx->vs || !ctx->fs)
		return -EINVAL;
	ctx_update_state(ctx);
	ctx->draws++;
	return 0;
}

/* Copy each bound program's literal pool into the heap object, at the offset
 * its pool_base names. The secondary PDS program DMAs it from there into the
 * sa bank; see work/uniform-abi/. */
static int ctx_upload_pools(struct sgx_context *ctx)
{
	const struct sgx_shader *sh[2];
	unsigned i;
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
		end = (uint64_t)(sh[i]->pool_base + sh[i]->pool_dwords) * 4;
		if (end > ctx->bo[SGX_CTX_BO_HEAP].size)
			return -ENOSPC;
		memcpy(dst + sh[i]->pool_base, sh[i]->pool,
		       sh[i]->pool_dwords * sizeof(uint32_t));
		ctx->uploads++;
	}
	return 0;
}

int sgx_flush(struct sgx_context *ctx)
{
	uint32_t ta[512], ta_ras[512], ras[512];
	unsigned nta, nta_ras, nras;
	struct sgx_bo *bos[SGX_CTX_BO_COUNT];
	unsigned nh = 0, i;
	int fence = -1;
	int ret;

	if (!ctx)
		return -EINVAL;
	if (!ctx->draws)
		return 0;		/* nothing to do, and not an error */
	if (!ctx->cookie_valid)
		return -EINVAL;

	ctx_update_state(ctx);

	/* The programs' constants have to be in the sa bank before the code
	 * runs. Uploading them at flush rather than at bind is what makes two
	 * draws with the same shaders cost one upload. */
	ret = ctx_upload_pools(ctx);
	if (ret)
		return ret;
	ret = ctx_emit_samplers(ctx);
	if (ret)
		return ret;

	nta     = xpsb_gen_ta_stream(ta);
	nta_ras = xpsb_gen_ta_raster_stream(ta_ras, (int)ctx->fb.width,
					    (int)ctx->fb.height);
	nras    = xpsb_gen_raster_stream(ras, (int)ctx->fb.width,
					 (int)ctx->fb.height);
	if (!nta || !nras)
		return -EINVAL;
	(void)nta_ras;

	for (i = 0; i < SGX_CTX_BO_COUNT; i++)
		if (ctx->bound[i])
			bos[nh++] = &ctx->bo[i];

	ret = sgx_submit(ctx->ws, ta, nta, ras, nras, bos, nh,
			 ctx->fb.width, ctx->fb.height, &fence);
	if (ret)
		return ret;

	ctx->last_fence = fence;
	ctx->draws = 0;
	ctx->flushes++;
	return 0;
}
