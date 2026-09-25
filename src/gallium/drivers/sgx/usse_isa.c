/*
 * usse_isa.c - SGX535 USSE instruction encoder, decoder and printer
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "usse_isa.h"

#define GRP(w1)		(((w1) >> 27) & 0x1F)

/* The destination and source bank numberings agree except that the vendor
 * decoder swaps slots 3 and 4 between them. */
static const uint8_t src_bank_code[USSE_BANK_COUNT] = { 0, 1, 2, 3, 5, 6, 7, 4 };
static const uint8_t dst_bank_code[USSE_BANK_COUNT] = { 0, 1, 2, 4, 5, 0xFF, 7, 3 };
static const uint8_t src_bank_from[8] = { USSE_TEMP, USSE_OUT, USSE_PA, USSE_SA,
					  USSE_INDEX, USSE_CONST, USSE_IMMB,
					  USSE_INTERNAL };
static const uint8_t dst_bank_from[8] = { USSE_TEMP, USSE_OUT, USSE_PA, USSE_INDEX,
					  USSE_SA, USSE_CONST, USSE_INTERNAL,
					  USSE_INTERNAL };
/* SMP takes its coordinate from an extended src0 bank with its own order. */
static const uint8_t smp_s0_code[USSE_BANK_COUNT] = { 0, 2, 1, 3, 0xFF, 0xFF, 0xFF, 0xFF };

static const char *const bank_pfx[USSE_BANK_COUNT] = {
	"r", "o", "pa", "sa", "c", "#", "i", "r[il + #"
};

static const uint8_t smp_s0_from[4] = { USSE_TEMP, USSE_PA, USSE_OUT, USSE_SA };

/* Which source slots each modelled opcode reads. Unsized on purpose: with an
 * explicit [USSE_OP_COUNT] the assert below is a tautology, and that is how
 * both tables came to be two entries short of the enum - DSX and DSY were
 * added to the opcode list and not here - so every opcode from DSX on read
 * its neighbour's row. A DSX encoded without its second source, a sample
 * whose coordinate and state registers were never counted, and a listing
 * that rendered a branch as "wdf" were all that one gap. */
static const uint8_t op_srcs[] = {
	0x7, 0x7, 0x7, 0x6,		/* MAD ADM MSA SUBFLR   */
	0x2, 0x2, 0x2, 0x2,		/* RCP RSQ LOG EXP      */
	0x6,				/* DP                   */
	0x6, 0x6,			/* MIN MAX              */
	0x6, 0x6,			/* DSX DSY              */
	0x2, 0x7,			/* MOV MOVC             */
	0x6, 0x6,			/* PCKU8F32 UNPCKF32U8  */
	0x3,				/* SMP: src0 + src1     */
	0x0, 0x0, 0x0, 0x0, 0x0, 0x0,	/* LIMM SMLSI EMIT NOP BA BR */
	0x6, 0x0,			/* TEST WDF             */
	0x6,				/* PCKF16F32            */
	0x6, 0x6, 0x6,			/* UNPCKF32F16 U16 S16  */
	0x7,				/* EFO                  */
	0x6,				/* SOPWM                */
	0x0				/* RAW                  */
};

_Static_assert(sizeof op_srcs / sizeof op_srcs[0] == USSE_OP_COUNT,
	       "op_srcs[] must have one entry per opcode");

static const char *const op_names[] = {
	"fmad", "fadm", "fmsa", "fsubflr",
	"frcp", "frsq", "flog", "fexp",
	"fdp", "fmin", "fmax",
	"fdsx", "fdsy",
	"mov", "movc", "pcku8f32", "unpckf32u8", "smp", "mov", "smlsi", "emit", "nop",
	"ba", "br", "fadd", "wdf", "pckf16f32",
	"unpckf32f16", "unpckf32u16", "unpckf32s16",
	"efo", "sop2wm", "raw"
};
_Static_assert(sizeof op_names / sizeof op_names[0] == USSE_OP_COUNT,
	       "op_names[] must have one entry per opcode");

static int is_pck(unsigned op)
{
	return op == USSE_PCKU8F32 || op == USSE_UNPCKF32U8 ||
	       op == USSE_PCKF16F32 || op == USSE_UNPCKF32F16 ||
	       op == USSE_UNPCKF32U16 || op == USSE_UNPCKF32S16;
}

/* The PCK source-format field for the unpacks whose destination is f32. */
static unsigned unpck_src_fmt(unsigned op)
{
	switch (op) {
	case USSE_UNPCKF32F16: return 5;
	case USSE_UNPCKF32U16: return 3;
	case USSE_UNPCKF32S16: return 4;
	default:	       return 0;	/* u8 */
	}
}

const char *usse_op_name(unsigned op)
{
	return op < USSE_OP_COUNT ? op_names[op] : "?";
}

unsigned usse_op_srcs(unsigned op)
{
	return op < USSE_OP_COUNT ? op_srcs[op] : 0;
}

int usse_op_has_skipinv(unsigned op)
{
	switch (op) {
	case USSE_SMLSI: case USSE_EMIT: case USSE_NOP:
	case USSE_BA: case USSE_BR: case USSE_WDF: case USSE_RAW:
		return 0;
	default:
		return op < USSE_OP_COUNT;
	}
}

/* Only the arithmetic forms carry per-source negate and absolute bits; MOV,
 * MOVC, the pack and the sample forms reuse those bits for other fields. */
int usse_op_has_srcmod(unsigned op)
{
	switch (op) {
	case USSE_MAD: case USSE_ADM: case USSE_MSA: case USSE_SUBFLR:
	case USSE_RCP: case USSE_RSQ: case USSE_LOG: case USSE_EXP:
	case USSE_DSX: case USSE_DSY: case USSE_DP: case USSE_MIN: case USSE_MAX:
	case USSE_EFO:
		return 1;
	default:
		return 0;
	}
}

/* Which optional fields each form actually has a home for. The encoder and
 * the printer both consult this, so they cannot disagree. */
#define F_MASK	0x01
#define F_SYNCS	0x02
#define F_NOSCH	0x04
#define F_END	0x08
#define F_PRED	0x10

/* Whether the opcode names a destination register. Not the same question as
 * F_MASK: LIMM and TEST carry no write mask and still write one. */
int usse_op_has_dst(unsigned op)
{
	switch (op) {
	case USSE_MOV: case USSE_MOVC:
	case USSE_MAD: case USSE_ADM: case USSE_MSA: case USSE_SUBFLR:
	case USSE_RCP: case USSE_RSQ: case USSE_LOG: case USSE_EXP:
	case USSE_DSX: case USSE_DSY: case USSE_DP: case USSE_MIN: case USSE_MAX:
	case USSE_PCKU8F32: case USSE_UNPCKF32U8: case USSE_PCKF16F32:
	case USSE_UNPCKF32F16: case USSE_UNPCKF32U16: case USSE_UNPCKF32S16:
	case USSE_SMP: case USSE_LIMM: case USSE_TEST: case USSE_EFO:
	case USSE_SOPWM:
		return 1;
	default:
		return 0;
	}
}

