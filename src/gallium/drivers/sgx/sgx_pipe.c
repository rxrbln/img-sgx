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
#include "util/format/u_format.h"
#include "util/u_screen.h"
#include "util/u_memory.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "draw/draw_context.h"
#include "nir/nir_to_tgsi.h"
#include "tgsi/tgsi_dump.h"
#include "util/u_upload_mgr.h"
#include "util/u_transfer.h"
#include "util/u_framebuffer.h"
#include "util/u_helpers.h"
#include "draw/draw_vbuf.h"

#include "sgx_pipe_vbuf.h"

#include "sgx_context.h"
#include "sgx_screen.h"
#include "sgx_resource.h"
#include "sgx_sampler.h"
#include "tgsi_parse.h"

#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

struct sgx_pipe_screen {
	struct pipe_screen base;
	int fd;
	struct sgx_winsys *ws;
};

struct sgx_pipe_context {
	struct pipe_context base;
	struct sgx_context ctx;

	/* The vertex stage: the caller's vertex shader runs here, and what
	 * comes out is what the hardware's pass-through program expects. */
	struct draw_context *draw;
	struct vbuf_render *vbuf;

	struct pipe_framebuffer_state fb;
	struct pipe_viewport_state viewport;
	void *vs;			/* struct draw_vertex_shader * */

	struct pipe_vertex_buffer vb[PIPE_MAX_ATTRIBS];
	unsigned nvb;

	/* What a frame can hold one of. A frame is a whole render with one
	 * fragment program, one texture and one blend, so a draw that needs a
	 * different one of any of them starts a new frame; these are what the
	 * pending frame was begun with. */
	void *cur_fs, *cur_blend, *frame_fs, *frame_blend;
	struct pipe_resource *cur_tex, *frame_tex;
};

/* A resource is a Gallium object in front of one of ours. The layout - and in
 * particular the stride, which the hardware derives from the width rather than
 * being told - is entirely the layer below's business. */
struct sgx_pipe_resource {
	struct pipe_resource base;
	struct sgx_resource r;
	struct sgx_winsys *ws;
};

/* The kernel's submit does not return until the render has ended, so by the
 * time anything can hold a fence the work behind it is done. There is one
 * fence object, shared and never signalled late, rather than a per-submit one
 * that would only ever be asked a question it already knows the answer to. */
/* SGX_DEBUG=1 reports what the adapter did with each call it could not
 * otherwise report on: a shader that did not compile and a draw that was
 * refused are both silent from above, and both show as an empty frame. */
static int sgx_debug(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("SGX_DEBUG");

		on = e && *e && *e != '0';
	}
	return on;
}

/* Arguments are evaluated only when debugging is on, so nothing that has to
 * happen may be written as one. That is not a style note: a call passed to
 * this as an argument stops happening the moment SGX_DEBUG is unset, and this
 * driver has lost a framebuffer bind and a sampler view to exactly that, each
 * time appearing as a feature that worked under debugging and not otherwise. */
#define sgx_dbg(...) do { if (sgx_debug()) fprintf(stderr, "sgx: " __VA_ARGS__); } while (0)

struct sgx_pipe_rast {
	struct pipe_rasterizer_state pipe;
	struct sgx_rasterizer_state hw;
};

struct sgx_pipe_velems {
	struct pipe_vertex_element el[PIPE_MAX_ATTRIBS];
	unsigned n;
};

struct sgx_pipe_fence {
	struct pipe_reference reference;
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
	case PIPE_FORMAT_B8G8R8X8_UNORM:	return SGX_FMT_A8R8G8B8;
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
	/* The depth buffer is the frame's own, four bytes a pixel and never
	 * described by a surface descriptor, so it has no code in the format
	 * table - it is answered for here rather than being refused as an
	 * unknown format. */
	if (util_format_is_depth_or_stencil(format))
		return (bind & ~(PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW)) == 0 &&
		       (format == PIPE_FORMAT_Z24X8_UNORM ||
			format == PIPE_FORMAT_Z24_UNORM_S8_UINT ||
			format == PIPE_FORMAT_Z16_UNORM);
	if (f == SGX_FMT_NONE)
		return false;

	if (bind & PIPE_BIND_SAMPLER_VIEW)
		need |= SGX_FMT_BIND_SAMPLER;
	if (bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET |
		    PIPE_BIND_SCANOUT)) {
		/* The hardware can render either channel order - the format
		 * table says so - but this driver's frame does not program the
		 * target's pixel-format field, so what comes out is always the
		 * order the captured frame used. Offering the other one makes
		 * mesa/st choose it and every red pixel comes out blue. */
		if (format != PIPE_FORMAT_B8G8R8A8_UNORM &&
		    format != PIPE_FORMAT_B8G8R8X8_UNORM &&
		    format != PIPE_FORMAT_B5G6R5_UNORM &&
		    format != PIPE_FORMAT_B5G5R5A1_UNORM)
			return false;
		need |= SGX_FMT_BIND_RENDER;
	}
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
/* What the hardware can do, in Gallium's terms.
 *
 * The vertex stage runs in the draw module - the hardware's vertex program is
 * still the frame's pass-through, so a caller's vertex shader is executed on
 * the CPU and what reaches the tiler is already in screen space. That is why
 * the vertex shader caps come from draw_init_shader_caps() rather than from
 * anything measured here: they describe draw's interpreter, which is what will
 * actually run the program.
 *
 * The fragment caps are the hardware's, and every one of them carries where it
 * came from in sgx_screen.c.
 */
static void sgx_pipe_init_shader_caps(struct pipe_screen *ps)
{
	struct pipe_shader_caps *c =
		(struct pipe_shader_caps *)&ps->shader_caps[MESA_SHADER_VERTEX];

	draw_init_shader_caps(c);
	c->supported_irs = (1 << PIPE_SHADER_IR_NIR) | (1 << PIPE_SHADER_IR_TGSI);
	/* mesa/st insists the two stages agree, and the fragment pipeline has
	 * no integer path at all. */
	c->integers = false;
	c->int16 = false;
	c->fp16 = false;
	c->fp16_derivatives = false;
	c->fp16_const_buffers = false;
	c->glsl_16bit_load_dst = false;
	c->indirect_temp_addr = false;
	c->max_texture_samplers = 0;
	c->max_sampler_views = 0;
	c->max_shader_buffers = 0;
	c->max_shader_images = 0;

	c = (struct pipe_shader_caps *)&ps->shader_caps[MESA_SHADER_FRAGMENT];
	c->supported_irs = (1 << PIPE_SHADER_IR_NIR) | (1 << PIPE_SHADER_IR_TGSI);
	c->max_instructions = 512;
	c->max_alu_instructions = 512;
	c->max_tex_instructions = 512;
	c->max_tex_indirections = 8;
	c->max_control_flow_depth = 8;
	c->max_inputs = 8;
	c->max_outputs = 1;
	c->max_temps = 32;
	c->max_const_buffer0_size =
		sgx_screen_cap(SGX_CAP_MAX_VERTEX_UNIFORMS) * sizeof(float[4]);
	c->max_const_buffers = 1;
	c->max_texture_samplers = sgx_screen_cap(SGX_CAP_MAX_TEXTURE_UNITS);
	c->max_sampler_views = sgx_screen_cap(SGX_CAP_MAX_TEXTURE_UNITS);
	c->indirect_const_addr = true;
	c->tgsi_any_inout_decl_range = true;
}

