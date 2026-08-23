/* SPDX-License-Identifier: MIT */
/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#include "sgx_state.h"

/* GL-IMPLEMENTATION.md section 3:
 *   [24:22] depth compare function, GL order NEVER=0 .. ALWAYS=7
 *   [20]    depth WRITE DISABLE - note the inversion against Gallium's
 *           writemask, which is the kind of thing that renders almost right
 *   [8]     stencil test enable
 *   [7:0]   stencil reference
 */
uint32_t sgx_isp_word0(const struct sgx_dsa_state *dsa)
{
	uint32_t w = 0;

	/* A disabled depth test is ALWAYS with writes off, which is exactly
	 * what the captured frame holds: 0x01d00000. */
	w |= (uint32_t)(dsa->depth_enabled ? (dsa->depth_func & 7)
					   : SGX_FUNC_ALWAYS) << 22;
	if (!dsa->depth_writemask || !dsa->depth_enabled)
		w |= 1u << 20;
	if (sgx_isp_has_stencil(dsa)) {
		w |= 1u << 8;
		w |= dsa->stencil_ref & 0xff;
	}
	/* Two-sided stencil means a second ISP set follows. */
	if (dsa->stencil[1].enabled)
		w |= 1u << 11;
	return w;
}

int sgx_isp_has_stencil(const struct sgx_dsa_state *dsa)
{
	return dsa->stencil[0].enabled || dsa->stencil[1].enabled;
}

/* The hardware's stencil ops are ordered
 *   0 KEEP 1 ZERO 2 REPLACE 3 INCR 4 DECR 5 INVERT 6 INCR_WRAP 7 DECR_WRAP
 * and Gallium's are
 *   0 KEEP 1 ZERO 2 REPLACE 3 INCR 4 DECR 5 INCR_WRAP 6 DECR_WRAP 7 INVERT
 * so the last three differ. A wrong mapping here still renders - it just
 * renders the wrong stencil - which is why it is a table rather than a cast.
 */
static uint32_t hw_op(unsigned gallium_op)
{
	static const uint8_t map[8] = { 0, 1, 2, 3, 4, 6, 7, 5 };

	return map[gallium_op & 7];
}

/* [27:25] stencil compare func, [24:22] sfail, [21:19] zfail, [18:16] zpass,
 * [15:8] compare mask, [7:0] write mask. */
uint32_t sgx_isp_word2(const struct sgx_stencil_face *f)
{
	return ((uint32_t)(f->func & 7) << 25) |
	       (hw_op(f->fail_op)  << 22) |
	       (hw_op(f->zfail_op) << 19) |
	       (hw_op(f->zpass_op) << 16) |
	       ((uint32_t)(f->valuemask & 0xff) << 8) |
	       (uint32_t)(f->writemask & 0xff);
}

/* [1:0] cull: 0 none, otherwise 1 + (winding XOR face XOR flipped) - the
 * hardware discards by device-space signed area, so which value culls which
 * face depends on the winding and on whether the target is y-flipped. Getting
 * this from three booleans rather than a lookup is why it is written out.
 * [18:17] shade model: 0 smooth, 3 flat. */
uint32_t sgx_raster_word(const struct sgx_rasterizer_state *r)
{
	uint32_t w = 0;

	if (r->cull_face) {
		unsigned back = r->cull_face == 2;
		unsigned v = 1u + ((r->front_ccw ^ back ^ r->target_y_flipped) & 1u);

		w |= v & 3u;
	}
	if (r->flatshade)
		w |= 3u << 17;
	return w;
}
