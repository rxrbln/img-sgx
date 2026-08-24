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
#include "tgsi_parse.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct sgx_pipe_screen {
	struct pipe_screen base;
	int fd;
	struct sgx_winsys *ws;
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

struct pipe_screen *sgx_screen_create(int fd);
struct pipe_screen *sgx_screen_create_ws(struct sgx_winsys *ws);

/* pipe_context::destroy. Mesa calls this unconditionally when a context goes
 * away - it is not optional, and leaving it NULL is a crash on teardown rather
 * than a missing feature. */
static void sgx_pipe_context_destroy(struct pipe_context *pc)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	if (!c)
		return;
	/* releases the objects the context owns */
	sgx_context_fini(&c->ctx);
	free(c);
}

/* pipe_screen::destroy, likewise. The screen owns the winsys it created from
 * the file descriptor, so it closes it. */
static void sgx_pipe_screen_destroy(struct pipe_screen *ps)
{
	struct sgx_pipe_screen *s = (struct sgx_pipe_screen *)ps;

	if (!s)
		return;
	if (s->ws)
		sgx_winsys_destroy(s->ws);
	free(s);
}

/* Acquiring the device and building the screen are separate, because they fail
 * for different reasons and because a test needs the second without the first.
 * sgx_winsys_create_drm() checks the device really is one of ours - it reads
 * the address windows back through GET_PARAM - so an fd for something else
 * fails here rather than at the first submit. */
struct pipe_screen *sgx_screen_create(int fd)
{
	struct sgx_winsys *ws = NULL;

	if (fd >= 0) {
		ws = sgx_winsys_create_drm(fd);
		if (!ws)
			return NULL;
	}
	return sgx_screen_create_ws(ws);
}

struct pipe_screen *sgx_screen_create_ws(struct sgx_winsys *ws)
{
	struct sgx_pipe_screen *s = calloc(1, sizeof(*s));