/* The fragment stage takes NIR and hands it to nir_to_tgsi, so the NIR it can
 * accept is whatever that pass can lower; the vertex stage runs in the draw
 * module's interpreter and takes what that can. Both sets are the ones i915
 * uses, which is the driver in the tree that is in the same position: no
 * integers, TGSI underneath, and the vertex stage in software.
 */
static const nir_shader_compiler_options sgx_fs_nir_options = {
   .fdot_replicates = true,
   .float_mul_add32 = nir_float_muladd_support_has_fmad | nir_float_muladd_support_fuse,
   .lower_bitops = true, /* nir_to_tgsi needs it without integers */
   .lower_extract_byte = true,
   .lower_extract_word = true,
   .lower_fdiv = true,
   .lower_fdph = true,
   .lower_flrp32 = true,
   .lower_fmod = true,
   .lower_sincos = true,
   .lower_uniforms_to_ubo = true,
   .force_indirect_unrolling = nir_var_all,
   .force_indirect_unrolling_sampler = true,
   .max_unroll_iterations = 32,
   .no_integers = true,
   .has_fused_comp_and_csel = true,
};

static const struct nir_shader_compiler_options sgx_vs_nir_options = {
   .lower_bitops = true, /* nir_to_tgsi needs it without integers */
   .lower_scmp = true,
   .lower_flrp32 = true,
   .lower_flrp64 = true,
   .lower_fsat = true,
   .lower_bitfield_insert = true,
   .lower_bitfield_extract = true,
   .lower_fdph = true,
   .lower_fmod = true,
   .lower_hadd = true,
   .lower_uadd_sat = true,
   .lower_usub_sat = true,
   .lower_iadd_sat = true,
   .lower_pack_snorm_2x16 = true,
   .lower_pack_snorm_4x8 = true,
   .lower_pack_unorm_2x16 = true,
   .lower_pack_unorm_4x8 = true,
   .lower_pack_half_2x16 = true,
   .lower_pack_split = true,
   .lower_unpack_snorm_2x16 = true,
   .lower_unpack_snorm_4x8 = true,
   .lower_unpack_unorm_2x16 = true,
   .lower_unpack_unorm_4x8 = true,
   .lower_unpack_half_2x16 = true,
   .lower_extract_byte = true,
   .lower_extract_word = true,
   .lower_uadd_carry = true,
   .lower_usub_borrow = true,
   .lower_mul_2x32_64 = true,
   .lower_ifind_msb = true,
   .max_unroll_iterations = 32,
   .lower_cs_local_index_to_id = true,
   .lower_uniforms_to_ubo = true,
   .lower_device_index_to_zero = true,
   /* .support_16bit_alu = true, */
   .support_indirect_inputs = (uint8_t)BITFIELD_MASK(MESA_SHADER_STAGES),
   .support_indirect_outputs = (uint8_t)BITFIELD_MASK(MESA_SHADER_STAGES),
   .no_integers = true,
   .has_fused_comp_and_csel = true,
};


static void sgx_pipe_init_caps(struct pipe_screen *ps)
{
	/* pipe_screen::caps is const to callers; a driver fills it in at
	 * creation, which is what the cast is for and the only place it is
	 * legitimate. */
	struct pipe_caps *c = (struct pipe_caps *)(uintptr_t)&ps->caps;

	u_init_pipe_screen_caps(ps, 1);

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

	/* GLSL 1.20 is what a driver without integers can honestly claim, and
	 * it is what ES 2.0 needs. */
	c->glsl_feature_level = 120;
	c->glsl_feature_level_compatibility = 120;

	/* All from the draw module, which is what runs the vertex stage. */
	c->user_vertex_buffers = true;
	c->vertex_element_instance_divisor = true;
	c->primitive_restart = true;
	c->primitive_restart_fixed_index = true;
	c->vs_instanceid = true;
	c->vertex_color_clamped = true;
	c->shareable_shaders = false;	/* they hold draw's per-context state */

	c->mixed_framebuffer_sizes = true;
	c->mixed_color_depth_bits = true;
	c->blend_equation_separate = true;
	c->tgsi_texcoord = true;
	c->max_varyings = 8;
	c->max_vertex_attrib_stride = 2048;
	c->max_viewports = 1;
	c->constant_buffer_offset_alignment = 16;
	c->min_map_buffer_alignment = 64;
	c->fs_coord_origin_upper_left = true;
	c->fs_coord_pixel_center_half_integer = true;
	c->endianness = PIPE_ENDIAN_LITTLE;
	c->uma = true;
	c->vendor_id = 0x8086;
	c->device_id = 0x8108;

	c->min_line_width = 1;
	c->min_line_width_aa = 1;
	c->min_point_size = 1;
	c->min_point_size_aa = 1;
	c->line_width_granularity = 0.1f;
	c->point_size_granularity = 0.1f;
	c->max_line_width = 7.5f;
	c->max_line_width_aa = 7.5f;
	c->max_point_size = 255.0f;
	c->max_point_size_aa = 255.0f;
	c->max_texture_anisotropy = 1.0f;
	c->max_texture_lod_bias = 16.0f;
}

static const void *sgx_pipe_resource_cpu(struct pipe_context *pc,
					 struct pipe_resource *pres);

/* --- resources ---------------------------------------------------------- */