static unsigned op_feat(unsigned op)
{
	switch (op) {
	case USSE_MOV: case USSE_MOVC:
	case USSE_MAD: case USSE_ADM: case USSE_MSA: case USSE_SUBFLR:
	case USSE_RCP: case USSE_RSQ: case USSE_LOG: case USSE_EXP:
	case USSE_DSX: case USSE_DSY: case USSE_DP: case USSE_MIN: case USSE_MAX: case USSE_PCKU8F32:
	case USSE_UNPCKF32U8: case USSE_PCKF16F32:
	case USSE_UNPCKF32F16: case USSE_UNPCKF32U16: case USSE_UNPCKF32S16:
		return F_MASK | F_SYNCS | F_NOSCH | F_END | F_PRED;
	case USSE_SMP:
		return F_MASK | F_SYNCS | F_PRED;
	case USSE_LIMM:
		return F_NOSCH | F_END | F_PRED;
	case USSE_EMIT:
		return F_END;
	case USSE_NOP:
		return F_SYNCS | F_END;
	case USSE_TEST:
		return F_PRED;
	/* useasm.c:7903 CheckFlags for an EFO admits only .skipinv, .nosched,
	 * a predicate and a repeat: w1[18] and w1[20] carry ISRC and DSRC, so
	 * the form has no .end and no .syncs, and w1[15:12] is the repeat
	 * count alone, so it has no write mask either. */
	case USSE_EFO:
		return F_NOSCH | F_PRED;
	/* No repeat and no .syncs: w1[21:20] and w1[14:11] carry the colour
	 * operator and the write mask, and the predicate is the short one. */
	case USSE_SOPWM:
		return F_NOSCH | F_END | F_PRED;
	case USSE_WDF:
		return 0;
	case USSE_BA: case USSE_BR:
		return F_PRED;
	default:
		return 0;
	}
}

static int op_has_repeat(unsigned op)
{
	return op == USSE_EFO || (op_feat(op) & F_MASK) != 0;
}

static void putf(uint32_t *w, unsigned hi, unsigned lo, uint32_t v)
{
	uint32_t m = (hi - lo == 31) ? 0xFFFFFFFFu : (((1u << (hi - lo + 1)) - 1) << lo);
	*w = (*w & ~m) | ((v << lo) & m);
}

static uint32_t getf(uint32_t w, unsigned hi, unsigned lo)
{
	return (w >> lo) & ((hi - lo == 31) ? 0xFFFFFFFFu : ((1u << (hi - lo + 1)) - 1));
}

/* Group and sub-selector for the plain ALU forms. */
static int alu_group(unsigned op, unsigned *grp, unsigned *sub)
{
	switch (op) {
	case USSE_MAD:    *grp = 0x00; *sub = 0; return 0;
	case USSE_ADM:    *grp = 0x00; *sub = 1; return 0;
	case USSE_MSA:    *grp = 0x00; *sub = 2; return 0;
	case USSE_SUBFLR: *grp = 0x00; *sub = 3; return 0;
	case USSE_RCP:    *grp = 0x01; *sub = 0; return 0;
	case USSE_RSQ:    *grp = 0x01; *sub = 1; return 0;
	case USSE_LOG:    *grp = 0x01; *sub = 2; return 0;
	case USSE_EXP:    *grp = 0x01; *sub = 3; return 0;
	case USSE_DP:     *grp = 0x02; *sub = 0; return 0;
	case USSE_MIN:    *grp = 0x03; *sub = 0; return 0;
	/* Group 0x04, sub 0 and 1. Corroborated by Imagination's compiler
	 * emitting fdsx at exactly this encoding for dFdx. */
	case USSE_DSX:    *grp = 0x04; *sub = 0; return 0;
	case USSE_DSY:    *grp = 0x04; *sub = 1; return 0;
	case USSE_MAX:    *grp = 0x03; *sub = 1; return 0;
	default: return -1;
	}
}

/* Register numbers per bank. The field carries 0..127, but the top four
 * temporaries are the internal registers i0..i3 under another name (useasm.c
 * CheckAndEncodeRegisterNumber, EURASIA_USE_NUM_TEMPS_MAPPED_TO_FPI) and the
 * constant bank has 64 entries (EURASIA_USE_FPCONSTANT_BANK_SIZE); a number
 * past either selects something else without a word said. */
static int chk_num(unsigned bank, unsigned num, const char *what,
		   const char **err)
{
	static char msg[96];
	unsigned max = 127;

	if (bank >= USSE_BANK_COUNT) { *err = "bad register bank"; return -1; }
	if (bank == USSE_TEMP)
		max = 123;
	else if (bank == USSE_CONST)
		max = 127;	/* c0..c63, then the global bank as g0..g63 */
	if (num <= max)
		return 0;
	snprintf(msg, sizeof msg, "%s register %s%u is past the %u the bank "
		 "holds", what, bank_pfx[bank], num, max);
	*err = msg;
	return -1;
}

/* Source 0 has no extended bank set, so an internal register there is one
 * of the top four temporaries (useasm.c GPIRegistersUseTempBank: the
 * dedicated bank exists only where the extended set does). */
static int s0_num(const struct usse_operand *s, unsigned *num, const char **err)
{
	if (s->bank == USSE_INTERNAL) {
		if (s->num > 3) {
			*err = "source 0 reaches internal registers i0..i3 only";
			return -1;
		}
		*num = s->num + 124;
		return 0;
	}
	if (s->bank != USSE_TEMP && s->bank != USSE_PA) {
		*err = "src0 can only address the temporary, primary attribute or internal bank";
		return -1;
	}
	*num = s->num;
	return 0;
}

/* EFO reaches the internal registers through the top four temporaries in
 * every operand slot, not through the extended bank: w1[19] carries ISRC
 * where a destination would hold DBEXT, and useasm.c:7994-7997 encodes all
 * three sources and the destination with the extension disabled. `which` is
 * 0 for the destination and 1..3 for source 0..2. */
static int efo_num(const struct usse_operand *o, unsigned which, unsigned *num,
		   unsigned *code, const char **err)
{
	static const uint8_t dst_ok[USSE_BANK_COUNT] = { 1, 1, 1, 0, 0, 0, 1, 1 };
	static const uint8_t s0_ok[USSE_BANK_COUNT]  = { 1, 0, 1, 0, 0, 0, 1, 0 };
	static const uint8_t s12_ok[USSE_BANK_COUNT] = { 1, 1, 1, 1, 0, 0, 1, 0 };
	static const uint8_t dst_code[USSE_BANK_COUNT] = { 0, 1, 2, 0, 0, 0, 0, 3 };
	static const uint8_t s12_code[USSE_BANK_COUNT] = { 0, 1, 2, 3, 0, 0, 0, 0 };
	const uint8_t *ok = which == 0 ? dst_ok : (which == 1 ? s0_ok : s12_ok);

	if (o->bank >= USSE_BANK_COUNT || !ok[o->bank]) {
		*err = which == 0 ? "efo destination bank" :
		       which == 1 ? "efo src0 takes the temporary, primary "
				    "attribute or internal bank only"
				  : "efo src1/src2 take the temporary, output, "
				    "primary attribute, secondary attribute or "
				    "internal bank only";
		return -1;
	}
	if (o->bank == USSE_INTERNAL) {
		if (o->num > 3) {
			*err = "internal register past i3";
			return -1;
		}
		*num = o->num + 124u;
		*code = 0;
		return 0;
	}
	if (chk_num(o->bank, o->num, which ? "efo source" : "efo destination", err))
		return -1;
	*num = o->num;
	*code = which == 0 ? dst_code[o->bank] :
		which == 1 ? (o->bank == USSE_PA) : s12_code[o->bank];
	return 0;
}

