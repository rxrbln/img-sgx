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
#define T_MIN	12
#define T_MAX	13
#define T_SLT	14
#define T_SGE	15
#define T_MAD	16
/* 17 is a gap: TGSI_OPCODE_SUB was removed upstream. */
#define T_END	117	/* aka HALT - the program terminator */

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
	{ "MIN", T_MIN, UIR_MIN, 2 },
	{ "MAX", T_MAX, UIR_MAX, 2 },
	{ "SLT", T_SLT, UIR_SLT, 2 },
	{ "SGE", T_SGE, UIR_SGE, 2 },
	{ "MAD", T_MAD, UIR_MAD, 3 },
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

	if (opcode == T_END)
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

enum tgsi_xlat_status tgsi_insn_to_uir(struct uir_shader *s,
				       const struct tgsi_insn *in)
{
	struct uir_insn *out;
	unsigned i, j;

	if (!s || !in)
		return TGSI_XLAT_BAD_OPERANDS;

	for (i = 0; i < direct_n; i++) {
		if (direct[i].tgsi != in->opcode)
			continue;
		if (in->nsrc != direct[i].nsrc)
			return TGSI_XLAT_BAD_OPERANDS;

		out = uir_emit(s, (enum uir_op)direct[i].uir);
		if (!out)
			return TGSI_XLAT_BAD_OPERANDS;
		out->type = UIR_F32;
		out->saturate = in->saturate;
		out->writemask = in->dst.writemask ? in->dst.writemask : 0xf;
		if (map_dst(s, &in->dst, &out->dst))
			return TGSI_XLAT_UNSUPPORTED_FILE;
		for (j = 0; j < in->nsrc; j++)
			if (map_src(s, &in->src[j], &out->src[j]))
				return TGSI_XLAT_UNSUPPORTED_FILE;
		out->nsrc = in->nsrc;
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
	unsigned i;

	for (i = 0; i < n; i++) {
		enum tgsi_xlat_status st = tgsi_insn_to_uir(s, &insns[i]);

		if (st != TGSI_XLAT_OK) {
			if (at)
				*at = i;
			return st;
		}
	}
	return TGSI_XLAT_OK;
}