static unsigned sgx_bind_of_pipe(unsigned bind)
{
	unsigned out = 0;

	if (bind & PIPE_BIND_SAMPLER_VIEW)
		out |= SGX_BIND_SAMPLER_VIEW;
	if (bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET |
		    PIPE_BIND_SCANOUT | PIPE_BIND_SHARED))
		out |= SGX_BIND_RENDER_TARGET;
	if (bind & PIPE_BIND_VERTEX_BUFFER)
		out |= SGX_BIND_VERTEX_BUFFER;
	if (bind & PIPE_BIND_INDEX_BUFFER)
		out |= SGX_BIND_INDEX_BUFFER;
	return out;
}

static struct pipe_resource *
sgx_pipe_resource_create(struct pipe_screen *ps,
			 const struct pipe_resource *templ)
{
	struct sgx_pipe_screen *s = (struct sgx_pipe_screen *)ps;
	struct sgx_pipe_resource *r = CALLOC_STRUCT(sgx_pipe_resource);
	enum sgx_format fmt;
	uint32_t w, h;
	unsigned bind;

	if (!r)
		return NULL;
	r->base = *templ;
	r->base.screen = ps;
	r->ws = s->ws;
	pipe_reference_init(&r->base.reference, 1);

	if (templ->target == PIPE_BUFFER) {
		fmt = SGX_FMT_NONE;
		w = templ->width0;
		h = 1;
		bind = sgx_bind_of_pipe(templ->bind);
	} else if (util_format_is_depth_or_stencil(templ->format)) {
		fmt = SGX_FMT_NONE;
		w = templ->width0;
		h = templ->height0;
		bind = SGX_BIND_DEPTH_STENCIL;
	} else {
		fmt = sgx_format_of(templ->format);
		w = templ->width0;
		h = templ->height0;
		bind = sgx_bind_of_pipe(templ->bind);
		if (fmt == SGX_FMT_NONE || !bind) {
			FREE(r);
			return NULL;
		}
	}
	if (sgx_resource_create(&r->r, s->ws, fmt, w, h, bind) !=
	    SGX_RESOURCE_OK) {
		FREE(r);
		return NULL;
	}
	return &r->base;
}

static void sgx_pipe_resource_destroy(struct pipe_screen *ps,
				      struct pipe_resource *pres)
{
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;

	(void)ps;
	if (!r)
		return;
	sgx_resource_destroy(&r->r, r->ws);
	FREE(r);
}

/* --- fences ------------------------------------------------------------- */

static struct sgx_pipe_fence sgx_the_fence;

static void sgx_pipe_fence_reference(struct pipe_screen *ps,
				     struct pipe_fence_handle **dst,
				     struct pipe_fence_handle *src)
{
	(void)ps;
	*dst = src;
}

static bool sgx_pipe_fence_finish(struct pipe_screen *ps,
				  struct pipe_context *pc,
				  struct pipe_fence_handle *fence,
				  uint64_t timeout)
{
	(void)ps; (void)pc; (void)fence; (void)timeout;
	/* The submit ioctl returns when the render has ended, so a fence that
	 * exists is a fence that has already passed. */
	return true;
}

static int sgx_pipe_get_screen_fd(struct pipe_screen *ps)
{
	return ((struct sgx_pipe_screen *)ps)->fd;
}

struct pipe_screen *sgx_screen_create(int fd);
struct pipe_screen *sgx_screen_create_ws(struct sgx_winsys *ws);
struct pipe_context *sgx_context_create(struct pipe_screen *screen,
					void *priv, unsigned flags);

/* pipe_context::destroy. Mesa calls this unconditionally when a context goes
 * away - it is not optional, and leaving it NULL is a crash on teardown rather
 * than a missing feature. */
static void sgx_pipe_context_destroy(struct pipe_context *pc)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	if (!c)
		return;
	if (c->base.stream_uploader)
		u_upload_destroy(c->base.stream_uploader);
	if (c->draw)
		draw_destroy(c->draw);
	util_unreference_framebuffer_state(&c->fb);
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
	s->fd = ws ? sgx_winsys_fd(ws) : -1;
	s->ws = ws;
	s->base.destroy = sgx_pipe_screen_destroy;
	s->base.get_name = sgx_pipe_get_name;
	s->base.get_vendor = sgx_pipe_get_vendor;
	s->base.get_device_vendor = sgx_pipe_get_device_vendor;
	s->base.is_format_supported = sgx_pipe_is_format_supported;
	s->base.context_create = sgx_context_create;
	s->base.resource_create = sgx_pipe_resource_create;
	s->base.resource_destroy = sgx_pipe_resource_destroy;
	s->base.fence_reference = sgx_pipe_fence_reference;
	s->base.fence_finish = sgx_pipe_fence_finish;
	s->base.get_screen_fd = sgx_pipe_get_screen_fd;
	s->base.nir_options[MESA_SHADER_VERTEX] = &sgx_vs_nir_options;
	s->base.nir_options[MESA_SHADER_FRAGMENT] = &sgx_fs_nir_options;
	sgx_pipe_init_caps(&s->base);
	sgx_pipe_init_shader_caps(&s->base);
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
	struct sgx_pipe_rast *r = calloc(1, sizeof(*r));

	(void)pc;
	if (!r)
		return NULL;
	/* Gallium's copy is kept as well as the translation: the draw module
	 * is handed the state it was given, not the hardware's view of it. */
	r->pipe = *in;
	/* Gallium's cull_face is a bitmask of faces; the hardware has one
	 * three-valued field, so culling both is not expressible and is
	 * reported as culling the back rather than silently culling one. */
	r->hw.cull_face = (in->cull_face == PIPE_FACE_FRONT) ? 1u :
			  (in->cull_face == PIPE_FACE_NONE) ? 0u : 2u;
	r->hw.front_ccw = in->front_ccw;
	r->hw.flatshade = in->flatshade;
	return r;
}

static void sgx_pipe_bind_rast(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_rast *r = state;

	/* Before the driver's own, as the draw module's note asks: it binds
	 * its own rasterizer state and would undo this. */
	draw_set_rasterizer_state(c->draw, r ? &r->pipe : NULL, state);
	if (r)
		sgx_bind_rasterizer(&c->ctx, &r->hw);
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

	util_copy_framebuffer_state(&c->fb, fb);
	/* The hardware renders into the caller's colour buffer, so the object
	 * behind it takes the target's address before the frame around it is
	 * built. */
	if (fb->nr_cbufs && fb->cbufs[0].texture) {
		struct sgx_pipe_resource *r =
			(struct sgx_pipe_resource *)fb->cbufs[0].texture;
		int ret = sgx_use_target(&c->ctx, &r->r.bo);

		if (ret) {
			sgx_dbg("framebuffer: the colour buffer would not take "
				"the target address: %d\n", ret);
			return;
		}
	}
	{
		int ret = sgx_set_framebuffer(&c->ctx, &f);

		sgx_dbg("framebuffer: %ux%u, %u colour buffer(s), depth %d: %d\n",
			f.width, f.height, fb->nr_cbufs, f.has_zsbuf, ret);
	}
}

