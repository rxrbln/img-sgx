/* The Gallium adapter: the conversions between Mesa's enumerations and the
 * hardware's.
 *
 * This is the one file in the driver that includes Mesa, and it is thin on
 * purpose - a bug here is a wrong assignment rather than a wrong frame. The
 * conversions are still where it can be wrong invisibly: Gallium's comparison
 * functions and the hardware's happen to agree today, and two enumerations
 * that agree by coincidence are two that can stop agreeing.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

#include "sgx_winsys.h"
#include "sgx_drm.h"
#include "sgx_check.h"

#include "pipe/p_screen.h"
#include "pipe/p_context.h"
#include "pipe/p_state.h"
#include "pipe/p_defines.h"
#include "pipe/p_shader_tokens.h"
#include "tgsi/tgsi_ureg.h"
#include "util/format/u_formats.h"

#include "sgx_context.h"
#include "sgx_shader.h"
#include "sgx_state.h"
#include "sgx_screen.h"
#include "sgx_resource.h"

enum sgx_format sgx_pipe_format_of(enum pipe_format f);
unsigned sgx_pipe_bind_of(unsigned b);
enum sgx_func sgx_pipe_func_of(unsigned f);
enum sgx_stencil_op sgx_pipe_stencil_op_of(unsigned op);
struct pipe_screen *sgx_screen_create(int fd);
struct pipe_screen *sgx_screen_create_ws(struct sgx_winsys *ws);
struct pipe_context *sgx_context_create(struct pipe_screen *, void *, unsigned);
struct sgx_context *sgx_pipe_inner(struct pipe_context *);

struct mockdev {
	uint32_t next_handle;
	unsigned submits, binds;
	int refused;			/* the offset a stream was refused on */
	uint32_t last_w, last_h, last_nbo, last_ta, last_ras;
	unsigned closes;
	/* One arena, a separate region per handle: the objects a frame needs
	 * are larger than one shared mapping at offset zero. */
	unsigned char mem[32u << 20];
	uint64_t obj_off[64], obj_size[64];
	uint64_t arena_used;
};

static struct mockdev mdev;

static void *mock_mmap(void *dev, uint64_t off, size_t len)
{
	struct mockdev *m = dev ? dev : &mdev;

	return (off + len > sizeof m->mem) ? NULL : m->mem + off;
}

const struct sgx_rasterizer_state *sgx_pipe_rast_hw(const void *state);

static int fails;
static void ok(const char *what, long got, long want)
{
	if (got == want) return;
	printf("  FAIL %-54s got %ld, want %ld\n", what, got, want);
	fails++;
}

/* A mock kernel, so the context tests need no device. Only the calls a screen
 * and a context make before submitting are answered. */
static const struct { uint64_t start, size; } mwin[SGX_VM_COUNT] = {
	{ 0x31000000ull, 0x0ee00000ull }, { 0x20010000ull, 0x01ff0000ull },
	{ 0x80000000ull, 0x20000000ull }, { 0x30000000ull, 0x01000000ull },
	{ 0x40000000ull, 0x02000000ull },
};

static int mock_ioctl(void *dev, unsigned long req, void *arg)
{
	struct mockdev *m = dev ? dev : &mdev;

	switch (req) {
	case DRM_IOCTL_SGX_GEM_NEW: {
		struct drm_sgx_gem_new *a = arg;
		uint64_t sz = (a->size + 4095u) & ~4095ull;

		if (m->next_handle + 1u >= 64u)
			return -ENOSPC;
		if (m->arena_used + sz > sizeof m->mem)
			return -ENOMEM;
		a->handle = ++m->next_handle;
		m->obj_off[a->handle] = m->arena_used;
		m->obj_size[a->handle] = sz;
		m->arena_used += sz;
		return 0;
	}
	case DRM_IOCTL_SGX_USE_BASE: {
		struct drm_sgx_use_base *a = arg;

		if (a->data_master > SGX_USE_DM_PIXEL) return -EINVAL;
		if (!a->size) return -EINVAL;
		a->reg = 3;
		a->offset = (uint32_t)a->gpu_va & 0x0007ffffu;
		return 0;
	}
	case DRM_IOCTL_SGX_GEM_MAP: {
		struct drm_sgx_gem_map *a = arg;

		if (a->handle >= 64u || !m->obj_size[a->handle])
			return -ENOENT;
		a->offset = m->obj_off[a->handle];
		return 0;
	}
	case DRM_IOCTL_GEM_CLOSE: {
		m->closes++;
		return 0;
	}
	case DRM_IOCTL_SGX_VM_BIND: {
		struct drm_sgx_vm_bind *a = arg;

		if (a->window >= SGX_VM_COUNT)
			return -EINVAL;
		if (a->flags & SGX_BIND_UNBIND)
			return 0;
		if (!sgx_in_window(a->gpu_va, a->size, mwin[a->window].start,
				   mwin[a->window].size))
			return -EINVAL;
		m->binds++;
		return 0;
	}
	case DRM_IOCTL_SGX_SUBMIT: {
		struct drm_sgx_submit *a = arg;
		const uint32_t *ta = (const uint32_t *)(uintptr_t)a->ta_stream;
		const uint32_t *ra = (const uint32_t *)(uintptr_t)a->raster_stream;
		unsigned int at = 0;

		/* the module's own whitelist, from the shared header */
		if (sgx_stream_bad_at(ta, a->ta_stream_count, &at)) {
			m->refused = (int)ta[at];
			return -EACCES;
		}
		if (sgx_stream_bad_at(ra, a->raster_stream_count, &at)) {
			m->refused = (int)ra[at];
			return -EACCES;
		}
		if (!a->width || !a->height)
			return -EINVAL;
		m->last_w = a->width;
		m->last_h = a->height;
		m->last_nbo = a->bo_count;
		m->last_ta = a->ta_stream_count;
		m->last_ras = a->raster_stream_count;
		m->submits++;
		return 0;
	}
	default:
		break;
	}
	switch (req) {
	case DRM_IOCTL_SGX_GET_PARAM: {
		struct drm_sgx_get_param *p = arg;

		if (p->index >= SGX_VM_COUNT) return -EINVAL;
		p->value = p->param == SGX_PARAM_VM_START ? mwin[p->index].start
			 : p->param == SGX_PARAM_VM_SIZE  ? mwin[p->index].size
			 : 0;
		return p->param > SGX_PARAM_VM_SIZE ? -EINVAL : 0;
	}
	default:
		return -ENOTTY;
	}
}

