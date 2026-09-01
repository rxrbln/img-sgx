/* SPDX-License-Identifier: MIT */
/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#include "sgx_state.h"

/* GL-IMPLEMENTATION.md section 3, and the DDK's EURASIA_ISPA_* (sgxdefs.h):
 *   [24:22] depth compare function, GL order NEVER=0 .. ALWAYS=7
 *   [20]    depth WRITE DISABLE - note the inversion against Gallium's
 *           writemask, which is the kind of thing that renders almost right
 *   [11]    2SIDED: a back-face set follows the front one (:1375)
 *   [9]     BPRES: word B follows (:1377)
 *   [8]     CPRES: word C follows (:1378)
 *   [7:0]   stencil reference, SREF (:1380)
 */
static uint32_t isp_depth_word(const struct sgx_dsa_state *dsa)
{
	uint32_t w = 0;

	/* A disabled depth test is ALWAYS with writes off, which is exactly
	 * what the captured frame holds: 0x01d00000. */
	w |= (uint32_t)(dsa->depth_enabled ? (dsa->depth_func & 7)
					   : SGX_FUNC_ALWAYS) << 22;
	if (!dsa->depth_writemask || !dsa->depth_enabled)
		w |= 1u << 20;
	return w;
}

/* One face's reference and, when its word C says anything the hardware's
 * default does not, CPRES - the vendor's rule (validate.c:3887-3890). */
static uint32_t isp_face_word(const struct sgx_dsa_state *dsa, unsigned face,
			      uint32_t depth)
{
	uint32_t w = depth;

	if (!sgx_isp_has_stencil(dsa))
		return w;
	w |= (face ? dsa->stencil_ref_back : dsa->stencil_ref) & 0xff;
	if (sgx_isp_word2(&dsa->stencil[face]) != SGX_ISPC_DEFAULT)
		w |= SGX_ISP_CPRES;
	return w;
}

uint32_t sgx_isp_word0_face(const struct sgx_dsa_state *dsa, unsigned face)
{
	return isp_face_word(dsa, face, isp_depth_word(dsa));
}

uint32_t sgx_isp_word0(const struct sgx_dsa_state *dsa)
{
	return sgx_isp_word0_face(dsa, 0);
}

unsigned sgx_isp_stencil_face(const struct sgx_dsa_state *dsa,
			      const struct sgx_rasterizer_state *r)
{
	if (!dsa->stencil[1].enabled)
		return 0;
	/* The front faces are culled, so only the back set can matter. */
	return (r && r->cull_face == 1) ? 1 : 0;
}

/* The MTE culls by device-space winding and the vendor's GL_BACK under a CCW
 * front face is CULLMODE_CW (validate.c:3541-3545), so the part's clockwise
 * face is GL's back face there. The ISP's two-sided front is that same
 * clockwise face: the vendor hands the front set GL's front stencil only
 * under glFrontFace(GL_CW) (:3739-3757), and inverts the winding again for a
 * y-flipped surface (:3514-3524). */
int sgx_isp_front_is_gl_front(const struct sgx_rasterizer_state *r)
{
	if (!r)
		return 0;
	return ((r->front_ccw ^ r->target_y_flipped) & 1u) == 0;
}

/* The vendor's conversion (validate.c:3590-3601): each of glPolygonOffset's
 * two floats, times an app hint that defaults to 1.0 (misc.c:627-631),
 * truncated to an integer and clamped to the signed five-bit field. The
 * units are the part's own depth steps, not GL's minimum resolvable
 * difference. */
static uint32_t isp_bias_field(float v, unsigned shift)
{
	int i = (int)v;

	if (i < -16)
		i = -16;
	if (i > 15)
		i = 15;
	return ((uint32_t)i & 0x1fu) << shift;
}

uint32_t sgx_isp_word1(const struct sgx_rasterizer_state *r, int hw_transform,
		       unsigned colormask)
{
	uint32_t w = 0;
	unsigned key;

	if (r && r->offset_tri && hw_transform) {
		w |= isp_bias_field(r->offset_units, SGX_ISPB_DBIASUNITS_SHIFT);
		w |= isp_bias_field(r->offset_scale, SGX_ISPB_DBIASFACTOR_SHIFT);
	}
	/* UPASSCTL is the vendor's GLES2_COLORMASK set (state.h:103-106, the
	 * branch without VEC34): red at the top, alpha at the bottom - the
	 * reverse of Mesa's PIPE_MASK_* nibble. */
	key = ((colormask & 0x1u) ? 8u : 0u) | ((colormask & 0x2u) ? 4u : 0u) |
	      ((colormask & 0x4u) ? 2u : 0u) | ((colormask & 0x8u) ? 1u : 0u);
	w |= key << SGX_ISPB_UPASSCTL_SHIFT;
	return w;
}