	if (!s)
		return NULL;
	s->fd = -1;
	s->ws = ws;
	s->base.destroy = sgx_pipe_screen_destroy;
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

/* pipe_context::create_fs_state and ::create_vs_state.
 *
 * Gallium hands over a token stream, so this is where the decoder and the
 * compiler meet Mesa. A shader that does not compile returns NULL rather than
 * a broken object: by bind time the caller no longer knows which shader it
 * was, and by draw time neither does anything else. */
static void *sgx_pipe_create_shader(struct pipe_context *pc,
				    const struct pipe_shader_state *st,
				    int stage)
{
	struct sgx_shader *sh;
	struct tgsi_insn insns[256];
	unsigned n = 0;
	int tstage = 0;

	(void)pc;
	/* NIR is not handled. A driver that quietly accepted it would compile
	 * whatever the tokens pointer happened to hold. */
	if (!st || st->type != PIPE_SHADER_IR_TGSI || !st->tokens)
		return NULL;

	/* The length comes from the header, not from a guess. tgsi_header
	 * carries HeaderSize in bits [7:0] and BodySize in [31:8], and the
	 * total is header plus body. Passing a fixed upper bound instead reads
	 * past the end of whatever Mesa allocated - which is what the first
	 * version of this did. */
	{
		const uint32_t *tok = (const uint32_t *)st->tokens;
		unsigned hdr = tok[0] & 0xffu;
		unsigned body = (tok[0] >> 8) & 0xffffffu;
		unsigned ntok = hdr + body;

		if (!hdr || ntok < 2 || ntok > 65536)
			return NULL;
		if (tgsi_parse_tokens(tok, ntok, insns, 256, &n, &tstage) !=
		    TGSI_PARSE_OK)
			return NULL;
	}

	sh = calloc(1, sizeof(*sh));
	if (!sh)
		return NULL;
	if (sgx_shader_from_tgsi(sh, stage, insns, n, NULL, 0, NULL, 0) !=
	    SGX_SHADER_OK) {
		free(sh);
		return NULL;
	}
	return sh;
}

static void *sgx_pipe_create_fs(struct pipe_context *pc,
				const struct pipe_shader_state *st)
{
	return sgx_pipe_create_shader(pc, st, UIR_STAGE_FRAGMENT);
}

static void *sgx_pipe_create_vs(struct pipe_context *pc,
				const struct pipe_shader_state *st)
{
	return sgx_pipe_create_shader(pc, st, UIR_STAGE_VERTEX);
}

static void sgx_pipe_bind_fs(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	sgx_bind_fs(&c->ctx, (const struct sgx_shader *)state);
}

static void sgx_pipe_bind_vs(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	sgx_bind_vs(&c->ctx, (const struct sgx_shader *)state);
}

/* pipe_context::set_vertex_buffers and the vertex element state.
 *
 * Gallium describes a vertex any way the application likes; the hardware's
 * record is eleven floats. The conversion is by element index: the first is
 * the position, the second the colour, the third a coordinate set. */
/* Only 32-bit float vertex data, and the component count with it. */
static unsigned sgx_pipe_float_comps(uint8_t f)
{
	/* pipe_vertex_element stores only the low eight bits of the format. */
	if (f == (uint8_t)PIPE_FORMAT_R32_FLOAT)          return 1;
	if (f == (uint8_t)PIPE_FORMAT_R32G32_FLOAT)       return 2;
	if (f == (uint8_t)PIPE_FORMAT_R32G32B32_FLOAT)    return 3;
	if (f == (uint8_t)PIPE_FORMAT_R32G32B32A32_FLOAT) return 4;
	return 0;
}

struct sgx_pipe_velems {
	struct sgx_vertex_element el[SGX_MAX_VERTEX_ELEMENTS];
	unsigned n;
};

static void *sgx_pipe_create_velems(struct pipe_context *pc, unsigned n,
				    const struct pipe_vertex_element *el)
{
	static const unsigned slot_of[3] = { 0, 4, 8 };
	struct sgx_pipe_velems *v;
	unsigned i;

	(void)pc;
	if (!el || n > SGX_MAX_VERTEX_ELEMENTS)
		return NULL;
	v = calloc(1, sizeof(*v));
	if (!v)
		return NULL;
	for (i = 0; i < n; i++) {
		unsigned ncomp = sgx_pipe_float_comps(el[i].src_format);

		/* Anything that is not plain 32-bit floats would need a
		 * conversion this does not do, and drawing it as if it were
		 * floats would be worse than refusing it. */
		if (!ncomp) {
			free(v);
			return NULL;
		}
		v->el[i].src_offset = el[i].src_offset;
		v->el[i].vb_index = el[i].vertex_buffer_index;
		v->el[i].ncomp = ncomp;
		v->el[i].stride = el[i].src_stride;
		v->el[i].slot = slot_of[i < 3 ? i : 2];
	}
	v->n = n;
	return v;
}

static void sgx_pipe_bind_velems(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_velems *v = state;

	if (!v)
		sgx_set_vertex_elements(&c->ctx, NULL, 0);
	else
		sgx_set_vertex_elements(&c->ctx, v->el, v->n);
}

static void sgx_pipe_delete_velems(struct pipe_context *pc, void *state)
{
	(void)pc;
	free(state);
}

static void sgx_pipe_set_vertex_buffers(struct pipe_context *pc, unsigned n,
					const struct pipe_vertex_buffer *vb)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_vertex_buffer out[SGX_MAX_VERTEX_ELEMENTS];
	unsigned i;

	memset(out, 0, sizeof out);
	if (!vb || n > SGX_MAX_VERTEX_ELEMENTS) {
		sgx_set_vertex_buffers(&c->ctx, NULL, 0);
		return;
	}
	for (i = 0; i < n; i++) {
		struct sgx_resource *r = (struct sgx_resource *)vb[i].buffer.resource;
		void *p = NULL;

		if (vb[i].is_user_buffer) {
			out[i].data = vb[i].buffer.user;
			out[i].size = (uint64_t)-1;
		} else if (r && sgx_resource_map(r, c->ctx.ws, &p) ==
			   SGX_RESOURCE_OK) {
			out[i].data = p;
			out[i].size = r->bo.size;
		}
		out[i].offset = vb[i].buffer_offset;
		/* Mesa moved the stride into the element state; it is the same
		 * value for every element that names this buffer. */
		out[i].stride = 0;
	}
	sgx_set_vertex_buffers(&c->ctx, out, n);
}

