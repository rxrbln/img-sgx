/* TGSI to UIR - see tgsi_to_uir.h.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include "tgsi_to_uir.h"

#include <string.h>

/* Mesa's numbering, from p_shader_tokens.h. Only the opcodes this maps are
 * named here; the test checks each against the generated table so a number
 * that moved in Mesa is caught rather than silently mistranslated. */
#define T_ARL	0
#define T_MOV	1
#define T_LIT	2
#define T_RCP	3
#define T_RSQ	4
#define T_MUL	7
#define T_ADD	8
#define T_DP3	9
#define T_DP4	10
#define T_DP2	71
#define T_SIN	48
#define T_COS	36
#define T_SSG	65
#define T_DDX	37
#define T_DDY	38
#define T_MIN	12
#define T_MAX	13
#define T_SLT	14
#define T_SGE	15
#define T_MAD	16
/* 17 is a gap: TGSI_OPCODE_SUB was removed upstream. */
#define T_END	117	/* aka HALT - the program terminator */
#define T_LRP	18
#define T_SQRT	20
#define T_FRC	24
#define T_FLR	26
#define T_EX2	28
#define T_LG2	29
#define T_POW	30
#define T_SEQ	45
#define T_SGT	47
#define T_SLE	49
#define T_SNE	50
#define T_TEX	52
#define T_TXP	54
#define T_DIV	70
#define T_TRUNC	86
#define T_CEIL	83
#define T_ROUND	27
#define T_CMP	66
#define T_TXB	68
#define T_TXL	72
#define T_KILL_IF 116
#define T_KILL	39
/* integers */
#define T_I2F	84
#define T_NOT	85
#define T_SHL	87
#define T_AND	89
#define T_OR	90
#define T_MOD	91
#define T_XOR	92
#define T_FSEQ	108
#define T_FSGE	109
#define T_FSLT	110
#define T_FSNE	111
#define T_F2I	119
#define T_IDIV	120
#define T_IMAX	121
#define T_IMIN	122
#define T_INEG	123
#define T_ISGE	124
#define T_ISHR	125
#define T_ISLT	126
#define T_F2U	127
#define T_U2F	128
#define T_UADD	129
#define T_UDIV	130
#define T_UMAD	131
#define T_UMAX	132
#define T_UMIN	133
#define T_UMOD	134
#define T_UMUL	135
#define T_USEQ	136
#define T_USGE	137
#define T_USHR	138
#define T_USLT	139
#define T_USNE	140
#define T_UCMP	158
#define T_TXF	94
#define T_TXQ	95
#define T_IABS	159
#define T_ISSG	160
/* control flow */
#define T_UIF	75
#define T_IF	74
#define T_ELSE	77
#define T_ENDIF	78
#define T_BRK	73
#define T_CONT	96
#define T_BGNLOOP 99
#define T_ENDLOOP 101

/* The mapping. A TGSI opcode with a direct UIR equivalent is one entry; the
 * ones that are not are handled in the switch below. */
static const struct tgsi_uir_map direct[] = {
	{ "MOV", T_MOV, UIR_MOV, 1 },
	{ "RCP", T_RCP, UIR_RCP, 1 },
	{ "RSQ", T_RSQ, UIR_RSQ, 1 },
	{ "MUL", T_MUL, UIR_MUL, 2 },
	{ "ADD", T_ADD, UIR_ADD, 2 },
	{ "DP3", T_DP3, UIR_DP3, 2 },
	{ "DP4", T_DP4, UIR_DP4, 2 },
	{ "DDX", T_DDX, UIR_DDX, 1 },
	{ "DDY", T_DDY, UIR_DDY, 1 },
	{ "MIN", T_MIN, UIR_MIN, 2 },
	{ "MAX", T_MAX, UIR_MAX, 2 },
	{ "SLT", T_SLT, UIR_SLT, 2 },
	{ "SGE", T_SGE, UIR_SGE, 2 },
	{ "MAD", T_MAD, UIR_MAD, 3 },
	{ "FRC", T_FRC, UIR_FRC, 1 },
	{ "FLR", T_FLR, UIR_FLOOR, 1 },
	{ "EX2", T_EX2, UIR_EXP2, 1 },
	{ "LG2", T_LG2, UIR_LOG2, 1 },
	{ "SQRT", T_SQRT, UIR_SQRT, 1 },
	{ "SEQ", T_SEQ, UIR_SEQ, 2 },
	{ "SNE", T_SNE, UIR_SNE, 2 },
	{ "CMP", T_CMP, UIR_CMP, 3 },
	/* Sampling. src0 is the coordinate and src1 the sampler, which is the
	 * order UIR_TEX takes them in; TGSI puts the sampler last for TEX and
	 * that is the same position with two sources. */
	{ "TEX", T_TEX, UIR_TEX, 2 },
	{ "TXP", T_TXP, UIR_TEXPROJ, 2 },
	/* integers; TGSI's I and U forms of add and multiply are one op */
	{ "UADD", T_UADD, UIR_IADD, 2 },
	{ "UMUL", T_UMUL, UIR_IMUL, 2 },
	{ "UMAD", T_UMAD, UIR_UMAD, 3 },
	{ "INEG", T_INEG, UIR_INEG, 1 },
	{ "IABS", T_IABS, UIR_IABS, 1 },
	{ "ISSG", T_ISSG, UIR_ISSG, 1 },
	{ "AND", T_AND, UIR_AND, 2 },
	{ "OR", T_OR, UIR_OR, 2 },
	{ "XOR", T_XOR, UIR_XOR, 2 },
	{ "NOT", T_NOT, UIR_NOT, 1 },
	{ "SHL", T_SHL, UIR_SHL, 2 },
	{ "ISHR", T_ISHR, UIR_ISHR, 2 },
	{ "USHR", T_USHR, UIR_USHR, 2 },
	{ "IMIN", T_IMIN, UIR_IMIN, 2 },
	{ "IMAX", T_IMAX, UIR_IMAX, 2 },
	{ "UMIN", T_UMIN, UIR_UMIN, 2 },
	{ "UMAX", T_UMAX, UIR_UMAX, 2 },
	{ "ISLT", T_ISLT, UIR_ISLT, 2 },
	{ "ISGE", T_ISGE, UIR_ISGE, 2 },
	{ "USLT", T_USLT, UIR_USLT, 2 },
	{ "USGE", T_USGE, UIR_USGE, 2 },
	{ "USEQ", T_USEQ, UIR_USEQ, 2 },
	{ "USNE", T_USNE, UIR_USNE, 2 },
	{ "UDIV", T_UDIV, UIR_UDIV, 2 },
	{ "UMOD", T_UMOD, UIR_UMOD, 2 },
	{ "IDIV", T_IDIV, UIR_IDIV, 2 },
	{ "MOD", T_MOD, UIR_IMOD, 2 },
	{ "I2F", T_I2F, UIR_I2F, 1 },
	{ "U2F", T_U2F, UIR_U2F, 1 },
	{ "F2I", T_F2I, UIR_F2I, 1 },
	{ "F2U", T_F2U, UIR_F2U, 1 },
	{ "FSLT", T_FSLT, UIR_FSLT, 2 },
	{ "FSGE", T_FSGE, UIR_FSGE, 2 },
	{ "FSEQ", T_FSEQ, UIR_FSEQ, 2 },
	{ "FSNE", T_FSNE, UIR_FSNE, 2 },
	{ "UCMP", T_UCMP, UIR_UCMP, 3 },
	{ "TXF", T_TXF, UIR_TXF, 2 },
	{ "TXQ", T_TXQ, UIR_TXQ, 2 },
	/* TXL and TXB take the level or bias in the coordinate's w and are
	 * mapped below, where that becomes UIR's third source. */
};

