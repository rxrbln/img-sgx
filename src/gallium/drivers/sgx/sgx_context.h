/* The driver-side context: what a Gallium pipe_context holds and does, in
 * plain structs.
 *
 * This is the layer that has been missing between the reverse engineering and
 * a Mesa driver. sgx_state.c translates one piece of state at a time; this
 * decides what a draw and a flush actually do with the results - which objects
 * a frame needs, in which address window, and what reaches the kernel.
 *
 * No Mesa tree is required. The fields mirror Gallium's names so wiring a real
 * pipe_context to it is assignment rather than translation, and the whole thing
 * is testable on the host today, which a real pipe_context would not be.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SGX_CONTEXT_H_
#define _SGX_CONTEXT_H_

#include <stdint.h>

#include "sgx_state.h"
#include "sgx_shader.h"
#include "sgx_sampler.h"
#include "sgx_winsys.h"

/* The objects a frame needs, one per address window. The SGX reaches these
 * through different requestors with different base registers, so which window
 * an object lives in is a property of what it is, not an allocator choice. */
enum sgx_ctx_bo {
	SGX_CTX_BO_PARAM,	/* the parameter heap the DPM fills */
	SGX_CTX_BO_HEAP,	/* state, PDS programs and USSE code */
	SGX_CTX_BO_TARGET,	/* the render target */
	SGX_CTX_BO_RASTGEOM,	/* raster geometry */
	SGX_CTX_BO_COUNT
};

struct sgx_framebuffer {
	uint32_t width, height;
	uint32_t cbuf_format;
	int has_zsbuf;
};

struct sgx_context {
	struct sgx_winsys *ws;
	struct sgx_bo bo[SGX_CTX_BO_COUNT];
	int bound[SGX_CTX_BO_COUNT];

	struct sgx_framebuffer fb;
	struct sgx_dsa_state dsa;
	struct sgx_rasterizer_state rast;

	/* what the state translation produced, recomputed on bind rather than
	 * on draw - Gallium binds state objects far less often than it draws */
	uint32_t isp_word0, isp_word2, raster_word;
	int isp_dirty;

	/* the scene cookie, from the framebuffer size */
	uint32_t cookie[16];
	uint32_t scene_size, clear_start, clear_pages;
	int cookie_valid;

	/* The bound programs. A draw without both is refused: the hardware has
	 * no fixed-function fallback, so there is nothing to fall back to. */
	const struct sgx_shader *vs, *fs;

	/* Sampler units. A view and a state are separate objects in Gallium and
	 * separate here, but the hardware has one pair of words per unit, so
	 * they are combined when the frame is built rather than at bind. */
	struct sgx_sampler_view views[SGX_MAX_SAMPLERS];
	struct sgx_sampler_state samplers[SGX_MAX_SAMPLERS];
	unsigned view_bound;		/* bitmask of units with a view    */
	unsigned nviews;		/* highest bound unit, plus one    */

	/* The secondary attribute bank the bound programs need filled before
	 * they run, recomputed on bind. A flush uploads it. */
	unsigned sa_dwords;
	unsigned uploads;	/* pools uploaded, for the test to count */
	unsigned tex_emitted;	/* sampler word pairs written            */

	unsigned draws;		/* draws accumulated since the last flush */
	unsigned flushes;
	int last_fence;		/* out fence of the most recent flush, or -1 */
};

int sgx_context_init(struct sgx_context *ctx, struct sgx_winsys *ws);
void sgx_context_fini(struct sgx_context *ctx);

/* pipe_context::set_framebuffer_state. Sizes the scene and allocates whatever
 * the new size needs; a resize is what makes the parameter heap grow. */
int sgx_set_framebuffer(struct sgx_context *ctx,
			const struct sgx_framebuffer *fb);

/* pipe_context::bind_depth_stencil_alpha_state and ::bind_rasterizer_state */
void sgx_bind_dsa(struct sgx_context *ctx, const struct sgx_dsa_state *dsa);
void sgx_bind_rasterizer(struct sgx_context *ctx,
			 const struct sgx_rasterizer_state *r);

/* pipe_context::bind_vs_state and ::bind_fs_state. A shader that did not
 * compile is refused here rather than at draw time, because by draw time the
 * caller has no way to know which of the two was bad. */
int sgx_bind_vs(struct sgx_context *ctx, const struct sgx_shader *vs);
int sgx_bind_fs(struct sgx_context *ctx, const struct sgx_shader *fs);

/* pipe_context::set_sampler_views and ::bind_sampler_states. A NULL view
 * unbinds the unit. The view is validated here rather than at draw, so a
 * texture the descriptor cannot express is reported while the caller still
 * knows which one it was. */
int sgx_set_sampler_view(struct sgx_context *ctx, unsigned unit,
			 const struct sgx_sampler_view *v);
int sgx_bind_sampler_state(struct sgx_context *ctx, unsigned unit,
			   const struct sgx_sampler_state *st);

/* pipe_context::draw_vbo, reduced to what the hardware needs to know */
int sgx_draw(struct sgx_context *ctx, unsigned vertex_count);

/* pipe_context::flush. Builds the streams and submits them. */
int sgx_flush(struct sgx_context *ctx);

#endif