/* validate.c:3722-3760. One set when the two faces agree, or when a cull
 * leaves only one of them to matter; both, under 2SIDED, when they differ
 * and nothing is culled. The back set carries every word (:2664-2677), so
 * the front set is given B as well rather than leave a B behind an absent
 * one. */
void sgx_isp_sets(const struct sgx_dsa_state *dsa,
		  const struct sgx_rasterizer_state *r, int hw_transform,
		  unsigned colormask, struct sgx_isp_set *ff,
		  struct sgx_isp_set *bf)
{
	uint32_t depth = isp_depth_word(dsa);
	unsigned face = 0, gl_front;
	int two;

	ff->a = depth;
	ff->b = sgx_isp_word1(r, hw_transform, colormask);
	ff->c = SGX_ISPC_DEFAULT;
	bf->a = 0;
	bf->b = ff->b;
	bf->c = SGX_ISPC_DEFAULT;
	if (ff->b != SGX_ISPB_DEFAULT)
		ff->a |= SGX_ISP_BPRES;
	if (!sgx_isp_has_stencil(dsa))
		return;
	two = dsa->stencil[1].enabled &&
	      (sgx_isp_word2(&dsa->stencil[1]) !=
	       sgx_isp_word2(&dsa->stencil[0]) ||
	       dsa->stencil_ref_back != dsa->stencil_ref);
	if (two && r && r->cull_face) {
		face = sgx_isp_stencil_face(dsa, r);
		two = 0;
	}
	if (!two) {
		ff->a = isp_face_word(dsa, face, ff->a);
		ff->c = sgx_isp_word2(&dsa->stencil[face]);
		return;
	}
	gl_front = sgx_isp_front_is_gl_front(r) ? 0u : 1u;
	ff->a |= SGX_ISP_2SIDED | SGX_ISP_BPRES;
	bf->a = ff->a;
	ff->a = isp_face_word(dsa, gl_front, ff->a);
	ff->c = sgx_isp_word2(&dsa->stencil[gl_front]);
	bf->a = isp_face_word(dsa, gl_front ^ 1u, bf->a);
	bf->c = sgx_isp_word2(&dsa->stencil[gl_front ^ 1u]);
}

/* The object type and, for a point or a line, its width. Both live in ISP
 * word A: the type at [18:15] and the width at [31:28] as width - 1.
 *
 * Note this is a different field from the one sgx_context.c calls the object
 * type when it stamps a record read-modify-write - that is the pass type at
 * [27:25], which says how the ISP schedules the object rather than what shape
 * it is. */