/* pipe_context::clear. The frame clears as it begins - the clearing draws are
 * part of it - so this is the colour they write rather than a separate pass.
 * Depth and stencil are cleared by the same frame whenever depth is on, which
 * is why only the colour is taken here. */
static void sgx_pipe_clear(struct pipe_context *pc, unsigned buffers,
			   uint32_t color_mask, uint8_t stencil_mask,
			   const struct pipe_scissor_state *scissor,
			   const union pipe_color_union *color,
			   double depth, unsigned stencil)
{
	(void)color_mask; (void)stencil_mask;
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	uint32_t packed;

	(void)scissor; (void)depth; (void)stencil;
	if (!(buffers & PIPE_CLEAR_COLOR) || !color)
		return;
	packed = (uint32_t)(CLAMP(color->f[3], 0.0f, 1.0f) * 255.0f + 0.5f) << 24 |
		 (uint32_t)(CLAMP(color->f[0], 0.0f, 1.0f) * 255.0f + 0.5f) << 16 |
		 (uint32_t)(CLAMP(color->f[1], 0.0f, 1.0f) * 255.0f + 0.5f) << 8 |
		 (uint32_t)(CLAMP(color->f[2], 0.0f, 1.0f) * 255.0f + 0.5f);
	sgx_set_clear_color(&c->ctx, packed);
}

static void sgx_pipe_set_viewport_states(struct pipe_context *pc,
					 unsigned start, unsigned n,
					 const struct pipe_viewport_state *vp)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	if (!n || !vp)
		return;
	c->viewport = vp[0];
	draw_set_viewport_states(c->draw, start, n, vp);
}

/* State the hardware has no path for yet. Accepting it and doing nothing is
 * wrong in a way that shows on screen; refusing it is wrong in a way that
 * stops the driver being usable at all. These are the second kind: they are
 * accepted, and what they would have changed is listed in the driver's
 * README rather than left to be discovered. */
/* Gallium's factors onto the Render operators the hardware's compositing
 * shader can carry out. Only the combinations that are one of those operators
 * exactly are taken; anything else would have to be approximated, and a
 * compositor drawing with the wrong blend is worse off than one told it cannot
 * have the blend it asked for. */
static enum sgx_blend_op sgx_blend_op_of(const struct pipe_blend_state *b)
{
	const struct pipe_rt_blend_state *rt = &b->rt[0];

	if (!rt->blend_enable)
		return SGX_BLEND_NONE;
	if (rt->rgb_func != PIPE_BLEND_ADD || rt->alpha_func != PIPE_BLEND_ADD)
		return SGX_BLEND_NONE;

	/* Premultiplied over: what every compositor and every Qt scene graph
	 * asks for. */
	if (rt->rgb_src_factor == PIPE_BLENDFACTOR_ONE &&
	    rt->rgb_dst_factor == PIPE_BLENDFACTOR_INV_SRC_ALPHA)
		return SGX_BLEND_OVER;
	if (rt->rgb_src_factor == PIPE_BLENDFACTOR_ONE &&
	    rt->rgb_dst_factor == PIPE_BLENDFACTOR_ONE)
		return SGX_BLEND_ADD;
	if (rt->rgb_src_factor == PIPE_BLENDFACTOR_ONE &&
	    rt->rgb_dst_factor == PIPE_BLENDFACTOR_ZERO)
		return SGX_BLEND_SRC;
	if (rt->rgb_src_factor == PIPE_BLENDFACTOR_ZERO &&
	    rt->rgb_dst_factor == PIPE_BLENDFACTOR_ONE)
		return SGX_BLEND_DST;
	if (rt->rgb_src_factor == PIPE_BLENDFACTOR_ZERO &&
	    rt->rgb_dst_factor == PIPE_BLENDFACTOR_ZERO)
		return SGX_BLEND_CLEAR;
	return SGX_BLEND_NONE;
}

static void *sgx_pipe_create_blend(struct pipe_context *pc,
				   const struct pipe_blend_state *b)
{
	struct sgx_blend_state *s = CALLOC_STRUCT(sgx_blend_state);

	(void)pc;
	if (!s)
		return NULL;
	s->op = sgx_blend_op_of(b);
	if (b->rt[0].blend_enable && s->op == SGX_BLEND_NONE)
		sgx_dbg("blend: %u/%u is not one of the operators this part "
			"has, so the draw is unblended\n",
			b->rt[0].rgb_src_factor, b->rt[0].rgb_dst_factor);
	return s;
}

static void sgx_pipe_bind_blend(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	c->cur_blend = state;
	sgx_bind_blend(&c->ctx, state);
}

static void sgx_pipe_set_blend_color(struct pipe_context *pc,
				     const struct pipe_blend_color *bc)
{
	(void)pc; (void)bc;
}

static void sgx_pipe_set_stencil_ref(struct pipe_context *pc,
				     const struct pipe_stencil_ref ref)
{
	(void)pc; (void)ref;
}

static void sgx_pipe_set_sample_mask(struct pipe_context *pc, unsigned mask)
{
	(void)pc; (void)mask;
}

static void sgx_pipe_set_scissor_states(struct pipe_context *pc,
					unsigned start, unsigned n,
					const struct pipe_scissor_state *sc)
{
	(void)pc; (void)start; (void)n; (void)sc;
}

static void sgx_pipe_set_constant_buffer(struct pipe_context *pc,
					 mesa_shader_stage stage, unsigned index,
					 const struct pipe_constant_buffer *cb)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	const void *p = NULL;
	unsigned size = 0;

	if (cb) {
		if (cb->user_buffer) {
			p = cb->user_buffer;
			size = cb->buffer_size;
		} else if (cb->buffer) {
			p = sgx_pipe_resource_cpu(pc, cb->buffer);
			p = p ? (const char *)p + cb->buffer_offset : NULL;
			size = cb->buffer_size;
		}
	}
	/* The vertex stage's constants are the draw module's, since that is
	 * what runs the program. The fragment stage's go into the secondary
	 * attribute bank when the frame is built. */
	draw_set_mapped_constant_buffer(c->draw, stage, index, p, size);
}