static int enc_efo(uint32_t *w0, uint32_t *w1, const struct usse_insn *in,
		   const char **err)
{
	unsigned num, code, i;

	if (in->end || in->syncstart) {
		*err = "an efo carries no .end and no .syncs";
		return -1;
	}
	if (in->mask > 1) {
		*err = "an efo carries no write mask";
		return -1;
	}
	if (in->repeat > USSE_EFO_MAX_REPEAT) {
		*err = "an efo repeats at most four times";
		return -1;
	}
	if (in->efo_dsrc > 3 || in->efo_isrc > 3 || in->efo_asrc > 3 ||
	    in->efo_msrc > 3) {
		*err = "efo source select out of range";
		return -1;
	}
	putf(w1, 31, 27, 0x07);
	if (efo_num(&in->dst, 0, &num, &code, err))
		return -1;
	putf(w0, 27, 21, num);
	putf(w1, 1, 0, code);
	if (efo_num(&in->src[0], 1, &num, &code, err))
		return -1;
	putf(w0, 20, 14, num);
	putf(w1, 2, 2, code);
	if (efo_num(&in->src[1], 2, &num, &code, err))
		return -1;
	putf(w0, 13, 7, num);
	putf(w0, 31, 30, code);
	if (efo_num(&in->src[2], 3, &num, &code, err))
		return -1;
	putf(w0, 6, 0, num);
	putf(w0, 29, 28, code);
	for (i = 0; i < 3; i++) {
		unsigned mod = (unsigned)in->src[i].neg | (in->src[i].abs << 1);

		putf(w1, 8 - 2 * i, 7 - 2 * i, mod);
	}
	putf(w1, 21, 20, in->efo_dsrc);
	putf(w1, 19, 18, in->efo_isrc);
	putf(w1, 17, 16, in->efo_asrc);
	putf(w1, 15, 14, in->efo_msrc);
	if (in->repeat)
		putf(w1, 13, 12, in->repeat - 1u);
	putf(w1, 11, 11, in->nosched);
	putf(w1, 10, 10, in->efo_wi0);
	putf(w1, 9, 9, in->efo_wi1);
	putf(w1, 22, 22, in->efo_a1lneg);
	putf(w1, 23, 23, in->skipinv);
	putf(w1, 26, 24, in->pred);
	return 0;
}

static int enc_src(uint32_t *w0, uint32_t *w1, unsigned slot,
		   const struct usse_operand *s, const char **err)
{
	unsigned code, num;

	if (chk_num(s->bank, s->num, "source", err))
		return -1;
	code = src_bank_code[s->bank];

	switch (slot) {
	case 0:
		if (s0_num(s, &num, err))
			return -1;
		putf(w0, 20, 14, num);
		putf(w1, 2, 2, s->bank == USSE_PA);
		putf(w1, 7, 7, s->neg);
		putf(w1, 8, 8, s->abs);
		return 0;
	case 1:
		putf(w0, 13, 7, s->num);
		putf(w0, 31, 30, code & 3);
		putf(w1, 17, 17, code >> 2);
		putf(w1, 5, 5, s->neg);
		putf(w1, 6, 6, s->abs);
		return 0;
	default:
		putf(w0, 6, 0, s->num);
		putf(w0, 29, 28, code & 3);
		putf(w1, 16, 16, code >> 2);
		putf(w1, 3, 3, s->neg);
		putf(w1, 4, 4, s->abs);
		return 0;
	}
}

static void dec_src(uint32_t w0, uint32_t w1, unsigned slot, struct usse_operand *s)
{
	memset(s, 0, sizeof *s);
	switch (slot) {
	case 0:
		s->num = getf(w0, 20, 14);
		s->bank = getf(w1, 2, 2) ? USSE_PA : USSE_TEMP;
		if (s->bank == USSE_TEMP && s->num >= 124) {
			s->bank = USSE_INTERNAL;
			s->num -= 124;
		}
		s->neg = getf(w1, 7, 7);
		s->abs = getf(w1, 8, 8);
		break;
	case 1:
		s->num = getf(w0, 13, 7);
		s->bank = src_bank_from[getf(w0, 31, 30) | (getf(w1, 17, 17) << 2)];
		s->neg = getf(w1, 5, 5);
		s->abs = getf(w1, 6, 6);
		break;
	default:
		s->num = getf(w0, 6, 0);
		s->bank = src_bank_from[getf(w0, 29, 28) | (getf(w1, 16, 16) << 2)];
		s->neg = getf(w1, 3, 3);
		s->abs = getf(w1, 4, 4);
		break;
	}
}

static int enc_dst(uint32_t *w0, uint32_t *w1, const struct usse_operand *d,
		   const char **err)
{
	unsigned code;

	if (d->bank >= USSE_BANK_COUNT || dst_bank_code[d->bank] == 0xFF) {
		*err = "bad destination bank";
		return -1;
	}
	if (chk_num(d->bank, d->num, "destination", err))
		return -1;
	code = dst_bank_code[d->bank];
	putf(w0, 27, 21, d->num);
	putf(w1, 1, 0, code & 3);
	putf(w1, 19, 19, code >> 2);
	return 0;
}

/* Iteration control: repeat mode counts, mask mode gates four iterations. */
static int enc_rep(uint32_t *w1, const struct usse_insn *in, const char **err)
{
	if (in->repeat) {
		if (in->repeat > 16) { *err = "repeat count above 16"; return -1; }
		putf(w1, 21, 21, 1);
		putf(w1, 15, 12, in->repeat - 1);
	} else {
		if (in->mask > 0xF) { *err = "write mask above 4 bits"; return -1; }
		putf(w1, 15, 12, in->mask);
	}
	return 0;
}

static void enc_common(uint32_t *w1, const struct usse_insn *in)
{
	putf(w1, 11, 11, in->nosched);
	putf(w1, 18, 18, in->end);
	putf(w1, 20, 20, in->syncstart);
	putf(w1, 23, 23, in->skipinv);
	putf(w1, 26, 24, in->pred);
}