uint32_t sgx_isp_objtype(uint32_t word0, unsigned objtype, unsigned width)
{
	word0 = (word0 & ~SGX_ISP_OBJTYPE_MASK) |
		((objtype << SGX_ISP_OBJTYPE_SHIFT) & SGX_ISP_OBJTYPE_MASK);
	if (objtype != SGX_ISP_OBJ_TRI) {
		if (!width)
			width = 1u;
		if (width > SGX_ISP_PLWIDTH_MAX)
			width = SGX_ISP_PLWIDTH_MAX;
		word0 = (word0 & ~SGX_ISP_PLWIDTH_MASK) |
			(((width - 1u) << SGX_ISP_PLWIDTH_SHIFT) &
			 SGX_ISP_PLWIDTH_MASK);
	}
	return word0;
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
 * [18:17] shade model, the DDK's EURASIA_MTE_SHADE_* on this core: 0 GOURAUD,
 * then VERTEX0, VERTEX1, VERTEX2 - flat, taking the colour from the corner
 * named. GL's provoking vertex is the last corner, or the first under
 * glProvokingVertex(GL_FIRST_VERTEX_CONVENTION); the decomposition of strips,
 * fans and quads puts it at the corner this field names. */
uint32_t sgx_raster_word(const struct sgx_rasterizer_state *r)
{
	uint32_t w = 0;

	if (r->cull_face) {
		unsigned back = r->cull_face == 2;
		unsigned v = 1u + ((r->front_ccw ^ back ^ r->target_y_flipped) & 1u);

		w |= v & 3u;
	}
	if (r->flatshade)
		w |= (r->flatshade_first ? 1u : 3u) << 17;
	/* Bit 16 says the vertices arrived already transformed, which on this
	 * driver's ordinary path they did: the draw module transforms on the
	 * CPU and the frame's vertex program is a pass-through. The only
	 * capture of an enabled cull in the tree carries 0x00010001 - cull
	 * value 1 with this bit set - and emitting the group without it
	 * discards every triangle whichever winding was selected.
	 *
	 * It describes the vertices, not the culling, so it belongs to the
	 * group rather than to the cull field: a flat-shaded draw that culls
	 * nothing still emits the group for the shade model, and setting the
	 * bit only alongside a cull face left every such draw with no
	 * geometry at all - glxheads draws one flat-shaded triangle and
	 * nothing but its clear ever reached the screen. A word of zero still
	 * means the group is not emitted. */
	if (w && !r->hw_transform)
		w |= 1u << 16;
	return w;
}

/* Blending, from the factors rather than from a table of named operators.
 *
 * The instruction is a SOP2, and its fields are the ones gl-re/state-model.md
 * reads straight off the captures:
 *
 *   hi  [8:6]   CSEL1, the select multiplying the source
 *       [24]    CMOD1, invert it - giving 1 - x
 *       [5:3]   CSEL2, the select multiplying the destination
 *       [15]    CMOD2, invert that
 *       [21:20] ASEL1 and [10:9] ASEL2 - the *alpha* selects, not the
 *               equations; carried through from the capture
 *   lo  [19:18] the colour equation, [17:16] the alpha equation
 *               0 ADD, 1 SUB, 2 MIN, 3 MAX
 *       0x40000000 instead of 0x10000000 swaps the operand order, which is
 *       what makes REVERSE_SUBTRACT
 *
 * The select enum is SOP2's own - 0 zero, 1 src, 2 dst, 3 src.a, 4 dst.a,
 * 5 asat - and differs from SOPWM/SOP3's, where saturate is 1 and the colour
 * selects sit elsewhere. Writing this against the SOPWM table encoded
 * GL_SRC_COLOR as the destination and GL_DST_COLOR as zero; ONE and
 * ONE_MINUS_SRC_ALPHA are the two codes the two enums agree on, which is
 * exactly why the byte-for-byte check against the captured instruction passed
 * with the table wrong.
 *
 * GL_ONE really is encoded as "zero, inverted", confirmed in both factor
 * positions across the captures.
 */
#define SGX_BLEND_HI_CAPTURED	0x81848a1du
#define SGX_BLEND_LO_NORMAL	0x10000000u
#define SGX_BLEND_LO_REVSUB	0x40000000u

#define SGX_BLEND_CSEL1		(7u << 6)
#define SGX_BLEND_CMOD1		(1u << 24)
#define SGX_BLEND_CSEL2		(7u << 3)
#define SGX_BLEND_CMOD2		(1u << 15)
#define SGX_BLEND_HI_FIELDS	(SGX_BLEND_CSEL1 | SGX_BLEND_CMOD1 | \
				 SGX_BLEND_CSEL2 | SGX_BLEND_CMOD2)
#define SGX_BLEND_ASEL1		(3u << 20)
#define SGX_BLEND_AMOD1		(1u << 11)
#define SGX_BLEND_ASEL2		(3u << 9)
#define SGX_BLEND_AMOD2		(1u << 2)
#define SGX_BLEND_A_FIELDS	(SGX_BLEND_ASEL1 | SGX_BLEND_AMOD1 | \
				 SGX_BLEND_ASEL2 | SGX_BLEND_AMOD2)
#define SGX_BLEND_COP		(3u << 18)
#define SGX_BLEND_AOP		(3u << 16)

