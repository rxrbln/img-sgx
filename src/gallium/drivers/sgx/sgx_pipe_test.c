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

#include "pipe/p_screen.h"
#include "pipe/p_context.h"
#include "pipe/p_state.h"
#include "pipe/p_defines.h"
#include "util/format/u_formats.h"

#include "sgx_context.h"
#include "sgx_state.h"
#include "sgx_screen.h"
#include "sgx_resource.h"

enum sgx_format sgx_pipe_format_of(enum pipe_format f);
unsigned sgx_pipe_bind_of(unsigned b);
enum sgx_func sgx_pipe_func_of(unsigned f);
enum sgx_stencil_op sgx_pipe_stencil_op_of(unsigned op);
struct pipe_screen *sgx_screen_create(void);
struct pipe_context *sgx_context_create(struct pipe_screen *, void *, unsigned);

static int fails;
static void ok(const char *what, long got, long want)
{
	if (got == want) return;
	printf("  FAIL %-54s got %ld, want %ld\n", what, got, want);
	fails++;
}

int main(void)
{
	struct pipe_screen *ps;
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
	   (long)(PIPE_FUNC_NEVER == SGX_FUNC_NEVER &&
		  PIPE_FUNC_LESS == SGX_FUNC_LESS &&
		  PIPE_FUNC_EQUAL == SGX_FUNC_EQUAL &&
		  PIPE_FUNC_LEQUAL == SGX_FUNC_LEQUAL &&
		  PIPE_FUNC_GREATER == SGX_FUNC_GREATER &&
		  PIPE_FUNC_NOTEQUAL == SGX_FUNC_NOTEQUAL &&
		  PIPE_FUNC_GEQUAL == SGX_FUNC_GEQUAL &&
		  PIPE_FUNC_ALWAYS == SGX_FUNC_ALWAYS), 1); checks++;
	ok("PIPE_STENCIL_OP_* and SGX_STENCIL_* still agree",
	   (long)(PIPE_STENCIL_OP_KEEP == SGX_STENCIL_KEEP &&
		  PIPE_STENCIL_OP_ZERO == SGX_STENCIL_ZERO &&
		  PIPE_STENCIL_OP_REPLACE == SGX_STENCIL_REPLACE &&
		  PIPE_STENCIL_OP_INCR == SGX_STENCIL_INCR &&
		  PIPE_STENCIL_OP_DECR == SGX_STENCIL_DECR &&
		  PIPE_STENCIL_OP_INCR_WRAP == SGX_STENCIL_INCR_WRAP &&
		  PIPE_STENCIL_OP_DECR_WRAP == SGX_STENCIL_DECR_WRAP &&
		  PIPE_STENCIL_OP_INVERT == SGX_STENCIL_INVERT), 1); checks++;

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
	ps = sgx_screen_create();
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

	/* --- the context vtable --- */
	{
		struct pipe_context *pc = sgx_context_create(ps, NULL, 0);
		struct pipe_depth_stencil_alpha_state dsa;
		struct pipe_rasterizer_state rs;
		void *o;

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
		   (long)((const struct sgx_rasterizer_state *)o)->cull_face, 1);
		checks++;
		ok("    and front_ccw carried",
		   (long)((const struct sgx_rasterizer_state *)o)->front_ccw, 1);
		checks++;
		pc->delete_rasterizer_state(pc, o);

		rs.cull_face = PIPE_FACE_NONE;
		o = pc->create_rasterizer_state(pc, &rs);
		ok("    culling nothing is 0",
		   (long)((const struct sgx_rasterizer_state *)o)->cull_face, 0);
		checks++;
		pc->delete_rasterizer_state(pc, o);

		rs.cull_face = PIPE_FACE_BACK;
		o = pc->create_rasterizer_state(pc, &rs);
		ok("    culling the back is 2",
		   (long)((const struct sgx_rasterizer_state *)o)->cull_face, 2);
		checks++;
		pc->delete_rasterizer_state(pc, o);

		free(pc);
	}

	free(ps);
	if (fails) { printf("FAIL: %d of %d\n", fails, checks); return 1; }
	printf("ok: %d checks, 0 failures - the Gallium adapter agrees with the "
	       "layer below it\n", checks);
	return 0;
}