int usse_encode(const struct usse_insn *in, uint64_t *out, const char **err)
{
	uint32_t w0 = 0, w1 = 0;
	unsigned grp, sub, i;
	const char *dummy = "";

	if (!err) err = &dummy;
	*err = NULL;
	if (in->op >= USSE_OP_COUNT) { *err = "unknown opcode"; return -1; }
	if (in->op == USSE_RAW) {
		*out = ((uint64_t)in->raw_w1 << 32) | in->imm;
		return 0;
	}

	/* Refuse rather than silently drop a modifier the form cannot hold. */
	if (!usse_op_has_srcmod(in->op))
		for (i = 0; i < 3; i++)
			if (in->src[i].neg || in->src[i].abs) {
				*err = "this form has no source negate/absolute";
				return -1;
			}

	if (alu_group(in->op, &grp, &sub) == 0) {
		putf(&w1, 31, 27, grp);
		putf(&w1, 10, 9, sub);
		if (enc_dst(&w0, &w1, &in->dst, err) || enc_rep(&w1, in, err))
			return -1;
		for (i = 0; i < 3; i++)
			if ((op_srcs[in->op] >> i) & 1)
				if (enc_src(&w0, &w1, i, &in->src[i], err))
					return -1;
		enc_common(&w1, in);
		*out = ((uint64_t)w1 << 32) | w0;
		return 0;
	}

	if (in->op == USSE_EFO) {
		if (enc_efo(&w0, &w1, in, err))
			return -1;
		*out = ((uint64_t)w1 << 32) | w0;
		return 0;
	}

	switch (in->op) {
	case USSE_SOPWM: {
		static const int8_t spred[8] = { 0, 1, 2, -1, -1, 3, -1, -1 };

		if (in->repeat || in->syncstart) {
			*err = "a sop2wm has no repeat and no .syncs";
			return -1;
		}
		if (in->pred > 7 || spred[in->pred] < 0) {
			*err = "a sop2wm takes p0, p1 or !p0 only";
			return -1;
		}
		if (in->sop_sel1 > 7 || in->sop_sel2 > 7 || in->sop_cop > 3 ||
		    in->sop_aop > 3 || in->sop_wmask > 0xF) {
			*err = "sop2wm field out of range";
			return -1;
		}
		putf(&w1, 31, 27, 0x12);
		if (enc_dst(&w0, &w1, &in->dst, err) ||
		    enc_src(&w0, &w1, 1, &in->src[1], err) ||
		    enc_src(&w0, &w1, 2, &in->src[2], err))
			return -1;
		/* After the sources: their modifier bits are the selectors. */
		putf(&w1, 26, 25, (uint32_t)spred[in->pred]);
		putf(&w1, 24, 24, in->sop_mod1);
		putf(&w1, 23, 23, in->skipinv);
		putf(&w1, 22, 22, in->nosched);
		putf(&w1, 21, 20, in->sop_cop);
		putf(&w1, 18, 18, in->end);
		putf(&w1, 15, 15, in->sop_mod2);
		putf(&w1, 14, 11, in->sop_wmask);
		putf(&w1, 10, 9, in->sop_aop);
		putf(&w1, 8, 6, in->sop_sel1);
		putf(&w1, 5, 3, in->sop_sel2);
		putf(&w1, 2, 2, 0);
		break;
	}

	case USSE_MOV:
		putf(&w1, 31, 27, 0x05);
		if (enc_dst(&w0, &w1, &in->dst, err) || enc_rep(&w1, in, err) ||
		    enc_src(&w0, &w1, 1, &in->src[1], err))
			return -1;
		enc_common(&w1, in);
		break;

	case USSE_MOVC:
		putf(&w1, 31, 27, 0x05);
		putf(&w1, 10, 8, 4);		/* float32 test data type */
		if (enc_dst(&w0, &w1, &in->dst, err) || enc_rep(&w1, in, err) ||
		    enc_src(&w0, &w1, 1, &in->src[1], err) ||
		    enc_src(&w0, &w1, 2, &in->src[2], err))
			return -1;
		if (chk_num(in->src[0].bank, in->src[0].num, "movc condition", err) ||
		    s0_num(&in->src[0], &i, err))
			return -1;
		putf(&w0, 20, 14, i);
		putf(&w1, 2, 2, in->src[0].bank == USSE_PA);
		putf(&w1, 7, 7, in->movc_test == USSE_MOVC_TNZ);
		putf(&w1, 22, 22, in->movc_test == USSE_MOVC_TN);
		enc_common(&w1, in);
		break;

	case USSE_UNPCKF32U8:
	case USSE_PCKU8F32:
	case USSE_PCKF16F32:
	case USSE_UNPCKF32F16:
	case USSE_UNPCKF32U16:
	case USSE_UNPCKF32S16:
		/* The byte mask has to cover the destination format: an f32
		 * whole, an f16 as one or both halves. useasm refuses anything
		 * else (EncodePackInstruction, "Invalid bytemask specified"). */
		if (in->op != USSE_PCKU8F32 && in->op != USSE_PCKF16F32 &&
		    in->bytemask != 0xF) {
			*err = "an f32 unpack destination takes bytemask1111 only";
			return -1;
		}
		if (in->op == USSE_PCKF16F32 && in->bytemask != 0xF &&
		    in->bytemask != 0xC && in->bytemask != 0x3) {
			*err = "an f16 pack destination takes bytemask 1111, 1100 or 0011";
			return -1;
		}
		/* The component is a byte offset into the source register and
		 * the source format bounds it: any byte for the 8-bit forms,
		 * 0 or 2 for a 16-bit one, 0 for a 32-bit one. The vendor's
		 * encoder refuses the rest outright (usp/hwinst.c
		 * HWInstEncodePCKUNPCKInstNonVec) and the part reads the
		 * wrong bytes, which is a channel that comes back zero
		 * rather than an error. */
		{
			unsigned sf = in->op == USSE_PCKU8F32 ||
				      in->op == USSE_PCKF16F32 ? 6u :
				      unpck_src_fmt(in->op);
			unsigned c1 = in->src[1].comp, c2 = in->src[2].comp;

			if ((sf == 3u || sf == 4u || sf == 5u) &&
			    ((c1 != 0 && c1 != 2) || (c2 != 0 && c2 != 2))) {
				*err = "a 16-bit pack source is at byte 0 or 2";
				return -1;
			}
			if (sf == 6u && (c1 || c2)) {
				*err = "a 32-bit pack source is at byte 0";
				return -1;
			}
		}
		putf(&w1, 31, 27, 0x08);
		/* The two format fields name the destination and the source;
		 * unpacking is the same instruction with them swapped.
		 * u8 is 0, f16 is 5 and f32 is 6. */
		putf(&w1, 8, 6, in->op == USSE_PCKU8F32 ? 0 :
				in->op == USSE_PCKF16F32 ? 5 : 6);
		putf(&w1, 11, 9, in->op == USSE_PCKU8F32 ||
				 in->op == USSE_PCKF16F32 ? 6 :
				 unpck_src_fmt(in->op));
		putf(&w1, 5, 2, in->bytemask);
		putf(&w0, 18, 18, in->scale);
		if (enc_dst(&w0, &w1, &in->dst, err) || enc_rep(&w1, in, err))
			return -1;
		if (chk_num(in->src[1].bank, in->src[1].num, "pack source", err) ||
		    chk_num(in->src[2].bank, in->src[2].num, "pack source", err))
			return -1;
		putf(&w0, 13, 7, in->src[1].num);
		putf(&w0, 31, 30, src_bank_code[in->src[1].bank] & 3);
		putf(&w1, 17, 17, src_bank_code[in->src[1].bank] >> 2);
		putf(&w0, 17, 16, in->src[1].comp);
		putf(&w0, 6, 0, in->src[2].num);
		putf(&w0, 29, 28, src_bank_code[in->src[2].bank] & 3);
		putf(&w1, 16, 16, src_bank_code[in->src[2].bank] >> 2);
		putf(&w0, 15, 14, in->src[2].comp);
		putf(&w1, 22, 22, in->nosched);
		putf(&w1, 18, 18, in->end);
		putf(&w1, 20, 20, in->syncstart);
		putf(&w1, 23, 23, in->skipinv);
		putf(&w1, 26, 24, in->pred);
		break;

	case USSE_SMP:
		/* SyncStart on a sample deschedules the task for good - the
		 * dependent read never lands and the wait on it never
		 * returns. Measured; refused here so it cannot come back. */
		if (in->syncstart) {
			*err = "a sample cannot carry syncstart";
			return -1;
		}
		/* Two of rev 1.2.1's errata, as useasm states them: a sample
		 * cannot be predicated (BRN25355, useasm.c:11438) and cannot
		 * repeat or take a mask other than .x (BRN26681,
		 * useasm.c:11255). */
		if (in->pred) {
			*err = "a sample cannot be predicated on this core (BRN25355)";
			return -1;
		}
		if (in->repeat || in->mask != 1) {
			*err = "a sample cannot repeat on this core (BRN26681)";
			return -1;
		}
		if (in->smp_drc > 1) {
			*err = "the part has two dependent read counters";
			return -1;
		}
		putf(&w1, 31, 27, 0x1C);
		if (in->smp_dim < 1 || in->smp_dim > 3) {
			*err = "sample coordinate dimension must be 1, 2 or 3";
			return -1;
		}
		putf(&w1, 11, 10, in->smp_dim - 1);
		if (in->smp_lodm > USSE_SMP_LODM_REPLACE) {
			*err = "only the bias and replace LOD modes are modelled";
			return -1;
		}
		putf(&w1, 9, 8, in->smp_lodm);
		putf(&w1, 1, 0, in->smp_drc & 3);
		/* The coordinate's format. The unit reads an f16 pair out of
		 * one register when this is set, and two f32 registers when
		 * it is not. */
		putf(&w1, 3, 3, in->smp_f16 ? 1 : 0);
		if (in->dst.bank != USSE_TEMP && in->dst.bank != USSE_PA) {
			*err = "sample destination must be a temporary or primary attribute";
			return -1;
		}
		if (chk_num(in->dst.bank, in->dst.num, "sample destination", err))
			return -1;
		putf(&w0, 27, 21, in->dst.num);
		putf(&w1, 7, 7, in->dst.bank == USSE_PA);
		if (in->src[0].bank >= USSE_BANK_COUNT ||
		    smp_s0_code[in->src[0].bank] == 0xFF) {
			*err = "sample coordinate bank not addressable by src0";
			return -1;
		}
		if (chk_num(in->src[0].bank, in->src[0].num, "sample coordinate", err) ||
		    chk_num(in->src[1].bank, in->src[1].num, "sample state", err))
			return -1;
		putf(&w0, 20, 14, in->src[0].num);
		putf(&w1, 2, 2, smp_s0_code[in->src[0].bank] & 1);
		putf(&w1, 18, 18, smp_s0_code[in->src[0].bank] >> 1);
		putf(&w0, 13, 7, in->src[1].num);
		putf(&w0, 31, 30, src_bank_code[in->src[1].bank] & 3);
		putf(&w1, 17, 17, src_bank_code[in->src[1].bank] >> 2);
		/* The LOD operand sits in the ordinary source-2 slot, as
		 * useasm's EncodeSMPInstruction places it (EncodeSrc2 with
		 * the extended bank set). Verified: "smp2dbias r0, pa0, sa4,
		 * r5" is 0xE0001504C0000205 and "smp2dreplace r4, pa2, sa7,
		 * sa9" is 0xE0001604F0808389 from useasm -target=sgx535. */
		if (in->smp_lodm) {
			unsigned code;

			/* Number and bank only: the modifier bits the other
			 * forms keep at w1[4:3] are the coordinate type here. */
			if (chk_num(in->src[2].bank, in->src[2].num,
				    "sample LOD", err))
				return -1;
			code = src_bank_code[in->src[2].bank];
			putf(&w0, 6, 0, in->src[2].num);
			putf(&w0, 29, 28, code & 3);
			putf(&w1, 16, 16, code >> 2);
		}
		if (enc_rep(&w1, in, err))
			return -1;
		putf(&w1, 20, 20, in->syncstart);
		putf(&w1, 23, 23, in->skipinv);
		putf(&w1, 26, 24, in->pred);
		break;

	/* TEST: an ALU operation whose result sets a predicate. The vector
	 * write is suppressed (w0[20] left at zero), so the destination is a
	 * placeholder - what the instruction produces is the predicate.
	 *
	 * The operands go in first: a source's neg and abs bits land on the
	 * channel-select and predicate-destination fields for this group, so
	 * the TEST fields have to be written over them. A modifier on a source
	 * therefore has nowhere to go and is refused. */
	case USSE_TEST:
		if (enc_dst(&w0, &w1, &in->dst, err))
			return -1;
		if (enc_src(&w0, &w1, 1, &in->src[1], err))
			return -1;
		if (enc_src(&w0, &w1, 2, &in->src[2], err))
			return -1;
		if (in->src[1].neg || in->src[1].abs ||
		    in->src[2].neg || in->src[2].abs) {
			*err = "test takes no source modifiers";
			return -1;
		}
		if (in->test_pdst > 3) {
			*err = "the part has four predicates";
			return -1;
		}
		/* useasm.c EncodeTestInstruction_Repeat: with a repeat mask
		 * other than .x the predicate written has to be p0. */
		if (in->mask != 1 && in->test_pdst) {
			*err = "a test with a repeat mask can only write p0";
			return -1;
		}
		putf(&w1, 31, 27, 0x09);
		putf(&w1, 26, 24, in->pred);
		putf(&w1, 23, 23, in->skipinv);
		putf(&w1, 15, 12, in->mask);
		putf(&w1, 11, 7, in->test_type);
		putf(&w1, 6, 4, in->test_chan);
		putf(&w1, 3, 2, in->test_pdst);
		putf(&w0, 19, 14, in->test_alu);
		putf(&w0, 20, 20, in->test_wr);
		break;

	case USSE_LIMM:
		putf(&w1, 31, 27, 0x1F);
		putf(&w1, 26, 24, 4);
		putf(&w1, 21, 20, 2);
		if (enc_dst(&w0, &w1, &in->dst, err))
			return -1;
		putf(&w0, 20, 0, in->imm & 0x1FFFFF);
		putf(&w1, 8, 4, (in->imm >> 21) & 0x1F);
		putf(&w1, 17, 12, (in->imm >> 26) & 0x3F);
		putf(&w1, 11, 9, in->pred);
		putf(&w1, 18, 18, in->end);
		putf(&w1, 22, 22, in->nosched);
		putf(&w1, 23, 23, in->skipinv);
		break;

	case USSE_SMLSI:
		putf(&w1, 31, 27, 0x1F);
		putf(&w1, 26, 24, 2);
		putf(&w1, 21, 20, 1);
		for (i = 0; i < 4; i++) {
			unsigned byte = in->moe_isswz[i] ? in->moe_swz[i]
							 : (unsigned)(in->moe_inc[i] & 0xFF);
			putf(&w0, 31 - 8 * i, 24 - 8 * i, byte);
			putf(&w1, 3 - i, 3 - i, in->moe_isswz[i] != 0);
		}
		break;

	case USSE_EMIT:
		putf(&w1, 31, 27, 0x1F);
		putf(&w1, 26, 24, 3);
		putf(&w1, 21, 20, 2);
		putf(&w1, 17, 16, 3);		/* constant in every captured emit */
		putf(&w1, 14, 12, in->emit_target);
		putf(&w1, 18, 18, in->end);
		putf(&w0, 31, 31, 1);
		putf(&w0, 29, 29, 1);
		putf(&w0, 21, 21, in->emit_freep);
		break;

	/* Wait for the dependent read the sampler started. Without it the
	 * program reads the texel register before the texture unit has
	 * written it. */
	case USSE_WDF:
		if (in->smp_drc > 1) {
			*err = "the part has two dependent read counters";
			return -1;
		}
		putf(&w1, 31, 27, 0x1F);
		putf(&w1, 26, 24, 1);
		putf(&w1, 21, 20, 2);
		putf(&w1, 1, 0, in->smp_drc & 3);
		break;

	case USSE_NOP:	/* word1 bit 23 is SyncStart here, not the end flag */
		putf(&w1, 31, 27, 0x1F);
		putf(&w1, 8, 6, 5);
		putf(&w1, 23, 23, in->syncstart);
		putf(&w1, 18, 18, in->end);
		break;

	case USSE_BA:
	case USSE_BR:
		putf(&w1, 31, 27, 0x1F);
		putf(&w1, 8, 6, in->op == USSE_BA ? 0 : 1);
		putf(&w1, 26, 24, in->pred);
		if (in->offset < -2048 || in->offset > 2047) {
			*err = "branch offset outside the 12-bit signed range";
			return -1;
		}
		putf(&w0, 11, 0, (uint32_t)in->offset & 0xFFF);
		break;

	default:
		*err = "opcode has no encoder";
		return -1;
	}

	*out = ((uint64_t)w1 << 32) | w0;
	return 0;
}