/* PIPE_BLENDFACTOR_*, in Mesa's numbering, onto SOP2's select/invert pair. */
static int sgx_blend_factor(unsigned f, unsigned *sel, unsigned *inv)
{
	switch (f) {
	case 0x1:  *sel = 0; *inv = 1; return 0;	/* ONE */
	case 0x2:  *sel = 1; *inv = 0; return 0;	/* SRC_COLOR */
	case 0x3:  *sel = 3; *inv = 0; return 0;	/* SRC_ALPHA */
	case 0x4:  *sel = 4; *inv = 0; return 0;	/* DST_ALPHA */
	case 0x5:  *sel = 2; *inv = 0; return 0;	/* DST_COLOR */
	case 0x6:  *sel = 5; *inv = 0; return 0;	/* SRC_ALPHA_SATURATE */
	case 0x11: *sel = 0; *inv = 0; return 0;	/* ZERO */
	case 0x12: *sel = 1; *inv = 1; return 0;	/* INV_SRC_COLOR */
	case 0x13: *sel = 3; *inv = 1; return 0;	/* INV_SRC_ALPHA */
	case 0x14: *sel = 4; *inv = 1; return 0;	/* INV_DST_ALPHA */
	case 0x15: *sel = 2; *inv = 1; return 0;	/* INV_DST_COLOR */
	default:   return -1;	/* the constant-colour factors take another path */
	}
}

/* The same, onto SOP2's two-bit *alpha* select. Its enum is a shorter one -
 * 0 zero, 1 src.a, 2 dst.a - so a colour factor and its alpha counterpart both
 * land on the alpha of the same operand, which is what the vendor's table
 * does. */
static int sgx_blend_afactor(unsigned f, unsigned *sel, unsigned *inv)
{
	switch (f) {
	case 0x1:  *sel = 0; *inv = 1; return 0;	/* ONE */
	case 0x6:  *sel = 0; *inv = 1; return 0;	/* SRC_ALPHA_SATURATE */
	case 0x2:					/* SRC_COLOR */
	case 0x3:  *sel = 1; *inv = 0; return 0;	/* SRC_ALPHA */
	case 0x4:					/* DST_ALPHA */
	case 0x5:  *sel = 2; *inv = 0; return 0;	/* DST_COLOR */
	case 0x11: *sel = 0; *inv = 0; return 0;	/* ZERO */
	case 0x12:					/* INV_SRC_COLOR */
	case 0x13: *sel = 1; *inv = 1; return 0;	/* INV_SRC_ALPHA */
	case 0x14:					/* INV_DST_ALPHA */
	case 0x15: *sel = 2; *inv = 1; return 0;	/* INV_DST_COLOR */
	default:   return -1;
	}
}

/* Under the bank swap operand 1 is the destination, so a select names the other
 * operand (SRC1<->SRC2); code 5, min(op1.a, 1 - op2.a), has no mirrored form. */
static int sgx_blend_factor_swapped(unsigned f, unsigned *sel, unsigned *inv)
{
	static const unsigned char mirror[5] = { 0, 2, 1, 4, 3 };

	if (sgx_blend_factor(f, sel, inv) || *sel > 4u)
		return -1;
	*sel = mirror[*sel];
	return 0;
}

static int sgx_blend_afactor_swapped(unsigned f, unsigned *sel, unsigned *inv)
{
	static const unsigned char mirror[3] = { 0, 2, 1 };

	if (sgx_blend_afactor(f, sel, inv))
		return -1;
	*sel = mirror[*sel];
	return 0;
}

/* PIPE_BLEND_*, onto the two-bit equation field. REVERSE_SUBTRACT is SUB with
 * the operands swapped, which the low word does. */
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

/* A source factor that scales by what is already in the framebuffer, so the
 * object cannot be removed before the one under it has been shaded. */
static int bf_reads_dst(unsigned f)
{
	return f == SGX_BF_DST_ALPHA || f == SGX_BF_DST_COLOR ||
	       f == SGX_BF_SRC_ALPHA_SAT || f == SGX_BF_INV_DST_ALPHA ||
	       f == SGX_BF_INV_DST_COLOR;
}

int sgx_blend_translucent(unsigned rgb_src, unsigned rgb_dst,
			  unsigned alpha_src, unsigned alpha_dst)
{
	if (rgb_dst != SGX_BF_ZERO || alpha_dst != SGX_BF_ZERO)
		return 1;
	return bf_reads_dst(rgb_src) || bf_reads_dst(alpha_src);
}