static const unsigned direct_n = sizeof direct / sizeof direct[0];

const struct tgsi_uir_map *tgsi_uir_mapping(unsigned *n)
{
	if (n)
		*n = direct_n;
	return direct;
}

int tgsi_opcode_supported(unsigned opcode)
{
	unsigned i;

	if (opcode == T_END || opcode == T_TXL || opcode == T_TXB)
		return 1;
	for (i = 0; i < direct_n; i++)
		if (direct[i].tgsi == opcode)
			return 1;
	return 0;
}

const char *tgsi_xlat_status_name(enum tgsi_xlat_status st)
{
	switch (st) {
	case TGSI_XLAT_OK:			return "ok";
	case TGSI_XLAT_UNSUPPORTED_OPCODE:	return "unsupported opcode";
	case TGSI_XLAT_UNSUPPORTED_FILE:	return "unsupported register file";
	case TGSI_XLAT_BAD_OPERANDS:		return "bad operands";
	case TGSI_XLAT_CF_UNBALANCED:		return "unbalanced control flow";
	case TGSI_XLAT_CF_NO_LOOP:		return "break or continue outside a loop";
	case TGSI_XLAT_CF_NEEDS_CONTEXT:	return "control flow needs a context";
	case TGSI_XLAT_UNSUPPORTED_TARGET:	return "unsupported texture target";
	}
	return "?";
}

/* TGSI's register files onto UIR's classes.
 *
 * TEMPORARY becomes a virtual register because the backend allocates the real
 * bank; the fixed classes must not be reallocated, so INPUT, CONSTANT and
 * OUTPUT map straight through and keep their index. ADDRESS and SYSTEM_VALUE
 * have no place on this hardware and are refused rather than approximated. */
static int map_file(enum tgsi_file f, enum uir_regclass *cls)
{
	switch (f) {
	case TGSI_F_TEMPORARY:	*cls = UIR_REG_VIRT;	return 0;
	case TGSI_F_INPUT:	*cls = UIR_REG_IN;	return 0;
	case TGSI_F_CONSTANT:	*cls = UIR_REG_UNIFORM;	return 0;
	case TGSI_F_OUTPUT:	*cls = UIR_REG_OUT;	return 0;
	case TGSI_F_IMMEDIATE:	*cls = UIR_REG_IMM;	return 0;
	case TGSI_F_SAMPLER:	*cls = UIR_REG_SAMPLER;	return 0;
	default:					return -1;
	}
}

/* A TGSI temporary becomes a UIR virtual register with the same index, but the
 * shader has to know the register exists: the backend tracks nvirt and refuses
 * a virtual it was never told about ("virtual register v0 was never defined").
 * Referencing one without allocating it was the first version of this file. */
static void ensure_virt(struct uir_shader *s, uint32_t index)
{
	while (s->nvirt <= index)
		uir_alloc_virt(s);
}

static int map_src(struct uir_shader *s, const struct tgsi_src *in,
		   struct uir_ref *out)
{
	enum uir_regclass cls;

	if (map_file(in->file, &cls))
		return -1;
	if (cls == UIR_REG_VIRT)
		ensure_virt(s, in->index);
	memset(out, 0, sizeof(*out));
	out->cls = cls;
	out->index = in->index;
	/* No sentinel here. TGSI always carries an explicit swizzle, and 0x00
	 * is .xxxx - a legitimate one. Treating zero as "unset" and
	 * substituting identity silently turned .xxxx into .xyzw, which
	 * compiles and renders and is wrong. */
	out->swizzle = in->swizzle;
	out->negate = in->negate;
	out->absolute = in->absolute;
	if (cls == UIR_REG_IMM)
		memcpy(out->imm, in->imm, sizeof(out->imm));
	return 0;
}

static int map_dst(struct uir_shader *s, const struct tgsi_dst *in,
		   struct uir_ref *out)
{
	enum uir_regclass cls;

	if (map_file(in->file, &cls))
		return -1;
	if (cls == UIR_REG_VIRT)
		ensure_virt(s, in->index);
	/* Only these three can be written. A shader writing a constant or a
	 * sampler is malformed, and letting it through would produce code that
	 * writes a bank the PDS is loading. */
	if (cls != UIR_REG_VIRT && cls != UIR_REG_OUT && cls != UIR_REG_IN)
		return -1;
	memset(out, 0, sizeof(*out));
	out->cls = cls;
	out->index = in->index;
	out->swizzle = 0xe4;
	return 0;
}

/* IF branches *past* its body when the condition is false, while UIR_BRC
 * branches when src0 is non-zero. Negating the source does not bridge that:
 * the negative of a non-zero value is still non-zero, so a negated BRC still
 * branches into the body. The inversion is done with the control flow itself
 * instead - branch into the body when the condition holds, and fall through
 * to an unconditional jump over it when it does not - which needs neither a
 * comparison nor a temporary to hold one. */