static void sgx_pipe_set_sampler_views(struct pipe_context *pc,
				       mesa_shader_stage stage,
				       unsigned start, unsigned n,
				       unsigned unbind,
				       struct pipe_sampler_view **views)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned i;

	if (stage != MESA_SHADER_FRAGMENT)
		return;
	for (i = 0; i < n; i++) {
		struct pipe_sampler_view *pv = views ? views[i] : NULL;
		struct sgx_sampler_view v;

		if (!pv || !pv->texture) {
			sgx_set_sampler_view(&c->ctx, start + i, NULL);
			continue;
		}
		{
			struct sgx_pipe_resource *r =
				(struct sgx_pipe_resource *)pv->texture;

			/* The frame relocates the texture address out of its
			 * own object, so the frame's first texture has to be
			 * that object. The ones after it keep the address they
			 * were allocated at and are named by the copy of the
			 * PDS data their draw record carries, which is what
			 * lets one frame sample more than one texture. */
			if (!c->ctx.draws &&
			    sgx_use_texture(&c->ctx, start + i, &r->r.bo)) {
				sgx_dbg("view %u: the texture would not take "
					"the unit's address\n", start + i);
				continue;
			}
			c->cur_tex = pv->texture;
			memset(&v, 0, sizeof(v));
			v.gpu_va = (uint32_t)r->r.bo.gpu_va;
			v.format = r->r.format;
			v.width = r->r.width;
			v.height = r->r.height;
			v.stride = r->r.stride;
			{
				int ret = sgx_set_sampler_view(&c->ctx,
							       start + i, &v);

				sgx_dbg("view %u: va 0x%08x fmt %d %ux%u "
					"stride %u -> %d\n", start + i,
					v.gpu_va, (int)v.format, v.width,
					v.height, v.stride, ret);
			}
		}
	}
	for (i = 0; i < unbind; i++)
		sgx_set_sampler_view(&c->ctx, start + n + i, NULL);
}

static struct pipe_sampler_view *
sgx_pipe_create_sampler_view(struct pipe_context *pc,
			     struct pipe_resource *texture,
			     const struct pipe_sampler_view *templ)
{
	struct pipe_sampler_view *v = CALLOC_STRUCT(pipe_sampler_view);

	(void)pc;
	if (!v)
		return NULL;
	*v = *templ;
	v->reference.count = 1;
	v->texture = NULL;
	pipe_resource_reference(&v->texture, texture);
	v->context = pc;
	return v;
}

static void sgx_pipe_sampler_view_destroy(struct pipe_context *pc,
					  struct pipe_sampler_view *v)
{
	(void)pc;
	pipe_resource_reference(&v->texture, NULL);
	FREE(v);
}

static enum sgx_wrap sgx_wrap_of(unsigned pipe_wrap)
{
	switch (pipe_wrap) {
	case PIPE_TEX_WRAP_REPEAT:		return SGX_WRAP_REPEAT;
	case PIPE_TEX_WRAP_MIRROR_REPEAT:	return SGX_WRAP_MIRROR_REPEAT;
	default:				return SGX_WRAP_CLAMP_TO_EDGE;
	}
}

static void *sgx_pipe_create_sampler_state(struct pipe_context *pc,
					   const struct pipe_sampler_state *st)
{
	struct sgx_sampler_state *s = CALLOC_STRUCT(sgx_sampler_state);

	(void)pc;
	if (!s)
		return NULL;
	s->min_filter = st->min_img_filter == PIPE_TEX_FILTER_LINEAR ?
			SGX_FILTER_LINEAR : SGX_FILTER_NEAREST;
	s->mag_filter = st->mag_img_filter == PIPE_TEX_FILTER_LINEAR ?
			SGX_FILTER_LINEAR : SGX_FILTER_NEAREST;
	/* Gallium's numbering is not the hardware's, and casting one to the
	 * other made CLAMP_TO_EDGE into MIRROR_REPEAT. The part has three
	 * modes; the ones it does not have are refused by taking the nearest
	 * it does, which is what every driver without a border colour does. */
	s->wrap_s = sgx_wrap_of(st->wrap_s);
	s->wrap_t = sgx_wrap_of(st->wrap_t);
	return s;
}

static void sgx_pipe_bind_sampler_states(struct pipe_context *pc,
					 mesa_shader_stage stage,
					 unsigned start, unsigned n,
					 void **states)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned i;

	if (stage != MESA_SHADER_FRAGMENT)
		return;
	for (i = 0; i < n; i++)
		sgx_bind_sampler_state(&c->ctx, start + i,
				       states ? states[i] : NULL);
}

/* --- transfers ---------------------------------------------------------- */

static void *sgx_pipe_texture_map(struct pipe_context *pc,
				  struct pipe_resource *pres, unsigned level,
				  unsigned usage, const struct pipe_box *box,
				  struct pipe_transfer **out)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	struct pipe_transfer *t;
	void *p = NULL;

	(void)level;
	if (!r || sgx_resource_map(&r->r, c->ctx.ws, &p) != SGX_RESOURCE_OK)
		return NULL;
	t = CALLOC_STRUCT(pipe_transfer);
	if (!t) {
		sgx_resource_unmap(&r->r);
		return NULL;
	}
	t->resource = NULL;
	pipe_resource_reference(&t->resource, pres);
	t->level = level;
	t->usage = usage;
	t->box = *box;
	t->stride = r->r.stride ? r->r.stride : pres->width0;
	t->layer_stride = t->stride * pres->height0;
	*out = t;
	return (char *)p + (size_t)box->y * t->stride +
	       (size_t)box->x * (r->r.stride && pres->height0 ?
				 r->r.stride / ((r->r.width + 31u) & ~31u) : 1);
}

static void sgx_pipe_texture_unmap(struct pipe_context *pc,
				   struct pipe_transfer *t)
{
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)t->resource;

	(void)pc;
	if (r)
		sgx_resource_unmap(&r->r);
	pipe_resource_reference(&t->resource, NULL);
	FREE(t);
}

static void sgx_pipe_buffer_subdata(struct pipe_context *pc,
				    struct pipe_resource *pres, unsigned usage,
				    unsigned offset, unsigned size,
				    const void *data)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	void *p = NULL;

	(void)usage;
	if (!r || sgx_resource_map(&r->r, c->ctx.ws, &p) != SGX_RESOURCE_OK)
		return;
	if ((uint64_t)offset + size <= r->r.size)
		memcpy((char *)p + offset, data, size);
	sgx_resource_unmap(&r->r);
}

