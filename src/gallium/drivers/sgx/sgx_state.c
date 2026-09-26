/* SPDX-License-Identifier: MIT */
/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#include "sgx_state.h"
#include <errno.h>
#include <string.h>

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

int sgx_isp_set_vistest(struct sgx_isp_set *ff, struct sgx_isp_set *bf, int reg)
{
	if (reg < 0)
		return 0;
	if (!ff || (unsigned)reg >= SGX_ISP_VISTEST_REGS)
		return -EINVAL;
	ff->b = (ff->b & ~SGX_ISPB_VISREG_MASK) | SGX_ISPB_VISTEST |
		(unsigned)reg;
	ff->a |= SGX_ISP_BPRES;
	if (bf && (ff->a & SGX_ISP_2SIDED)) {
		bf->b = (bf->b & ~SGX_ISPB_VISREG_MASK) | SGX_ISPB_VISTEST |
			(unsigned)reg;
		bf->a |= SGX_ISP_BPRES;
	}
	return 0;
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
		w |= (r->flatshade_first ? 1u : 3u) << SGX_MTE_SHADE_SHIFT;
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

/* 1 + the corner a flat value comes from, or 0 when the draw is gouraud. The
 * MTE names it here, the iterator's DOUTI FLATSHADE field and the vertex data
 * master's index list word each name it in their own encoding, and the vendor
 * writes all three from the one shade model (opengles1/usegles.c:2240-2252,
 * validate.c:4476-4482, validate.c:5013-5025). */
unsigned sgx_raster_flat_corner(uint32_t raster_word)
{
	return (raster_word & SGX_MTE_SHADE_MASK) >> SGX_MTE_SHADE_SHIFT;
}

/* Blending, from the factors rather than from a table of named operators.
 *
 * The equation lives in the fragment program: the vendor appends one of
 * three integer sum-of-products instructions to it, and which one depends on
 * what the factors need (GL-IMPLEMENTATION.md "Blending", opengles2/use.c
 * CreateFBBlendUSECode). Every field below is the DDK's:
 *
 *   SOP2  (op 0x10, sgxdefs.h:5648-5745)  two operands, separate colour and
 *         alpha selects: hi [8:6] CSEL1, [24] CMOD1, [5:3] CSEL2, [15] CMOD2,
 *         [21:20] ASEL1, [11] AMOD1, [10:9] ASEL2, [2] AMOD2; lo [19:18] COP,
 *         [17:16] AOP (0 ADD 1 SUB 2 MIN 3 MAX), [14] ADSTMOD - negate the
 *         alpha result, which is how SUB and REVERSE_SUBTRACT mix.
 *         CSEL: 0 zero 1 src1 2 src2 3 src1.a 4 src2.a 5 min(src1.a,1-src2.a).
 *         ASEL: 0 zero 1 src1.a 2 src2.a.
 *   SOPWM (op 0x12, :5751-5822) one select pair for all four channels and a
 *         write mask hi [14:11] (R 8, G 4, B 2, A 1); hi [21:20] COP, [10:9]
 *         AOP, [8:6] SEL1, [5:3] SEL2, [24]/[15] the complements.
 *         SEL: 0 zero 1 asat 2 src1 3 src1.a 6 src2 7 src2.a.
 *   SOP3  (op 0x11, :5828-5909) a third operand, src0 in lo [20:14] with its
 *         bank in hi [2]: CSEL adds 4 src0 and 5 src0.a; alpha is hi [13:12]
 *         ASEL1 (0 zero 1 src0.a 2 src1.a 3 src2.a) with [14] AMOD1, and the
 *         alpha destination factor is CSEL2's alpha lane. COP has ADD and SUB
 *         only; hi [11] (DESTMOD) selects the ARSOP co-issue, which BRN
 *         25060 breaks on this core with a complemented CSEL2, so it stays
 *         clear. The captured single-instruction constant-colour path is
 *         "mov rC, sa1 ; sop3 o0, rC, rN, o0" (work/blendfb/).
 *
 * REVERSE_SUBTRACT is SUB with the operand banks swapped (lo [31:30] and
 * [29:28]) and every select re-expressed against the swapped registers - the
 * vendor's EncodeTwoSourceBlend() and its aui32SOP2FlipSel. GL_ONE is "zero,
 * complemented" in every form.
 *
 * The register names are patched here, not by the caller: the source colour
 * is `src` (a temporary), the destination is o0 - readable as a source under
 * the read-modify-write object type - and the constant, when a factor needs
 * it, is loaded into a temporary with LIMM first (sgxdefs.h:7437-7447), the
 * way the vendor stages it from the secondary attribute bank.
 */
#define SGX_USE1_SKIPINV	(1u << 23)
#define SGX_USE1_END		(1u << 18)
#define SGX_USE1_OP(op)		((uint32_t)(op) << 27)
#define SGX_USE0_DST(r)		(((uint32_t)(r) & 0x7fu) << 21)
#define SGX_USE0_SRC0(r)	(((uint32_t)(r) & 0x7fu) << 14)
#define SGX_USE0_SRC1(r)	(((uint32_t)(r) & 0x7fu) << 7)
#define SGX_USE0_SRC2(r)	((uint32_t)(r) & 0x7fu)
#define SGX_USE0_S1BANK(b)	((uint32_t)(b) << 30)
#define SGX_USE0_S2BANK(b)	((uint32_t)(b) << 28)
#define SGX_BANK_TEMP		0u
#define SGX_BANK_OUTPUT		1u

/* The captured SOP2 - over, premultiplied - and the swap it keys on. */
#define SGX_BLEND_LO_NORMAL	0x10000000u
#define SGX_BLEND_LO_REVSUB	0x40000000u

/* A blend factor, taken apart: what it reads, which channel, complemented. */
enum sgx_bf_kind { SGX_BK_ZERO, SGX_BK_SRC, SGX_BK_DST, SGX_BK_CONST,
		   SGX_BK_ASAT, SGX_BK_SRC1 };

struct sgx_bf {
	unsigned char kind, alpha, inv;
};

/* PIPE_BLENDFACTOR_*: bit 4 is the complement, [3:0] the operand; ONE is
 * zero complemented. SRC1_* is the fragment program's second colour, which
 * reaches the blend in SOP3's src0 - the same slot the blend constant uses,
 * so a state that wants both is refused rather than mis-encoded. */
static int bf_decode(unsigned f, struct sgx_bf *b)
{
	b->inv = (f & 0x10u) != 0;
	b->alpha = 0;
	switch (f & 0xfu) {
	case 0x1: b->kind = SGX_BK_ZERO; b->inv = !b->inv; return 0;
	case 0x2: b->kind = SGX_BK_SRC; return 0;
	case 0x3: b->kind = SGX_BK_SRC; b->alpha = 1; return 0;
	case 0x4: b->kind = SGX_BK_DST; b->alpha = 1; return 0;
	case 0x5: b->kind = SGX_BK_DST; return 0;
	case 0x6: b->kind = SGX_BK_ASAT; return b->inv ? -1 : 0;
	case 0x7: b->kind = SGX_BK_CONST; return 0;
	case 0x8: b->kind = SGX_BK_CONST; b->alpha = 1; return 0;
	case 0x9: b->kind = SGX_BK_SRC1; return 0;
	case 0xa: b->kind = SGX_BK_SRC1; b->alpha = 1; return 0;
	default:  return -1;
	}
}

/* The ISP's translucent pass type: any factor that reads the destination.
 * A write mask or a logic op does not make an object translucent, and neither
 * does a dual-source factor - the second colour is the program's own. */
int sgx_blend_translucent(unsigned rgb_src, unsigned rgb_dst,
			  unsigned alpha_src, unsigned alpha_dst)
{
	struct sgx_bf s, a;

	if (rgb_dst != SGX_BF_ZERO || alpha_dst != SGX_BF_ZERO)
		return 1;
	/* A source factor that reads the destination, or its alpha. */
	return (!bf_decode(rgb_src, &s) &&
		(s.kind == SGX_BK_DST || s.kind == SGX_BK_ASAT)) ||
	       (!bf_decode(alpha_src, &a) &&
		(a.kind == SGX_BK_DST || a.kind == SGX_BK_ASAT));
}

static const struct sgx_bf bf_one = { SGX_BK_ZERO, 0, 1 };

/* What the factor contributes to the alpha channel: a colour select's alpha
 * lane is that operand's alpha, and saturate's is one (GL, and the vendor's
 * ASEL table). */
static struct sgx_bf bf_lane(struct sgx_bf b)
{
	if (b.kind == SGX_BK_ASAT)
		return bf_one;
	if (b.kind != SGX_BK_ZERO)
		b.alpha = 1;
	return b;
}

static int bf_same(struct sgx_bf a, struct sgx_bf b)
{
	return a.kind == b.kind && a.alpha == b.alpha && a.inv == b.inv;
}

static int bf_is_one(struct sgx_bf b)
{
	return b.kind == SGX_BK_ZERO && b.inv;
}

/* A select code for a factor whose referent sits in operand `slot` (0, 1 or
 * 2). SOP2's enum differs from the one SOPWM and SOP3 share. */
static int sel_sop2(struct sgx_bf b, unsigned slot, unsigned *sel)
{
	switch (b.kind) {
	case SGX_BK_ZERO: *sel = 0; return 0;
	case SGX_BK_ASAT: *sel = 5; return slot == 1 ? 0 : -1;
	case SGX_BK_SRC:
	case SGX_BK_DST:  *sel = (b.alpha ? 2u : 0u) + slot;
			  return slot == 1 || slot == 2 ? 0 : -1;
	/* SGX_BK_CONST and SGX_BK_SRC1 both live in src0, which this
	 * instruction does not have. */
	default:	  return -1;
	}
}

static int asel_sop2(struct sgx_bf b, unsigned slot, unsigned *sel)
{
	b = bf_lane(b);
	if (b.kind == SGX_BK_ZERO) {
		*sel = 0;
		return 0;
	}
	if ((b.kind != SGX_BK_SRC && b.kind != SGX_BK_DST) ||
	    (slot != 1 && slot != 2))
		return -1;		/* src0's factors, again */
	*sel = slot;
	return 0;
}

static int sel_sop3(struct sgx_bf b, unsigned slot, unsigned *sel)
{
	static const unsigned char base[3] = { 4, 2, 6 };

	switch (b.kind) {
	case SGX_BK_ZERO: *sel = 0; return 0;
	case SGX_BK_ASAT: *sel = 1; return slot == 1 ? 0 : -1;
	default:
		if (slot > 2)
			return -1;
		*sel = base[slot] + (b.alpha ? 1u : 0u);
		return 0;
	}
}

static int asel_sop3(struct sgx_bf b, unsigned slot, unsigned *sel)
{
	b = bf_lane(b);
	if (b.kind == SGX_BK_ZERO) {
		*sel = 0;
		return 0;
	}
	if (slot > 2)
		return -1;
	*sel = slot + 1u;
	return 0;
}

/* One sum-of-products instruction, before encoding. Selects are in the
 * form's own enum; sel/mod 1 multiply operand 1, sel/mod 2 operand 2. */
struct sgx_sop {
	unsigned dbank, dst;
	unsigned s1bank, s1, s2bank, s2, s0;	/* s0 is always a temporary */
	unsigned csel1, cmod1, csel2, cmod2;
	unsigned asel1, amod1, asel2, amod2;
	unsigned cop, aop, aneg;
	unsigned mask;				/* SOPWM: R 8 G 4 B 2 A 1 */
};

static uint32_t sop_lo(const struct sgx_sop *s)
{
	return SGX_USE0_S1BANK(s->s1bank) | SGX_USE0_S2BANK(s->s2bank) |
	       SGX_USE0_DST(s->dst) | SGX_USE0_SRC1(s->s1) |
	       SGX_USE0_SRC2(s->s2);
}

static uint64_t enc_sop2(const struct sgx_sop *s)
{
	uint32_t hi = SGX_USE1_OP(0x10) | SGX_USE1_SKIPINV | (s->dbank & 3u) |
		      ((s->csel1 & 7u) << 6) | (s->cmod1 ? 1u << 24 : 0u) |
		      ((s->csel2 & 7u) << 3) | (s->cmod2 ? 1u << 15 : 0u) |
		      ((s->asel1 & 3u) << 20) | (s->amod1 ? 1u << 11 : 0u) |
		      ((s->asel2 & 3u) << 9) | (s->amod2 ? 1u << 2 : 0u);
	uint32_t lo = sop_lo(s) | ((s->cop & 3u) << 18) |
		      ((s->aop & 3u) << 16) | (s->aneg ? 1u << 14 : 0u);

	return ((uint64_t)hi << 32) | lo;
}

static uint64_t enc_sopwm(const struct sgx_sop *s)
{
	uint32_t hi = SGX_USE1_OP(0x12) | SGX_USE1_SKIPINV | (s->dbank & 3u) |
		      ((s->cop & 3u) << 20) | ((s->aop & 3u) << 9) |
		      ((s->mask & 0xfu) << 11) |
		      ((s->csel1 & 7u) << 6) | (s->cmod1 ? 1u << 24 : 0u) |
		      ((s->csel2 & 7u) << 3) | (s->cmod2 ? 1u << 15 : 0u);

	return ((uint64_t)hi << 32) | sop_lo(s);
}

static uint64_t enc_sop3(const struct sgx_sop *s)
{
	uint32_t hi = SGX_USE1_OP(0x11) | SGX_USE1_SKIPINV | (s->dbank & 3u) |
		      ((s->cop & 3u) << 20) | ((s->aop & 3u) << 9) |
		      ((s->csel1 & 7u) << 6) | (s->cmod1 ? 1u << 24 : 0u) |
		      ((s->csel2 & 7u) << 3) | (s->cmod2 ? 1u << 15 : 0u) |
		      ((s->asel1 & 3u) << 12) | (s->amod1 ? 1u << 14 : 0u);

	return ((uint64_t)hi << 32) | (sop_lo(s) | SGX_USE0_SRC0(s->s0));
}

/* limm rN, #imm: op 0x1f, OTHER (2) at [21:20], LIMM (4) at [26:24]; the
 * immediate is lo [20:0], hi [8:4] and hi [17:12]. */
static uint64_t enc_limm(unsigned reg, uint32_t imm)
{
	uint32_t hi = SGX_USE1_OP(0x1f) | (4u << 24) | (2u << 20) |
		      SGX_USE1_SKIPINV | (((imm >> 21) & 0x1fu) << 4) |
		      (((imm >> 26) & 0x3fu) << 12);

	return ((uint64_t)hi << 32) | SGX_USE0_DST(reg) | (imm & 0x1fffffu);
}

/* PIPE_BLEND_*: the two-bit op and whether the operands are reversed. */
static int blend_op(unsigned func, unsigned *op, unsigned *rev)
{
	*rev = 0;
	switch (func) {
	case 0: *op = 0; return 0;		/* ADD */
	case 1: *op = 1; return 0;		/* SUBTRACT */
	case 2: *op = 1; *rev = 1; return 0;	/* REVERSE_SUBTRACT */
	case 3: *op = 2; return 0;		/* MIN */
	case 4: *op = 3; return 0;		/* MAX */
	default: return -1;
	}
}

/* Where a factor's referent is, given which operand holds the source. */
static unsigned bf_slot(struct sgx_bf b, unsigned src_slot)
{
	switch (b.kind) {
	case SGX_BK_SRC:
	case SGX_BK_ASAT: return src_slot;
	case SGX_BK_DST:  return 3u - src_slot;
	default:	  return 0;		/* the constant, SOP3's src0 */
	}
}

/* Mesa's mask (R 1, G 2, B 4, A 8) onto the SOPWM nibble, which runs the
 * other way (EURASIA_USE1_SOP2WM_WRITEMASK_R is 8, _A is 1). */
static unsigned wm_nibble(unsigned mask)
{
	return ((mask & 1u) ? 8u : 0u) | ((mask & 2u) ? 4u : 0u) |
	       ((mask & 4u) ? 2u : 0u) | ((mask & 8u) ? 1u : 0u);
}

/* The list being built. */
struct sgx_bl {
	uint64_t *out;
	unsigned n, cap;
	int err;
};

static void bl_put(struct sgx_bl *l, uint64_t insn)
{
	if (l->n >= l->cap) {
		l->err = -ENOSPC;
		return;
	}
	l->out[l->n++] = insn;
}

/* The equation itself: op1 * f1 op op2 * f2 into dst, as one SOP2, or as
 * two SOPWMs (RGB, then A) when `split` asks for each channel group to carry
 * its own equation and swap. A constant factor cannot reach here. */
static int bl_equation(struct sgx_bl *l, struct sgx_bf fs, struct sgx_bf fd,
		       struct sgx_bf as, struct sgx_bf ad,
		       unsigned cop, unsigned crev, unsigned aop, unsigned arev,
		       unsigned op1bank, unsigned op1, unsigned op2bank,
		       unsigned op2, unsigned dbank, unsigned dst, int split)
{
	struct sgx_sop s;
	unsigned swap, src_slot;

	memset(&s, 0, sizeof s);
	s.dbank = dbank;
	s.dst = dst;
	if (!split) {
		/* The vendor's rule: the swap follows the colour equation, and
		 * the alpha subtraction is negated when its direction differs
		 * from what the swap gave it. */
		swap = crev;
		s.aneg = aop == 1u && arev != swap;
		src_slot = swap ? 2u : 1u;
		s.s1bank = swap ? op2bank : op1bank;
		s.s1 = swap ? op2 : op1;
		s.s2bank = swap ? op1bank : op2bank;
		s.s2 = swap ? op1 : op2;
		s.cop = cop;
		s.aop = aop;
		if (sel_sop2(swap ? fd : fs, bf_slot(swap ? fd : fs, src_slot),
			     &s.csel1) ||
		    sel_sop2(swap ? fs : fd, bf_slot(swap ? fs : fd, src_slot),
			     &s.csel2) ||
		    asel_sop2(swap ? ad : as, bf_slot(swap ? ad : as, src_slot),
			      &s.asel1) ||
		    asel_sop2(swap ? as : ad, bf_slot(swap ? as : ad, src_slot),
			      &s.asel2))
			return -ENOTSUP;
		s.cmod1 = (swap ? fd : fs).inv;
		s.cmod2 = (swap ? fs : fd).inv;
		s.amod1 = bf_lane(swap ? ad : as).inv;
		s.amod2 = bf_lane(swap ? as : ad).inv;
		bl_put(l, enc_sop2(&s));
		return l->err;
	}
	/* RGB, with its own swap. */
	swap = crev;
	src_slot = swap ? 2u : 1u;
	s.s1bank = swap ? op2bank : op1bank;
	s.s1 = swap ? op2 : op1;
	s.s2bank = swap ? op1bank : op2bank;
	s.s2 = swap ? op1 : op2;
	s.cop = s.aop = cop;
	s.mask = 0xeu;
	if (sel_sop3(swap ? fd : fs, bf_slot(swap ? fd : fs, src_slot),
		     &s.csel1) ||
	    sel_sop3(swap ? fs : fd, bf_slot(swap ? fs : fd, src_slot),
		     &s.csel2))
		return -ENOTSUP;
	s.cmod1 = (swap ? fd : fs).inv;
	s.cmod2 = (swap ? fs : fd).inv;
	bl_put(l, enc_sopwm(&s));
	/* A, likewise, from the alpha lanes. */
	swap = arev;
	src_slot = swap ? 2u : 1u;
	s.s1bank = swap ? op2bank : op1bank;
	s.s1 = swap ? op2 : op1;
	s.s2bank = swap ? op1bank : op2bank;
	s.s2 = swap ? op1 : op2;
	s.cop = s.aop = aop;
	s.mask = 0x1u;
	as = bf_lane(as);
	ad = bf_lane(ad);
	if (sel_sop3(swap ? ad : as, bf_slot(swap ? ad : as, src_slot),
		     &s.csel1) ||
	    sel_sop3(swap ? as : ad, bf_slot(swap ? as : ad, src_slot),
		     &s.csel2))
		return -ENOTSUP;
	s.cmod1 = (swap ? ad : as).inv;
	s.cmod2 = (swap ? as : ad).inv;
	bl_put(l, enc_sopwm(&s));
	return l->err;
}

/* Scale one operand by its factors into `dst`: the vendor's
 * EncodeThreeSourceBlend(), which is how a constant reaches a form with two
 * operand selects. The scaled operand sits in `slot`; the other operand of
 * the SOPWM is whatever the factor refers to. One instruction when the alpha
 * factor is the colour factor's own alpha lane, else RGB and A separately. */
static int bl_scale(struct sgx_bl *l, struct sgx_bf f, struct sgx_bf fa,
		    unsigned slot, unsigned opbank, unsigned op,
		    unsigned src, unsigned rc, unsigned dst)
{
	struct sgx_sop s;
	unsigned k, passes = 1;
	struct sgx_bf fac[2];
	unsigned masks[2];

	fac[0] = f;
	masks[0] = 0xfu;
	if (f.kind == SGX_BK_ASAT || !bf_same(bf_lane(f), bf_lane(fa))) {
		passes = 2;
		masks[0] = 0xeu;
		fac[1] = bf_lane(fa);
		masks[1] = 0x1u;
	}
	for (k = 0; k < passes; k++) {
		unsigned obank, oreg, oslot = 3u - slot, sel;

		/* Scaling in place, an alpha of one has nothing to do. */
		if (k && dst == op && opbank == SGX_BANK_TEMP &&
		    bf_is_one(fac[k]))
			break;

		/* The other register: the constant, the source, or the
		 * destination in o0. Saturate wants the source in operand 1
		 * and the destination in operand 2, whichever is scaled. */
		switch (fac[k].kind) {
		case SGX_BK_CONST: obank = SGX_BANK_TEMP; oreg = rc; break;
		case SGX_BK_DST: obank = SGX_BANK_OUTPUT; oreg = 0; break;
		case SGX_BK_ASAT:
			obank = slot == 1u ? SGX_BANK_OUTPUT : SGX_BANK_TEMP;
			oreg = slot == 1u ? 0 : src;
			break;
		default: obank = SGX_BANK_TEMP; oreg = src; break;
		}
		memset(&s, 0, sizeof s);
		s.dbank = SGX_BANK_TEMP;
		s.dst = dst;
		s.mask = masks[k];
		if (slot == 1u) {
			s.s1bank = opbank; s.s1 = op;
			s.s2bank = obank; s.s2 = oreg;
		} else {
			s.s1bank = obank; s.s1 = oreg;
			s.s2bank = opbank; s.s2 = op;
		}
		/* A factor names the slot its referent sits in; saturate is
		 * min(src1.a, 1 - src2.a) in either arrangement. */
		if (fac[k].kind == SGX_BK_ASAT)
			sel = 1;
		else if (fac[k].kind == SGX_BK_ZERO)
			sel = 0;
		else if (sel_sop3(fac[k], fac[k].kind == SGX_BK_SRC ? 1u :
					  fac[k].kind == SGX_BK_DST ? 2u : oslot,
				  &sel))
			return -ENOTSUP;
		if (slot == 1u) {
			s.csel1 = sel; s.cmod1 = fac[k].inv;
		} else {
			s.csel2 = sel; s.cmod2 = fac[k].inv;
		}
		bl_put(l, enc_sopwm(&s));
	}
	return l->err;
}

/* The single-instruction constant form: src0 holds the constant, and the
 * alpha destination factor is whatever CSEL2's alpha lane gives. */
static int bl_sop3(struct sgx_bl *l, struct sgx_bf fs, struct sgx_bf fd,
		   struct sgx_bf as, struct sgx_bf ad, unsigned cop,
		   unsigned crev, unsigned aop, unsigned arev,
		   unsigned src, unsigned rc, unsigned dbank, unsigned dst)
{
	struct sgx_sop s;
	unsigned swap = crev, src_slot = swap ? 2u : 1u;
	struct sgx_bf f1 = swap ? fd : fs, f2 = swap ? fs : fd;
	struct sgx_bf a1 = swap ? ad : as, a2 = swap ? as : ad;

	if (cop >= 2u || aop >= 2u || (aop == 1u && arev != swap))
		return -ENOTSUP;
	/* The implicit alpha factor 2 is f2's lane; saturate's lane in this
	 * form is not established. */
	if (f2.kind == SGX_BK_ASAT || !bf_same(bf_lane(f2), bf_lane(a2)))
		return -ENOTSUP;
	memset(&s, 0, sizeof s);
	s.dbank = dbank;
	s.dst = dst;
	s.s0 = rc;
	s.s1bank = swap ? SGX_BANK_OUTPUT : SGX_BANK_TEMP;
	s.s1 = swap ? 0 : src;
	s.s2bank = swap ? SGX_BANK_TEMP : SGX_BANK_OUTPUT;
	s.s2 = swap ? src : 0;
	s.cop = cop;
	s.aop = aop;
	if (sel_sop3(f1, bf_slot(f1, src_slot), &s.csel1) ||
	    sel_sop3(f2, bf_slot(f2, src_slot), &s.csel2) ||
	    asel_sop3(a1, bf_slot(a1, src_slot), &s.asel1))
		return -ENOTSUP;
	s.cmod1 = f1.inv;
	s.cmod2 = f2.inv;
	s.amod1 = bf_lane(a1).inv;
	bl_put(l, enc_sop3(&s));
	return l->err;
}

/* Whether the state names the fragment program's second colour. The caller
 * has to have compiled one and to know which register it is in. */
int sgx_blend_uses_src1(const struct sgx_blend_desc *d)
{
	struct sgx_bf a, b, c, e;

	if (!d || !d->enable)
		return 0;
	return (!bf_decode(d->rgb_src, &a) && a.kind == SGX_BK_SRC1) ||
	       (!bf_decode(d->rgb_dst, &b) && b.kind == SGX_BK_SRC1) ||
	       (!bf_decode(d->alpha_src, &c) && c.kind == SGX_BK_SRC1) ||
	       (!bf_decode(d->alpha_dst, &e) && e.kind == SGX_BK_SRC1);
}

/* A target without alpha reads its destination alpha as one, so the factors
 * naming it become constants - what mesa/st does for an FBO, and what a
 * window's XRGB surface needs from the driver. */
static unsigned char bf_dst_alpha_one(unsigned char f)
{
	switch (f) {
	case SGX_BF_DST_ALPHA:
		return SGX_BF_ONE;
	case SGX_BF_INV_DST_ALPHA:
	case SGX_BF_SRC_ALPHA_SAT:	/* min(As, 1 - 1) */
		return SGX_BF_ZERO;
	default:
		return f;
	}
}

void sgx_blend_dst_alpha_one(struct sgx_blend_desc *d)
{
	if (!d)
		return;
	d->rgb_src = bf_dst_alpha_one(d->rgb_src);
	d->rgb_dst = bf_dst_alpha_one(d->rgb_dst);
	d->alpha_src = bf_dst_alpha_one(d->alpha_src);
	d->alpha_dst = bf_dst_alpha_one(d->alpha_dst);
}

int sgx_blend_build(const struct sgx_blend_desc *d, uint32_t constant,
		    unsigned src, unsigned src1, unsigned tmp, unsigned ntmp,
		    unsigned flags, uint64_t *out, unsigned cap, unsigned *n,
		    unsigned *used)
{
	struct sgx_bf fs, fd, as, ad;
	struct sgx_bl l = { out, 0, cap, 0 };
	unsigned cop, crev, aop, arev, next = tmp;
	unsigned rc = 0, rd = 0, rt = 0, has_const, has_src1;
	unsigned op2bank = SGX_BANK_OUTPUT, op2 = 0;
	unsigned dbank = SGX_BANK_OUTPUT, dst = 0;
	int split = (flags & SGX_BLEND_F_SPLIT) != 0;
	int r;

	if (!d || !out || !n || !used || src > 0x7fu)
		return -EINVAL;
	*n = 0;
	*used = 0;
	/* A write mask without blending is the copy alone. */
	if (!d->enable) {
		struct sgx_sop s;

		if (d->mask == 0xfu)
			return -EINVAL;
		memset(&s, 0, sizeof s);
		s.dbank = SGX_BANK_OUTPUT;
		s.s1bank = s.s2bank = SGX_BANK_TEMP;
		s.s1 = s.s2 = src;
		s.mask = wm_nibble(d->mask);
		s.cmod1 = 1;			/* one, zero: the source */
		bl_put(&l, enc_sopwm(&s) | ((uint64_t)SGX_USE1_END << 32));
		*n = l.n;
		return l.err;
	}
	if (bf_decode(d->rgb_src, &fs) || bf_decode(d->rgb_dst, &fd) ||
	    bf_decode(d->alpha_src, &as) || bf_decode(d->alpha_dst, &ad) ||
	    blend_op(d->rgb_func, &cop, &crev) ||
	    blend_op(d->alpha_func, &aop, &arev))
		return -ENOTSUP;
	/* MIN and MAX take no factors: the vendor writes ONE/ONE, and GL
	 * says the factors are ignored. Per side, since each has its own. */
	if (cop >= 2u)
		fs = fd = bf_one;
	if (aop >= 2u)
		as = ad = bf_one;
	has_const = fs.kind == SGX_BK_CONST || fd.kind == SGX_BK_CONST ||
		    as.kind == SGX_BK_CONST || ad.kind == SGX_BK_CONST;
	has_src1 = fs.kind == SGX_BK_SRC1 || fd.kind == SGX_BK_SRC1 ||
		   as.kind == SGX_BK_SRC1 || ad.kind == SGX_BK_SRC1;
	/* Both want SOP3's src0 and only one can have it. GL allows the pair;
	 * the part cannot name three colours and a constant in one
	 * instruction, and staging the constant into a temporary would need a
	 * fourth operand this form has no slot for. */
	if (has_const && has_src1)
		return -ENOTSUP;
	if (has_src1) {
		if (src1 > 0x7fu)
			return -EINVAL;
		/* The second colour is already in a register - the fragment
		 * program computed it - so src0 names it rather than staging
		 * anything. */
		rc = src1;
	} else if (has_const) {
		if (next - tmp >= ntmp)
			return -ENOSPC;
		rc = next++;
		bl_put(&l, enc_limm(rc, constant));
	}
	if (d->mask != 0xfu) {
		if (next - tmp >= ntmp)
			return -ENOSPC;
		rt = next++;
		dbank = SGX_BANK_TEMP;
		dst = rt;
	}
	if (!has_const && !has_src1) {
		r = bl_equation(&l, fs, fd, as, ad, cop, crev, aop, arev,
				SGX_BANK_TEMP, src, SGX_BANK_OUTPUT, 0,
				dbank, dst, split);
	} else if (!split &&
		   !bl_sop3(&l, fs, fd, as, ad, cop, crev, aop, arev, src,
			    rc, dbank, dst)) {
		r = 0;
	} else if (has_src1) {
		/* The staged form below scales through src0, which is where
		 * the second colour is; there is nowhere to put it. A dual
		 * source blend is the one instruction or nothing. */
		return -ENOTSUP;
	} else {
		/* Scale both operands by their factors first - the
		 * destination before the source, which it may read - and
		 * combine them with ONE/ONE. */
		if (!bf_is_one(fd) || !bf_is_one(ad)) {
			if (next - tmp >= ntmp)
				return -ENOSPC;
			rd = next++;
			r = bl_scale(&l, fd, ad, 2u, SGX_BANK_OUTPUT, 0, src,
				     rc, rd);
			if (r)
				return r;
			op2bank = SGX_BANK_TEMP;
			op2 = rd;
		}
		if (!bf_is_one(fs) || !bf_is_one(as)) {
			r = bl_scale(&l, fs, as, 1u, SGX_BANK_TEMP, src, src,
				     rc, src);
			if (r)
				return r;
		}
		r = bl_equation(&l, bf_one, bf_one, bf_one, bf_one, cop, crev,
				aop, arev, SGX_BANK_TEMP, src, op2bank, op2,
				dbank, dst, split);
	}
	if (r)
		return r;
	if (d->mask != 0xfu) {
		/* The vendor's CreateColorMaskUSECode(): the masked channels
		 * are copied into o0 by a write-masked instruction. */
		struct sgx_sop s;

		memset(&s, 0, sizeof s);
		s.dbank = SGX_BANK_OUTPUT;
		s.s1bank = s.s2bank = SGX_BANK_TEMP;
		s.s1 = s.s2 = rt;
		s.mask = wm_nibble(d->mask);
		s.cmod1 = 1;
		bl_put(&l, enc_sopwm(&s));
	}
	if (l.err)
		return l.err;
	out[l.n - 1u] |= (uint64_t)SGX_USE1_END << 32;
	*n = l.n;
	*used = next - tmp;
	return 0;
}

int sgx_blend_insn(unsigned rgb_src, unsigned rgb_dst, unsigned alpha_src,
		   unsigned alpha_dst, unsigned rgb_func, unsigned alpha_func,
		   uint32_t *hi, uint32_t *lo)
{
	struct sgx_blend_desc d;
	uint64_t insn[SGX_BLEND_MAX_INSNS];
	unsigned n = 0, used = 0;

	if (!hi || !lo)
		return -1;
	memset(&d, 0, sizeof d);
	d.rgb_src = (unsigned char)rgb_src;
	d.rgb_dst = (unsigned char)rgb_dst;
	d.alpha_src = (unsigned char)alpha_src;
	d.alpha_dst = (unsigned char)alpha_dst;
	d.rgb_func = (unsigned char)rgb_func;
	d.alpha_func = (unsigned char)alpha_func;
	d.mask = 0xf;
	d.enable = 1;
	if (sgx_blend_build(&d, 0, 0, 0, 1, 1, 0, insn, SGX_BLEND_MAX_INSNS,
			    &n, &used) || n != 1u ||
	    ((insn[0] >> 59) & 0x1fu) != 0x10u)
		return -1;
	*hi = (uint32_t)(insn[0] >> 32);
	*lo = (uint32_t)insn[0];
	return 0;
}

uint32_t sgx_blend_const_pack(const float *rgba)
{
	static const unsigned char shift[4] = { 16, 8, 0, 24 };
	uint32_t w = 0;
	unsigned i;

	for (i = 0; i < 4; i++) {
		float c = rgba[i];
		unsigned b = c <= 0.0f ? 0u : c >= 1.0f ? 255u :
			     (unsigned)(c * 255.0f + 0.5f);

		w |= b << shift[i];
	}
	return w;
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
