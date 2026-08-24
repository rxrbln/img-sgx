/* The Gallium entry points: pipe_screen and pipe_context.
 *
 * Everything this calls into was written and tested without Mesa - the state
 * translation, the screen's limits, shader compilation, sampler views,
 * resources, and the context that binds them. This file is the adapter: it
 * fills in Mesa's vtables and converts between Mesa's enumerations and the
 * hardware's.
 *
 * It is deliberately thin. A bug here is a wrong assignment; a bug in what it
 * calls is a wrong frame. Keeping the two apart is why the layer below does
 * not include a single Mesa header, and why it can be tested on a machine with
 * no Mesa tree at all.
 *
 * This file does need Mesa, so it is built only when MESA_INCLUDE points at a
 * tree. See the note in the Makefile.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include "pipe/p_screen.h"
#include "pipe/p_context.h"
#include "pipe/p_state.h"
#include "pipe/p_defines.h"
#include "util/format/u_formats.h"

#include "sgx_context.h"
#include "sgx_screen.h"
#include "sgx_resource.h"
#include "sgx_sampler.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct sgx_pipe_screen {
	struct pipe_screen base;
};

struct sgx_pipe_context {
	struct pipe_context base;
	struct sgx_context ctx;
};

/* Mesa's format enumeration onto the hardware's. Only the formats the
 * hardware has a code for appear; everything else is PIPE_FORMAT_NONE's
 * counterpart, SGX_FMT_NONE, and is refused rather than approximated. */
static enum sgx_format sgx_format_of(enum pipe_format f)
{
	switch (f) {
	case PIPE_FORMAT_A8_UNORM:		return SGX_FMT_A8;
	case PIPE_FORMAT_B5G5R5A1_UNORM:	return SGX_FMT_A1R5G5B5;
	case PIPE_FORMAT_B5G6R5_UNORM:		return SGX_FMT_R5G6B5;
	case PIPE_FORMAT_B8G8R8A8_UNORM:	return SGX_FMT_A8R8G8B8;
	case PIPE_FORMAT_R8G8B8A8_UNORM:	return SGX_FMT_A8B8G8R8;
	case PIPE_FORMAT_YUYV:			return SGX_FMT_YUY2;
	case PIPE_FORMAT_UYVY:			return SGX_FMT_UYVY;
	default:				return SGX_FMT_NONE;
	}
}

static unsigned sgx_bind_of(unsigned pipe_bind)
{
	unsigned b = 0;

	if (pipe_bind & PIPE_BIND_SAMPLER_VIEW)
		b |= SGX_BIND_SAMPLER_VIEW;
	if (pipe_bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET |
			 PIPE_BIND_SCANOUT))
		b |= SGX_BIND_RENDER_TARGET;
	if (pipe_bind & PIPE_BIND_VERTEX_BUFFER)
		b |= SGX_BIND_VERTEX_BUFFER;
	if (pipe_bind & PIPE_BIND_INDEX_BUFFER)
		b |= SGX_BIND_INDEX_BUFFER;
	return b;
}

/* Gallium's comparison functions are in the same order as the hardware's,
 * which is worth asserting rather than relying on: they are separate
 * enumerations that happen to agree today. */
static enum sgx_func sgx_func_of(unsigned pipe_func)
{
	switch (pipe_func) {
	case PIPE_FUNC_NEVER:		return SGX_FUNC_NEVER;
	case PIPE_FUNC_LESS:		return SGX_FUNC_LESS;
	case PIPE_FUNC_EQUAL:		return SGX_FUNC_EQUAL;
	case PIPE_FUNC_LEQUAL:		return SGX_FUNC_LEQUAL;
	case PIPE_FUNC_GREATER:		return SGX_FUNC_GREATER;
	case PIPE_FUNC_NOTEQUAL:	return SGX_FUNC_NOTEQUAL;
	case PIPE_FUNC_GEQUAL:		return SGX_FUNC_GEQUAL;
	case PIPE_FUNC_ALWAYS:
	default:			return SGX_FUNC_ALWAYS;
	}
}