static void sgx_pipe_texture_subdata(struct pipe_context *pc,
				     struct pipe_resource *pres, unsigned level,
				     unsigned usage, const struct pipe_box *box,
				     const void *data, unsigned stride,
				     uintptr_t layer_stride)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	unsigned bpp = sgx_format_bytes(r ? r->r.format : SGX_FMT_NONE);
	void *p = NULL;
	int y;

	(void)level; (void)usage; (void)layer_stride;
	if (!r || !bpp ||
	    sgx_resource_map(&r->r, c->ctx.ws, &p) != SGX_RESOURCE_OK)
		return;
	for (y = 0; y < (int)box->depth * (int)box->height; y++)
		memcpy((char *)p + (size_t)(box->y + y) * r->r.stride +
		       (size_t)box->x * bpp,
		       (const char *)data + (size_t)y * stride,
		       (size_t)box->width * bpp);
	sgx_resource_unmap(&r->r);
}

/* Called on every draw whether the state means anything to the hardware or
 * not, so they exist to be called rather than to do anything. */
static void sgx_pipe_set_polygon_stipple(struct pipe_context *pc,
					 const struct pipe_poly_stipple *st)
{
	(void)pc; (void)st;
}

static void sgx_pipe_set_clip_state(struct pipe_context *pc,
				    const struct pipe_clip_state *clip)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	draw_set_clip_state(c->draw, clip);
}

static void sgx_pipe_set_min_samples(struct pipe_context *pc, unsigned n)
{
	(void)pc; (void)n;
}

static void sgx_pipe_set_active_query_state(struct pipe_context *pc, bool on)
{
	(void)pc; (void)on;
}

static void sgx_pipe_flush_resource(struct pipe_context *pc,
				    struct pipe_resource *r)
{
	(void)pc; (void)r;
}

static void sgx_pipe_set_debug_callback(struct pipe_context *pc,
					const struct util_debug_callback *cb)
{
	(void)pc; (void)cb;
}

/* --- copies -------------------------------------------------------------
 *
 * On the CPU. Both resources are linear and mappable, and the state tracker
 * uses a blit to upload texture data, so this is on the path of every
 * glTexImage2D - but a copy the hardware could do is a copy this driver has no
 * frame for yet, and doing it slowly is better than not at all.
 */
static void *sgx_pipe_map_res(struct sgx_pipe_context *c,
			      struct pipe_resource *pres, unsigned *stride,
			      enum pipe_format *fmt)
{
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	void *p = NULL;

	if (!r || sgx_resource_map(&r->r, c->ctx.ws, &p) != SGX_RESOURCE_OK)
		return NULL;
	*stride = r->r.stride;
	*fmt = pres->format;
	return p;
}

static void sgx_pipe_resource_copy_region(struct pipe_context *pc,
					  struct pipe_resource *dst,
					  unsigned dst_level, unsigned dstx,
					  unsigned dsty, unsigned dstz,
					  struct pipe_resource *src,
					  unsigned src_level,
					  const struct pipe_box *box)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned ds = 0, ss = 0;
	enum pipe_format df = PIPE_FORMAT_NONE, sf = PIPE_FORMAT_NONE;
	void *dp, *sp;

	(void)dst_level; (void)src_level; (void)dstz;
	dp = sgx_pipe_map_res(c, dst, &ds, &df);
	sp = sgx_pipe_map_res(c, src, &ss, &sf);
	if (!dp || !sp) {
		sgx_dbg("copy: a resource would not map\n");
		goto out;
	}
	if (dst->target == PIPE_BUFFER || src->target == PIPE_BUFFER) {
		unsigned bytes = box->width;

		memcpy((char *)dp + dstx, (const char *)sp + box->x, bytes);
		goto out;
	}
	if (!util_format_translate(df, dp, ds, dstx, dsty,
				   sf, sp, ss, box->x, box->y,
				   box->width, box->height))
		sgx_dbg("copy: %s to %s is not a conversion util_format has\n",
			util_format_short_name(sf), util_format_short_name(df));
out:
	if (sp)
		sgx_resource_unmap(&((struct sgx_pipe_resource *)src)->r);
	if (dp)
		sgx_resource_unmap(&((struct sgx_pipe_resource *)dst)->r);
}

static void sgx_pipe_blit(struct pipe_context *pc,
			  const struct pipe_blit_info *info)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned ds = 0, ss = 0;
	enum pipe_format df = PIPE_FORMAT_NONE, sf = PIPE_FORMAT_NONE;
	void *dp, *sp;
	int x, y;

	if (info->src.box.width == info->dst.box.width &&
	    info->src.box.height == info->dst.box.height) {
		sgx_pipe_resource_copy_region(pc, info->dst.resource,
					      info->dst.level, info->dst.box.x,
					      info->dst.box.y, info->dst.box.z,
					      info->src.resource,
					      info->src.level, &info->src.box);
		return;
	}
	/* Scaled, so each destination pixel is sampled rather than copied.
	 * Nearest only: the state tracker asks for a filtered blit when it is
	 * scaling an image down for a mipmap, and this driver has no mipmaps. */
	dp = sgx_pipe_map_res(c, info->dst.resource, &ds, &df);
	sp = sgx_pipe_map_res(c, info->src.resource, &ss, &sf);
	if (!dp || !sp) {
		sgx_dbg("blit: a resource would not map\n");
		goto out;
	}
	for (y = 0; y < info->dst.box.height; y++) {
		for (x = 0; x < info->dst.box.width; x++) {
			int sx = info->src.box.x + x * info->src.box.width /
				 info->dst.box.width;
			int sy = info->src.box.y + y * info->src.box.height /
				 info->dst.box.height;

			util_format_translate(df, dp, ds,
					      info->dst.box.x + x,
					      info->dst.box.y + y,
					      sf, sp, ss, sx, sy, 1, 1);
		}
	}
out:
	if (sp)
		sgx_resource_unmap(&((struct sgx_pipe_resource *)info->src.resource)->r);
	if (dp)
		sgx_resource_unmap(&((struct sgx_pipe_resource *)info->dst.resource)->r);
}

static void sgx_pipe_texture_barrier(struct pipe_context *pc, unsigned flags)
{
	(void)pc; (void)flags;
}

static void sgx_pipe_memory_barrier(struct pipe_context *pc, unsigned flags)
{
	(void)pc; (void)flags;
}