int sgx_blend_insn(unsigned rgb_src, unsigned rgb_dst, unsigned alpha_src,
		   unsigned alpha_dst, unsigned rgb_func, unsigned alpha_func,
		   uint32_t *hi, uint32_t *lo)
{
	unsigned s1, i1, s2, i2, cop, aop, a1, ai1, a2, ai2;
	int swap, swap_a;

	if (!hi || !lo)
		return -1;
	if (sgx_blend_op_code(rgb_func, &cop, &swap) ||
	    sgx_blend_op_code(alpha_func, &aop, &swap_a))
		return -1;
	/* One low word carries the swap, so the two equations cannot disagree
	 * about it. Mixed SUB and REVERSE_SUBTRACT needs lo[14], which
	 * reverses the alpha subtraction alone and this does not build. */
	if (swap != swap_a)
		return -1;
	/* One equation of the pair cannot be MIN or MAX while the other is
	 * ADD: the forcing below applies to both factor pairs at once, so
	 * glBlendEquationSeparate(ADD, MAX) silently replaced the colour
	 * factors the caller chose. Refused rather than blended wrongly. */
	if ((cop >= 2) != (aop >= 2))
		return -1;
	/* MIN and MAX force the factors to ONE/ONE whatever glBlendFunc said,
	 * which the captures show the hardware doing regardless. */
	/* Under the swap operand 1 is the destination, so its factor is the
	 * destination's and the selects are mirrored; see the swapped forms. */
	if (cop >= 2 || aop >= 2) {
		s1 = 0; i1 = 1;
		s2 = 0; i2 = 1;
	} else if (swap ? (sgx_blend_factor_swapped(rgb_dst, &s1, &i1) ||
			   sgx_blend_factor_swapped(rgb_src, &s2, &i2))
			: (sgx_blend_factor(rgb_src, &s1, &i1) ||
			   sgx_blend_factor(rgb_dst, &s2, &i2))) {
		return -1;
	}

	/* The alpha factors, which used to be whatever the captured word had.
	 * glBlendFuncSeparate could not reach them at all, and even a plain
	 * glBlendFunc got the capture's pair rather than its own. */
	if (cop >= 2 || aop >= 2) {
		a1 = 0; ai1 = 1;
		a2 = 0; ai2 = 1;
	} else if (swap ? (sgx_blend_afactor_swapped(alpha_dst, &a1, &ai1) ||
			   sgx_blend_afactor_swapped(alpha_src, &a2, &ai2))
			: (sgx_blend_afactor(alpha_src, &a1, &ai1) ||
			   sgx_blend_afactor(alpha_dst, &a2, &ai2))) {
		return -1;
	}
	*lo = (swap ? SGX_BLEND_LO_REVSUB : SGX_BLEND_LO_NORMAL) |
	      ((cop & 3u) << 18) | ((aop & 3u) << 16);
	*hi = (SGX_BLEND_HI_CAPTURED & ~SGX_BLEND_HI_FIELDS &
	       ~SGX_BLEND_A_FIELDS) |
	      ((s1 & 7u) << 6) | (i1 ? SGX_BLEND_CMOD1 : 0u) |
	      ((s2 & 7u) << 3) | (i2 ? SGX_BLEND_CMOD2 : 0u) |
	      ((a1 & 3u) << 20) | (ai1 ? SGX_BLEND_AMOD1 : 0u) |
	      ((a2 & 3u) << 9) | (ai2 ? SGX_BLEND_AMOD2 : 0u);
	return 0;
}

/* Blending with a per-channel write mask - a SOPWM rather than a SOP2.
 *
 * SOP2 has no write mask, so glColorMask of anything but all four channels
 * needs this form. It is a different opcode with its own field layout and its
 * own select enum, which is the trap: writing it against SOP2's positions
 * produces a word that assembles and means something else.
 *
 *   w1[31:27] 0x12, the group      w1[24]    CMOD1
 *   w1[23]    skipinv              w1[21:20] colour equation
 *   w1[18]    end                  w1[15]    CMOD2
 *   w1[14:11] the write mask, R G B A from 14 down to 11
 *   w1[10:9]  alpha equation       w1[8:6]   SEL1
 *   w1[5:3]   SEL2
 *
 * and the selects are 0 zero, 1 asat, 2 s1, 3 s1a, 6 s2, 7 s2a - not SOP2's
 * order. The equations move into the high word too, where SOP2 keeps them in
 * the low one.
 *
 * Checked three ways: the base word matches the vendor's own constant, and
 * every word this builds round-trips through the tree's assembler and
 * disassembler to the instruction intended.
 */