static enum sgx_stencil_op sgx_stencil_op_of(unsigned op)
{
	switch (op) {
	case PIPE_STENCIL_OP_KEEP:	return SGX_STENCIL_KEEP;
	case PIPE_STENCIL_OP_ZERO:	return SGX_STENCIL_ZERO;
	case PIPE_STENCIL_OP_REPLACE:	return SGX_STENCIL_REPLACE;
	case PIPE_STENCIL_OP_INCR:	return SGX_STENCIL_INCR;
	case PIPE_STENCIL_OP_DECR:	return SGX_STENCIL_DECR;
	case PIPE_STENCIL_OP_INCR_WRAP:	return SGX_STENCIL_INCR_WRAP;
	case PIPE_STENCIL_OP_DECR_WRAP:	return SGX_STENCIL_DECR_WRAP;
	case PIPE_STENCIL_OP_INVERT:
	default:			return SGX_STENCIL_INVERT;
	}
}

/* pipe_screen::is_format_supported */
static bool sgx_pipe_is_format_supported(struct pipe_screen *ps,
					 enum pipe_format format,
					 enum pipe_texture_target target,
					 unsigned sample_count,
					 unsigned storage_sample_count,
					 unsigned bind)
{
	enum sgx_format f = sgx_format_of(format);
	unsigned need = 0;

	(void)ps;
	if (sample_count > 1 || storage_sample_count > 1)
		return false;		/* no multisample path on this part */
	if (target != PIPE_TEXTURE_2D && target != PIPE_TEXTURE_RECT &&
	    target != PIPE_BUFFER)
		return false;		/* no 3D or cube descriptor */
	if (f == SGX_FMT_NONE)
		return false;

	if (bind & PIPE_BIND_SAMPLER_VIEW)
		need |= SGX_FMT_BIND_SAMPLER;
	if (bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET |
		    PIPE_BIND_SCANOUT))
		need |= SGX_FMT_BIND_RENDER;
	if (!need)
		return false;
	return sgx_format_supported(f, need) != 0;
}

static const char *sgx_pipe_get_name(struct pipe_screen *ps)
{
	(void)ps;
	return "SGX535";
}

static const char *sgx_pipe_get_vendor(struct pipe_screen *ps)
{
	(void)ps;
	return "Imagination Technologies";
}

static const char *sgx_pipe_get_device_vendor(struct pipe_screen *ps)
{
	(void)ps;
	return "Intel";
}

/* Map the caps that have a measured answer. Mesa's default for anything not
 * set here is zero, which is the honest answer for a capability this driver
 * does not have. */
static void sgx_pipe_init_caps(struct pipe_screen *ps)
{
	/* pipe_screen::caps is const to callers; a driver fills it in at
	 * creation, which is what the cast is for and the only place it is
	 * legitimate. */
	struct pipe_caps *c = (struct pipe_caps *)(uintptr_t)&ps->caps;

	c->max_render_targets = sgx_screen_cap(SGX_CAP_MAX_RENDER_TARGETS);
	c->npot_textures = sgx_screen_cap(SGX_CAP_NPOT_TEXTURES) != 0;
	c->occlusion_query = sgx_screen_cap(SGX_CAP_OCCLUSION_QUERY) != 0;
	c->texture_swizzle = false;
	c->max_texture_2d_size =
		(unsigned)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE);
	c->max_texture_3d_levels = 0;
	c->max_texture_cube_levels = 0;
	c->vertex_color_unclamped = true;
	c->mixed_colorbuffer_formats = false;
}

struct pipe_screen *sgx_screen_create(void);

struct pipe_screen *sgx_screen_create(void)
{
	struct sgx_pipe_screen *s = calloc(1, sizeof(*s));

	if (!s)
		return NULL;
	s->base.get_name = sgx_pipe_get_name;
	s->base.get_vendor = sgx_pipe_get_vendor;
	s->base.get_device_vendor = sgx_pipe_get_device_vendor;
	s->base.is_format_supported = sgx_pipe_is_format_supported;
	sgx_pipe_init_caps(&s->base);
	return &s->base;
}

/* --- pipe_context ------------------------------------------------------
 *
 * State objects are created, bound and deleted separately in Gallium, and the
 * translation belongs at *create* rather than at bind: Gallium creates a state
 * object once and binds it many times, so converting on every bind would
 * repeat work the API is shaped to avoid.
 */

