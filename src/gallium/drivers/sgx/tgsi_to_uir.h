/* TGSI to UIR - the front end a Gallium driver needs.
 *
 * usse-cc compiles GLSL, which is not what a Gallium driver is handed. Gallium
 * hands a driver TGSI (or NIR, which Mesa can lower to TGSI), and the backend
 * that turns UIR into SGX535 machine code already exists and already runs on
 * silicon. So the missing link is exactly this: TGSI in, UIR out.
 *
 * The input is decoded TGSI rather than raw tokens. Token parsing is Mesa's
 * job and its result is a struct much like this one; keeping them separate
 * means this file is about the *mapping* - which is the part that needs the
 * hardware knowledge - and is testable without Mesa in the loop.
 *
 * Opcode numbers come from Mesa's own p_shader_tokens.h, extracted by
 * extract-opcodes.sh rather than transcribed.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _TGSI_TO_UIR_H_
#define _TGSI_TO_UIR_H_

#include "usse_ir.h"

/* TGSI_FILE_*, in Mesa's numbering. */
enum tgsi_file {
	TGSI_F_NULL = 0,
	TGSI_F_CONSTANT,
	TGSI_F_INPUT,
	TGSI_F_OUTPUT,
	TGSI_F_TEMPORARY,
	TGSI_F_SAMPLER,
	TGSI_F_ADDRESS,
	TGSI_F_IMMEDIATE,
	TGSI_F_SYSTEM_VALUE
};

/* A SYSTEM_VALUE operand is named by its TGSI semantic, not by its
 * declaration index: tgsi_parse.c rewrites the index from the declaration, and
 * a driver that synthesises one writes the semantic directly. FACE is the only
 * one this hardware has a source for - the ISP's backface bit - and it comes
 * out as +1.0 for a front-facing fragment and -1.0 otherwise, which is the
 * float form Mesa's FACE input takes. The number is Mesa's TGSI_SEMANTIC_FACE. */
#define TGSI_SEM_FACE	7

struct tgsi_src {
	enum tgsi_file file;
	unsigned index;
	unsigned char swizzle;		/* 2 bits per channel, 0xe4 identity */
	unsigned char negate, absolute;
	float imm[4];			/* when file is TGSI_F_IMMEDIATE */
};

struct tgsi_dst {
	enum tgsi_file file;
	unsigned index;
	unsigned char writemask;	/* bit0 = x .. bit3 = w */
};

/* TGSI_TEXTURE_*, in Mesa's numbering (p_shader_tokens.h). */
enum tgsi_tex_target {
	TGSI_TEX_BUFFER = 0,
	TGSI_TEX_1D,
	TGSI_TEX_2D,
	TGSI_TEX_3D,
	TGSI_TEX_CUBE,
	TGSI_TEX_RECT,
	TGSI_TEX_SHADOW1D,
	TGSI_TEX_SHADOW2D,
	TGSI_TEX_SHADOWRECT,
	TGSI_TEX_1D_ARRAY,
	TGSI_TEX_2D_ARRAY,
	TGSI_TEX_SHADOW1D_ARRAY,
	TGSI_TEX_SHADOW2D_ARRAY,
	TGSI_TEX_SHADOWCUBE,
	TGSI_TEX_2D_MSAA,
	TGSI_TEX_2D_ARRAY_MSAA,
	TGSI_TEX_CUBE_ARRAY,
	TGSI_TEX_SHADOWCUBE_ARRAY
};

struct tgsi_insn {
	unsigned opcode;		/* TGSI_OPCODE_*, Mesa's numbering */
	unsigned char saturate;
	/* What a sampling instruction samples, enum tgsi_tex_target, from
	 * the texture token of a TEX/TXP/TXL/TXB; zero (BUFFER) on anything
	 * else. A volume or cube sample reads three coordinate components;
	 * the translator refuses what the part has no descriptor for and
	 * what the driver has to lower first - a shadow target's comparison. */
	unsigned char tex_target;
	struct tgsi_dst dst;
	struct tgsi_src src[4];
	unsigned nsrc;
};