static void sgx_pipe_flush(struct pipe_context *pc,
			   struct pipe_fence_handle **fence, unsigned flags)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	(void)flags;
	if (c->ctx.draws) {
		int ret = sgx_flush(&c->ctx);

		sgx_dbg("flush: %u draw(s), %d\n", c->ctx.draws, ret);
	} else {
		sgx_dbg("flush: nothing to submit\n");
	}
	if (fence)
		*fence = (struct pipe_fence_handle *)&sgx_the_fence;
}

/* pipe_context::create_fs_state and ::create_vs_state.
 *
 * Gallium hands over a token stream, so this is where the decoder and the
 * compiler meet Mesa. A shader that does not compile returns NULL rather than
 * a broken object: by bind time the caller no longer knows which shader it
 * was, and by draw time neither does anything else. */
static void *sgx_pipe_create_shader(struct pipe_context *pc,
				    const struct pipe_shader_state *st,
				    int stage);

static void *sgx_pipe_create_shader(struct pipe_context *pc,
				    const struct pipe_shader_state *st,
				    int stage)
{
	struct sgx_shader *sh;
	struct tgsi_insn insns[256];
	unsigned n = 0;
	int tstage = 0;

	sgx_dbg("create shader: stage %d, ir %d\n", stage, st ? (int)st->type : -1);
	if (!st)
		return NULL;
	/* mesa/st hands drivers NIR now, so the tokens this compiler takes
	 * come from nir_to_tgsi rather than from the state tracker. The tokens
	 * are freed below: they exist only to be compiled. */
	if (st->type == PIPE_SHADER_IR_NIR && st->ir.nir) {
		struct pipe_shader_state conv = *st;
		void *sh;

		conv.type = PIPE_SHADER_IR_TGSI;
		conv.tokens = nir_to_tgsi(st->ir.nir, pc->screen);
		if (!conv.tokens) {
			sgx_dbg("stage %d: nir_to_tgsi produced nothing\n", stage);
			return NULL;
		}
		if (sgx_debug()) {
			const uint32_t *t = (const uint32_t *)conv.tokens;
			unsigned k, ntok = (t[0] & 0xffu) + ((t[0] >> 8) & 0xffffffu);

			fprintf(stderr, "sgx: nir_to_tgsi produced %u tokens:\n", ntok);
			for (k = 0; k < ntok && k < 64; k++)
				fprintf(stderr, "  [%2u] %08x\n", k, t[k]);
			tgsi_dump(conv.tokens, 0);
		}
		sh = sgx_pipe_create_shader(pc, &conv, stage);
		FREE((void *)conv.tokens);
		return sh;
	}
	if (st->type != PIPE_SHADER_IR_TGSI || !st->tokens) {
		sgx_dbg("stage %d: shader is neither NIR nor TGSI\n", stage);
		return NULL;
	}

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

		if (!hdr || ntok < 2 || ntok > 65536) {
			sgx_dbg("stage %d: a %u token header is not one\n",
				stage, ntok);
			return NULL;
		}
		{
			int pr = tgsi_parse_tokens(tok, ntok, insns, 256, &n,
						  &tstage);

			if (pr != TGSI_PARSE_OK) {
				sgx_dbg("stage %d: %u tokens did not parse: %s\n",
					stage, ntok, tgsi_parse_status_name(pr));
				return NULL;
			}
		}
	}

	sh = calloc(1, sizeof(*sh));
	if (!sh)
		return NULL;
	if (sgx_shader_from_tgsi(sh, stage, insns, n, NULL, 0, NULL, 0) !=
	    SGX_SHADER_OK) {
		sgx_dbg("stage %d: %u TGSI instructions did not compile\n",
			stage, n);
		free(sh);
		return NULL;
	}
	sgx_dbg("stage %d: %u TGSI in, %u USSE out, %u temps\n", stage, n,
		sh->ninsns, sh->ntemps);
	return sh;
}

static void *sgx_pipe_create_fs(struct pipe_context *pc,
				const struct pipe_shader_state *st)
{
	return sgx_pipe_create_shader(pc, st, UIR_STAGE_FRAGMENT);
}

/* The vertex shader is the draw module's: it is what executes it. The
 * hardware still runs the frame's pass-through program, which is what the
 * draw module's output is shaped for. */
static void *sgx_pipe_create_vs(struct pipe_context *pc,
				const struct pipe_shader_state *st)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	return draw_create_vertex_shader(c->draw, st);
}

static void sgx_pipe_bind_fs(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	sgx_dbg("bind fs: %s\n", state ? "a compiled program" : "none");
	c->cur_fs = state;
	sgx_bind_fs(&c->ctx, (const struct sgx_shader *)state);
}

static void sgx_pipe_bind_vs(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	c->vs = state;
	sgx_dbg("bind vs: %s\n", state ? "the caller's, for the draw module" : "none");
	draw_bind_vertex_shader(c->draw, state);
	/* The hardware's own vertex program is the frame's pass-through, and
	 * the context refuses a draw without one bound. It is the same program
	 * whatever the caller's shader is, because the caller's runs in the
	 * draw module. */
	sgx_bind_vs(&c->ctx, sgx_passthrough_vs());
}

