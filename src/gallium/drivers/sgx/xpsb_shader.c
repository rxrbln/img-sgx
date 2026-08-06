/* Open replacement for Xpsb.so - composite pixel shader generation.
 *
 * Transcribed from XpsbCompositeShader at 0xa660 and the two tables it
 * indexes, at .rodata 0xd700 (per-op precompiled program, all zero in this
 * build) and 0xd740 (per-op offset into the blend-word blob at 0xd0e0).
 *
 * A Render composite is two USSE SOP2 instructions:
 *
 *   sop2      i0, <src>, <mask>, s2a, zero, add + asop2 s2a, zero, add
 *   sop2.end  o0, i0, o0, <cs>, <cd>, add + asop2 <as>, <ad>, add
 *
 * The first modulates the source by the mask alpha into internal register
 * i0; the second applies the Porter-Duff factor pair for the operator. Both
 * were checked against tools/isa-usse, which reproduces every word.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include "xpsb_shader.h"

/* The per-operator blend instruction, from the blob at .rodata 0xd0e0 offset
 * 0x30 upwards. Disassembled, these are exactly the Porter-Duff factor pairs
 * the Render specification calls for:
 *
 *   Clear         mov o0, #0
 *   Src           src*1        + dst*0
 *   Dst           src*0        + dst*1
 *   Over          src*1        + dst*(1-Sa)
 *   OverReverse   src*(1-Da)   + dst*1
 *   In            src*Da       + dst*0
 *   InReverse     src*0        + dst*Sa
 *   Out           src*(1-Da)   + dst*0
 *   OutReverse    src*0        + dst*(1-Sa)
 *   Atop          src*Da       + dst*(1-Sa)
 *   AtopReverse   src*(1-Da)   + dst*Sa
 *   Xor           src*(1-Da)   + dst*(1-Sa)
 *   Add           src*1        + dst*1
 *   Saturate      src*asat     + dst*1
 *
 * s1a is the source alpha and s2a the destination alpha, because the blend
 * instruction's sources are (i0, o0) in that order.
 */
static const struct { uint32_t lo, hi; } op_blend[XPSB_NUM_OPS] = {
	{ 0x00000000, 0xfca40001 },	/* Clear       */
	{ 0xd0000000, 0x81860801 },	/* Src         */
	{ 0xd0000000, 0x80868005 },	/* Dst         */
	{ 0xd0000000, 0x81868a1d },	/* Over        */
	{ 0xd0000000, 0x81a68905 },	/* OverReverse */
	{ 0xd0000000, 0x80a60101 },	/* In          */
	{ 0xd0000000, 0x80860219 },	/* InReverse   */
	{ 0xd0000000, 0x81a60901 },	/* Out         */
	{ 0xd0000000, 0x8086821d },	/* OutReverse  */
	{ 0xd0000000, 0x80a6831d },	/* Atop        */
	{ 0xd0000000, 0x81a60b19 },	/* AtopReverse */
	{ 0xd0000000, 0x81a68b1d },	/* Xor         */
	{ 0xd0000000, 0x81868805 },	/* Add         */
	{ 0xd0000000, 0x80868945 },	/* Saturate    */
};

/* PictOpClear and PictOpSrc do not read the destination. */
const uint8_t xpsb_opaque_ops[XPSB_NUM_OPS] = { 1, 1 };

int xpsb_composite_shader(int op, const struct xpsb_shader_flags *f,
			  uint32_t *out)
{
	uint32_t w0, w1;

	if (op < 0 || op >= XPSB_NUM_OPS)
		return -1;

	if (f->src_is_a8) {
		/* An a8 source contributes alpha only: i0.rgb is forced to
		 * zero and only the alpha half of the pair does any work. */
		w0 = f->scalar_mask ? 0xb0000000u : 0xa0000001u;
		w1 = 0x80e80003u;
	} else {
		w0 = 0xa0000001u;
		w1 = f->src_no_alpha ? 0x80c80107u : 0x80e80103u;
		if (f->scalar_mask)
			w0 = (w0 & 0x0ffffff0u) | 0xb0000000u;
		else if (f->scalar_src)
			w0 = (w0 & 0x0ffffff0u) | 0xe0000000u;
	}

	/* PictOpSrc needs no destination read, so the modulate writes the
	 * output register and ends the program; the blend below is then dead
	 * but is still emitted, and computes the same value. */
	if (op == XPSB_OP_SRC)
		w1 = ((w1 & 0xffbbffffu) | 0x40000u) & 0xfff7fffdu;
	/* PictOpSaturate is the one operator whose factor is a clamp rather
	 * than a product, so the modulate becomes the write-masked form with
	 * a min combiner. */
	else if (op == XPSB_OP_SATURATE)
		w1 = (w1 & 0xeffffeffu) | 0x10000000u;

	out[0] = w0;
	out[1] = w1;
	out[2] = op_blend[op].lo;
	out[3] = op_blend[op].hi;
	return 0;
}