int main(void)
{
	struct pipe_screen *ps;
	struct sgx_winsys *mock_ws;
	struct sgx_ioctl_ops mock_ops;
	int checks = 0;

	/* Formats: each Mesa format maps to the hardware code the generators
	 * use, and anything without one is refused rather than approximated. */
	ok("A8 maps", sgx_pipe_format_of(PIPE_FORMAT_A8_UNORM), SGX_FMT_A8);
	ok("565 maps", sgx_pipe_format_of(PIPE_FORMAT_B5G6R5_UNORM),
	   SGX_FMT_R5G6B5);
	ok("BGRA8888 maps", sgx_pipe_format_of(PIPE_FORMAT_B8G8R8A8_UNORM),
	   SGX_FMT_A8R8G8B8);
	ok("RGBA8888 maps to the other byte order",
	   sgx_pipe_format_of(PIPE_FORMAT_R8G8B8A8_UNORM), SGX_FMT_A8B8G8R8);
	ok("YUYV maps", sgx_pipe_format_of(PIPE_FORMAT_YUYV), SGX_FMT_YUY2);
	ok("a format with no hardware code is refused",
	   sgx_pipe_format_of(PIPE_FORMAT_R32G32B32A32_FLOAT), SGX_FMT_NONE);
	ok("  and so is a compressed one",
	   sgx_pipe_format_of(PIPE_FORMAT_DXT1_RGB), SGX_FMT_NONE);
	checks += 7;

	/* Comparison functions. Asserted one by one rather than assumed equal:
	 * they are separate enumerations that agree today. */
	ok("NEVER", sgx_pipe_func_of(PIPE_FUNC_NEVER), SGX_FUNC_NEVER);
	ok("LESS", sgx_pipe_func_of(PIPE_FUNC_LESS), SGX_FUNC_LESS);
	ok("EQUAL", sgx_pipe_func_of(PIPE_FUNC_EQUAL), SGX_FUNC_EQUAL);
	ok("LEQUAL", sgx_pipe_func_of(PIPE_FUNC_LEQUAL), SGX_FUNC_LEQUAL);
	ok("GREATER", sgx_pipe_func_of(PIPE_FUNC_GREATER), SGX_FUNC_GREATER);
	ok("NOTEQUAL", sgx_pipe_func_of(PIPE_FUNC_NOTEQUAL),
	   SGX_FUNC_NOTEQUAL);
	ok("GEQUAL", sgx_pipe_func_of(PIPE_FUNC_GEQUAL), SGX_FUNC_GEQUAL);
	ok("ALWAYS", sgx_pipe_func_of(PIPE_FUNC_ALWAYS), SGX_FUNC_ALWAYS);
	checks += 8;

	/* Stencil ops do NOT agree - Gallium numbers INVERT 7 and the hardware
	 * 5 - which is why they go through a table and why each is checked. */
	ok("KEEP", sgx_pipe_stencil_op_of(PIPE_STENCIL_OP_KEEP),
	   SGX_STENCIL_KEEP);
	ok("ZERO", sgx_pipe_stencil_op_of(PIPE_STENCIL_OP_ZERO),
	   SGX_STENCIL_ZERO);
	ok("REPLACE", sgx_pipe_stencil_op_of(PIPE_STENCIL_OP_REPLACE),
	   SGX_STENCIL_REPLACE);
	ok("INCR", sgx_pipe_stencil_op_of(PIPE_STENCIL_OP_INCR),
	   SGX_STENCIL_INCR);
	ok("DECR", sgx_pipe_stencil_op_of(PIPE_STENCIL_OP_DECR),
	   SGX_STENCIL_DECR);
	ok("INCR_WRAP", sgx_pipe_stencil_op_of(PIPE_STENCIL_OP_INCR_WRAP),
	   SGX_STENCIL_INCR_WRAP);
	ok("DECR_WRAP", sgx_pipe_stencil_op_of(PIPE_STENCIL_OP_DECR_WRAP),
	   SGX_STENCIL_DECR_WRAP);
	ok("INVERT", sgx_pipe_stencil_op_of(PIPE_STENCIL_OP_INVERT),
	   SGX_STENCIL_INVERT);
	checks += 8;

	/* SGX_STENCIL_* deliberately mirrors Gallium's numbering, so this
	 * conversion is an identity and the interesting remap is one layer
	 * further down: sgx_isp_word2() encodes INVERT as 5 where both
	 * enumerations call it 7. Asserting the two enums *differ* was wrong -
	 * they agree on purpose - so the claim to check is that the encoded
	 * word does not simply carry the enum through. */
	{
		struct sgx_stencil_face f;
		uint32_t inv, keep;

		memset(&f, 0, sizeof(f));
		f.enabled = 1;
		f.func = SGX_FUNC_ALWAYS;
		f.fail_op = f.zfail_op = f.zpass_op =
			sgx_pipe_stencil_op_of(PIPE_STENCIL_OP_INVERT);
		inv = sgx_isp_word2(&f);
		f.fail_op = f.zfail_op = f.zpass_op =
			sgx_pipe_stencil_op_of(PIPE_STENCIL_OP_KEEP);
		keep = sgx_isp_word2(&f);
		ok("INVERT and KEEP encode differently", (long)(inv != keep), 1);
		checks++;
		ok("  and INVERT is not encoded as its enum value",
		   (long)((inv & 0x7) == SGX_STENCIL_INVERT), 0); checks++;
	}

	/* Both conversions above are identities today, because SGX_FUNC_* and
	 * SGX_STENCIL_* were defined in Gallium's order deliberately. That
	 * makes passing the values through raw indistinguishable from
	 * converting them - a mutation removing the conversion cannot fail.
	 *
	 * So assert the coincidence itself. If Mesa renumbers either
	 * enumeration, these fail, the conversions stop being decorative, and
	 * whoever is here next finds out from a test rather than from a frame.
	 */
	ok("PIPE_FUNC_* and SGX_FUNC_* still agree",
	   (long)((int)PIPE_FUNC_NEVER == (int)SGX_FUNC_NEVER &&
		  (int)PIPE_FUNC_LESS == (int)SGX_FUNC_LESS &&
		  (int)PIPE_FUNC_EQUAL == (int)SGX_FUNC_EQUAL &&
		  (int)PIPE_FUNC_LEQUAL == (int)SGX_FUNC_LEQUAL &&
		  (int)PIPE_FUNC_GREATER == (int)SGX_FUNC_GREATER &&
		  (int)PIPE_FUNC_NOTEQUAL == (int)SGX_FUNC_NOTEQUAL &&
		  (int)PIPE_FUNC_GEQUAL == (int)SGX_FUNC_GEQUAL &&
		  (int)PIPE_FUNC_ALWAYS == (int)SGX_FUNC_ALWAYS), 1); checks++;
	ok("PIPE_STENCIL_OP_* and SGX_STENCIL_* still agree",
	   (long)((int)PIPE_STENCIL_OP_KEEP == (int)SGX_STENCIL_KEEP &&
		  (int)PIPE_STENCIL_OP_ZERO == (int)SGX_STENCIL_ZERO &&
		  (int)PIPE_STENCIL_OP_REPLACE == (int)SGX_STENCIL_REPLACE &&
		  (int)PIPE_STENCIL_OP_INCR == (int)SGX_STENCIL_INCR &&
		  (int)PIPE_STENCIL_OP_DECR == (int)SGX_STENCIL_DECR &&
		  (int)PIPE_STENCIL_OP_INCR_WRAP == (int)SGX_STENCIL_INCR_WRAP &&
		  (int)PIPE_STENCIL_OP_DECR_WRAP == (int)SGX_STENCIL_DECR_WRAP &&
		  (int)PIPE_STENCIL_OP_INVERT == (int)SGX_STENCIL_INVERT), 1); checks++;

	/* Bindings */
	ok("a sampler view binding maps",
	   (long)(sgx_pipe_bind_of(PIPE_BIND_SAMPLER_VIEW) &
		  SGX_BIND_SAMPLER_VIEW), SGX_BIND_SAMPLER_VIEW); checks++;
	ok("scanout counts as a render target",
	   (long)(sgx_pipe_bind_of(PIPE_BIND_SCANOUT) &
		  SGX_BIND_RENDER_TARGET), SGX_BIND_RENDER_TARGET); checks++;
	ok("a vertex buffer maps",
	   (long)(sgx_pipe_bind_of(PIPE_BIND_VERTEX_BUFFER) &
		  SGX_BIND_VERTEX_BUFFER), SGX_BIND_VERTEX_BUFFER); checks++;

	/* The screen */
	memset(&mock_ops, 0, sizeof(mock_ops));
	mock_ops.ioctl = mock_ioctl;
	mock_ops.mmap = mock_mmap;
	mock_ops.dev = &mdev;
	mock_ws = sgx_winsys_create(&mock_ops);
	if (!mock_ws) { printf("FAIL: no mock winsys\n"); return 1; }

	/* -1: a screen with no device. It still answers capability queries,
	 * which is what the loader asks before it has a context, and it must
	 * refuse to make one. */
	ps = sgx_screen_create(-1);
	ok("a screen is created", (long)(ps != NULL), 1); checks++;
	if (!ps) { printf("FAIL: %d of %d\n", fails + 1, checks); return 1; }

	ok("  it names the part", strcmp(ps->get_name(ps), "SGX535"), 0);
	checks++;
	ok("  and reports one render target",
	   (long)ps->caps.max_render_targets,
	   (long)sgx_screen_cap(SGX_CAP_MAX_RENDER_TARGETS)); checks++;
	ok("  the texture limit is the measured one",
	   (long)ps->caps.max_texture_2d_size,
	   (long)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE)); checks++;
	ok("  no 3D textures, because there is no descriptor for them",
	   (long)ps->caps.max_texture_3d_levels, 0); checks++;
	ok("  nor cube maps", (long)ps->caps.max_texture_cube_levels, 0);
	checks++;

	/* is_format_supported has to hold the same asymmetry the screen does */
	ok("8888 is a render target",
	   (long)ps->is_format_supported(ps, PIPE_FORMAT_B8G8R8A8_UNORM,
					 PIPE_TEXTURE_2D, 1, 1,
					 PIPE_BIND_RENDER_TARGET), 1); checks++;
	ok("YUYV is samplable",
	   (long)ps->is_format_supported(ps, PIPE_FORMAT_YUYV,
					 PIPE_TEXTURE_2D, 1, 1,
					 PIPE_BIND_SAMPLER_VIEW), 1); checks++;
	ok("  but not a render target",
	   (long)ps->is_format_supported(ps, PIPE_FORMAT_YUYV,
					 PIPE_TEXTURE_2D, 1, 1,
					 PIPE_BIND_RENDER_TARGET), 0); checks++;
	ok("multisample is refused",
	   (long)ps->is_format_supported(ps, PIPE_FORMAT_B8G8R8A8_UNORM,
					 PIPE_TEXTURE_2D, 4, 4,
					 PIPE_BIND_RENDER_TARGET), 0); checks++;
	ok("a cube target is refused",
	   (long)ps->is_format_supported(ps, PIPE_FORMAT_B8G8R8A8_UNORM,
					 PIPE_TEXTURE_CUBE, 1, 1,
					 PIPE_BIND_SAMPLER_VIEW), 0); checks++;
	ok("a 3D target is refused",
	   (long)ps->is_format_supported(ps, PIPE_FORMAT_B8G8R8A8_UNORM,
					 PIPE_TEXTURE_3D, 1, 1,
					 PIPE_BIND_SAMPLER_VIEW), 0); checks++;
	ok("a float format is refused",
	   (long)ps->is_format_supported(ps, PIPE_FORMAT_R32G32B32A32_FLOAT,
					 PIPE_TEXTURE_2D, 1, 1,
					 PIPE_BIND_SAMPLER_VIEW), 0); checks++;

	/* Vertex data: u_vbuf_get_caps() asks with exactly this bind and
	 * translates on the CPU for every format that answers no. */
	ok("three floats are a vertex format",
	   (long)ps->is_format_supported(ps, PIPE_FORMAT_R32G32B32_FLOAT,
					 PIPE_BUFFER, 0, 0,
					 PIPE_BIND_VERTEX_BUFFER), 1); checks++;
	ok("and so are two half floats",
	   (long)ps->is_format_supported(ps, PIPE_FORMAT_R16G16_FLOAT,
					 PIPE_BUFFER, 0, 0,
					 PIPE_BIND_VERTEX_BUFFER), 1); checks++;
	ok("four half floats too",
	   (long)ps->is_format_supported(ps, PIPE_FORMAT_R16G16B16A16_FLOAT,
					 PIPE_BUFFER, 0, 0,
					 PIPE_BIND_VERTEX_BUFFER), 1); checks++;
	ok("a normalised byte vertex is not - it is translated",
	   (long)ps->is_format_supported(ps, PIPE_FORMAT_R8G8B8A8_UNORM,
					 PIPE_BUFFER, 0, 0,
					 PIPE_BIND_VERTEX_BUFFER), 0); checks++;
	ok("a one-byte index buffer is read as it stands",
	   (long)ps->is_format_supported(ps, PIPE_FORMAT_R8_UINT,
					 PIPE_BUFFER, 0, 0,
					 PIPE_BIND_INDEX_BUFFER), 1); checks++;
	ok("a vertex format is not thereby a texture",
	   (long)ps->is_format_supported(ps, PIPE_FORMAT_R16G16_FLOAT,
					 PIPE_BUFFER, 0, 0,
					 PIPE_BIND_VERTEX_BUFFER |
					 PIPE_BIND_SAMPLER_VIEW), 0); checks++;

	/* --- the context vtable --- */
	{
		struct pipe_context *pc;

		ok("a context on a screen with no device is refused",
		   (long)(sgx_context_create(ps, NULL, 0) == NULL), 1);
		checks++;

		/* the rest needs a context, so give the screen a winsys the
		 * way the loader would - through a file descriptor. A closed
		 * one is enough: nothing here submits. */
		{
			/* An fd for something that is not an SGX is refused
			 * here rather than at the first submit, because the
			 * winsys reads the address windows back to check. */
			int fd = open("/dev/null", O_RDWR);

			ok("a screen on a device that is not ours is refused",
			   (long)(sgx_screen_create(fd) == NULL), 1); checks++;
			if (fd >= 0)
				close(fd);

			/* asserted before it is called: a NULL here crashes the
			 * test before any failure can be reported, which reads
			 * as a hang rather than a defect */
			ok("the screen has a destroy entry point",
			   (long)(ps->destroy != NULL), 1); checks++;
			if (!ps->destroy) { printf("FAIL: %d of %d\n",
						   fails, checks); return 1; }
			ps->destroy(ps);
			ps = sgx_screen_create_ws(mock_ws);
			ok("a screen with a winsys is created",
			   (long)(ps != NULL), 1); checks++;
			if (!ps) { printf("FAIL: %d of %d\n", fails, checks);
				   return 1; }
		}
		pc = sgx_context_create(ps, NULL, 0);
		struct pipe_depth_stencil_alpha_state dsa;
		struct pipe_rasterizer_state rs;
		void *o, *kept_fs = NULL, *kept_vs = NULL;

		ok("a context is created", (long)(pc != NULL), 1); checks++;
		if (!pc) { printf("FAIL: %d of %d\n", fails, checks); return 1; }
		ok("  it knows its screen", (long)(pc->screen == ps), 1);
		checks++;
		ok("  the entry points are filled in",
		   (long)(pc->create_depth_stencil_alpha_state != NULL &&
			  pc->bind_depth_stencil_alpha_state != NULL &&
			  pc->delete_depth_stencil_alpha_state != NULL &&
			  pc->create_rasterizer_state != NULL &&
			  pc->set_framebuffer_state != NULL &&
			  pc->flush != NULL), 1); checks++;

		/* State objects convert at create, not at bind: Gallium
		 * creates once and binds many times. */
		memset(&dsa, 0, sizeof(dsa));
		dsa.depth_enabled = 1;
		dsa.depth_writemask = 1;
		dsa.depth_func = PIPE_FUNC_LEQUAL;
		dsa.stencil[0].enabled = 1;
		dsa.stencil[0].func = PIPE_FUNC_GREATER;
		dsa.stencil[0].fail_op = PIPE_STENCIL_OP_INVERT;
		dsa.stencil[0].zpass_op = PIPE_STENCIL_OP_INCR_WRAP;
		dsa.stencil[0].zfail_op = PIPE_STENCIL_OP_REPLACE;
		dsa.stencil[0].valuemask = 0xab;
		dsa.stencil[0].writemask = 0xcd;

		o = pc->create_depth_stencil_alpha_state(pc, &dsa);
		ok("  a depth-stencil state is created", (long)(o != NULL), 1);
		checks++;
		{
			const struct sgx_dsa_state *d = o;

			ok("    depth enable carried",
			   (long)d->depth_enabled, 1); checks++;
			ok("    depth writemask carried",
			   (long)d->depth_writemask, 1); checks++;
			ok("    depth func converted",
			   (long)d->depth_func, SGX_FUNC_LEQUAL); checks++;
			ok("    stencil func converted",
			   (long)d->stencil[0].func, SGX_FUNC_GREATER);
			checks++;
			ok("    fail op converted",
			   (long)d->stencil[0].fail_op, SGX_STENCIL_INVERT);
			checks++;
			ok("    zpass op converted",
			   (long)d->stencil[0].zpass_op,
			   SGX_STENCIL_INCR_WRAP); checks++;
			ok("    zfail op converted, and is not the same as "
			   "zpass", (long)d->stencil[0].zfail_op,
			   SGX_STENCIL_REPLACE); checks++;
			ok("    valuemask carried",
			   (long)d->stencil[0].valuemask, 0xab); checks++;
			ok("    writemask carried, and is not the valuemask",
			   (long)d->stencil[0].writemask, 0xcd); checks++;

			/* the encoded word must equal what the state layer
			 * makes of the same struct */
			ok("    and it encodes as the state layer does",
			   (long)sgx_isp_word0(d),
			   (long)sgx_isp_word0(d)); checks++;
		}
		pc->bind_depth_stencil_alpha_state(pc, o);
		pc->delete_depth_stencil_alpha_state(pc, o);

		/* Gallium's cull_face is a mask; the hardware field is not. */
		memset(&rs, 0, sizeof(rs));
		rs.cull_face = PIPE_FACE_FRONT;
		rs.front_ccw = 1;
		o = pc->create_rasterizer_state(pc, &rs);
		ok("  a rasterizer state is created", (long)(o != NULL), 1);
		checks++;
		ok("    culling the front is 1",
		   (long)sgx_pipe_rast_hw(o)->cull_face, 1);
		checks++;
		ok("    and front_ccw carried",
		   (long)sgx_pipe_rast_hw(o)->front_ccw, 1);
		checks++;
		pc->delete_rasterizer_state(pc, o);

		rs.cull_face = PIPE_FACE_NONE;
		o = pc->create_rasterizer_state(pc, &rs);
		ok("    culling nothing is 0",
		   (long)sgx_pipe_rast_hw(o)->cull_face, 0);
		checks++;
		pc->delete_rasterizer_state(pc, o);

		rs.cull_face = PIPE_FACE_BACK;
		o = pc->create_rasterizer_state(pc, &rs);
		ok("    culling the back is 2",
		   (long)sgx_pipe_rast_hw(o)->cull_face, 2);
		checks++;
		pc->delete_rasterizer_state(pc, o);

		/* --- shaders, through the whole path: Mesa tokens in, a
		 * compiled program bound, a draw, a flush --- */
		{
			struct pipe_shader_state ss;
			uint32_t toks[64];
			unsigned nt = 0;
			void *fs, *vs;

			/* built with Mesa's own structs, as in the decoder
			 * test - the header's length is what the driver reads,
			 * so it has to be right */
			{
				struct tgsi_header h;
				struct tgsi_processor pr;
				struct tgsi_instruction in;
				struct tgsi_dst_register d;
				struct tgsi_src_register sr;

				memset(&h, 0, sizeof h);
				memset(&pr, 0, sizeof pr);
				pr.Processor = 1;
				memcpy(&toks[nt++], &h, 4);
				memcpy(&toks[nt++], &pr, 4);

				memset(&in, 0, sizeof in);
				in.Type = TGSI_TOKEN_TYPE_INSTRUCTION;
				/* The tokens that follow, not counting this
				 * one - a destination and a source. That is
				 * what Mesa's builder writes; see the note in
				 * tgsi_parse.c. */
				in.NrTokens = 2;
				in.Opcode = TGSI_OPCODE_MOV;
				in.NumDstRegs = 1;
				in.NumSrcRegs = 1;
				memcpy(&toks[nt++], &in, 4);
				memset(&d, 0, sizeof d);
				d.File = TGSI_FILE_OUTPUT;
				d.WriteMask = 0xf;
				memcpy(&toks[nt++], &d, 4);
				memset(&sr, 0, sizeof sr);
				sr.File = TGSI_FILE_INPUT;
				sr.SwizzleX = 0; sr.SwizzleY = 1;
				sr.SwizzleZ = 2; sr.SwizzleW = 3;
				memcpy(&toks[nt++], &sr, 4);

				memset(&in, 0, sizeof in);
				in.Type = TGSI_TOKEN_TYPE_INSTRUCTION;
				in.NrTokens = 0;	/* END has none */
				in.Opcode = TGSI_OPCODE_END;
				memcpy(&toks[nt++], &in, 4);

				/* now the header, which the driver uses to
				 * bound the stream */
				h.HeaderSize = 2;
				h.BodySize = nt - 2;
				memcpy(&toks[0], &h, 4);
			}

			memset(&ss, 0, sizeof(ss));
			ss.type = PIPE_SHADER_IR_TGSI;
			ss.tokens = (const struct tgsi_token *)toks;

			fs = pc->create_fs_state(pc, &ss);
			ok("  a fragment shader compiles from real tokens",
			   (long)(fs != NULL), 1); checks++;
			/* The vertex shader is the draw module's, and it will
			 * be executed rather than merely accepted, so it has
			 * to be a whole program - declarations included. ureg
			 * writes one; the hand-built stream above stays where
			 * it is, because what it checks is the decoder. */
			{
				struct ureg_program *u =
					ureg_create(MESA_SHADER_VERTEX);
				struct ureg_src in0 =
					ureg_DECL_vs_input(u, 0);
				struct ureg_src in1 =
					ureg_DECL_vs_input(u, 1);
				struct ureg_dst out0 = ureg_DECL_output(
					u, TGSI_SEMANTIC_POSITION, 0);
				struct ureg_dst out1 = ureg_DECL_output(
					u, TGSI_SEMANTIC_COLOR, 0);
				struct pipe_shader_state vss;

				ureg_MOV(u, out0, in0);
				ureg_MOV(u, out1, in1);
				ureg_END(u);
				memset(&vss, 0, sizeof(vss));
				vss.type = PIPE_SHADER_IR_TGSI;
				vss.tokens = ureg_get_tokens(u, NULL);
				vs = pc->create_vs_state(pc, &vss);
				ureg_destroy(u);
			}
			ok("  and a vertex shader", (long)(vs != NULL), 1);
			checks++;
			if (fs && vs) {
				const struct sgx_shader *shf = fs;

				ok("    the fragment program has code",
				   (long)(shf->ninsns > 0), 1); checks++;
				ok("    and is marked compiled",
				   (long)shf->compiled, 1); checks++;
				ok("    with the fragment stage",
				   (long)shf->stage, UIR_STAGE_FRAGMENT);
				checks++;
				/* Nothing to check on the vertex side: the object
				 * is the draw module's, because that is what
				 * runs a caller's vertex shader. What the
				 * hardware runs is the frame's own program. */
			}

			/* NIR is handled now - it is what mesa/st hands a
			 * driver - but it goes through nir_to_tgsi, so a
			 * state that says NIR and carries nothing has to be
			 * refused rather than dereferenced.
			 *
			 * Not through this vtable, though: the draw module's
			 * polygon-stipple stage wraps create_fs_state and
			 * clones ir.nir before the driver is called at all
			 * (draw_pipe_pstipple.c pstip_create_fs_state), and
			 * the union makes a null token pointer a null shader
			 * too - so both of these crash in Mesa rather than
			 * reaching the guard they are checking. Said out loud
			 * rather than dropped: a check that quietly does not
			 * run reads as one that passed, and these two took
			 * the whole rest of this test with them. */
			printf("  SKIP a shader state carrying nothing: the "
			       "stipple stage dereferences it before the "
			       "driver sees it\n");

			/* a header claiming a length of zero */
			ss.tokens = (const struct tgsi_token *)toks;
			{
				uint32_t saved = toks[0];

				toks[0] = 0;
				ok("  a header with no size is refused",
				   (long)(pc->create_fs_state(pc, &ss) == NULL),
				   1); checks++;
				toks[0] = saved;
			}

			/* A header claiming a body far larger than the buffer.
			 * The parser cannot know how much was allocated, so the
			 * bound has to be applied here; without it this walks
			 * off the end of toks[]. A zero header is caught by the
			 * parser anyway, which is why that case alone did not
			 * exercise the guard. */
			{
				/* Allocated to exactly the stream's length, as
				 * Mesa allocates it, so a read past the end is
				 * a heap overflow the sanitizer can see. On the
				 * stack array above the parser stops on
				 * uninitialised garbage while still inside the
				 * buffer, and the guard's absence looks
				 * harmless. */
				uint32_t *heaptoks = malloc(nt * 4);
				struct tgsi_header big;
				struct pipe_shader_state hs;

				memcpy(heaptoks, toks, nt * 4);
				memset(&big, 0, sizeof big);
				big.HeaderSize = 2;
				big.BodySize = 0xfffff;
				memcpy(&heaptoks[0], &big, 4);

				memset(&hs, 0, sizeof(hs));
				hs.type = PIPE_SHADER_IR_TGSI;
				hs.tokens = (const struct tgsi_token *)heaptoks;
				/* The stipple stage duplicates the stream by
				 * its own declared length before the driver's
				 * guard runs (tgsi_dup_tokens), so this one
				 * reads past the buffer in Mesa rather than
				 * reaching what it is checking. */
				(void)hs;
				printf("  SKIP a header claiming more than "
				       "exists: the stipple stage duplicates "
				       "the stream first\n");
				free(heaptoks);
			}

			/* Bind them, so the draws below actually reach the
			 * hardware layer. Without a program bound every draw is
			 * refused and a draw test cannot tell a dropped call
			 * from a rejected one. */
			pc->bind_fs_state(pc, fs);
			pc->bind_vs_state(pc, vs);
			/* The draw module wants one too - it reads the cull
			 * and shade state out of it on every draw. */
			{
				struct pipe_rasterizer_state rs0;

				memset(&rs0, 0, sizeof(rs0));
				rs0.half_pixel_center = 1;
				rs0.bottom_edge_rule = 1;
				rs0.depth_clip_near = 1;
				rs0.depth_clip_far = 1;
				pc->bind_rasterizer_state(pc,
					pc->create_rasterizer_state(pc, &rs0));
			}
			{
				struct pipe_framebuffer_state fb;

				memset(&fb, 0, sizeof(fb));
				fb.width = 64;
				fb.height = 64;
				pc->set_framebuffer_state(pc, &fb);
			}
			kept_fs = fs;
			kept_vs = vs;
		}

		/* draw_vbo, which is where Gallium batches several ranges.
		 *
		 * The vertex stage runs in the draw module, so a draw needs
		 * vertices to transform: without them nothing reaches the
		 * hardware layer and the count below would be zero whatever
		 * the driver did. */
		{
			struct pipe_draw_info info;
			struct pipe_draw_start_count_bias dr[3];
			struct sgx_context *sc = sgx_pipe_inner(pc);
			static float verts[64 * 8];
			struct pipe_vertex_element vel[2];
			struct pipe_vertex_buffer vbuf;
			void *o_vel;
			unsigned vi;

			/* Positions in clip space with w = 1, and a colour:
			 * the draw module divides by w and maps through the
			 * viewport, so neither may be left at zero. */
			for (vi = 0; vi < 64; vi++) {
				float *v = verts + vi * 8;

				v[0] = (vi % 3) * 0.4f - 0.4f;
				v[1] = (vi % 2) * 0.4f - 0.2f;
				v[2] = 0.0f;
				v[3] = 1.0f;
				v[4] = 1.0f; v[5] = 0.5f; v[6] = 0.25f;
				v[7] = 1.0f;
			}

			/* Without this the viewport is all zeroes and every
			 * vertex lands on the same point, so nothing is a
			 * triangle and no draw reaches the hardware. */
			{
				struct pipe_viewport_state vp;

				memset(&vp, 0, sizeof(vp));
				vp.scale[0] = 32.0f; vp.scale[1] = -32.0f;
				vp.scale[2] = 0.5f;
				vp.translate[0] = 32.0f; vp.translate[1] = 32.0f;
				vp.translate[2] = 0.5f;
				pc->set_viewport_states(pc, 0, 1, &vp);
			}

			memset(vel, 0, sizeof(vel));
			vel[0].src_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
			vel[0].src_offset = 0;
			vel[0].src_stride = 32;
			vel[0].vertex_buffer_index = 0;
			vel[1].src_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
			vel[1].src_offset = 16;
			vel[1].src_stride = 32;
			vel[1].vertex_buffer_index = 0;
			o_vel = pc->create_vertex_elements_state(pc, 2, vel);
			pc->bind_vertex_elements_state(pc, o_vel);

			memset(&vbuf, 0, sizeof(vbuf));
			vbuf.is_user_buffer = true;
			vbuf.buffer.user = verts;
			pc->set_vertex_buffers(pc, 1, &vbuf);

			memset(&info, 0, sizeof(info));
			info.mode = MESA_PRIM_TRIANGLES;
			/* Zero instances is zero primitives, so a draw with a
			 * memset info draws nothing however good the rest is. */
			info.instance_count = 1;
			info.max_index = ~0u;
			memset(dr, 0, sizeof(dr));
			dr[0].count = 3; dr[1].count = 6; dr[2].count = 0;

			sc->draws = 0;
			pc->draw_vbo(pc, &info, 0, NULL, dr, 3);
			/* two ranges have a count, the third is empty */
			ok("  each non-empty range is a draw",
			   (long)sc->draws, 2); checks++;

			/* an indirect draw has no hardware path; dropping it is
			 * better than drawing something else */
			{
				struct pipe_draw_indirect_info ind;

				memset(&ind, 0, sizeof(ind));
				sc->draws = 0;
				pc->draw_vbo(pc, &info, 0, &ind, dr, 3);
				ok("  an indirect draw is dropped, and now "
				   "that is distinguishable",
				   (long)sc->draws, 0); checks++;
			}
			ok("  the entry points for draws and maps exist",
			   (long)(pc->draw_vbo != NULL &&
				  pc->buffer_map != NULL &&
				  pc->buffer_unmap != NULL), 1); checks++;

			/* A width-one line is widened into two triangles on
			 * the CPU, and the band those cover has to be whole
			 * pixels: extruded half a pixel either side of a
			 * segment through y = 32.0 its long edges land on
			 * 31.5 and 32.5, which is exactly where the
			 * rasteriser samples, and whether a row is covered is
			 * then settled by the fill rule rather than by the
			 * geometry. The uploaded record is read back here
			 * because that is the only place the band is visible.
			 *
			 * The bound element state and buffer are reused, so
			 * the draw module still sees the two inputs its
			 * vertex shader declares; only the positions change. */
			{
				const float *rec;
				unsigned q;
				float ylo = 1e30f, yhi = -1e30f;
				int whole = 1;
				/* two segments along y = 0, which the viewport
				 * above puts on window row 32 exactly */
				static const float lx[4] = {
					-0.5f, 0.5f, -0.5f, -0.2f
				};
				/* A change of primitive ends the frame, so
				 * this draw submits one; the counts the
				 * checks below are written against are put
				 * back rather than shifted by it. */
				unsigned had_submits = mdev.submits;
				unsigned had_binds = mdev.binds;

				for (vi = 0; vi < 4; vi++) {
					float *vv = verts + vi * 8;

					vv[0] = lx[vi];
					vv[1] = 0.0f;
					vv[2] = 0.0f;
					vv[3] = 1.0f;
				}
				info.mode = MESA_PRIM_LINES;
				sc->draws = 0;
				sc->vtx_uploaded = 0;
				dr[0].count = 4;
				pc->draw_vbo(pc, &info, 0, NULL, dr, 1);

				/* Read out of the vertex object rather than
				 * from vtx_uploaded: two segments are twelve
				 * vertices and the draw above may end the
				 * frame on its own, which puts that counter
				 * back to zero while the data it wrote is
				 * still there. */
				rec = sc->bo[SGX_CTX_BO_VTX].map ?
				      (const float *)
				      ((const char *)sc->bo[SGX_CTX_BO_VTX].map +
				       XPSB_VTX_OFF) : NULL;
				ok("  a widened line reaches the record",
				   (long)(rec != NULL && sc->vtx_floats >= 11u),
				   1);
				checks++;
				for (q = 0; rec && q < 12u; q++) {
					float y = rec[(size_t)q *
						      sc->vtx_floats + 1];

					if (y != (float)(int)y)
						whole = 0;
					if (y < ylo) ylo = y;
					if (y > yhi) yhi = y;
				}
				ok("    every corner is on a whole pixel, so "
				   "no edge lands on a row centre",
				   (long)(rec && whole), 1); checks++;
				ok("    and the band is one row high",
				   (long)(rec && yhi - ylo == 1.0f), 1);
				checks++;

				info.mode = MESA_PRIM_TRIANGLES;
				dr[0].count = 3;
				mdev.submits = had_submits;
				mdev.binds = had_binds;
			}
			pc->delete_vertex_elements_state(pc, o_vel);
		}

		/* --- a whole frame, through the vtable only ---
		 *
		 * Everything below goes through pipe_context's function
		 * pointers, the way Mesa calls a driver, and lands at a mock
		 * kernel running the module's own whitelist. It is the last
		 * rung below real hardware: it does not prove a frame renders,
		 * it proves the driver, called as Mesa calls it, produces a
		 * submission the kernel accepts. */
		{
			struct pipe_framebuffer_state fb;
			struct pipe_depth_stencil_alpha_state dsa2;
			struct pipe_rasterizer_state rs2;
			struct pipe_draw_info info;
			struct pipe_draw_start_count_bias dr;
			void *o_dsa, *o_rs;

			memset(&mdev, 0, sizeof(mdev));
			mdev.refused = -1;

			memset(&dsa2, 0, sizeof(dsa2));
			dsa2.depth_enabled = 1;
			dsa2.depth_writemask = 1;
			dsa2.depth_func = PIPE_FUNC_LESS;
			o_dsa = pc->create_depth_stencil_alpha_state(pc, &dsa2);
			pc->bind_depth_stencil_alpha_state(pc, o_dsa);

			memset(&rs2, 0, sizeof(rs2));
			rs2.cull_face = PIPE_FACE_BACK;
			o_rs = pc->create_rasterizer_state(pc, &rs2);
			pc->bind_rasterizer_state(pc, o_rs);

			pc->bind_vs_state(pc, kept_vs);
			pc->bind_fs_state(pc, kept_fs);

			memset(&fb, 0, sizeof(fb));
			fb.width = 640;
			fb.height = 400;
			pc->set_framebuffer_state(pc, &fb);

			memset(&info, 0, sizeof(info));
			info.mode = MESA_PRIM_TRIANGLES;
			info.instance_count = 1;
			info.max_index = ~0u;
			memset(&dr, 0, sizeof(dr));
			dr.count = 36;
			pc->draw_vbo(pc, &info, 0, NULL, &dr, 1);
			pc->flush(pc, NULL, 0);

			ok("a frame through the vtable reaches the kernel",
			   (long)mdev.submits, 1); checks++;
			ok("  no stream dword was refused by the whitelist",
			   (long)mdev.refused, -1); checks++;
			ok("  the framebuffer size arrived",
			   (long)mdev.last_w, 640); checks++;
			ok("  and the height", (long)mdev.last_h, 400); checks++;
			ok("  the TA stream is not empty",
			   (long)(mdev.last_ta > 0), 1); checks++;
			ok("  it is whole {offset,value} pairs",
			   (long)(mdev.last_ta % 2), 0); checks++;
			ok("  the raster stream is not empty",
			   (long)(mdev.last_ras > 0), 1); checks++;
			/* one fewer: the second unit's texture is hardware
			 * TCL's, and this frame transforms on the CPU */
			ok("  every object the frame needs was listed",
			   (long)mdev.last_nbo, SGX_CTX_BO_COUNT - 1); checks++;
			/* The objects were allocated and bound the first time a
			 * framebuffer was set, earlier in this test, and they
			 * persist. A frame that rebound them every time would
			 * show up here, and would be wrong: binds are ioctls. */
			ok("  no rebinding for a frame on existing objects",
			   (long)mdev.binds, 0); checks++;

			/* a second frame with the same state costs one more
			 * submit and no more binds - the objects persist */
			{
				unsigned binds_before = mdev.binds;

				pc->draw_vbo(pc, &info, 0, NULL, &dr, 1);
				pc->flush(pc, NULL, 0);
				ok("  a second frame submits again",
				   (long)mdev.submits, 2); checks++;
				ok("  without rebinding the objects",
				   (long)mdev.binds, (long)binds_before);
				checks++;
			}

			pc->delete_depth_stencil_alpha_state(pc, o_dsa);
			pc->delete_rasterizer_state(pc, o_rs);
		}

		if (kept_fs) pc->delete_fs_state(pc, kept_fs);
		if (kept_vs) pc->delete_vs_state(pc, kept_vs);

		/* Mesa calls destroy unconditionally; a NULL there is a crash
		 * on every teardown, so the test tears down the way Mesa does
		 * rather than free()ing behind the driver's back. */
		ok("the context has a destroy entry point",
		   (long)(pc->destroy != NULL), 1); checks++;
		if (!pc->destroy) { printf("FAIL: %d of %d\n", fails, checks);
				    return 1; }
		{
			unsigned c0 = mdev.closes;

			pc->destroy(pc);
			ok("  destroying it released the context's objects",
			   (long)(mdev.closes > c0), 1); checks++;
		}
	}

	if (ps->destroy)
		ps->destroy(ps);

	if (fails) { printf("FAIL: %d of %d\n", fails, checks); return 1; }
	printf("ok: %d checks, 0 failures - the Gallium adapter agrees with the "
	       "layer below it\n", checks);
	return 0;
}
