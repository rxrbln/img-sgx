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
		/* Bit 16 says the vertices arrived already transformed, which
		 * on this driver's ordinary path they did: the draw module
		 * transforms on the CPU and the frame's vertex program is a
		 * pass-through. The only capture of an enabled cull in the
		 * tree carries 0x00010001 - cull value 1 with this bit set -
		 * and emitting the value without it culled every triangle
		 * whichever winding was selected. gl-re/state-model.md has it
		 * as a separate flag rather than part of the shade model. It
		 * sits inside this branch so that no culling still means a
		 * word of zero, which is what decides whether the group is
		 * emitted at all. */
		if (!r->hw_transform)
			w |= 1u << 16;
	}
	if (r->flatshade)
		w |= 3u << 17;
	return w;
}

/* Blending, from the factors rather than from a table of named operators.
 *
 * GL-IMPLEMENTATION.md, "Blending - decoded", records the whole encoding:
 *
 *   lo  0x10000000 normally, 0x40000000 for FUNC_REVERSE_SUBTRACT, which is
 *       an operand-order swap rather than a fifth opcode
 *   hi  [8:6]   factor-1 select, multiplying operand 1 (the source)
 *       [24]    factor-1 invert, giving 1 - x
 *       [5:3]   factor-2 select, multiplying operand 2 (the destination)
 *       [15]    factor-2 invert
 *       [21:20] colour op: 0 ADD, 1 SUB, 2 MIN, 3 MAX
 *       [10:9]  alpha op, same encoding
 *
 * The select is three bits: bit 2 picks the operand register, bits [1:0] are
 * 00 zero, 01 alpha-saturate, 10 colour, 11 alpha. GL_ONE really is encoded as
 * "zero, inverted", confirmed in both factor positions across the captures.
 *
 * The base word is the captured premultiplied-over instruction with every
 * field this builds cleared, so anything the capture carried that is not one
 * of these fields is preserved rather than guessed at.
 */
#define SGX_BLEND_HI_CAPTURED	0x81848a1du
#define SGX_BLEND_LO_NORMAL	0x10000000u
#define SGX_BLEND_LO_REVSUB	0x40000000u

#define SGX_BLEND_F1_SEL	(7u << 6)
#define SGX_BLEND_F1_INV	(1u << 24)
#define SGX_BLEND_F2_SEL	(7u << 3)
#define SGX_BLEND_F2_INV	(1u << 15)
#define SGX_BLEND_COP		(3u << 20)
#define SGX_BLEND_AOP		(3u << 9)
/* [10:9], the alpha op, is deliberately not in this set. The one instruction
 * this project has run on hardware carries 01 there for an ADD/ADD blend, so
 * whatever that field selects is not simply the alpha equation - and no
 * capture varies it. It is carried through from the capture rather than
 * computed, so the premultiplied-over case reproduces byte for byte. */
#define SGX_BLEND_FIELDS	(SGX_BLEND_F1_SEL | SGX_BLEND_F1_INV | \
				 SGX_BLEND_F2_SEL | SGX_BLEND_F2_INV | \
				 SGX_BLEND_COP)

/* PIPE_BLENDFACTOR_*, in Mesa's numbering, onto the select/invert pair. */
static int sgx_blend_factor(unsigned f, unsigned *sel, unsigned *inv)
{
	switch (f) {
	case 0x1:  *sel = 0; *inv = 1; return 0;	/* ONE */
	case 0x2:  *sel = 2; *inv = 0; return 0;	/* SRC_COLOR */
	case 0x3:  *sel = 3; *inv = 0; return 0;	/* SRC_ALPHA */
	case 0x4:  *sel = 7; *inv = 0; return 0;	/* DST_ALPHA */
	case 0x5:  *sel = 6; *inv = 0; return 0;	/* DST_COLOR */
	case 0x6:  *sel = 1; *inv = 0; return 0;	/* SRC_ALPHA_SATURATE */
	case 0x11: *sel = 0; *inv = 0; return 0;	/* ZERO */
	case 0x12: *sel = 2; *inv = 1; return 0;	/* INV_SRC_COLOR */
	case 0x13: *sel = 3; *inv = 1; return 0;	/* INV_SRC_ALPHA */
	case 0x14: *sel = 7; *inv = 1; return 0;	/* INV_DST_ALPHA */
	case 0x15: *sel = 6; *inv = 1; return 0;	/* INV_DST_COLOR */
	default:   return -1;	/* the constant-colour factors take another path */
	}
}

/* PIPE_BLEND_*, onto the two-bit op field. REVERSE_SUBTRACT is SUB with the
 * operands swapped, which the low word does. */
static int sgx_blend_op_code(unsigned func, unsigned *op, int *swap)
{
	*swap = 0;
	switch (func) {
	case 0: *op = 0; return 0;			/* ADD */
	case 1: *op = 1; return 0;			/* SUBTRACT */
	case 2: *op = 1; *swap = 1; return 0;		/* REVERSE_SUBTRACT */
	case 3: *op = 2; return 0;			/* MIN */
	case 4: *op = 3; return 0;			/* MAX */
	default: return -1;
	}
}

int sgx_blend_insn(unsigned rgb_src, unsigned rgb_dst, unsigned rgb_func,
		   unsigned alpha_func, uint32_t *hi, uint32_t *lo)
{
	unsigned s1, i1, s2, i2, cop, aop;
	int swap, swap_a;

	if (!hi || !lo)
		return -1;
	if (sgx_blend_op_code(rgb_func, &cop, &swap) ||
	    sgx_blend_op_code(alpha_func, &aop, &swap_a))
		return -1;
	/* One low word carries the swap, so the two equations cannot disagree
	 * about it. Mixed SUB and REVERSE_SUBTRACT needs SOP2's separate alpha
	 * path, which this does not build. */
	if (swap != swap_a)
		return -1;
	/* MIN and MAX force the factors to ONE/ONE whatever glBlendFunc said,
	 * which the captures show the hardware doing regardless. */
	if (cop >= 2 || aop >= 2) {
		s1 = 0; i1 = 1;
		s2 = 0; i2 = 1;
	} else if (sgx_blend_factor(rgb_src, &s1, &i1) ||
		   sgx_blend_factor(rgb_dst, &s2, &i2)) {
		return -1;
	}

	*lo = swap ? SGX_BLEND_LO_REVSUB : SGX_BLEND_LO_NORMAL;
	*hi = (SGX_BLEND_HI_CAPTURED & ~SGX_BLEND_FIELDS) |
	      ((s1 & 7u) << 6) | (i1 ? SGX_BLEND_F1_INV : 0u) |
	      ((s2 & 7u) << 3) | (i2 ? SGX_BLEND_F2_INV : 0u) |
	      ((cop & 3u) << 20);
	(void)aop;
	return 0;
}