static void sgx_pipe_delete_vs(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	draw_delete_vertex_shader(c->draw, state);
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

/* The vertex elements and buffers go to the draw module, which is what reads
 * them: it runs the vertex shader, and the hardware never sees the caller's
 * layout at all. */
static void *sgx_pipe_create_velems(struct pipe_context *pc, unsigned n,
				    const struct pipe_vertex_element *el)
{
	struct sgx_pipe_velems *v;

	(void)pc;
	if (!el || n > PIPE_MAX_ATTRIBS)
		return NULL;
	v = calloc(1, sizeof(*v));
	if (!v)
		return NULL;
	memcpy(v->el, el, n * sizeof(*el));
	v->n = n;
	return v;
}

static void sgx_pipe_bind_velems(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_velems *v = state;

	draw_set_vertex_elements(c->draw, v ? v->n : 0, v ? v->el : NULL);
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
	unsigned i;

	if (n > PIPE_MAX_ATTRIBS)
		return;
	for (i = 0; i < PIPE_MAX_ATTRIBS; i++)
		c->vb[i] = (i < n && vb) ? vb[i] :
			   (struct pipe_vertex_buffer){ 0 };
	c->nvb = n;
	draw_set_vertex_buffers(c->draw, n, vb);
}

/* The draw module reads vertices and indices with the CPU, so a resource has
 * to be mapped for it. The mapping is left in place: a resource is mapped once
 * and drawn from many times, and the winsys counts the nesting. */
static const void *sgx_pipe_resource_cpu(struct pipe_context *pc,
					 struct pipe_resource *pres)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	void *p = NULL;

	if (!r || sgx_resource_map(&r->r, c->ctx.ws, &p) != SGX_RESOURCE_OK)
		return NULL;
	return p;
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

	/* The vertex data has to be where the draw module can read it, which
	 * is the CPU: it runs the vertex shader. */
	for (i = 0; i < c->nvb; i++) {
		const struct pipe_vertex_buffer *vb = &c->vb[i];
		const void *p = NULL;

		if (vb->is_user_buffer)
			p = vb->buffer.user;
		else if (vb->buffer.resource)
			p = sgx_pipe_resource_cpu(pc, vb->buffer.resource);
		draw_set_mapped_vertex_buffer(c->draw, i, p,
					      p ? ~(size_t)0 : 0);
	}
	if (info->index_size) {
		const void *p = info->has_user_indices ? info->index.user :
			sgx_pipe_resource_cpu(pc, info->index.resource);

		draw_set_indexes(c->draw, p, info->index_size, ~0u);
	}

	/* A frame holds one fragment program, one texture and one blend, and a
	 * draw needing a different one of them cannot join it. Ending the
	 * frame here would be the answer if a frame could be made to preserve
	 * what the last one left, and it cannot yet - see the note on
	 * sgx_set_clear_enable(). Until then the draws merge and the last
	 * state wins, which is reported rather than hidden. */
	if (c->ctx.draws &&
	    (c->cur_fs != c->frame_fs || c->cur_blend != c->frame_blend ||
	     c->cur_tex != c->frame_tex)) {
		sgx_dbg("draw: the state changed, so this draw gets its own "
			"record\n");
		sgx_next_draw_record(&c->ctx);
	}
	c->frame_fs = c->cur_fs;
	c->frame_blend = c->cur_blend;
	c->frame_tex = c->cur_tex;

	/* An indirect draw takes its count from a buffer the hardware would
	 * have to read. Dropping it is better than drawing something else. */
	if (indirect) {
		sgx_dbg("draw_vbo: an indirect draw has no path here\n");
		return;
	}
	sgx_dbg("draw_vbo: mode %u, %u range(s), %u instance(s), %u buffer(s)\n",
		info->mode, num_draws, info->instance_count, c->nvb);
	draw_vbo(c->draw, info, drawid_offset, indirect, draws, num_draws, 0);
	draw_flush(c->draw);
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
	c->base.priv = priv;
	sgx_context_init(&c->ctx, s->ws);

	c->draw = draw_create(&c->base);
	if (!c->draw) {
		free(c);
		return NULL;
	}
	c->vbuf = sgx_vbuf_create(&c->ctx, c->draw);
	if (!c->vbuf) {
		draw_destroy(c->draw);
		free(c);
		return NULL;
	}
	{
		struct draw_stage *stage = draw_vbuf_stage(c->draw, c->vbuf);

		if (!stage) {
			c->vbuf->destroy(c->vbuf);
			draw_destroy(c->draw);
			free(c);
			return NULL;
		}
		draw_set_rasterize_stage(c->draw, stage);
		/* The stage and the backend are set separately; the fast path
		 * that bypasses the pipeline goes straight to the backend. */
		draw_set_render(c->draw, c->vbuf);
	}

	c->base.stream_uploader = u_upload_create_default(&c->base);
	c->base.const_uploader = c->base.stream_uploader;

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
	c->base.delete_vs_state = sgx_pipe_delete_vs;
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
	c->base.clear = sgx_pipe_clear;
	c->base.set_viewport_states = sgx_pipe_set_viewport_states;
	c->base.set_scissor_states = sgx_pipe_set_scissor_states;
	c->base.create_blend_state = sgx_pipe_create_blend;
	c->base.bind_blend_state = sgx_pipe_bind_blend;
	c->base.delete_blend_state = sgx_pipe_delete_state;
	c->base.set_blend_color = sgx_pipe_set_blend_color;
	c->base.set_stencil_ref = sgx_pipe_set_stencil_ref;
	c->base.set_sample_mask = sgx_pipe_set_sample_mask;
	c->base.set_constant_buffer = sgx_pipe_set_constant_buffer;
	c->base.set_sampler_views = sgx_pipe_set_sampler_views;
	c->base.create_sampler_view = sgx_pipe_create_sampler_view;
	c->base.sampler_view_destroy = sgx_pipe_sampler_view_destroy;
	c->base.create_sampler_state = sgx_pipe_create_sampler_state;
	c->base.bind_sampler_states = sgx_pipe_bind_sampler_states;
	c->base.delete_sampler_state = sgx_pipe_delete_state;
	c->base.texture_map = sgx_pipe_texture_map;
	c->base.texture_unmap = sgx_pipe_texture_unmap;
	c->base.buffer_subdata = sgx_pipe_buffer_subdata;
	c->base.texture_subdata = sgx_pipe_texture_subdata;
	c->base.texture_barrier = sgx_pipe_texture_barrier;
	c->base.memory_barrier = sgx_pipe_memory_barrier;
	c->base.set_polygon_stipple = sgx_pipe_set_polygon_stipple;
	c->base.set_clip_state = sgx_pipe_set_clip_state;
	c->base.set_min_samples = sgx_pipe_set_min_samples;
	c->base.set_active_query_state = sgx_pipe_set_active_query_state;
	c->base.flush_resource = sgx_pipe_flush_resource;
	c->base.set_debug_callback = sgx_pipe_set_debug_callback;
	c->base.resource_copy_region = sgx_pipe_resource_copy_region;
	c->base.blit = sgx_pipe_blit;
	return &c->base;
}

/* Exposed for the test: the context behind a pipe_context, so a test can see
 * what a draw did without a second copy of the struct layout. */
struct sgx_context *sgx_pipe_inner(struct pipe_context *pc);

struct sgx_context *sgx_pipe_inner(struct pipe_context *pc)
{
	return &((struct sgx_pipe_context *)pc)->ctx;
}

/* Exposed for the test: the hardware half of a rasterizer state object, which
 * now carries Gallium's copy as well because the draw module is handed the
 * state it was given. */
const struct sgx_rasterizer_state *sgx_pipe_rast_hw(const void *state);

const struct sgx_rasterizer_state *sgx_pipe_rast_hw(const void *state)
{
	return &((const struct sgx_pipe_rast *)state)->hw;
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