static void dec_common(uint32_t w1, struct usse_insn *o)
{
	o->nosched = getf(w1, 11, 11);
	o->end = getf(w1, 18, 18);
	o->syncstart = getf(w1, 20, 20);
	o->skipinv = getf(w1, 23, 23);
	o->pred = getf(w1, 26, 24);
	if (getf(w1, 21, 21))
		o->repeat = getf(w1, 15, 12) + 1;
	else
		o->mask = getf(w1, 15, 12);
}

int usse_decode(uint64_t word, struct usse_insn *o)
{
	uint32_t w0 = (uint32_t)word, w1 = (uint32_t)(word >> 32);
	unsigned grp = GRP(w1), sub = getf(w1, 10, 9), i;

	memset(o, 0, sizeof *o);

	switch (grp) {
	case 0x00: o->op = USSE_MAD + sub; break;
	case 0x01: o->op = USSE_RCP + sub; break;
	case 0x02: if (sub) return -1; o->op = USSE_DP; break;
	case 0x03: if (sub > 1) return -1; o->op = USSE_MIN + sub; break;
	case 0x04: if (sub > 1) return -1; o->op = USSE_DSX + sub; break;
	case 0x05:
		if (getf(w1, 10, 8) == 0)
			o->op = USSE_MOV;
		else if (getf(w1, 10, 8) == 4)
			o->op = USSE_MOVC;
		else
			return -1;
		break;
	case 0x07: {
		static const uint8_t s12_from[4] = { USSE_TEMP, USSE_OUT,
						     USSE_PA, USSE_SA };
		static const uint8_t d_from[4] = { USSE_TEMP, USSE_OUT,
						   USSE_PA, USSE_INTERNAL };
		struct usse_operand *s;

		o->op = USSE_EFO;
		o->efo_dsrc = (uint8_t)getf(w1, 21, 20);
		o->efo_isrc = (uint8_t)getf(w1, 19, 18);
		o->efo_asrc = (uint8_t)getf(w1, 17, 16);
		o->efo_msrc = (uint8_t)getf(w1, 15, 14);
		o->repeat = (uint8_t)(getf(w1, 13, 12) + 1u);
		o->nosched = (uint8_t)getf(w1, 11, 11);
		o->efo_wi0 = (uint8_t)getf(w1, 10, 10);
		o->efo_wi1 = (uint8_t)getf(w1, 9, 9);
		o->efo_a1lneg = (uint8_t)getf(w1, 22, 22);
		o->skipinv = (uint8_t)getf(w1, 23, 23);
		o->pred = (uint8_t)getf(w1, 26, 24);
		o->dst.bank = d_from[getf(w1, 1, 0)];
		o->dst.num = (uint8_t)getf(w0, 27, 21);
		o->src[0].bank = getf(w1, 2, 2) ? USSE_PA : USSE_TEMP;
		o->src[0].num = (uint8_t)getf(w0, 20, 14);
		o->src[1].bank = s12_from[getf(w0, 31, 30)];
		o->src[1].num = (uint8_t)getf(w0, 13, 7);
		o->src[2].bank = s12_from[getf(w0, 29, 28)];
		o->src[2].num = (uint8_t)getf(w0, 6, 0);
		for (i = 0; i < 3; i++) {
			unsigned mod = getf(w1, 8 - 2 * i, 7 - 2 * i);

			o->src[i].neg = (uint8_t)(mod & 1);
			o->src[i].abs = (uint8_t)((mod >> 1) & 1);
		}
		/* The top four of the temporary bank are i0..i3 in every slot.
		 * The destination's fourth bank code is the dedicated internal
		 * bank, which the vendor's own output does not use. */
		for (i = 0; i < 4; i++) {
			s = i ? &o->src[i - 1] : &o->dst;
			if (s->bank == USSE_TEMP && s->num >= 124) {
				s->bank = USSE_INTERNAL;
				s->num = (uint8_t)(s->num - 124u);
			}
		}
		return 0;
	}
	case 0x12: {
		static const uint8_t pred_of[4] = { 0, 1, 2, 5 };

		o->op = USSE_SOPWM;
		o->pred = pred_of[getf(w1, 26, 25)];
		o->sop_mod1 = (uint8_t)getf(w1, 24, 24);
		o->skipinv = (uint8_t)getf(w1, 23, 23);
		o->nosched = (uint8_t)getf(w1, 22, 22);
		o->sop_cop = (uint8_t)getf(w1, 21, 20);
		o->end = (uint8_t)getf(w1, 18, 18);
		o->sop_mod2 = (uint8_t)getf(w1, 15, 15);
		o->sop_wmask = (uint8_t)getf(w1, 14, 11);
		o->sop_aop = (uint8_t)getf(w1, 10, 9);
		o->sop_sel1 = (uint8_t)getf(w1, 8, 6);
		o->sop_sel2 = (uint8_t)getf(w1, 5, 3);
		o->mask = 1;
		dec_src(w0, w1, 1, &o->src[1]);
		dec_src(w0, w1, 2, &o->src[2]);
		o->src[1].neg = o->src[1].abs = 0;
		o->src[2].neg = o->src[2].abs = 0;
		o->dst.bank = dst_bank_from[getf(w1, 1, 0) |
					    (getf(w1, 19, 19) << 2)];
		o->dst.num = (uint8_t)getf(w0, 27, 21);
		return 0;
	}
	case 0x08: {
		unsigned df = getf(w1, 8, 6), sf = getf(w1, 11, 9);

		if (df == 0 && sf == 6)
			o->op = USSE_PCKU8F32;
		else if (df == 6 && sf == 0)
			o->op = USSE_UNPCKF32U8;
		else if (df == 5 && sf == 6)
			o->op = USSE_PCKF16F32;
		else if (df == 6 && sf == 5)
			o->op = USSE_UNPCKF32F16;
		else if (df == 6 && sf == 3)
			o->op = USSE_UNPCKF32U16;
		else if (df == 6 && sf == 4)
			o->op = USSE_UNPCKF32S16;
		else
			return -1;
		break;
	}
	case 0x09:
		o->op = USSE_TEST;
		o->test_type = (uint8_t)getf(w1, 11, 7);
		o->test_chan = (uint8_t)getf(w1, 6, 4);
		o->test_pdst = (uint8_t)getf(w1, 3, 2);
		o->test_alu = (uint8_t)getf(w0, 19, 14);
		o->test_wr = (uint8_t)getf(w0, 20, 20);
		o->mask = (uint8_t)getf(w1, 15, 12);
		o->skipinv = (uint8_t)getf(w1, 23, 23);
		o->pred = (uint8_t)getf(w1, 26, 24);
		dec_src(w0, w1, 1, &o->src[1]);
		dec_src(w0, w1, 2, &o->src[2]);
		o->src[1].neg = o->src[1].abs = 0;
		o->src[2].neg = o->src[2].abs = 0;
		o->dst.bank = dst_bank_from[getf(w1, 1, 0) |
					    (getf(w1, 19, 19) << 2)];
		o->dst.num = (uint8_t)getf(w0, 27, 21);
		return 0;
	case 0x1C:
		if (getf(w1, 9, 8) == 3 || getf(w1, 11, 10) == 3)
			return -1;
		o->op = USSE_SMP;
		break;
	case 0x1F:
		if (getf(w1, 21, 20) == 0 && getf(w1, 8, 6) == 0) o->op = USSE_BA;
		else if (getf(w1, 21, 20) == 0 && getf(w1, 8, 6) == 1) o->op = USSE_BR;
		else if (getf(w1, 21, 20) == 0 && getf(w1, 8, 6) == 5) o->op = USSE_NOP;
		else if (getf(w1, 21, 20) == 1 && getf(w1, 26, 24) == 2) o->op = USSE_SMLSI;
		else if (getf(w1, 21, 20) == 2 && getf(w1, 26, 24) == 4) o->op = USSE_LIMM;
		else if (getf(w1, 21, 20) == 2 && getf(w1, 26, 24) == 3) o->op = USSE_EMIT;
		else if (getf(w1, 21, 20) == 2 && getf(w1, 26, 24) == 1) {
			o->op = USSE_WDF;
			o->smp_drc = (uint8_t)getf(w1, 1, 0);
		} else return -1;
		break;
	default:
		return -1;
	}

	switch (o->op) {
	case USSE_LIMM:
		o->dst.num = getf(w0, 27, 21);
		o->dst.bank = dst_bank_from[getf(w1, 1, 0) | (getf(w1, 19, 19) << 2)];
		o->imm = getf(w0, 20, 0) | (getf(w1, 8, 4) << 21) | (getf(w1, 17, 12) << 26);
		o->pred = getf(w1, 11, 9);
		o->end = getf(w1, 18, 18);
		o->nosched = getf(w1, 22, 22);
		o->skipinv = getf(w1, 23, 23);
		return 0;
	case USSE_SMLSI:
		for (i = 0; i < 4; i++) {
			unsigned byte = getf(w0, 31 - 8 * i, 24 - 8 * i);
			o->moe_isswz[i] = getf(w1, 3 - i, 3 - i);
			if (o->moe_isswz[i])
				o->moe_swz[i] = (uint8_t)byte;
			else
				o->moe_inc[i] = (int8_t)byte;
		}
		return 0;
	case USSE_EMIT:
		o->emit_target = getf(w1, 14, 12);
		o->end = getf(w1, 18, 18);
		o->emit_freep = getf(w0, 21, 21);
		return 0;
	case USSE_NOP:
		o->syncstart = getf(w1, 23, 23);
		return 0;
	case USSE_BA:
	case USSE_BR:
		o->pred = getf(w1, 26, 24);
		o->offset = (int32_t)(getf(w0, 11, 0) << 20) >> 20;
		return 0;
	case USSE_SMP:
		o->smp_dim = getf(w1, 11, 10) + 1;
		o->smp_drc = getf(w1, 1, 0);
		o->dst.num = getf(w0, 27, 21);
		o->dst.bank = getf(w1, 7, 7) ? USSE_PA : USSE_TEMP;
		o->src[0].num = getf(w0, 20, 14);
		o->src[0].bank = smp_s0_from[getf(w1, 2, 2) | (getf(w1, 18, 18) << 1)];
		o->src[1].num = getf(w0, 13, 7);
		o->src[1].bank = src_bank_from[getf(w0, 31, 30) | (getf(w1, 17, 17) << 2)];
		o->syncstart = getf(w1, 20, 20);
		o->skipinv = getf(w1, 23, 23);
		o->pred = getf(w1, 26, 24);
		if (getf(w1, 21, 21)) o->repeat = getf(w1, 15, 12) + 1;
		else o->mask = getf(w1, 15, 12);
		o->smp_f16 = getf(w1, 3, 3);
		o->smp_lodm = (uint8_t)getf(w1, 9, 8);
		if (o->smp_lodm) {
			dec_src(w0, w1, 2, &o->src[2]);
			o->src[2].neg = o->src[2].abs = 0;
		}
		return 0;
	case USSE_PCKU8F32:
	case USSE_UNPCKF32U8:
	case USSE_PCKF16F32:
	case USSE_UNPCKF32F16:
	case USSE_UNPCKF32U16:
	case USSE_UNPCKF32S16:
		o->dst.num = getf(w0, 27, 21);
		o->dst.bank = dst_bank_from[getf(w1, 1, 0) | (getf(w1, 19, 19) << 2)];
		o->bytemask = getf(w1, 5, 2);
		o->scale = getf(w0, 18, 18);
		o->src[1].num = getf(w0, 13, 7);
		o->src[1].bank = src_bank_from[getf(w0, 31, 30) | (getf(w1, 17, 17) << 2)];
		o->src[1].comp = getf(w0, 17, 16);
		o->src[2].num = getf(w0, 6, 0);
		o->src[2].bank = src_bank_from[getf(w0, 29, 28) | (getf(w1, 16, 16) << 2)];
		o->src[2].comp = getf(w0, 15, 14);
		o->end = getf(w1, 18, 18);
		o->syncstart = getf(w1, 20, 20);
		o->nosched = getf(w1, 22, 22);
		o->skipinv = getf(w1, 23, 23);
		o->pred = getf(w1, 26, 24);
		if (getf(w1, 21, 21)) o->repeat = getf(w1, 15, 12) + 1;
		else o->mask = getf(w1, 15, 12);
		return 0;
	default:
		break;
	}

	o->dst.num = getf(w0, 27, 21);
	o->dst.bank = dst_bank_from[getf(w1, 1, 0) | (getf(w1, 19, 19) << 2)];
	for (i = 0; i < 3; i++)
		if ((op_srcs[o->op] >> i) & 1)
			dec_src(w0, w1, i, &o->src[i]);
	dec_common(w1, o);
	if (o->op == USSE_MOVC) {
		dec_src(w0, w1, 0, &o->src[0]);
		o->src[0].neg = o->src[0].abs = 0;
		o->movc_test = getf(w1, 22, 22) ? USSE_MOVC_TN
			     : (getf(w1, 7, 7) ? USSE_MOVC_TNZ : USSE_MOVC_TZ);
	}
	return 0;
}