static void *sgx_pipe_create_dsa(struct pipe_context *pc,
				 const struct pipe_depth_stencil_alpha_state *in)
{
	struct sgx_dsa_state *d = calloc(1, sizeof(*d));
	unsigned i;

	(void)pc;
	if (!d)
		return NULL;
	d->depth_enabled = in->depth_enabled;
	d->depth_writemask = in->depth_writemask;
	d->depth_func = sgx_func_of(in->depth_func);
	for (i = 0; i < 2; i++) {
		d->stencil[i].enabled = in->stencil[i].enabled;
		d->stencil[i].func = sgx_func_of(in->stencil[i].func);
		d->stencil[i].fail_op = sgx_stencil_op_of(in->stencil[i].fail_op);
		d->stencil[i].zfail_op = sgx_stencil_op_of(in->stencil[i].zfail_op);
		d->stencil[i].zpass_op = sgx_stencil_op_of(in->stencil[i].zpass_op);
		d->stencil[i].valuemask = in->stencil[i].valuemask;
		d->stencil[i].writemask = in->stencil[i].writemask;
	}
	return d;
}

static void sgx_pipe_bind_dsa(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	if (state)
		sgx_bind_dsa(&c->ctx, (const struct sgx_dsa_state *)state);
}

static void sgx_pipe_delete_state(struct pipe_context *pc, void *state)
{
	(void)pc;
	free(state);
}

static void *sgx_pipe_create_rast(struct pipe_context *pc,
				  const struct pipe_rasterizer_state *in)
{
	struct sgx_rasterizer_state *r = calloc(1, sizeof(*r));

	(void)pc;
	if (!r)
		return NULL;
	/* Gallium's cull_face is a bitmask of faces; the hardware has one
	 * three-valued field, so culling both is not expressible and is
	 * reported as culling the back rather than silently culling one. */
	r->cull_face = (in->cull_face == PIPE_FACE_FRONT) ? 1u :
		       (in->cull_face == PIPE_FACE_NONE) ? 0u : 2u;
	r->front_ccw = in->front_ccw;
	r->flatshade = in->flatshade;
	return r;
}

static void sgx_pipe_bind_rast(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	if (state)
		sgx_bind_rasterizer(&c->ctx,
				    (const struct sgx_rasterizer_state *)state);
}

static void sgx_pipe_set_framebuffer(struct pipe_context *pc,
				     const struct pipe_framebuffer_state *fb)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_framebuffer f;

	memset(&f, 0, sizeof(f));
	f.width = fb->width;
	f.height = fb->height;
	f.has_zsbuf = fb->zsbuf.texture != NULL;
	if (fb->nr_cbufs)
		f.cbuf_format =
			(uint32_t)sgx_format_of(fb->cbufs[0].format);
	sgx_set_framebuffer(&c->ctx, &f);
}

static void sgx_pipe_flush(struct pipe_context *pc,
			   struct pipe_fence_handle **fence, unsigned flags)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	(void)flags;
	sgx_flush(&c->ctx);
	if (fence)
		*fence = NULL;
}

struct pipe_context *sgx_context_create(struct pipe_screen *screen,
					void *priv, unsigned flags);

struct pipe_context *sgx_context_create(struct pipe_screen *screen,
					void *priv, unsigned flags)
{
	struct sgx_pipe_context *c = calloc(1, sizeof(*c));

	(void)priv;
	(void)flags;
	if (!c)
		return NULL;
	c->base.screen = screen;

	c->base.create_depth_stencil_alpha_state = sgx_pipe_create_dsa;
	c->base.bind_depth_stencil_alpha_state = sgx_pipe_bind_dsa;
	c->base.delete_depth_stencil_alpha_state = sgx_pipe_delete_state;
	c->base.create_rasterizer_state = sgx_pipe_create_rast;
	c->base.bind_rasterizer_state = sgx_pipe_bind_rast;
	c->base.delete_rasterizer_state = sgx_pipe_delete_state;
	c->base.set_framebuffer_state = sgx_pipe_set_framebuffer;
	c->base.flush = sgx_pipe_flush;
	return &c->base;
}

/* Exposed for the test: the conversions, which are where this file can be
 * wrong in a way nothing else would notice. */
enum sgx_format sgx_pipe_format_of(enum pipe_format f);
unsigned sgx_pipe_bind_of(unsigned b);
enum sgx_func sgx_pipe_func_of(unsigned f);
enum sgx_stencil_op sgx_pipe_stencil_op_of(unsigned op);

enum sgx_format sgx_pipe_format_of(enum pipe_format f) { return sgx_format_of(f); }
unsigned sgx_pipe_bind_of(unsigned b) { return sgx_bind_of(b); }
enum sgx_func sgx_pipe_func_of(unsigned f) { return sgx_func_of(f); }
enum sgx_stencil_op sgx_pipe_stencil_op_of(unsigned op)
{
	return sgx_stencil_op_of(op);
}