#define SGX_WM_BASE		0x90840001u
#define SGX_WM_CMOD1		(1u << 24)
#define SGX_WM_CMOD2		(1u << 15)
#define SGX_WM_COP		(3u << 20)
#define SGX_WM_AOP		(3u << 9)
#define SGX_WM_SEL1		(7u << 6)
#define SGX_WM_SEL2		(7u << 3)
#define SGX_WM_MASK		(0xfu << 11)

/* SOP2's select code onto SOPWM's, which orders them differently. */
static int sgx_wm_sel(unsigned sop2_sel, unsigned *out)
{
	static const unsigned char map[6] = { 0, 2, 6, 3, 7, 1 };

	if (sop2_sel >= sizeof map / sizeof map[0])
		return -1;
	*out = map[sop2_sel];
	return 0;
}

int sgx_blend_wm_insn(unsigned rgb_src, unsigned rgb_dst, unsigned rgb_func,
		      unsigned alpha_func, unsigned mask,
		      uint32_t *hi, uint32_t *lo)
{
	unsigned s1, i1, s2, i2, cop, aop, w1, w2, nib;
	int swap, swap_a;

	if (!hi || !lo)
		return -1;
	if (sgx_blend_op_code(rgb_func, &cop, &swap) ||
	    sgx_blend_op_code(alpha_func, &aop, &swap_a))
		return -1;
	/* The operand-order swap lives in the low word, which this form does
	 * not otherwise use; refuse rather than emit something that ignores
	 * the caller. */
	if (swap || swap_a)
		return -1;
	if (cop >= 2 || aop >= 2) {
		s1 = 0; i1 = 1;
		s2 = 0; i2 = 1;
	} else if (sgx_blend_factor(rgb_src, &s1, &i1) ||
		   sgx_blend_factor(rgb_dst, &s2, &i2)) {
		return -1;
	}
	if (sgx_wm_sel(s1, &w1) || sgx_wm_sel(s2, &w2))
		return -1;

	/* Mesa's mask is R=1 G=2 B=4 A=8; the hardware's nibble runs the other
	 * way, R at the top. */
	nib = ((mask & 0x1u) ? 8u : 0u) | ((mask & 0x2u) ? 4u : 0u) |
	      ((mask & 0x4u) ? 2u : 0u) | ((mask & 0x8u) ? 1u : 0u);

	*lo = SGX_BLEND_LO_NORMAL;
	*hi = (SGX_WM_BASE & ~(SGX_WM_CMOD1 | SGX_WM_CMOD2 | SGX_WM_COP |
			       SGX_WM_AOP | SGX_WM_SEL1 | SGX_WM_SEL2 |
			       SGX_WM_MASK)) |
	      (nib << 11) | ((w1 & 7u) << 6) | (i1 ? SGX_WM_CMOD1 : 0u) |
	      ((w2 & 7u) << 3) | (i2 ? SGX_WM_CMOD2 : 0u) |
	      ((cop & 3u) << 20) | ((aop & 3u) << 9);
	return 0;
}

/* GL logic ops, as the part does them: a bitwise instruction at the end of the
 * fragment program with the destination register o0 as one operand. Under the
 * read-modify-write object type - the same one blending uses - o0 arrives
 * holding the pixel already in the framebuffer, and what the program leaves
 * there is written back, so "xor o0, colour, o0" is the whole of GL_XOR.
 *
 * The bitwise group is w1[31:27]: 0x0a is AND with w1[3] clear and OR with it
 * set, 0x0b is XOR. w1[11] complements source 2. Operands are the packed
 * 8888 dword, so one 32-bit operation is the per-channel one GL asks for.
 *
 * The words are the vendor's own, read out of psb_dri.so's logic-op emitter
 * (the jump table at .rodata 0x259348, indexed by the op less GL_CLEAR) and
 * checked field by field against USSE_ISA.txt. Two of the sixteen take a
 * second instruction to invert the result.
 *
 * c56 reads all-ones. That is the one part of this not measured: the constant
 * bank's 0.0 and 1.0 groups are established, the 16-bit-plus-rotate immediate
 * form cannot express 0xffffffff, and the vendor uses c56 wherever it needs a
 * NOT - so it can be nothing else. GL_INVERT passing is the proof.
 */