static enum tgsi_xlat_status xlat_cf(struct uir_shader *s,
				     struct tgsi_xlat_ctx *ctx,
				     const struct tgsi_insn *in)
{
	struct uir_insn *b;

	if (!ctx)
		return TGSI_XLAT_CF_NEEDS_CONTEXT;

	switch (in->opcode) {
	case T_IF: case T_UIF: {
		uint32_t body;

		if (in->nsrc != 1)
			return TGSI_XLAT_BAD_OPERANDS;
		if (ctx->depth >= TGSI_MAX_CF_DEPTH)
			return TGSI_XLAT_CF_UNBALANCED;
		ctx->cf[ctx->depth].kind = TGSI_CF_IF;
		ctx->cf[ctx->depth].a = uir_alloc_label(s);
		ctx->cf[ctx->depth].b = uir_alloc_label(s);
		ctx->cf[ctx->depth].has_else = 0;
		body = uir_alloc_label(s);

		b = uir_emit(s, UIR_BRC);
		if (!b)
			return TGSI_XLAT_BAD_OPERANDS;
		b->type = in->opcode == T_UIF ? UIR_I32 : UIR_F32;
		b->writemask = 0xf;
		if (map_src(s, &in->src[0], &b->src[0]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		b->nsrc = 1;
		b->branch_target = body;

		b = uir_emit(s, UIR_BR);
		if (!b)
			return TGSI_XLAT_BAD_OPERANDS;
		b->branch_target = ctx->cf[ctx->depth].a;

		b = uir_emit(s, UIR_LABEL);
		if (!b)
			return TGSI_XLAT_BAD_OPERANDS;
		b->label_id = body;
		ctx->depth++;
		return TGSI_XLAT_OK;
	}

	case T_ELSE: {
		struct uir_insn *lbl;

		if (!ctx->depth ||
		    ctx->cf[ctx->depth - 1].kind != TGSI_CF_IF)
			return TGSI_XLAT_CF_UNBALANCED;
		if (ctx->cf[ctx->depth - 1].has_else)
			return TGSI_XLAT_CF_UNBALANCED;
		/* the true body falls out over the else body */
		b = uir_emit(s, UIR_BR);
		if (!b)
			return TGSI_XLAT_BAD_OPERANDS;
		b->branch_target = ctx->cf[ctx->depth - 1].b;
		lbl = uir_emit(s, UIR_LABEL);
		if (!lbl)
			return TGSI_XLAT_BAD_OPERANDS;
		lbl->label_id = ctx->cf[ctx->depth - 1].a;
		ctx->cf[ctx->depth - 1].has_else = 1;
		return TGSI_XLAT_OK;
	}

	case T_ENDIF: {
		struct uir_insn *lbl;

		if (!ctx->depth ||
		    ctx->cf[ctx->depth - 1].kind != TGSI_CF_IF)
			return TGSI_XLAT_CF_UNBALANCED;
		ctx->depth--;
		/* Without an ELSE the false path jumps straight here, so the
		 * else label has to land somewhere: both labels go at the end.
		 */
		if (!ctx->cf[ctx->depth].has_else) {
			lbl = uir_emit(s, UIR_LABEL);
			if (!lbl)
				return TGSI_XLAT_BAD_OPERANDS;
			lbl->label_id = ctx->cf[ctx->depth].a;
		}
		lbl = uir_emit(s, UIR_LABEL);
		if (!lbl)
			return TGSI_XLAT_BAD_OPERANDS;
		lbl->label_id = ctx->cf[ctx->depth].b;
		return TGSI_XLAT_OK;
	}

	case T_BGNLOOP: {
		struct uir_insn *lbl;

		if (ctx->depth >= TGSI_MAX_CF_DEPTH)
			return TGSI_XLAT_CF_UNBALANCED;
		ctx->cf[ctx->depth].kind = TGSI_CF_LOOP;
		ctx->cf[ctx->depth].a = uir_alloc_label(s);	/* top   */
		ctx->cf[ctx->depth].b = uir_alloc_label(s);	/* break */
		ctx->cf[ctx->depth].has_else = 0;
		lbl = uir_emit(s, UIR_LABEL);
		if (!lbl)
			return TGSI_XLAT_BAD_OPERANDS;
		lbl->label_id = ctx->cf[ctx->depth].a;
		ctx->depth++;
		return TGSI_XLAT_OK;
	}

	case T_ENDLOOP: {
		struct uir_insn *lbl;

		if (!ctx->depth ||
		    ctx->cf[ctx->depth - 1].kind != TGSI_CF_LOOP)
			return TGSI_XLAT_CF_UNBALANCED;
		ctx->depth--;
		b = uir_emit(s, UIR_BR);		/* back to the top */
		if (!b)
			return TGSI_XLAT_BAD_OPERANDS;
		b->branch_target = ctx->cf[ctx->depth].a;
		lbl = uir_emit(s, UIR_LABEL);		/* where BRK lands */
		if (!lbl)
			return TGSI_XLAT_BAD_OPERANDS;
		lbl->label_id = ctx->cf[ctx->depth].b;
		return TGSI_XLAT_OK;
	}

	case T_BRK:
	case T_CONT: {
		unsigned d = ctx->depth;

		/* Walk out to the innermost enclosing loop, past any IFs.
		 * Targeting ctx->cf[depth - 1] blindly breaks the IF instead,
		 * which is a shader that loops the wrong number of times. */
		while (d && ctx->cf[d - 1].kind != TGSI_CF_LOOP)
			d--;
		if (!d)
			return TGSI_XLAT_CF_NO_LOOP;
		b = uir_emit(s, UIR_BR);
		if (!b)
			return TGSI_XLAT_BAD_OPERANDS;
		b->branch_target = (in->opcode == T_BRK)
				 ? ctx->cf[d - 1].b   /* out of the loop */
				 : ctx->cf[d - 1].a;  /* back to the top */
		return TGSI_XLAT_OK;
	}

	default:
		return TGSI_XLAT_UNSUPPORTED_OPCODE;
	}
}

enum tgsi_xlat_status tgsi_insn_to_uir(struct uir_shader *s,
				       const struct tgsi_insn *in)
{
	return tgsi_insn_to_uir_ctx(s, NULL, in);
}

/* A system value has no register the instruction could read, so it is
 * computed into a virtual register just ahead of its user and the instruction
 * reads that instead. Returns 1 with *copy rewritten, 0 when there was nothing
 * to do, -1 for a value this hardware cannot produce. */
static int lower_sysvals(struct uir_shader *s, const struct tgsi_insn *in,
			 struct tgsi_insn *copy)
{
	unsigned j;
	int done = 0;

	for (j = 0; j < in->nsrc; j++) {
		struct uir_insn *f;
		uint32_t v;

		if (in->src[j].file != TGSI_F_SYSTEM_VALUE)
			continue;
		if (in->src[j].index != TGSI_SEM_FACE)
			return -1;
		if (!done)
			*copy = *in;
		v = uir_alloc_virt(s);
		f = uir_emit(s, UIR_FACE);
		if (!f)
			return -1;
		f->type = UIR_F32;
		f->writemask = 0xf;
		f->dst = uir_reg(UIR_REG_VIRT, v);
		f->nsrc = 0;
		copy->src[j].file = TGSI_F_TEMPORARY;
		copy->src[j].index = v;
		done = 1;
	}
	return done;
}

static enum tgsi_xlat_status xlat_lowered(struct uir_shader *s,
					  struct tgsi_xlat_ctx *ctx,
					  const struct tgsi_insn *in);
static enum tgsi_xlat_status sat_move(struct uir_shader *s,
				      const struct tgsi_insn *in);

enum tgsi_xlat_status tgsi_insn_to_uir_ctx(struct uir_shader *s,
					   struct tgsi_xlat_ctx *ctx,
					   const struct tgsi_insn *in)
{
	struct uir_insn *out;
	struct tgsi_insn sv;
	unsigned i, j;
	int lowered;

	if (!s || !in)
		return TGSI_XLAT_BAD_OPERANDS;

	lowered = lower_sysvals(s, in, &sv);
	if (lowered < 0)
		return TGSI_XLAT_UNSUPPORTED_FILE;
	if (lowered)
		in = &sv;

	switch (in->opcode) {
	case T_IF: case T_UIF: case T_ELSE: case T_ENDIF:
	case T_BGNLOOP: case T_ENDLOOP: case T_BRK: case T_CONT:
		return xlat_cf(s, ctx, in);
	/* The part samples 2D surfaces, volumes and cubes: a 1D one is a
	 * row of a 2D texture (lowered by the driver), a rectangle a 2D one
	 * with unnormalised coordinates the driver scales, and a volume or
	 * cube a three-coordinate sample. A shadow target's comparison is not in
	 * the unit - the DDK's CMPMODE is a fourth descriptor word this
	 * core does not have - so the driver lowers it into the program
	 * before the tokens get here (nir_lower_tex_shadow), and one that
	 * still arrives would sample the depth as a colour. Volumes,
	 * arrays and multisampled targets have no descriptor at all. */
	case T_TEX: case T_TXP: case T_TXL: case T_TXB: case T_TXF: case T_TXQ:
		switch (in->tex_target) {
		/* BUFFER is Mesa's zero, which is also what a decoded
		 * instruction built without a texture token carries; no
		 * buffer texture can reach here, since the screen does not
		 * offer them, so it reads as "unspecified". A volume and a
		 * cube read a third coordinate (tex_dim below). */
		case TGSI_TEX_BUFFER: case TGSI_TEX_1D: case TGSI_TEX_2D:
		case TGSI_TEX_3D: case TGSI_TEX_RECT: case TGSI_TEX_CUBE:
			break;
		/* a size query left on a lowered shadow sampler's target */
		case TGSI_TEX_SHADOW1D: case TGSI_TEX_SHADOW2D:
		case TGSI_TEX_SHADOWRECT:
			if (in->opcode == T_TXQ)
				break;
			return TGSI_XLAT_UNSUPPORTED_TARGET;
		default:
			return TGSI_XLAT_UNSUPPORTED_TARGET;
		}
		break;
	default:
		break;
	}

	for (i = 0; i < direct_n; i++) {
		if (direct[i].tgsi != in->opcode)
			continue;
		if (in->nsrc != direct[i].nsrc)
			return TGSI_XLAT_BAD_OPERANDS;

		out = uir_emit(s, (enum uir_op)direct[i].uir);
		if (!out)
			return TGSI_XLAT_BAD_OPERANDS;
		out->type = out->op >= UIR_IADD ? UIR_I32 : UIR_F32;
		out->saturate = in->saturate;
		out->writemask = in->dst.writemask ? in->dst.writemask : 0xf;
		if (map_dst(s, &in->dst, &out->dst))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		for (j = 0; j < in->nsrc; j++)
			if (map_src(s, &in->src[j], &out->src[j]))
				return TGSI_XLAT_UNSUPPORTED_FILE;
		out->nsrc = in->nsrc;
		if (out->op == UIR_TEX || out->op == UIR_TEXPROJ ||
		    out->op == UIR_TEXLOD || out->op == UIR_TXF ||
		    out->op == UIR_TXQ)
			out->tex_dim = (uint8_t)tgsi_tex_coord_dim(in->tex_target);
		return TGSI_XLAT_OK;
	}

	{
		enum tgsi_xlat_status st = xlat_lowered(s, ctx, in);

		/* A lowered sequence ends in whichever instruction it ends in,
		 * and most of them did not carry the clamp: POW_SAT came out
		 * unclamped (fs-saturate-pow). One saturating move does. */
		if (st == TGSI_XLAT_OK && in->saturate &&
		    (in->dst.file == TGSI_F_TEMPORARY ||
		     (in->dst.file == TGSI_F_OUTPUT &&
		      s->stage == UIR_STAGE_FRAGMENT)) &&
		    in->opcode != T_SGT && in->opcode != T_SLE)
			st = sat_move(s, in);
		return st;
	}
}

static enum tgsi_xlat_status sat_move(struct uir_shader *s,
				      const struct tgsi_insn *in)
{
	struct uir_insn *m = uir_emit(s, UIR_MOV);

	if (!m)
		return TGSI_XLAT_BAD_OPERANDS;
	m->type = UIR_F32;
	m->saturate = 1;
	m->writemask = in->dst.writemask ? in->dst.writemask : 0xf;
	if (map_dst(s, &in->dst, &m->dst) || map_dst(s, &in->dst, &m->src[0]))
		return TGSI_XLAT_UNSUPPORTED_FILE;
	m->src[0].swizzle = UIR_SWZ_XYZW;
	m->nsrc = 1;
	return TGSI_XLAT_OK;
}

static enum tgsi_xlat_status xlat_lowered(struct uir_shader *s,
					  struct tgsi_xlat_ctx *ctx,
					  const struct tgsi_insn *in)
{
	struct uir_insn *out;

	/* TXL samples at the level in the coordinate's w, TXB at the level
	 * the unit computes plus that w. UIR carries the value as a third
	 * source of its own, so it is the coordinate again, read through w. */
	if (in->opcode == T_TXL || in->opcode == T_TXB) {
		unsigned w;

		/* Two sources as Mesa writes it; three when the driver has
		 * folded the coordinate onto its varying and moved the value
		 * out of the temporary's w into a source of its own. */
		if (in->nsrc != 2 && in->nsrc != 3)
			return TGSI_XLAT_BAD_OPERANDS;
		out = uir_emit(s, in->opcode == T_TXL ? UIR_TEXLOD : UIR_TEXBIAS);
		if (!out)
			return TGSI_XLAT_BAD_OPERANDS;
		out->type = UIR_F32;
		out->saturate = in->saturate;
		out->writemask = in->dst.writemask ? in->dst.writemask : 0xf;
		if (map_dst(s, &in->dst, &out->dst) ||
		    map_src(s, &in->src[0], &out->src[0]) ||
		    map_src(s, &in->src[1], &out->src[1]) ||
		    map_src(s, &in->src[in->nsrc == 3 ? 2 : 0], &out->src[2]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		if (in->nsrc == 2) {
			w = (in->src[0].swizzle >> 6) & 3u;
			out->src[2].swizzle = (unsigned char)(w | (w << 2) |
							      (w << 4) | (w << 6));
		}
		out->nsrc = 3;
		out->tex_dim = (uint8_t)tgsi_tex_coord_dim(in->tex_target);
		return TGSI_XLAT_OK;
	}

	/* TGSI has both directions of every comparison; UIR has SLT and SGE.
	 * SGT(a,b) is SLT(b,a) and SLE(a,b) is SGE(b,a), so they are the same
	 * instruction with the sources exchanged rather than two more opcodes
	 * for the backend to lower. */
	if (in->opcode == T_SGT || in->opcode == T_SLE) {
		struct tgsi_insn t = *in;

		if (in->nsrc != 2)
			return TGSI_XLAT_BAD_OPERANDS;
		t.opcode = (in->opcode == T_SGT) ? T_SLT : T_SGE;
		t.src[0] = in->src[1];
		t.src[1] = in->src[0];
		return tgsi_insn_to_uir_ctx(s, ctx, &t);
	}

	/* SSG is sign(x): -1, 0 or +1. Two comparisons and a subtract, which
	 * gets the zero case right where a single SGE against zero does not -
	 * SGE(0, 0) is one, and sign(0) is zero. */
	if (in->opcode == T_SSG) {
		struct uir_insn *pos, *neg, *sub;
		uint32_t p1 = uir_alloc_virt(s);
		uint32_t n1 = uir_alloc_virt(s);
		struct uir_ref zero, pr, nr;

		if (in->nsrc != 1)
			return TGSI_XLAT_BAD_OPERANDS;
		zero = uir_imm1(0.0f);
		memset(&pr, 0, sizeof pr);
		pr.cls = UIR_REG_VIRT;
		pr.index = p1;
		pr.swizzle = 0xe4;
		nr = pr;
		nr.index = n1;

		/* 1 where 0 < x */
		pos = uir_emit(s, UIR_SLT);
		if (!pos)
			return TGSI_XLAT_BAD_OPERANDS;
		pos->type = UIR_F32;
		pos->writemask = in->dst.writemask;
		pos->dst.cls = UIR_REG_VIRT;
		pos->dst.index = p1;
		pos->dst.swizzle = 0xe4;
		pos->src[0] = zero;
		if (map_src(s, &in->src[0], &pos->src[1]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		pos->nsrc = 2;

		/* 1 where x < 0 */
		neg = uir_emit(s, UIR_SLT);
		if (!neg)
			return TGSI_XLAT_BAD_OPERANDS;
		neg->type = UIR_F32;
		neg->writemask = in->dst.writemask;
		neg->dst.cls = UIR_REG_VIRT;
		neg->dst.index = n1;
		neg->dst.swizzle = 0xe4;
		if (map_src(s, &in->src[0], &neg->src[0]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		neg->src[1] = zero;
		neg->nsrc = 2;

		sub = uir_emit(s, UIR_ADD);
		if (!sub)
			return TGSI_XLAT_BAD_OPERANDS;
		sub->type = UIR_F32;
		if (map_dst(s, &in->dst, &sub->dst))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		sub->writemask = in->dst.writemask;
		sub->src[0] = pr;
		sub->src[1] = nr;
		sub->src[1].negate = 1;
		sub->nsrc = 2;
		return TGSI_XLAT_OK;
	}

	/* SIN and COS have no instruction at all: the transcendental unit is
	 * RCP, RSQ, LOG, EXP and FRC, and the seventy-five USSE opcodes have
	 * no trig. So they are lowered the way every driver on hardware
	 * without trig lowers them - range reduction and a polynomial.
	 *
	 * Reduce with FRC: x/2pi + bias, take the fraction, scale back. The
	 * bias is 0.5 for sine and 0.75 for cosine, because cos(x) is
	 * sin(x + pi/2) and pi/2 is a quarter turn - so the two differ by one
	 * constant and share everything else.
	 *
	 * Then the sine series on the reduced angle. The parabola fit this
	 * used, a thousandth over the circle, drew trig visibly off.
	 *
	 * TGSI's SIN and COS are scalar: the source's x is used and the result
	 * replicated across the destination mask, which is what the swizzles
	 * below do. */
	if (in->opcode == T_SIN || in->opcode == T_COS) {
		static const float k_inv2pi = 0.15915494309189535f;
		static const float k_2pi = 6.28318530717958648f;
		static const float k_pi = 3.14159265358979324f;
		struct uir_insn *i0, *i1, *i2, *i3, *i4, *i5, *i7;
		uint32_t t = uir_alloc_virt(s);
		uint32_t y = uir_alloc_virt(s);
		struct uir_ref tx, yx;

		if (in->nsrc != 1)
			return TGSI_XLAT_BAD_OPERANDS;
		memset(&tx, 0, sizeof tx);
		tx.cls = UIR_REG_VIRT;
		tx.index = t;
		tx.swizzle = UIR_SWZ_XXXX;
		yx = tx;
		yx.index = y;

#define SIN_SCALAR(ins, op)						\
		do {							\
			(ins) = uir_emit(s, (op));			\
			if (!(ins))					\
				return TGSI_XLAT_BAD_OPERANDS;		\
			(ins)->type = UIR_F32;				\
			(ins)->writemask = 0x1;				\
			(ins)->dst.cls = UIR_REG_VIRT;			\
			(ins)->dst.swizzle = 0xe4;			\
		} while (0)

		/* t = frac(x * 1/2pi + bias) */
		SIN_SCALAR(i0, UIR_MAD);
		i0->dst.index = t;
		if (map_src(s, &in->src[0], &i0->src[0]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		i0->src[1] = uir_imm1(k_inv2pi);
		i0->src[2] = uir_imm1(in->opcode == T_COS ? 0.75f : 0.5f);
		i0->nsrc = 3;

		SIN_SCALAR(i1, UIR_FRC);
		i1->dst.index = t;
		i1->src[0] = tx;
		i1->nsrc = 1;

		/* x' = t * 2pi - pi, in [-pi, pi) */
		SIN_SCALAR(i2, UIR_MAD);
		i2->dst.index = t;
		i2->src[0] = tx;
		i2->src[1] = uir_imm1(k_2pi);
		i2->src[2] = uir_imm1(-k_pi);
		i2->nsrc = 3;

		/* sin(x') by its series to x'^15 on z = x'^2, Horner from the top:
		 * at most pi^17/17! (8e-7) from the truncation over [-pi, pi]. */
		SIN_SCALAR(i3, UIR_MUL);
		i3->dst.index = y;
		i3->src[0] = tx;
		i3->src[1] = tx;
		i3->nsrc = 2;
		{
			static const double fact[] = { 1.0, 6.0, 120.0, 5040.0,
				362880.0, 39916800.0, 6227020800.0,
				1307674368000.0 };
			int k;

			/* p = c15 * z + c13, then p = p * z + c(k) */
			SIN_SCALAR(i4, UIR_MAD);
			i4->dst.index = uir_alloc_virt(s);
			{
				uint32_t pv = i4->dst.index;
				struct uir_ref px = tx;

				px.index = pv;
				i4->src[0] = yx;
				i4->src[1] = uir_imm1((float)(-1.0 / fact[7]));
				i4->src[2] = uir_imm1((float)(1.0 / fact[6]));
				i4->nsrc = 3;
				for (k = 5; k >= 0; k--) {
					SIN_SCALAR(i5, UIR_MAD);
					i5->dst.index = pv;
					i5->src[0] = px;
					i5->src[1] = yx;
					i5->src[2] = uir_imm1((float)((k & 1 ? -1.0 :
								1.0) / fact[k]));
					i5->nsrc = 3;
				}
#undef SIN_SCALAR
				/* r = p * x' */
				i7 = uir_emit(s, UIR_MUL);
				if (!i7)
					return TGSI_XLAT_BAD_OPERANDS;
				i7->type = UIR_F32;
				if (map_dst(s, &in->dst, &i7->dst))
					return TGSI_XLAT_UNSUPPORTED_FILE;
				i7->writemask = in->dst.writemask;
				i7->src[0] = px;
				i7->src[1] = tx;
				i7->nsrc = 2;
			}
		}
		return TGSI_XLAT_OK;
	}

	/* DP2 has no instruction of its own either, and needs no transcendental
	 * to stand in: a.x*b.x + a.y*b.y is a two-channel multiply and one add
	 * of the two channels against each other, replicated the way the three
	 * and four-component dots already are. ioquake3's opengl2 renderer
	 * refuses to link without it. */
	if (in->opcode == T_DP2) {
		struct uir_insn *mul, *add;
		uint32_t t = uir_alloc_virt(s);

		if (in->nsrc != 2)
			return TGSI_XLAT_BAD_OPERANDS;
		mul = uir_emit(s, UIR_MUL);
		if (!mul)
			return TGSI_XLAT_BAD_OPERANDS;
		mul->type = UIR_F32;
		mul->writemask = 0x3;		/* x and y */
		mul->dst.cls = UIR_REG_VIRT;
		mul->dst.index = t;
		mul->dst.swizzle = 0xe4;
		if (map_src(s, &in->src[0], &mul->src[0]) ||
		    map_src(s, &in->src[1], &mul->src[1]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		mul->nsrc = 2;

		add = uir_emit(s, UIR_ADD);
		if (!add)
			return TGSI_XLAT_BAD_OPERANDS;
		add->type = UIR_F32;
		if (map_dst(s, &in->dst, &add->dst))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		add->writemask = in->dst.writemask;
		memset(&add->src[0], 0, sizeof(add->src[0]));
		add->src[0].cls = UIR_REG_VIRT;
		add->src[0].index = t;
		add->src[0].swizzle = 0x00;	/* .xxxx */
		memset(&add->src[1], 0, sizeof(add->src[1]));
		add->src[1].cls = UIR_REG_VIRT;
		add->src[1].index = t;
		add->src[1].swizzle = 0x55;	/* .yyyy */
		add->nsrc = 2;
		return TGSI_XLAT_OK;
	}

	/* POW has no instruction of its own: a^b is exp2(b * log2(a)), which
	 * the part already has both halves of. Both are scalar, so the
	 * intermediate is one channel of a fresh virtual register broadcast
	 * back out. glmark2's phong and blinn-phong shading both need it, and
	 * without it the whole fragment program was refused. */
	if (in->opcode == T_POW) {
		struct uir_insn *lg, *mul, *ex;
		uint32_t t = uir_alloc_virt(s);

		if (in->nsrc != 2)
			return TGSI_XLAT_BAD_OPERANDS;
		lg = uir_emit(s, UIR_LOG2);
		if (!lg)
			return TGSI_XLAT_BAD_OPERANDS;
		lg->type = UIR_F32;
		lg->writemask = 0x1;
		lg->dst.cls = UIR_REG_VIRT;
		lg->dst.index = t;
		lg->dst.swizzle = 0xe4;
		if (map_src(s, &in->src[0], &lg->src[0]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		lg->nsrc = 1;

		mul = uir_emit(s, UIR_MUL);
		if (!mul)
			return TGSI_XLAT_BAD_OPERANDS;
		mul->type = UIR_F32;
		mul->writemask = 0x1;
		mul->dst = lg->dst;
		if (map_src(s, &in->src[1], &mul->src[0]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		memset(&mul->src[1], 0, sizeof(mul->src[1]));
		mul->src[1].cls = UIR_REG_VIRT;
		mul->src[1].index = t;
		mul->src[1].swizzle = 0x00;	/* .xxxx */
		mul->nsrc = 2;

		ex = uir_emit(s, UIR_EXP2);
		if (!ex)
			return TGSI_XLAT_BAD_OPERANDS;
		ex->type = UIR_F32;
		if (map_dst(s, &in->dst, &ex->dst))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		ex->writemask = in->dst.writemask;
		memset(&ex->src[0], 0, sizeof(ex->src[0]));
		ex->src[0].cls = UIR_REG_VIRT;
		ex->src[0].index = t;
		ex->src[0].swizzle = 0x00;
		ex->nsrc = 1;
		return TGSI_XLAT_OK;
	}

	/* DIV has no instruction of its own: a/b is a * (1/b), and the
	 * reciprocal is per component here, so the whole thing is two
	 * instructions under the destination's own write mask. sway's
	 * clients want it - alacritty's fragment program is refused without
	 * it and the terminal never comes up. */
	if (in->opcode == T_DIV) {
		struct uir_insn *rc, *mul;
		uint32_t t = uir_alloc_virt(s);

		if (in->nsrc != 2)
			return TGSI_XLAT_BAD_OPERANDS;
		rc = uir_emit(s, UIR_RCP);
		if (!rc)
			return TGSI_XLAT_BAD_OPERANDS;
		rc->type = UIR_F32;
		rc->writemask = in->dst.writemask;
		rc->dst.cls = UIR_REG_VIRT;
		rc->dst.index = t;
		rc->dst.swizzle = 0xe4;
		if (map_src(s, &in->src[1], &rc->src[0]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		rc->nsrc = 1;

		mul = uir_emit(s, UIR_MUL);
		if (!mul)
			return TGSI_XLAT_BAD_OPERANDS;
		mul->type = UIR_F32;
		if (map_dst(s, &in->dst, &mul->dst))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		mul->writemask = in->dst.writemask;
		if (map_src(s, &in->src[0], &mul->src[0]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		memset(&mul->src[1], 0, sizeof(mul->src[1]));
		mul->src[1].cls = UIR_REG_VIRT;
		mul->src[1].index = t;
		mul->src[1].swizzle = 0xe4;
		mul->nsrc = 2;
		return TGSI_XLAT_OK;
	}

	/* TRUNC rounds towards zero, which floor does not: floor(-1.5) is -2
	 * where trunc(-1.5) is -1. So take the floor of the magnitude and put
	 * the sign back, which is what the select is for. */
	if (in->opcode == T_TRUNC) {
		struct uir_insn *fl, *cm;
		uint32_t t = uir_alloc_virt(s);

		if (in->nsrc != 1)
			return TGSI_XLAT_BAD_OPERANDS;
		fl = uir_emit(s, UIR_FLOOR);
		if (!fl)
			return TGSI_XLAT_BAD_OPERANDS;
		fl->type = UIR_F32;
		fl->writemask = in->dst.writemask;
		fl->dst.cls = UIR_REG_VIRT;
		fl->dst.index = t;
		fl->dst.swizzle = 0xe4;
		if (map_src(s, &in->src[0], &fl->src[0]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		fl->src[0].absolute = 1;
		fl->src[0].negate = 0;
		fl->nsrc = 1;

		/* src0 < 0 ? -floor(|src0|) : floor(|src0|) */
		cm = uir_emit(s, UIR_CMP);
		if (!cm)
			return TGSI_XLAT_BAD_OPERANDS;
		cm->type = UIR_F32;
		if (map_dst(s, &in->dst, &cm->dst))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		cm->writemask = in->dst.writemask;
		if (map_src(s, &in->src[0], &cm->src[0]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		memset(&cm->src[1], 0, sizeof(cm->src[1]));
		cm->src[1].cls = UIR_REG_VIRT;
		cm->src[1].index = t;
		cm->src[1].swizzle = 0xe4;
		cm->src[1].negate = 1;
		memset(&cm->src[2], 0, sizeof(cm->src[2]));
		cm->src[2].cls = UIR_REG_VIRT;
		cm->src[2].index = t;
		cm->src[2].swizzle = 0xe4;
		cm->nsrc = 3;
		return TGSI_XLAT_OK;
	}

	/* ROUND is round half to even: f = floor(x + 0.5), less one on a tie
	 * with f odd; from 2^23 up every float is an integer and x stands. */
	if (in->opcode == T_ROUND) {
		struct uir_ref x, v[8];
		static const enum uir_op op[9] = {
			UIR_ADD, UIR_FLOOR, UIR_FRC, UIR_SEQ, UIR_MUL, UIR_FRC,
			UIR_MUL, UIR_MAD, UIR_SGE
		};
		struct uir_insn *o;
		unsigned k, m = in->dst.writemask ? in->dst.writemask : 0xf;

		if (in->nsrc != 1 || map_src(s, &in->src[0], &x))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		for (k = 0; k < 8; k++)
			v[k] = uir_reg(UIR_REG_VIRT, uir_alloc_virt(s));
		for (k = 0; k < 11; k++) {
			o = uir_emit(s, k < 9 ? op[k] : k == 9 ? UIR_SUB : UIR_MAD);
			if (!o)
				return TGSI_XLAT_BAD_OPERANDS;
			o->type = UIR_F32;
			o->writemask = (uint8_t)m;
			o->nsrc = 2;
			switch (k) {
			case 0: o->dst = v[0]; o->src[0] = x;	/* t = x + .5 */
				o->src[1] = uir_imm1(0.5f); break;
			case 1: o->dst = v[1]; o->src[0] = v[0];	/* f */
				o->nsrc = 1; break;
			case 2: o->dst = v[2]; o->src[0] = v[0];	/* frc t */
				o->nsrc = 1; break;
			case 3: o->dst = v[2]; o->src[0] = v[2];	/* tie */
				o->src[1] = uir_imm1(0.0f); break;
			case 4: o->dst = v[3]; o->src[0] = v[1];	/* f / 2 */
				o->src[1] = uir_imm1(0.5f); break;
			case 5: o->dst = v[3]; o->src[0] = v[3];	/* odd / 2 */
				o->nsrc = 1; break;
			case 6: o->dst = v[3]; o->src[0] = v[2];
				o->src[1] = v[3]; break;
			case 7: o->dst = v[4]; o->src[0] = v[3];	/* r */
				o->src[1] = uir_imm1(-2.0f);
				o->src[2] = v[1]; o->nsrc = 3; break;
			case 8: o->dst = v[5]; o->src[0] = x;	/* big */
				o->src[0].absolute = 1; o->src[0].negate = 0;
				o->src[1] = uir_imm1(8388608.0f); break;
			case 9: o->dst = v[6]; o->src[0] = x;
				o->src[1] = v[4]; break;
			default:
				if (map_dst(s, &in->dst, &o->dst))
					return TGSI_XLAT_UNSUPPORTED_FILE;
				o->saturate = in->saturate;
				o->src[0] = v[5]; o->src[1] = v[6];
				o->src[2] = v[4]; o->nsrc = 3; break;
			}
		}
		return TGSI_XLAT_OK;
	}

	/* ceil(x) is -floor(-x). */
	if (in->opcode == T_CEIL) {
		struct uir_insn *fl, *mv;
		uint32_t t = uir_alloc_virt(s);

		if (in->nsrc != 1)
			return TGSI_XLAT_BAD_OPERANDS;
		fl = uir_emit(s, UIR_FLOOR);
		if (!fl)
			return TGSI_XLAT_BAD_OPERANDS;
		fl->type = UIR_F32;
		fl->writemask = in->dst.writemask;
		fl->dst.cls = UIR_REG_VIRT;
		fl->dst.index = t;
		fl->dst.swizzle = 0xe4;
		if (map_src(s, &in->src[0], &fl->src[0]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		fl->src[0].negate ^= 1;
		fl->nsrc = 1;

		mv = uir_emit(s, UIR_MOV);
		if (!mv)
			return TGSI_XLAT_BAD_OPERANDS;
		mv->type = UIR_F32;
		if (map_dst(s, &in->dst, &mv->dst))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		mv->writemask = in->dst.writemask;
		memset(&mv->src[0], 0, sizeof(mv->src[0]));
		mv->src[0].cls = UIR_REG_VIRT;
		mv->src[0].index = t;
		mv->src[0].swizzle = 0xe4;
		mv->src[0].negate = 1;
		mv->nsrc = 1;
		return TGSI_XLAT_OK;
	}

	/* KILL_IF discards where src0 < 0, which is UIR_KILL exactly. The
	 * shader has to say so: the backend keeps the depth write until after
	 * the kill, and cannot know to do that from the instruction alone. */
	/* KILL discards unconditionally: KILL_IF on a negative literal. */
	if (in->opcode == T_KILL) {
		struct uir_insn *k;
		unsigned c;

		k = uir_emit(s, UIR_KILL);
		if (!k)
			return TGSI_XLAT_BAD_OPERANDS;
		k->type = UIR_F32;
		k->writemask = 0xf;
		memset(&k->src[0], 0, sizeof(k->src[0]));
		k->src[0].cls = UIR_REG_IMM;
		k->src[0].swizzle = 0xe4;
		for (c = 0; c < 4; c++)
			k->src[0].imm[c] = -1.0f;
		k->nsrc = 1;
		s->uses_kill = 1;
		return TGSI_XLAT_OK;
	}

	if (in->opcode == T_KILL_IF) {
		struct uir_insn *k;

		if (in->nsrc != 1)
			return TGSI_XLAT_BAD_OPERANDS;
		k = uir_emit(s, UIR_KILL);
		if (!k)
			return TGSI_XLAT_BAD_OPERANDS;
		k->type = UIR_F32;
		k->writemask = 0xf;
		if (map_src(s, &in->src[0], &k->src[0]))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		k->nsrc = 1;
		s->uses_kill = 1;
		return TGSI_XLAT_OK;
	}

	/* END terminates the program. It becomes UIR_EMIT, which is what the
	 * backend turns into the output write and the .end flag on the last
	 * instruction - and a USSE program whose last instruction lacks .end
	 * runs on into whatever follows it in memory. */
	if (in->opcode == T_END) {
		struct uir_insn *out2 = uir_emit(s, UIR_EMIT);

		if (!out2)
			return TGSI_XLAT_BAD_OPERANDS;
		out2->type = UIR_F32;
		out2->writemask = 0xf;
		return TGSI_XLAT_OK;
	}

	/* There is deliberately no SUB case. TGSI_OPCODE_SUB was removed
	 * upstream - 17 is a gap in Mesa 26.2.1 - and Mesa lowers subtraction
	 * to ADD with a negated source before a driver ever sees it. A special
	 * case here would be dead code keyed to an opcode that no longer
	 * exists, which is what the first version of this file was. */
	return TGSI_XLAT_UNSUPPORTED_OPCODE;
}

enum tgsi_xlat_status tgsi_to_uir(struct uir_shader *s,
				  const struct tgsi_insn *insns, unsigned n,
				  unsigned *at)
{
	struct tgsi_xlat_ctx ctx;
	unsigned i;

	memset(&ctx, 0, sizeof(ctx));
	/* Claim every temporary the shader names before translating, so a
	 * scratch register taken for a lowered opcode sits above them all.
	 * TGSI temporaries map onto virtual registers by index, so one taken
	 * from the middle is the same register as a TEMP the shader has not
	 * mentioned yet. */
	for (i = 0; i < n; i++) {
		unsigned j;

		if (insns[i].dst.file == TGSI_F_TEMPORARY)
			ensure_virt(s, insns[i].dst.index);
		for (j = 0; j < insns[i].nsrc; j++)
			if (insns[i].src[j].file == TGSI_F_TEMPORARY)
				ensure_virt(s, insns[i].src[j].index);
	}
	for (i = 0; i < n; i++) {
		enum tgsi_xlat_status st =
			tgsi_insn_to_uir_ctx(s, &ctx, &insns[i]);

		if (st != TGSI_XLAT_OK) {
			if (at)
				*at = i;
			return st;
		}
	}
	/* An IF left open would produce a branch to a label that is never
	 * emitted, which the backend resolves to whatever follows. */
	if (ctx.depth) {
		if (at)
			*at = n;
		return TGSI_XLAT_CF_UNBALANCED;
	}
	return TGSI_XLAT_OK;
}