/* --- text, in Imagination's disassembly syntax ------------------------- */

static char *put(char *p, char *end, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (p >= end)
		return p;
	va_start(ap, fmt);
	n = vsnprintf(p, (size_t)(end - p), fmt, ap);
	va_end(ap);
	return n < 0 ? p : (p + n > end ? end : p + n);
}

/* The vendor renders the upper half of the constant bank as the global bank. */
static char *put_reg(char *p, char *end, unsigned bank, unsigned num)
{
	if (bank == USSE_INDEX)
		return put(p, end, "r[il + #%u]", num);
	if (bank == USSE_CONST && num >= 64)
		return put(p, end, "g%u", num - 64);
	return put(p, end, "%s%u", bank_pfx[bank], num);
}

static char *put_src(char *p, char *end, const struct usse_operand *s, int pck)
{
	p = put_reg(p, end, s->bank, s->num);
	if (pck)
		p = put(p, end, ".%u", s->comp);
	if (s->neg)
		p = put(p, end, ".neg");
	if (s->abs)
		p = put(p, end, ".abs");
	return p;
}

static char *put_dst(char *p, char *end, const struct usse_insn *in)
{
	static const char ch[4] = { 'x', 'y', 'z', 'w' };
	unsigned i;

	p = put_reg(p, end, in->dst.bank, in->dst.num);
	/* The vendor leaves a full byte mask unsaid. */
	if (is_pck(in->op) && in->bytemask != 0xF)
		p = put(p, end, ".bytemask%u%u%u%u", (in->bytemask >> 3) & 1,
			(in->bytemask >> 2) & 1, (in->bytemask >> 1) & 1,
			in->bytemask & 1);
	if ((op_feat(in->op) & F_MASK) && !in->repeat && in->mask != 1) {
		p = put(p, end, ".");
		for (i = 0; i < 4; i++)
			if (in->mask & (1u << i))
				p = put(p, end, "%c", ch[i]);
	}
	return p;
}