/* Coordinate components a sample of the target reads: three for a volume
 * or a cube, two otherwise. */
static inline unsigned tgsi_tex_coord_dim(unsigned char target)
{
	return target == TGSI_TEX_3D || target == TGSI_TEX_CUBE ||
	       target == TGSI_TEX_SHADOWCUBE || target == TGSI_TEX_CUBE_ARRAY
	       ? 3u : 2u;
}

/* Why a TGSI instruction could not be translated. */
enum tgsi_xlat_status {
	TGSI_XLAT_OK = 0,
	TGSI_XLAT_UNSUPPORTED_OPCODE,
	TGSI_XLAT_UNSUPPORTED_FILE,
	TGSI_XLAT_BAD_OPERANDS,
	TGSI_XLAT_CF_UNBALANCED,	/* ELSE or ENDIF with no IF, or too deep */
	TGSI_XLAT_CF_NO_LOOP,		/* BRK or CONT outside any loop */
	TGSI_XLAT_CF_NEEDS_CONTEXT,	/* control flow without a ctx */
	TGSI_XLAT_UNSUPPORTED_TARGET	/* a texture target not sampled here */
};

/* Control flow is not per-instruction: IF needs to know where its ELSE and
 * ENDIF will land, so the labels outlive the instruction that opened them.
 * This is that state. Depth is bounded because a shader that nests deeper than
 * this has other problems, and running off the end is reported rather than
 * scribbling. */
#define TGSI_MAX_CF_DEPTH	16

/* One stack for both constructs, with a kind, because BRK inside an IF inside
 * a loop has to leave the *loop*. A separate if-stack and loop-stack gets that
 * right only by accident, and a BRK that breaks the wrong block is a shader
 * that runs the wrong number of times rather than one that fails to build. */
enum tgsi_cf_kind { TGSI_CF_IF, TGSI_CF_LOOP };

struct tgsi_xlat_ctx {
	struct {
		enum tgsi_cf_kind kind;
		uint32_t a, b;		/* IF: else, endif. LOOP: top, break */
		int has_else;
	} cf[TGSI_MAX_CF_DEPTH];
	unsigned depth;
};

/* Translate one instruction, appending to the shader. Some TGSI opcodes expand
 * to more than one UIR instruction, so this may emit several. ctx may be NULL,
 * in which case control-flow opcodes are refused rather than mistranslated -
 * they cannot be handled without it. */
enum tgsi_xlat_status tgsi_insn_to_uir_ctx(struct uir_shader *s,
					   struct tgsi_xlat_ctx *ctx,
					   const struct tgsi_insn *in);

enum tgsi_xlat_status tgsi_insn_to_uir(struct uir_shader *s,
				       const struct tgsi_insn *in);

/* Translate a whole instruction list. On failure *at is the index that failed. */
enum tgsi_xlat_status tgsi_to_uir(struct uir_shader *s,
				  const struct tgsi_insn *insns, unsigned n,
				  unsigned *at);

const char *tgsi_xlat_status_name(enum tgsi_xlat_status st);

/* Exposed for the test: is this TGSI opcode translatable at all? */
int tgsi_opcode_supported(unsigned opcode);

/* The mapping table itself, so a test can check the numbers this file actually
 * uses against Mesa's rather than against a second copy of them. A parallel
 * list in the test was the first attempt and it verified nothing: renumbering
 * an opcode here left the test passing. */
struct tgsi_uir_map {
	const char *name;	/* the TGSI mnemonic, for looking Mesa's up */
	unsigned tgsi;		/* the number this file believes */
	int uir;		/* enum uir_op */
	unsigned nsrc;
};

const struct tgsi_uir_map *tgsi_uir_mapping(unsigned *n);

#endif