#define SGX_LOP_SRC_NONE	0	/* the op does not read the colour  */
#define SGX_LOP_SRC_1		1	/* source 1, w0[13:7]               */
#define SGX_LOP_SRC_2		2	/* source 2, w0[6:0]                */
#define SGX_LOP_SRC_BOTH	3	/* both, which is how COPY is done  */

static const struct {
	uint32_t hi, lo;	/* w1 and w0, with the colour left out */
	unsigned char where;	/* where the colour register goes      */
	uint32_t hi2, lo2;	/* a second instruction, or zero       */
} sgx_lop[16] = {
	/* PIPE_LOGICOP_CLEAR         xor o0, o0, o0            */
	{ 0x58a00001u, 0x50000000u, SGX_LOP_SRC_NONE, 0, 0 },
	/* NOR                        or o0, s, o0 ; xor o0, c56, o0 */
	{ 0x50a00009u, 0x10000000u, SGX_LOP_SRC_1,
	  0x58a20001u, 0x50001c00u },
	/* AND_INVERTED               and o0, o0, ~s            */
	{ 0x50a00801u, 0x40000000u, SGX_LOP_SRC_2, 0, 0 },
	/* COPY_INVERTED              xor o0, c56, s            */
	{ 0x58a20001u, 0x40001c00u, SGX_LOP_SRC_2, 0, 0 },
	/* AND_REVERSE                and o0, s, ~o0            */
	{ 0x50a00801u, 0x10000000u, SGX_LOP_SRC_1, 0, 0 },
	/* INVERT                     xor o0, c56, o0           */
	{ 0x58a20001u, 0x50001c00u, SGX_LOP_SRC_NONE, 0, 0 },
	/* XOR                        xor o0, s, o0             */
	{ 0x58a00001u, 0x10000000u, SGX_LOP_SRC_1, 0, 0 },
	/* NAND                       and o0, s, o0 ; xor o0, c56, o0 */
	{ 0x50a00001u, 0x10000000u, SGX_LOP_SRC_1,
	  0x58a20001u, 0x50001c00u },
	/* AND                        and o0, s, o0             */
	{ 0x50a00001u, 0x10000000u, SGX_LOP_SRC_1, 0, 0 },
	/* EQUIV                      xor o0, s, ~o0            */
	{ 0x58a00801u, 0x10000000u, SGX_LOP_SRC_1, 0, 0 },
	/* NOOP                       or o0, o0, o0             */
	{ 0x50a00009u, 0x50000000u, SGX_LOP_SRC_NONE, 0, 0 },
	/* OR_INVERTED                or o0, o0, ~s             */
	{ 0x50a00809u, 0x40000000u, SGX_LOP_SRC_2, 0, 0 },
	/* COPY                       or o0, s, s               */
	{ 0x50a00009u, 0x00000000u, SGX_LOP_SRC_BOTH, 0, 0 },
	/* OR_REVERSE                 or o0, s, ~o0             */
	{ 0x50a00809u, 0x10000000u, SGX_LOP_SRC_1, 0, 0 },
	/* OR                         or o0, s, o0              */
	{ 0x50a00009u, 0x10000000u, SGX_LOP_SRC_1, 0, 0 },
	/* SET                        xor o0, o0, ~o0           */
	{ 0x58a00801u, 0x50000000u, SGX_LOP_SRC_NONE, 0, 0 },
};

int sgx_logicop_insn(unsigned func, unsigned reg, uint64_t *out, unsigned *n)
{
	uint32_t lo;

	if (func >= 16 || !out || !n || reg > 0x7fu)
		return -1;
	lo = sgx_lop[func].lo;
	if (sgx_lop[func].where & SGX_LOP_SRC_1)
		lo |= (reg & 0x7fu) << 7;
	if (sgx_lop[func].where & SGX_LOP_SRC_2)
		lo |= reg & 0x7fu;
	out[0] = ((uint64_t)sgx_lop[func].hi << 32) | lo;
	*n = 1;
	if (sgx_lop[func].hi2) {
		out[1] = ((uint64_t)sgx_lop[func].hi2 << 32) |
			 sgx_lop[func].lo2;
		*n = 2;
	}
	/* The vendor's words carry no .end - its emitter appends a terminator
	 * of its own afterwards. These replace the move that ended the
	 * program, so the last of them has to end it, or the USSE runs on
	 * into whatever follows and the pixel is never written. */
	out[*n - 1] |= (uint64_t)(1u << 18) << 32;
	return 0;
}