void usse_text(const struct usse_insn *in, char *buf, size_t n)
{
	static const char *const pred_pfx[8] = {
		"", "p0 ", "p1 ", "p2 ", "p3 ", "!p0 ", "!p1 ", "Pn "
	};
	static const char *const movc_sfx[3] = { ".tz", ".tnz", ".tn" };
	char *p = buf, *end = buf + n;
	unsigned i, feat;

	if (!n)
		return;
	buf[0] = 0;
	feat = op_feat(in->op);

	if (in->op == USSE_SMLSI) {
		p = put(p, end, "smlsi ");
		for (i = 0; i < 4; i++) {
			if (in->moe_isswz[i]) {
				static const char c[4] = { 'x', 'y', 'z', 'w' };
				p = put(p, end, "swizzle(%c%c%c%c)",
					c[in->moe_swz[i] & 3], c[(in->moe_swz[i] >> 2) & 3],
					c[(in->moe_swz[i] >> 4) & 3], c[(in->moe_swz[i] >> 6) & 3]);
			} else {
				p = put(p, end, "#%d", in->moe_inc[i]);
			}
			p = put(p, end, ", ");
		}
		for (i = 0; i < 4; i++)
			p = put(p, end, "%s, ", in->moe_isswz[i] ? "swizzlemode"
								 : "incrementmode");
		put(p, end, "#0, #0, #0");
		return;
	}

	/* The vendor's own rendering, which the oracle compares against:
	 * "efo.skipinv o1= i1, i0 = m0, i1 = m1, a0=m0+m1, a1=i1+i0,
	 *  m0=src0*src1, m1=src0*src2, pa0, sa12, sa13". The adder line for
	 * ASRC 3 carries no comma between its halves; that is the
	 * disassembler's own spelling, not a slip. */
	if (in->op == USSE_EFO) {
		static const char *const dsel[4] = { "i0", "i1", "a0", "a1" };
		static const char *const isel[4][2] = {
			{ "a0", "a1" }, { "a1", "a0" },
			{ "m0", "m1" }, { "a0", "m1" }
		};
		static const char *const add[4][2] = {
			{ "a0=m0+m1",   "a1=%si1+i0" },
			{ "a0=m0+src2", "a1=%si1+i0" },
			{ "a0=i0+m0",   "a1=%si1+m1" },
			{ "a0=src0+src1", "a1=%ssrc2+src0" }
		};
		static const char *const mul[4] = {
			"m0=src0*src1, m1=src0*src2",
			"m0=src0*src1, m1=src0*src0",
			"m0=src1*src2, m1=src0*src0",
			"m0=src1*i0, m1=src0*i1"
		};
		const char *neg = in->efo_a1lneg ? "-" : "";

		p = put(p, end, "%sefo", pred_pfx[in->pred & 7]);
		if (in->skipinv) p = put(p, end, ".skipinv");
		if (in->nosched) p = put(p, end, ".nosched");
		if (in->repeat > 1) p = put(p, end, ".repeat%u", in->repeat);
		p = put(p, end, " ");
		p = put_reg(p, end, in->dst.bank, in->dst.num);
		p = put(p, end, "= %s, ", dsel[in->efo_dsrc & 3]);
		p = put(p, end, "%si0 = %s, ", in->efo_wi0 ? "" : "!",
			isel[in->efo_isrc & 3][0]);
		p = put(p, end, "%si1 = %s, ", in->efo_wi1 ? "" : "!",
			isel[in->efo_isrc & 3][1]);
		p = put(p, end, "%s%s", add[in->efo_asrc & 3][0],
			(in->efo_asrc & 3) == 3 ? " " : ", ");
		p = put(p, end, add[in->efo_asrc & 3][1], neg);
		p = put(p, end, ", %s", mul[in->efo_msrc & 3]);
		for (i = 0; i < 3; i++) {
			p = put(p, end, ", ");
			p = put_src(p, end, &in->src[i], 0);
		}
		return;
	}

	/* In the vendor's argument order: destination with its byte mask,
	 * the two sources, the two selectors, then the colour and alpha
	 * operators. */
	if (in->op == USSE_SOPWM) {
		static const char *const sel[8] = {
			"zero", "asat", "s1", "s1a", "undef", "undef", "s2", "s2a"
		};
		static const char *const op[4] = { "add", "sub", "min", "max" };
		unsigned bm = ((in->sop_wmask & USSE_SOP_WM_A) ? 8u : 0u) |
			      ((in->sop_wmask & USSE_SOP_WM_R) ? 4u : 0u) |
			      ((in->sop_wmask & USSE_SOP_WM_G) ? 2u : 0u) |
			      ((in->sop_wmask & USSE_SOP_WM_B) ? 1u : 0u);

		p = put(p, end, "%ssop2wm", pred_pfx[in->pred & 7]);
		if (in->skipinv) p = put(p, end, ".skipinv");
		if (in->nosched) p = put(p, end, ".nosched");
		if (in->end) p = put(p, end, ".end");
		p = put(p, end, " ");
		p = put_reg(p, end, in->dst.bank, in->dst.num);
		p = put(p, end, ".bytemask%u%u%u%u, ", (bm >> 3) & 1,
			(bm >> 2) & 1, (bm >> 1) & 1, bm & 1);
		p = put_src(p, end, &in->src[1], 0);
		p = put(p, end, ", ");
		p = put_src(p, end, &in->src[2], 0);
		put(p, end, ", %s%s, %s%s, %s, %s",
		    in->sop_mod1 ? "1-" : "", sel[in->sop_sel1 & 7],
		    in->sop_mod2 ? "1-" : "", sel[in->sop_sel2 & 7],
		    op[in->sop_cop & 3], op[in->sop_aop & 3]);
		return;
	}

	if (in->op == USSE_EMIT) {
		static const char *const tgt[8] = {
			"emitpix2", "emitpix2", "emitpix2", "emitpix2",
			"emitst", "emitvtx", "emitprimitive", "?"
		};
		p = put(p, end, "%s", tgt[in->emit_target & 7]);
		if (in->end) p = put(p, end, ".end");
		if (in->emit_freep) p = put(p, end, ".freep");
		/* The pixel form carries extra operands whose fields are not
		 * decoded; every encoding we can produce leaves them zero. */
		if (in->emit_target < 4)
			put(p, end, " #0 /* incp */, r0, #0, #0, #0x00000000");
		else
			put(p, end, " #0 /* incp */, #0");
		return;
	}

	p = put(p, end, "%s", (feat & F_PRED) ? pred_pfx[in->pred & 7] : "");

	if (in->op == USSE_SMP)
		p = put(p, end, "smp%ud%s", in->smp_dim,
			in->smp_lodm == USSE_SMP_LODM_BIAS ? "bias" :
			in->smp_lodm == USSE_SMP_LODM_REPLACE ? "replace" : "");
	else if (in->op == USSE_TEST && (in->test_alu >> 4) == 3)
		/* The bitwise unit's ops, as the vendor names the test by. */
		p = put(p, end, "%s", (in->test_alu & 0xF) < 8 ?
			(const char *const[]){ "and", "or", "xor", "shl", "shr",
					       "rol", "?", "asr" }[in->test_alu & 0xF] :
			"?");
	else
		p = put(p, end, "%s", op_names[in->op]);

	if (in->skipinv && usse_op_has_skipinv(in->op)) p = put(p, end, ".skipinv");
	if (in->syncstart && (feat & F_SYNCS)) p = put(p, end, ".syncs");
	if (in->nosched && (feat & F_NOSCH)) p = put(p, end, ".nosched");
	if (in->end && (feat & F_END)) p = put(p, end, ".end");
	if (in->op == USSE_MOVC) p = put(p, end, ".flt");
	if (is_pck(in->op) && in->scale) p = put(p, end, ".scale");
	if (in->repeat > 1 && op_has_repeat(in->op))
		p = put(p, end, ".repeat%u", in->repeat);
	if (in->op == USSE_MOVC) p = put(p, end, "%s", movc_sfx[in->movc_test % 3]);
	/* test<sign><combine><zero>, the vendor's own spelling: sign t/n/p
	 * from w1[11:10], combine o/a from w1[7], zero t/z/nz from w1[9:8]. */
	if (in->op == USSE_TEST) {
		static const char sign[4] = { 't', 'n', 'p', '?' };
		static const char *const zero[4] = { "t", "z", "nz", "?" };

		p = put(p, end, ".test%c%c%s.chan%u",
			sign[(in->test_type >> 3) & 3],
			(in->test_type & 1) ? 'a' : 'o',
			zero[(in->test_type >> 1) & 3], in->test_chan);
	}

	if (in->op == USSE_WDF) {
		put(p, end, " drc%u", in->smp_drc & 3);
		return;
	}
	if (in->op == USSE_NOP)
		return;

	if (in->op == USSE_BA || in->op == USSE_BR) {
		if (in->offset < 0)
			put(p, end, " -#0x%08X", (unsigned)-in->offset);
		else
			put(p, end, " #0x%08X", (unsigned)in->offset);
		return;
	}

	p = put(p, end, " ");
	/* The vector write is suppressed on a test, which the disassembly
	 * marks by negating the destination; the predicate it does write
	 * follows it. */
	if (in->op == USSE_TEST && !in->test_wr)
		p = put(p, end, "!");
	p = put_dst(p, end, in);
	if (in->op == USSE_TEST)
		p = put(p, end, ", p%u", in->test_pdst);

	if (in->op == USSE_LIMM) {
		put(p, end, ", #0x%08X", in->imm);
		return;
	}
	if (in->op == USSE_SMP) {
		p = put(p, end, ", ");
		p = put_src(p, end, &in->src[0], 0);
		if (in->smp_f16)
			p = put(p, end, ".flt16");
		p = put(p, end, ", ");
		p = put_src(p, end, &in->src[1], 0);
		if (in->smp_lodm) {
			p = put(p, end, ", ");
			p = put_src(p, end, &in->src[2], 0);
		}
		put(p, end, ", drc%u", in->smp_drc);
		return;
	}

	for (i = 0; i < 3; i++) {
		if (!((op_srcs[in->op] >> i) & 1))
			continue;
		p = put(p, end, ", ");
		p = put_src(p, end, &in->src[i], is_pck(in->op));
	}
	if (is_pck(in->op))
		put(p, end, ", nearest");
}