/* pipe_context::draw_vbo. Gallium batches several draws into one call, and
 * each is a separate primitive range, so each is a separate draw here. */
static void sgx_pipe_draw_vbo(struct pipe_context *pc,
			      const struct pipe_draw_info *info,
			      unsigned drawid_offset,
			      const struct pipe_draw_indirect_info *indirect,
			      const struct pipe_draw_start_count_bias *draws,
			      unsigned num_draws)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned i;

	(void)drawid_offset;
	/* Indirect draws read their parameters from a buffer, which needs a
	 * hardware path this part does not have. Dropping the call is the only
	 * option, and it is better than drawing something else. */
	if (indirect || !info || !draws)
		return;

	for (i = 0; i < num_draws; i++)
		if (draws[i].count)
			sgx_draw(&c->ctx, draws[i].count);
}

/* pipe_context::buffer_map and ::texture_map. */
static void *sgx_pipe_buffer_map(struct pipe_context *pc,
				 struct pipe_resource *res, unsigned level,
				 unsigned usage, const struct pipe_box *box,
				 struct pipe_transfer **out)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_resource *r = (struct sgx_resource *)res;
	void *p = NULL;

	(void)level;
	(void)usage;
	(void)box;
	if (out)
		*out = NULL;
	if (!r)
		return NULL;
	if (sgx_resource_map(r, c->ctx.ws, &p) != SGX_RESOURCE_OK)
		return NULL;
	return p;
}

static void sgx_pipe_buffer_unmap(struct pipe_context *pc,
				  struct pipe_transfer *t)
{
	(void)pc;
	(void)t;
}

struct pipe_context *sgx_context_create(struct pipe_screen *screen,
					void *priv, unsigned flags);

struct pipe_context *sgx_context_create(struct pipe_screen *screen,
					void *priv, unsigned flags)
{
	struct sgx_pipe_screen *s = (struct sgx_pipe_screen *)screen;
	struct sgx_pipe_context *c;

	(void)priv;
	(void)flags;
	/* No winsys means no device. Handing back a context that cannot submit
	 * would fail at the first flush instead of here. */
	if (!s || !s->ws)
		return NULL;
	c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	c->base.screen = screen;
	sgx_context_init(&c->ctx, s->ws);

	c->base.create_depth_stencil_alpha_state = sgx_pipe_create_dsa;
	c->base.bind_depth_stencil_alpha_state = sgx_pipe_bind_dsa;
	c->base.delete_depth_stencil_alpha_state = sgx_pipe_delete_state;
	c->base.create_rasterizer_state = sgx_pipe_create_rast;
	c->base.bind_rasterizer_state = sgx_pipe_bind_rast;
	c->base.delete_rasterizer_state = sgx_pipe_delete_state;
	c->base.create_fs_state = sgx_pipe_create_fs;
	c->base.bind_fs_state = sgx_pipe_bind_fs;
	c->base.delete_fs_state = sgx_pipe_delete_state;
	c->base.create_vs_state = sgx_pipe_create_vs;
	c->base.bind_vs_state = sgx_pipe_bind_vs;
	c->base.delete_vs_state = sgx_pipe_delete_state;
	c->base.draw_vbo = sgx_pipe_draw_vbo;
	c->base.create_vertex_elements_state = sgx_pipe_create_velems;
	c->base.bind_vertex_elements_state = sgx_pipe_bind_velems;
	c->base.delete_vertex_elements_state = sgx_pipe_delete_velems;
	c->base.set_vertex_buffers = sgx_pipe_set_vertex_buffers;
	c->base.set_framebuffer_state = sgx_pipe_set_framebuffer;
	c->base.buffer_map = sgx_pipe_buffer_map;
	c->base.buffer_unmap = sgx_pipe_buffer_unmap;
	c->base.flush = sgx_pipe_flush;
	c->base.destroy = sgx_pipe_context_destroy;
	return &c->base;
}

/* Exposed for the test: the context behind a pipe_context, so a test can see
 * what a draw did without a second copy of the struct layout. */
struct sgx_context *sgx_pipe_inner(struct pipe_context *pc);

struct sgx_context *sgx_pipe_inner(struct pipe_context *pc)
{
	return &((struct sgx_pipe_context *)pc)->ctx;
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
