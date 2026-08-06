/*
 * usse-core.c - USSE (PowerVR SGX Series5 / SGX535) instruction decoder
 *
 * Decodes 64-bit USSE instructions into the text form used by Imagination's
 * own Series5 disassembler, so that output can be diffed directly against
 * both the vendor tool and the published SGX540 microkernel disassembly.
 *
 * Field layout was derived from upstream/usse-docs/USSE_ISA.txt and refined
 * by exhaustive single-bit probing of the vendor decoder (see README.md).
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include "usse.h"

const char *const usp_opcode_name[USP_OPCODE_COUNT] = {
	"INVALID", "MAD", "ADM", "MSA", "FRC", "RCP", "RSQ", "LOG", "EXP", "DP",
	"DDP", "DDPC", "MIN", "MAX", "DSX", "DSY", "MOVC", "FMAD16", "EFO",
	"PCKUNPCK", "TEST", "AND", "OR", "XOR", "SHL", "ROL", "SHR", "ASR",
	"RLP", "TESTMASK", "SOP2", "SOP3", "SOPWM", "IMA8", "IMA16", "IMAE",
	"ADIF", "BILIN", "FIRV", "FIRH", "DOT3", "DOT4", "FPMA", "SMP",
	"SMPBIAS", "SMPREPLACE", "SMPGRAD", "LD", "ST", "BA", "BR", "LAPC",
	"SETL", "SAVL", "NOP", "SMOA", "SMR", "SMLSI", "SMBO", "IMO", "SETFC",
	"IDF", "WDF", "SETM", "EMIT", "LIMM", "LOCK", "RELEASE", "LDR", "STR",
	"WOP", "PCOEFF", "PTOFF", "ATST8", "DEPTHF"
};

const char *const usse_bank_name[9] = {
	"r", "o", "pa", "sa", "idx", "c", "#", "i", "ireg"
};

/* ------------------------------------------------------------------ */
/* string builder							      */

struct sb {
	char *p;
	size_t left;
	int trunc;
};

static void sb_init(struct sb *s, char *buf, size_t len)
{
	s->p = buf; s->left = len; s->trunc = 0;
	if (len) buf[0] = 0;
}

static void sbs(struct sb *s, const char *str)
{
	size_t n = strlen(str);
	if (n + 1 > s->left) { s->trunc = 1; n = s->left ? s->left - 1 : 0; }
	memcpy(s->p, str, n);
	s->p += n; s->left -= n;
	if (s->left) *s->p = 0;
}

static void sbf(struct sb *s, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

static void sbf(struct sb *s, const char *fmt, ...)
{
	char tmp[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	sbs(s, tmp);
}

/* ------------------------------------------------------------------ */
/* common field extraction					              */

/* Predicate, 3-bit form at w1[26:24] (most instructions). */
static const char *const pred3[8] = {
	"", "p0 ", "p1 ", "p2 ", "p3 ", "!p0 ", "!p1 ", "Pn "
};
/* Predicate, 2-bit form at w1[26:25] (IMA16/IMAE/IMA8/FPMA/SOP...). */
static const char *const pred2[4] = { "", "p0 ", "p1 ", "!p0 " };

/* Source-operand bank, 3-bit {ext, w0 pair}. */
static const char *const sbank[8] = { "r", "o", "pa", "sa", NULL, "c", NULL, "i" };
/* Destination bank, 3-bit {w1[19], w1[1:0]}. */
static const char *const dbank[8] = { "r", "o", "pa", NULL, "sa", "c", NULL, "i" };

struct operand {
	int bank;		/* 0..7 in the respective ordering */
	unsigned num;
	int neg, abs;
	const char *fmtsuf;	/* extra suffix such as ".low" */
};

/* An indexed operand packs {bank, index-register, offset} into the
 * register-number field. In F16 mode every subfield shifts down one bit
 * because bit 0 then selects the 16-bit half. */
static void emit_indexed(struct sb *s, unsigned num, int f16)
{
	static const char *const bk[4] = { "r", "o", "pa", "sa" };
	if (f16)
		sbf(s, "%s[i%c + #%u]", bk[BF(num, 5, 4)],
		    BIT(num, 3) ? 'h' : 'l', BF(num, 2, 0));
	else
		sbf(s, "%s[i%c + #%u]", bk[BF(num, 6, 5)],
		    BIT(num, 4) ? 'h' : 'l', BF(num, 3, 0));
}

/* f16: 0 = plain 32-bit operand, 1 = the instruction is in F16 mode, where
 * bit 6 of the number marks the operand as a 16-bit half-register.
 * 2 = as 1 but the vendor omits the component index (DP group). */
static const char *src_tail;	/* format suffix printed after .neg/.abs */
static int src0_alias;		/* source 0 aliases i0..i3 at the bank top */

static void emit_src_f(struct sb *s, int bank, unsigned num, int neg, int ab,
		       const char *suf, int f16)
{
	int half = f16 && BIT(num, 6) && bank != 6 && bank != 5;
	unsigned n = half && bank != 4 ? BF(num, 5, 1) : num;
	int alias = 0;

	if (src0_alias && bank == 0) {		/* temp bank only */
		if (half) {
			if (num >= 124) { alias = 1; n = (num - 124) >> 1; }
		} else if (f16) {
			if (num >= 60 && num < 64) { alias = 1; n = num - 60; }
		} else if (num >= 124) {
			alias = 1; n = num - 124;
		}
	}
	if (alias)
		sbf(s, "i%u", n);
	else if (bank == 4)		/* indexed */
		emit_indexed(s, num, f16);
	else if (bank == 6)		/* immediate */
		sbf(s, "#%u", n);
	else if (bank == 5)		/* special bank: constants, then globals */
		sbf(s, n < 64 ? "c%u" : "g%u", n < 64 ? n : n - 64);
	else
		sbf(s, "%s%u", sbank[bank], n);
	if (suf) sbs(s, suf);
	if (neg) sbs(s, ".neg");
	if (ab) sbs(s, ".abs");
	if (src_tail) { sbs(s, src_tail); src_tail = NULL; }
	if (half) {
		unsigned comp = bank == 4 ? 0 : BIT(num, 0) * 2;
		if (f16 == 2 && !comp) sbs(s, ".flt16");
		else sbf(s, ".flt16.%u", comp);
	}
}

static void emit_src(struct sb *s, int bank, unsigned num, int neg, int ab,
		     const char *suf)
{
	emit_src_f(s, bank, num, neg, ab, suf, 0);
}

static void emit_dst(struct sb *s, int bank, unsigned num)
{
	if (bank == 3)
		emit_indexed(s, num, 0);
	else if (bank == 6)
		sbf(s, "i.%s%s", BIT(num, 0) ? "l" : "", BIT(num, 1) ? "h" : "");
	else if (bank == 5)
		sbf(s, num < 64 ? "c%u" : "g%u", num < 64 ? num : num - 64);
	else
		sbf(s, "%s%u", dbank[bank], num);
}

/* destination write-mask suffix; mask 1 renders as nothing, 0 as a bare dot */
static void emit_mask(struct sb *s, unsigned mask)
{
	static const char ch[4] = { 'x', 'y', 'z', 'w' };
	char t[8];
	int n = 0, i;
	if (mask == 1) return;
	t[n++] = '.';
	for (i = 0; i < 4; i++)
		if (mask & (1u << i)) t[n++] = ch[i];
	t[n] = 0;
	sbs(s, t);
}

/* repeat / write-mask handling shared by the "standard" ALU encodings:
 * w1[21] selects repeat mode, w1[15:12] is then a count, else a mask. */
static void emit_repeat(struct sb *s, uint32_t w1)
{
	if (BIT(w1, 21)) {
		unsigned n = BF(w1, 15, 12) + 1;
		if (n > 1) sbf(s, ".repeat%u", n);
	}
}

static void emit_dstmask(struct sb *s, uint32_t w1)
{
	if (!BIT(w1, 21)) emit_mask(s, BF(w1, 15, 12));
}

/* skipinv / syncs / nosched / end, in the order the vendor prints them */
static void emit_stdmods(struct sb *s, uint32_t w1, int has_nosched)
{
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 20)) sbs(s, ".syncs");
	if (has_nosched && BIT(w1, 11)) sbs(s, ".nosched");
	if (BIT(w1, 18)) sbs(s, ".end");
}

/* ------------------------------------------------------------------ */

static int src_bank(uint32_t w0, uint32_t w1, int which)
{
	switch (which) {
	case 1: return (BIT(w1, 17) << 2) | BF(w0, 31, 30);
	case 2: return (BIT(w1, 16) << 2) | BF(w0, 29, 28);
	}
	return 0;
}

/* An immediate source-2 borrows the (otherwise unused) source-0 field for
 * its upper seven bits, giving a 14-bit constant. */
static unsigned src2_imm(uint32_t w0)
{
	return BF(w0, 6, 0) | (BF(w0, 20, 14) << 7);
}

/* Source 0 carries only one bank bit; temp numbers 124..127 alias the four
 * internal registers. */
static void emit_src0_f(struct sb *s, uint32_t w0, uint32_t w1, int neg, int ab,
			const char *suf, int f16)
{
	src0_alias = 1;
	emit_src_f(s, BIT(w1, 2) ? 2 : 0, BF(w0, 20, 14), neg, ab, suf, f16);
	src0_alias = 0;
}

/* The opcodes flagged CanUseExtSrc0Banks order the source-0 bank differently */
static void emit_src0_ext(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const bb[4] = { "r", "pa", "o", "sa" };
	sbf(s, "%s%u", bb[(BIT(w1, 19) << 1) | BIT(w1, 2)], BF(w0, 20, 14));
}

static void emit_src0(struct sb *s, uint32_t w0, uint32_t w1, int neg, int ab,
		      const char *suf)
{
	emit_src0_f(s, w0, w1, neg, ab, suf, 0);
}

/* ------------------------------------------------------------------ */
/* opcode classification						      */

enum usp_opcode usse_classify(const struct usse_insn *in)
{
	uint32_t w1 = in->w1, w0 = in->w0;
	unsigned op = BF(w1, 31, 27);

	switch (op) {
	case 0x00: return (enum usp_opcode)(USP_MAD + BF(w1, 10, 9));
	case 0x01: return (enum usp_opcode)(USP_RCP + BF(w1, 10, 9));
	case 0x02:
		if (BF(w1, 10, 9) == 3) return USP_INVALID;
		return (enum usp_opcode)(USP_DP + BF(w1, 10, 9));
	case 0x03:
		if (BF(w1, 10, 9) >= 2) return USP_INVALID;
		return (enum usp_opcode)(USP_MIN + BF(w1, 10, 9));
	case 0x04:
		if (BF(w1, 10, 9) >= 2) return USP_INVALID;
		return (enum usp_opcode)(USP_DSX + BF(w1, 10, 9));
	case 0x05: return USP_MOVC;
	case 0x06: return BF(w1, 10, 9) == 0 ? USP_FMAD16 : USP_INVALID;
	case 0x07: return USP_EFO;
	case 0x08: return USP_PCKUNPCK;
	case 0x09: return USP_TEST;
	case 0x0A: return BIT(w1, 3) ? USP_OR : USP_AND;
	case 0x0B: return USP_XOR;
	case 0x0C: return BIT(w1, 3) ? USP_ROL : USP_SHL;
	case 0x0D: return BIT(w1, 3) ? USP_ASR : USP_SHR;
	case 0x0E: return USP_RLP;
	case 0x0F: return USP_TESTMASK;
	case 0x10: return USP_SOP2;
	case 0x11: return USP_SOP3;
	case 0x12: return USP_SOPWM;
	case 0x13: return USP_IMA8;
	case 0x14: return USP_IMA16;
	case 0x15: return USP_IMAE;
	case 0x16:
		switch (BF(w1, 21, 20)) {
		case 0: return USP_ADIF;
		case 2: return USP_BILIN;
		case 3: return USP_FIRV;
		}
		return USP_INVALID;
	case 0x17: return USP_FIRH;
	case 0x18: return BIT(w1, 24) ? USP_DOT4 : USP_DOT3;
	case 0x19: return USP_FPMA;
	case 0x1A: case 0x1B: return USP_INVALID;
	case 0x1C: return (enum usp_opcode)(USP_SMP + BF(w1, 9, 8));
	case 0x1D: return USP_LD;
	case 0x1E: return USP_ST;
	case 0x1F:
		switch (BF(w1, 21, 20)) {
		case 0:
			switch (BF(w1, 8, 6)) {
			case 0: return USP_BA;
			case 1: return USP_BR;
			case 2: return USP_LAPC;
			case 3: return USP_SETL;
			case 4: return USP_SAVL;
			case 5: return USP_NOP;
			}
			return USP_INVALID;
		case 1:
			switch (BF(w1, 26, 24)) {
			case 0: return USP_SMOA;
			case 1: return USP_SMR;
			case 2: return USP_SMLSI;
			case 3: return USP_SMBO;
			case 4: return USP_IMO;
			case 5: return USP_SETFC;
			}
			return USP_INVALID;
		case 2:
			switch (BF(w1, 26, 24)) {
			case 0: return USP_IDF;
			case 1: return USP_WDF;
			case 2: return USP_SETM;
			case 3: return USP_EMIT;
			case 4: return USP_LIMM;
			case 5: return BIT(w0, 1) ? USP_RELEASE : USP_LOCK;
			case 6: return BIT(w1, 19) ? USP_STR : USP_LDR;
			case 7: return USP_WOP;
			}
			return USP_INVALID;
		case 3:
			switch (BF(w1, 26, 24)) {
			case 0: return BIT(w1, 15) ? USP_PTOFF : USP_PCOEFF;
			case 1: return USP_ATST8;
			case 3: return USP_DEPTHF;
			}
			return USP_INVALID;
		}
		return USP_INVALID;
	}
	return USP_INVALID;
}

/* ------------------------------------------------------------------ */
/* per-group formatting						      */

/* group 0x00: MAD / ADM / MSA / FRC */
static void dis_mad(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const nm[4] = { "fmad", "fadm", "fmsa", "fsubflr" };
	unsigned sub = BF(w1, 10, 9);
	int f16 = BIT(w1, 22) ? (sub == 3 ? 2 : 1) : 0;
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, nm[sub]);
	emit_stdmods(s, w1, 1);
	emit_repeat(s, w1);
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	emit_dstmask(s, w1);
	sbs(s, ", ");
	if (sub != 3) {			/* FRC has no source 0 */
		emit_src0_f(s, w0, w1, BIT(w1, 7), BIT(w1, 8), NULL, f16);
		sbs(s, ", ");
	}
	emit_src_f(s, src_bank(w0, w1, 1), BF(w0, 13, 7),
		   BIT(w1, 5), BIT(w1, 6), NULL, f16);
	sbs(s, ", ");
	emit_src_f(s, src_bank(w0, w1, 2), BF(w0, 6, 0),
		   BIT(w1, 3), BIT(w1, 4), NULL, f16);
}

/* group 0x01: RCP / RSQ / LOG / EXP - single source with a format selector */
static void dis_rcp(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const nm[4] = { "frcp", "frsq", "flog", "fexp" };
	unsigned f = BF(w1, 8, 7);
	char fmt[16];
	if (f == 3) { sbs(s, "invalid_complex_data_type"); return; }
	sprintf(fmt, ".%s.%u", f == 1 ? "flt16" : "c10",
		f == 1 ? BIT(w1, 3) * 2 : BF(w1, 4, 3));
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, nm[BF(w1, 10, 9)]);
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 20)) sbs(s, ".syncs");
	if (BIT(w1, 11)) sbs(s, ".nosched");
	if (BIT(w1, 18)) sbs(s, ".end");
	if (BIT(w1, 2)) sbs(s, ".tpres");
	emit_repeat(s, w1);
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	emit_dstmask(s, w1);
	sbs(s, ", ");
	src_tail = f ? fmt : NULL;
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7),
		 BIT(w1, 5), BIT(w1, 6), NULL);
	src_tail = NULL;
}

/* groups 0x02..0x04, 0x06: two-source float ops sharing one shape */
static void dis_2src(struct sb *s, uint32_t w0, uint32_t w1, const char *name,
		     int nsrc)
{
	int f16 = BIT(w1, 22);
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, name);
	emit_stdmods(s, w1, 1);
	emit_repeat(s, w1);
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	emit_dstmask(s, w1);
	if (nsrc >= 3) {
		sbs(s, ", ");
		emit_src0_f(s, w0, w1, BIT(w1, 7), BIT(w1, 8), NULL, f16);
	}
	sbs(s, ", ");
	emit_src_f(s, src_bank(w0, w1, 1), BF(w0, 13, 7),
		   BIT(w1, 5), BIT(w1, 6), NULL, f16);
	sbs(s, ", ");
	emit_src_f(s, src_bank(w0, w1, 2), BF(w0, 6, 0),
		   BIT(w1, 3), BIT(w1, 4), NULL, f16);
}

/* group 0x07: EFO - the "extended floating point operation" unit. Sources with
 * bit 6 of their number set render as an F16 register pair. */
static void efo_src(struct sb *s, int bank, unsigned num, int neg, int ab, int a0)
{
	src0_alias = a0;
	emit_src_f(s, bank, num, neg, ab, NULL, 0);
	if (BIT(num, 6)) {
		sbs(s, "/");
		if (a0 && bank == 0 && num >= 124) {
			sbf(s, "i%u", (num - 124) >> 1);
			if (neg) sbs(s, ".neg");
			if (ab) sbs(s, ".abs");
		}
		else
			emit_src_f(s, bank, BF(num, 5, 1), neg, ab, NULL, 0);
		sbf(s, ".flt16.%u", BIT(num, 0) * 2);
	}
	src0_alias = 0;
}

static void dis_efo(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const dsel[4] = { "i0", "i1", "a0", "a1" };
	static const char *const isel[4][2] = {
		{ "a0", "a1" }, { "a1", "a0" }, { "m0", "m1" }, { "a0", "m1" }
	};
	static const char *const msel[4] = {
		"m0=src0*src1, m1=src0*src2", "m0=src0*src1, m1=src0*src0",
		"m0=src1*src2, m1=src0*src0", "m0=src1*i0, m1=src0*i1"
	};
	unsigned a = BF(w1, 17, 16), i = BF(w1, 19, 18), rp = BF(w1, 13, 12) + 1;
	const char *ng = BIT(w1, 22) ? "-" : "";

	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, "efo");
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 11)) sbs(s, ".nosched");
	if (rp > 1) sbf(s, ".repeat%u", rp);
	sbs(s, " ");
	if (BF(w1, 1, 0) == 0 && BF(w0, 27, 21) >= 124)
		sbf(s, "i%u", BF(w0, 27, 21) - 124);
	else
		emit_dst(s, BF(w1, 1, 0), BF(w0, 27, 21));
	sbf(s, "= %s, ", dsel[BF(w1, 21, 20)]);
	sbf(s, "%si0 = %s, ", BIT(w1, 10) ? "" : "!", isel[i][0]);
	sbf(s, "%si1 = %s, ", BIT(w1, 9) ? "" : "!", isel[i][1]);
	switch (a) {
	case 0: sbf(s, "a0=m0+m1, a1=%si1+i0, ", ng); break;
	case 1: sbf(s, "a0=m0+src2, a1=%si1+i0, ", ng); break;
	case 2: sbf(s, "a0=i0+m0, a1=%si1+m1, ", ng); break;
	default: sbf(s, "a0=src0+src1 a1=%ssrc2+src0, ", ng); break;
	}
	sbf(s, "%s, ", msel[BF(w1, 15, 14)]);
	efo_src(s, BIT(w1, 2) ? 2 : 0, BF(w0, 20, 14), BIT(w1, 7), BIT(w1, 8), 1);
	sbs(s, ", ");
	efo_src(s, BF(w0, 31, 30), BF(w0, 13, 7), BIT(w1, 5), BIT(w1, 6), 1);
	sbs(s, ", ");
	efo_src(s, BF(w0, 29, 28), BF(w0, 6, 0), BIT(w1, 3), BIT(w1, 4), 1);
}

/* group 0x06: FMAD16 - the sources are already 16-bit, so no F16 remap */
static void dis_fmad16(struct sb *s, uint32_t w0, uint32_t w1)
{
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, "fmad16");
	emit_stdmods(s, w1, 1);
	emit_repeat(s, w1);
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	emit_dstmask(s, w1);
	sbs(s, ", ");
	emit_src0(s, w0, w1, BIT(w1, 7), BIT(w1, 8), NULL);
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), BIT(w1, 5), BIT(w1, 6), NULL);
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0), BIT(w1, 3), BIT(w1, 4), NULL);
}

/* group 0x02: DP / DDP / DDPC. Bit 14 of word 0 turns the plain dot product
 * into its clip-plane form. */
static void dis_dp(struct sb *s, uint32_t w0, uint32_t w1)
{
	unsigned sub = BF(w1, 10, 9);
	int clip = BIT(w0, 14), f16;
	if (sub == 3) { sbs(s, "invalid_float_op2"); return; }
	f16 = BIT(w1, 22) ? (sub == 0 && clip ? 2 : 1) : 0;
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, sub == 0 ? (clip ? "fdpc" : "fdp") : sub == 1 ? "fddp" : "fddpc");
	emit_stdmods(s, w1, 1);
	emit_repeat(s, w1);
	sbs(s, " ");
	if (sub == 0)
		emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	else
		emit_dst(s, BF(w1, 1, 0) == 3 ? 3 : BF(w1, 1, 0), BF(w0, 27, 21));
	emit_dstmask(s, w1);
	sbs(s, ", ");
	if (sub != 0) {
		sbf(s, "i%u, ", BIT(w1, 19));
		if (sub == 2) sbf(s, "cp%u, cp%u, ", BF(w1, 5, 3), BF(w1, 8, 6));
		if (sub == 2) {
			emit_src0_f(s, w0, w1, 0, 0, NULL, f16);
			sbs(s, ", ");
			emit_src_f(s, src_bank(w0, w1, 1), BF(w0, 13, 7),
				   0, 0, NULL, f16);
			sbs(s, ", ");
			emit_src_f(s, src_bank(w0, w1, 2), BF(w0, 6, 0),
				   0, 0, NULL, f16 ? 2 : 0);
			return;
		}
		emit_src0_f(s, w0, w1, BIT(w1, 7), BIT(w1, 8), NULL, f16);
		sbs(s, ", ");
		emit_src_f(s, src_bank(w0, w1, 1), BF(w0, 13, 7),
			   BIT(w1, 5), BIT(w1, 6), NULL, f16);
		sbs(s, ", ");
		emit_src_f(s, src_bank(w0, w1, 2), BF(w0, 6, 0),
			   BIT(w1, 3), BIT(w1, 4), NULL, f16 ? 2 : 0);
		return;
	}
	if (clip) sbf(s, "cp%u, ", BF(w0, 17, 15));
	emit_src_f(s, src_bank(w0, w1, 1), BF(w0, 13, 7),
		   BIT(w1, 5), BIT(w1, 6), NULL, f16);
	sbs(s, ", ");
	emit_src_f(s, src_bank(w0, w1, 2), BF(w0, 6, 0),
		   BIT(w1, 3), BIT(w1, 4), NULL, f16);
}

/* group 0x05: MOVC - plain move, or a conditional move with a test type */
static void dis_movc(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const dt[8] = {
		NULL, ".i8", ".i16", ".i32", ".flt", ".i10", NULL, NULL
	};
	static const char *const tst[4] = { ".tz", ".tnz", ".tn", ".tp|z" };
	unsigned t = BF(w1, 10, 8);
	if (t >= 6) { sbs(s, "invalid_movc_data_type"); return; }
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, t ? "movc" : "mov");
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 20)) sbs(s, ".syncs");
	if (BIT(w1, 11)) sbs(s, ".nosched");
	if (BIT(w1, 18)) sbs(s, ".end");
	if (t == 1) {			/* the i8 case emits repeat first */
		emit_repeat(s, w1);
		sbs(s, dt[t]);
	} else if (t) {
		sbs(s, dt[t]);
		emit_repeat(s, w1);
	} else {
		emit_repeat(s, w1);
	}
	if (t) sbs(s, tst[(BIT(w1, 22) << 1) | BIT(w1, 7)]);
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	emit_dstmask(s, w1);
	sbs(s, ", ");
	if (t) {
		emit_src0(s, w0, w1, 0, 0, NULL);
		sbs(s, ", ");
	}
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
	if (t) {
		int b = src_bank(w0, w1, 2);
		sbs(s, ", ");
		emit_src(s, b, BF(w0, 6, 0), 0, 0, NULL);
	}
}

/* group 0x08: PCKUNPCK. word1[11:9] selects the source format and [8:6] the
 * destination format; the vendor spells the pair out in the mnemonic. */
const char *const pck_name[64] = {
	"unpcku8u8", "unpcku8s8", NULL, "unpcku16u8", "unpcks16u8",
	"unpckf16u8", "unpckf32u8", NULL,
	"statomic", NULL, NULL, "unpcku16s8", "unpcks16s8", "unpckf16s8",
	"unpckf32s8", NULL,
	NULL, NULL, NULL, "unpcku16o8", "unpcks16o8", "unpckf16o8",
	"unpckf32o8", NULL,
	"pcku8u16", "pcks8u16", "pcko8u16", "pcku16u16", "pcks16u16",
	"pckf16u16", "unpckf32u16", "pckc10u16",
	"pcku8s16", "pcks8s16", "pcko8s16", "pcku16s16", "pcks16s16",
	"pckf16s16", "unpckf32s16", "pckc10s16",
	"pcku8f16", "pcks8f16", "pcko8f16", "pcku16f16", "pcks16f16",
	"pckf16f16", "unpckf32f16", "pckc10f16",
	"pcku8f32", "pcks8f32", "pcko8f32", "pcku16f32", "pcks16f32",
	"pckf16f32", "unpckf32f32", "pckc10f32",
	NULL, NULL, NULL, "unpcku16c10", "unpcks16c10", "unpckf16c10",
	"unpckf32c10", "unpckc10c10"
};

static void dis_pck(struct sb *s, uint32_t w0, uint32_t w1)
{
	unsigned f = BF(w1, 11, 6), bm = BF(w1, 5, 2);
	int atomic;
	if (!pck_name[f]) { sbs(s, "invalid_pck_format_combination"); return; }
	atomic = !strcmp(pck_name[f], "statomic");
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, pck_name[f]);
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 20)) sbs(s, ".syncs");
	if (BIT(w1, 22)) sbs(s, ".nosched");
	if (BIT(w1, 18)) sbs(s, ".end");
	if (BIT(w0, 18)) sbs(s, ".scale");
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	if (bm != 15)
		sbf(s, ".bytemask%u%u%u%u", BIT(bm, 3), BIT(bm, 2),
		    BIT(bm, 1), BIT(bm, 0));
	if (!BIT(w1, 21)) emit_mask(s, BF(w1, 15, 12));
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
	if (!atomic) sbf(s, ".%u", BF(w0, 17, 16));
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0), 0, 0, NULL);
	if (!atomic) sbf(s, ".%u", BF(w0, 15, 14));
	sbs(s, ", nearest");
}

/* group 0x10: SOP2 - two sum-of-products units, colour and alpha independent.
 * Field positions mirror SOPWM, but the operand select table differs and the
 * two ops live in w0 rather than w1. Mapped by sweeping all 64 bits through
 * Imagination's decoder, and both select fields swept over all their values
 * from three independent base words. */
static void dis_sop2(struct sb *s, uint32_t w0, uint32_t w1)
{
	/* The two operands do not share one select table: they agree up to the
	 * alpha-saturate slot and then diverge, source 1 taking s2scale where
	 * source 2 takes zeros. Same split on the alpha side. */
	static const char *const csel1[8] = {
		"zero", "s1", "s2", "s1a", "s2a", "asat", "s2scale", NULL
	};
	static const char *const csel2[8] = {
		"zero", "s1", "s2", "s1a", "s2a", "asat", "zeros", NULL
	};
	static const char *const asel1[4] = { "zero", "s1a", "s2a", "s2scale" };
	static const char *const asel2[4] = { "zero", "s1a", "s2a", "zeros" };
	static const char *const op[4] = { "add", "sub", "min", "max" };
	unsigned c1 = BF(w1, 8, 6), c2 = BF(w1, 5, 3);
	unsigned a1 = BF(w1, 21, 20), a2 = BF(w1, 10, 9);

	if (!csel1[c1]) { sbs(s, "invalid_sop2_csel1"); return; }
	if (!csel2[c2]) { sbs(s, "invalid_sop2_csel2"); return; }
	sbs(s, "sop2");
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 22)) sbs(s, ".nosched");
	if (BIT(w1, 18)) sbs(s, ".end");
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7) & 0x3f, 0, 0,
		 BIT(w0, 13) ? ".c10" : NULL);
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0) & 0x3f, 0, 0,
		 BIT(w0, 6) ? ".c10" : NULL);
	sbf(s, ", %s%s", csel1[c1], BIT(w1, 24) ? ".comp" : "");
	sbf(s, ", %s%s", csel2[c2], BIT(w1, 15) ? ".comp" : "");
	sbf(s, ", %s+asop2 ", op[BF(w0, 19, 18)]);
	sbf(s, "%s%s", asel1[a1], BIT(w1, 11) ? ".comp" : "");
	sbf(s, ", %s%s", asel2[a2], BIT(w1, 2) ? ".comp" : "");
	sbf(s, ", %s", op[BF(w0, 17, 16)]);
	if (BIT(w0, 14)) sbs(s, ", neg");
}

/* group 0x11: a three-source group with three sub-forms. w1[21] picks SOP3
 * versus the LRPs and w1[10] picks LRP1 from LRP2. Field meanings differ per
 * sub-form, which is why single-bit flips from one base looked incoherent -
 * each field had to be enumerated across all its values.
 *
 * LRP1 is the form the driver's constant-blend path uses, and is decoded here.
 * SOP3 and LRP2 are named but left raw: their operand layouts shift again
 * (SOP3 puts an operation where LRP1 has a select, LRP2 prints "+alrp" with a
 * different field count) and neither has been enumerated. */
static const char *const sop3_sel[8] = {
	"zero", "asat", "s1", "s1a", "s0", "s0a", "s2", "s2a"
};

static const char *sop3_form(uint32_t w1)
{
	if (!BIT(w1, 21)) return "SOP3";
	return BIT(w1, 10) ? "LRP2" : "LRP1";
}

/* SOP3's alpha side has three forms, chosen by w1[11:10]: asop, alrp and
 * arsop, each printing a different number of operands. The alrp form below is
 * correct in every field except the first source's register bank: the one real
 * instance in the corpus decodes as i0, an internal register, where this prints
 * a primary attribute. The 0x11 group evidently takes that bank from a
 * different bit than SOP2 does (the LRP1 sweep moved it with w1[2]), and one
 * bit cannot express four banks. Not dispatched until that is resolved -
 * keeping it raw is better than a decode known to be wrong. */
static void dis_sop3(struct sb *s, uint32_t w0, uint32_t w1)
{
	sbs(s, "sop3");
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 22)) sbs(s, ".nosched");
	if (BIT(w1, 18)) sbs(s, ".end");
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 20, 14) & 0x3f, 0, 0,
		 BIT(w0, 20) ? ".c10" : NULL);
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7) & 0x3f, 0, 0,
		 BIT(w0, 13) ? ".c10" : NULL);
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0) & 0x3f, 0, 0,
		 BIT(w0, 6) ? ".c10" : NULL);
	sbf(s, ", %s%s", sop3_sel[BF(w1, 8, 6)], BIT(w1, 24) ? ".comp" : "");
	sbf(s, ", %s%s", sop3_sel[BF(w1, 5, 3)], BIT(w1, 15) ? ".comp" : "");
	sbf(s, ", %s+alrp ", BIT(w1, 20) ? "sub" : "add");
	sbf(s, "%s%s", BIT(w1, 13) ? "s1a" : "zero", BIT(w1, 9) ? ".comp" : "");
	sbf(s, ", %s%s", BIT(w1, 12) ? "s2a" : "zero", BIT(w1, 14) ? ".comp" : "");
}

static void dis_lrp1(struct sb *s, uint32_t w0, uint32_t w1)
{
	sbs(s, "lrp1");
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 22)) sbs(s, ".nosched");
	if (BIT(w1, 18)) sbs(s, ".end");
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 20, 14) & 0x3f, 0, 0,
		 BIT(w0, 20) ? ".c10" : NULL);
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7) & 0x3f, 0, 0,
		 BIT(w0, 13) ? ".c10" : NULL);
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0) & 0x3f, 0, 0,
		 BIT(w0, 6) ? ".c10" : NULL);
	/* two one-bit selects with their own complements */
	sbf(s, ", %s%s", BIT(w1, 13) ? "s1" : "zero", BIT(w1, 20) ? ".comp" : "");
	sbf(s, ", %s%s", BIT(w1, 12) ? "s2" : "zero", BIT(w1, 14) ? ".comp" : "");
	sbf(s, ", %s+asop ", BIT(w1, 11) ? "s0a" : "s0");
	sbf(s, "%s%s", sop3_sel[BF(w1, 8, 6)], BIT(w1, 24) ? ".comp" : "");
	sbf(s, ", %s%s", sop3_sel[BF(w1, 5, 3)], BIT(w1, 15) ? ".comp" : "");
	sbf(s, ", %s", BIT(w1, 9) ? "sub" : "add");
}

/* group 0x12: SOPWM - sum of products with a byte write mask */
static void dis_sopwm(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const sel[8] = {
		"zero", "asat", "s1", "s1a", NULL, NULL, "s2", "s2a"
	};
	static const char *const cop[4] = { "add", "sub", "min", "max" };
	unsigned s1 = BF(w1, 8, 6), s2 = BF(w1, 5, 3);
	if (!sel[s1]) { sbs(s, "invalid_sopwm_sel1"); return; }
	if (!sel[s2]) { sbs(s, "invalid_sopwm_sel2"); return; }
	sbs(s, "sop2wm");
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 22)) sbs(s, ".nosched");
	if (BIT(w1, 18)) sbs(s, ".end");
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	sbf(s, ".bytemask%u%u%u%u", BIT(w1, 11), BIT(w1, 14), BIT(w1, 13),
	    BIT(w1, 12));
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7) & 0x3f, 0, 0,
		 BIT(w0, 13) ? ".c10" : NULL);
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0) & 0x3f, 0, 0,
		 BIT(w0, 6) ? ".c10" : NULL);
	sbf(s, ", %s%s", sel[s1], BIT(w1, 24) ? ".comp" : "");
	sbf(s, ", %s%s", sel[s2], BIT(w1, 15) ? ".comp" : "");
	sbf(s, ", %s, %s", cop[BF(w1, 21, 20)], cop[BF(w1, 10, 9)]);
}

/* ALU sub-operation selector shared by TEST and TESTMASK, w0[19:14] */
static const char *const test_alu[64] = {
	"fadd", NULL, NULL, "fsubflr", "frcp", "frsq", "flog", "fexp",
	"fdp", "fmin", "fmax", "fdsx", "fdsy", "fmul", "fsub", NULL,
	NULL, NULL, NULL, NULL, NULL, NULL, "iadd16", "isub16",
	"imul16", "iaddu16", "isubu16", "imulu16", "iadd32", "iaddu32", NULL, NULL,
	"iadd8", "isub8", "iaddu8", "isubu8", "imul8", "fpmul8", "imulu8", "fpadd8",
	"fpsub8", NULL, NULL, NULL, NULL, NULL, NULL, NULL,
	"and", "or", "xor", "shl", "shr", "rol", NULL, "asr",
	NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL
};
/* number of sources each ALU sub-operation prints */
static int test_alu_nsrc(unsigned a)
{
	return (a >= 4 && a <= 7) ? 1 : 2;
}

/* build the ".test<sign><zero><t>" suffix from w1[11:7] */
static int test_suffix(char *out, unsigned tt)
{
	static const char sign[4] = { 't', 'n', 'p', '?' };
	static const char *const z[8] = {
		"ot", "at", "oz", "az", "onz", "anz", NULL, NULL
	};
	unsigned sg = tt >> 3, zz = tt & 7;
	if (sg == 3) return -2;
	if (!z[zz]) return -1;
	sprintf(out, ".test%c%s", sign[sg], z[zz]);
	return 0;
}

static const char *const test_chan[8] = {
	"chan0", "chan1", "chan2", "chan3", "andall", "orall", "and02", "or02"
};

/* group 0x09: TEST */
static void dis_test(struct sb *s, uint32_t w0, uint32_t w1)
{
	unsigned a = BF(w0, 19, 14);
	char suf[16];
	int r;
	if (!test_alu[a]) { sbs(s, "invalid_test_aluop"); return; }
	r = test_suffix(suf, BF(w1, 11, 7));
	if (r == -1) { sbs(s, "invalid_test_zero_test"); return; }
	if (r == -2) { sbs(s, "invalid_test_sign_test"); return; }
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, test_alu[a]);
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 20)) sbs(s, ".syncs");
	if (BIT(w1, 21)) sbs(s, ".onceonly");
	sbs(s, suf);
	sbf(s, ".%s ", test_chan[BF(w1, 6, 4)]);
	if (!BIT(w0, 20)) sbs(s, "!");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	emit_mask(s, BF(w1, 15, 12));
	sbf(s, ", p%u, ", BF(w1, 3, 2));
	if (a >= 48 && src_bank(w0, w1, 1) == 6)
		sbf(s, "#0x%08X", BF(w0, 13, 7));
	else
		emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
	if (test_alu_nsrc(a) == 2) {
		int b = src_bank(w0, w1, 2);
		sbs(s, ", ");
		emit_src(s, b, BF(w0, 6, 0), 0, 0, NULL);
	}
}

/* group 0x0F: TESTMASK - like TEST but writes a mask, no predicate operand */
static void dis_testmask(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const mk[4] = { "bmsk", "wmsk", "dmsk", NULL };
	unsigned a = BF(w0, 19, 14);
	char suf[16];
	int r;
	if (!test_alu[a]) { sbs(s, "invalid_test_aluop"); return; }
	r = test_suffix(suf, BF(w1, 11, 7));
	if (r == -1) { sbs(s, "invalid_test_zero_test"); return; }
	if (r == -2) { sbs(s, "invalid_test_sign_test"); return; }
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, test_alu[a]);
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 20)) sbs(s, ".syncs");
	if (BIT(w1, 2)) sbs(s, ".partial");
	if (BIT(w1, 21)) sbs(s, ".onceonly");
	sbs(s, suf);
	if (!mk[BF(w1, 5, 4)]) { sbs(s, "invalid_test_mask_type"); return; }
	sbf(s, ".%s ", mk[BF(w1, 5, 4)]);
	if (!BIT(w0, 20)) sbs(s, "!");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	emit_mask(s, BF(w1, 15, 12));
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
	if (test_alu_nsrc(a) == 2) {
		int b = src_bank(w0, w1, 2);
		sbs(s, ", ");
		emit_src(s, b, BF(w0, 6, 0), 0, 0, NULL);
	}
}

/* groups 0x0A..0x0D: bitwise ops. An immediate source 2 is a 16-bit field
 * scaled by the built-in shifter; the vendor decoder folds the shift into
 * the printed constant, which is why the shift never appears in the text. */
static void dis_bitwise(struct sb *s, uint32_t w0, uint32_t w1, const char *name)
{
	int b2 = src_bank(w0, w1, 2);
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, name);
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 20)) sbs(s, ".syncs");
	if (BIT(w1, 18)) sbs(s, ".end");
	if (BIT(w1, 2)) sbs(s, ".partial");
	emit_repeat(s, w1);
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	emit_dstmask(s, w1);
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
	sbs(s, ", ");
	if (BIT(w1, 11)) sbs(s, "~");
	if (b2 == 6) {
		uint32_t imm = BF(w0, 6, 0) | (BF(w0, 20, 14) << 7) |
			       (BF(w1, 5, 4) << 14);
		unsigned rot = BF(w1, 10, 6);
		sbf(s, "#0x%08X", rot ? (imm << rot) | (imm >> (32 - rot)) : imm);
	} else {
		emit_src(s, b2, BF(w0, 6, 0), 0, 0, NULL);
	}
}

/* group 0x0E: RLP */
static void dis_rlp(struct sb *s, uint32_t w0, uint32_t w1)
{
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, "rlp");
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 20)) sbs(s, ".syncs");
	if (BIT(w1, 18)) sbs(s, ".end");
	if (BIT(w1, 2)) sbs(s, ".partial");
	emit_repeat(s, w1);
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	emit_dstmask(s, w1);
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
	sbf(s, ", p%u", BF(w0, 20, 14));
}

/* groups 0x14/0x15: IMA16 / IMAE */
static void dis_imae(struct sb *s, uint32_t w0, uint32_t w1, int is_imae)
{
	static const char *const sz[4] = { "z16", "u16", "u32", NULL };
	static const char *const sgn[4] = { ".u", ".s", ".usat", ".ssat" };
	unsigned f = BF(w1, 7, 6);
	unsigned rp = BF(w1, 14, 12) + 1;
	unsigned rs = is_imae ? BF(w1, 5, 3) : BF(w1, 4, 3);
	int b2 = src_bank(w0, w1, 2);
	if (is_imae && !sz[f]) { sbs(s, "invalid_imae_src2_type"); return; }
	sbs(s, pred2[BF(w1, 26, 25)]);
	sbs(s, is_imae ? "imae" : "ima16");
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 22)) sbs(s, ".nosched");
	if (BIT(w1, 18)) sbs(s, ".end");
	if (rp > 1) sbf(s, ".repeat%u", rp);
	sbs(s, sgn[(BIT(w1, 10) << 1) | BIT(w1, 11)]);
	if (rs) sbf(s, ".rs%u", rs);
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	if (!is_imae && BIT(w1, 24)) sbs(s, ".abs");
	sbs(s, ", ");
	if (is_imae) {
		emit_src0(s, w0, w1, 0, 0, BIT(w1, 24) ? ".high" : ".low");
		sbs(s, ", ");
		emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0,
			 BIT(w1, 21) ? ".high" : ".low");
		sbs(s, ", ");
		emit_src(s, b2, BF(w0, 6, 0), 0, 0,
			 f == 2 || f == 3 ? NULL :
			 (BIT(w1, 20) ? ".high" : ".low"));
		sbf(s, ", %s", sz[f]);
		if (BIT(w1, 8)) sbs(s, ", coe");
		if (BIT(w1, 9)) sbs(s, ", cie");
		if (BIT(w1, 8) || BIT(w1, 9)) sbf(s, ", i%u", BIT(w1, 15));
	} else {
		static const char *const i16[4] = { "u16", "u8", "s8", "o8" };
		emit_src0(s, w0, w1, 0, 0, NULL);
		sbs(s, ", ");
		emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0,
			 BF(w1, 7, 6) ? (BIT(w1, 20) ? ".high" : ".low") : NULL);
		sbs(s, ", ");
		emit_src(s, b2, BF(w0, 6, 0), BIT(w1, 21), 0, NULL);
		if (BF(w1, 9, 8)) sbs(s, BIT(w1, 5) ? ".high" : ".low");
		sbf(s, ", %s, %s", i16[BF(w1, 7, 6)], i16[BF(w1, 9, 8)]);
	}
}

/* groups 0x1D/0x1E: LD and ST */
static void dis_ldst(struct sb *s, uint32_t w0, uint32_t w1, int is_store)
{
	static const char *const mode[4] = { "a", "l", "t", "?" };
	static const char *const size[4] = { "d", "w", "b", "?" };
	unsigned md = BF(w1, 11, 10), sz = BF(w1, 5, 4);
	int base_bank = (BIT(w1, 18) << 1) | BIT(w1, 2);
	static const char *const bb[4] = { "r", "pa", "o", "sa" };
	int ofs_bank = src_bank(w0, w1, 1);

	if (md == 3 || sz == 3) { sbs(s, "invalid_ldst_data_size"); return; }
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbf(s, "%s%s%s", is_store ? "st" : "ld", mode[md], size[sz]);
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 20)) sbs(s, ".syncs");
	if (BIT(w1, 19)) sbs(s, ".bpcache");
	if (BIT(w1, 1)) sbs(s, ".fcfill");
	if (is_store && BIT(w1, 6)) sbs(s, ".rangeenable");
	if (BIT(w1, 21)) {
		unsigned n = BF(w1, 15, 12) + 1;
		if (n > 1) sbf(s, ".repeat%u", n);
	} else {
		sbf(s, ".fetch%u", BF(w1, 15, 12) + 1);
	}
	sbs(s, " ");
	if (!is_store) {
		sbf(s, "%s%u, ", BIT(w1, 7) ? "pa" : "r", BF(w0, 27, 21));
	}
	sbf(s, "[%s%u,", bb[base_bank], BF(w0, 20, 14));
	if (BF(w1, 9, 8) != 1 && BF(w1, 9, 8) != 2)
		sbs(s, BIT(w1, 3) ? "-" : "+");
	else if (BF(w1, 9, 8) == 1)
		sbs(s, BIT(w1, 3) ? "--" : "++");
	if (ofs_bank == 6)
		sbf(s, "#%u", BF(w0, 13, 7));
	else
		emit_src(s, ofs_bank, BF(w0, 13, 7), 0, 0, NULL);
	if (BF(w1, 9, 8) == 2) sbs(s, BIT(w1, 3) ? "--" : "++");
	sbs(s, "]");
	if (is_store) {
		int b = src_bank(w0, w1, 2);
		sbs(s, ", ");
		emit_src(s, b, b == 6 ? BF(w0, 6, 0) : BF(w0, 6, 0), 0, 0, NULL);
	} else {
		if (BIT(w1, 6)) {
			int b = src_bank(w0, w1, 2);
			sbs(s, ", ");
			emit_src(s, b, BF(w0, 6, 0), 0, 0, NULL);
		}
		sbf(s, ", drc%u", BF(w1, 0, 0));
	}
}

/* group 0x1F, sub-group 21:20 == 0: flow control */
static void dis_flow(struct sb *s, uint32_t w0, uint32_t w1, enum usp_opcode op)
{
	if (BIT(w1, 22)) { sbs(s, "invalid_other_op2"); return; }
	if (op == USP_NOP) {
		sbs(s, "nop");
		if (BIT(w1, 18)) sbs(s, ".end");
		if (BIT(w1, 23)) sbs(s, ".syncs");
		return;
	}
	sbs(s, pred3[BF(w1, 26, 24)]);
	switch (op) {
	case USP_BA:
	case USP_BR:
		sbs(s, op == USP_BA ? "ba" : "br");
		if (BIT(w1, 9)) sbs(s, ".savelink");
		if (BIT(w1, 23)) sbs(s, ".synce");
		sbf(s, " #0x%08X", BF(w0, 11, 0));
		break;
	case USP_LAPC:
		sbs(s, "lapc");
		if (BIT(w1, 23)) sbs(s, ".synce");
		break;
	case USP_SETL:
		sbs(s, "mov pclink, ");
		emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
		break;
	case USP_SAVL:
		sbs(s, "mov ");
		emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
		sbs(s, ", pclink");
		break;
	case USP_NOP:
		break;
	default:
		sbs(s, "invalid_flow_control_op2");
	}
}

/* group 0x1F, sub-group 21:20 == 1: MOE control */
static void dis_moe(struct sb *s, uint32_t w0, uint32_t w1, enum usp_opcode op)
{
	unsigned i;
	switch (op) {
	case USP_SMOA:
		sbs(s, "smoa ");
		for (i = 0; i < 4; i++)
			sbf(s, "#%u%s", BF(w0, 31 - i * 8, 24 - i * 8), ", ");
		sbs(s, "none, none, none, none");
		break;
	case USP_SMR:
		sbf(s, "smr #%u, #%u, #%u, #%u", BF(w1, 15, 4),
		    BF(w0, 31, 24) | (BF(w1, 3, 0) << 8),
		    BF(w0, 23, 12), BF(w0, 11, 0));
		break;
	case USP_SMLSI:
		sbs(s, "smlsi ");
		for (i = 0; i < 4; i++) {
			int v = (int)(signed char)BF(w0, 31 - i * 8, 24 - i * 8);
			if (BIT(w1, 3 - i)) sbf(s, "#%u, ", (unsigned)(v & 0xff));
			else sbf(s, "#%d, ", v);
		}
		for (i = 0; i < 4; i++)
			sbf(s, "%s, ", BIT(w1, 3 - i) ? "swizzlemode"
						     : "incrementmode");
		sbf(s, "#%u, #%u, #%u", BIT(w1, 8), BIT(w1, 9), BIT(w1, 10));
		break;
	case USP_SMBO:
		sbf(s, "smbo #%u, #%u, #%u, #%u",
		    BF(w1, 15, 4), BF(w0, 31, 24) | (BF(w1, 3, 0) << 8),
		    BF(w0, 23, 12), BF(w0, 11, 0));
		break;
	case USP_IMO:
		sbf(s, "imo #%u, #%u, #%u, #%u", BF(w1, 15, 4),
		    BF(w0, 31, 24) | (BF(w1, 3, 0) << 8),
		    BF(w0, 23, 12), BF(w0, 11, 0));
		break;
	case USP_SETFC:
		sbf(s, "setfc #%u, #%u", BIT(w0, 8), BIT(w0, 0));
		break;
	default:
		sbs(s, "invalid_moe_op2");
	}
}

/* group 0x1F, sub-group 21:20 == 2: memory / misc */
static void dis_misc(struct sb *s, uint32_t w0, uint32_t w1, enum usp_opcode op)
{
	static const char *const idfp[4] = { "bif", "pixelbe", "reserved(=2)", "reserved(=3)" };
	uint32_t imm;
	switch (op) {
	case USP_IDF:
		sbf(s, "idf drc%u, %s", BF(w1, 1, 0), idfp[BF(w1, 15, 14)]);
		break;
	case USP_WDF:
		sbf(s, "wdf drc%u", BF(w1, 1, 0));
		break;
	case USP_EMIT: {
		unsigned tgt = BF(w1, 15, 14);
		unsigned sb = BF(w0, 27, 22) | (BF(w1, 8, 3) << 6) |
			      (BF(w1, 23, 22) << 12);
		int nsrc = 3, wimm = 1;
		if (tgt == 3) { sbs(s, "invalid_emit_target"); break; }
		if (tgt == 0) {
			sbs(s, BIT(w0, 26) ? "emitpix1" : "emitpix2");
			if (BIT(w0, 26)) { nsrc = 2; wimm = 0; }
		} else if (tgt == 1) {
			if (BIT(w1, 13)) { sbs(s, "emitprimitive"); nsrc = 2; }
			else if (BIT(w1, 12)) { sbs(s, "emitvtx"); nsrc = 1; wimm = 0; }
			else { sbs(s, "emitst"); nsrc = 1; wimm = 0; }
		} else {
			sbs(s, "emitpds");
			if (BIT(w1, 13)) sbs(s, ".tasks");
			if (BIT(w1, 12)) sbs(s, ".taske");
		}
		if (BIT(w1, 18)) sbs(s, ".end");
		if (BIT(w0, 21)) sbs(s, ".freep");
		sbf(s, " #%u /* incp */", BF(w1, 1, 0));
		if (nsrc == 3) {
			sbs(s, ", ");
			emit_src0_ext(s, w0, w1);
		}
		if (nsrc >= 1) {
			sbs(s, ", ");
			emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
		}
		if (nsrc >= 2) {
			sbs(s, ", ");
			emit_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0), 0, 0, NULL);
		}
		if (wimm) sbf(s, ", #0x%08X", sb);
		break;
	}
	case USP_LIMM:
		imm = BF(w0, 20, 0) | (BF(w1, 8, 4) << 21) | (BF(w1, 17, 12) << 26);
		sbs(s, pred3[BF(w1, 11, 9)]);
		sbs(s, "mov");
		if (BIT(w1, 23)) sbs(s, ".skipinv");
		if (BIT(w1, 22)) sbs(s, ".nosched");
		if (BIT(w1, 18)) sbs(s, ".end");
		sbs(s, " ");
		emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
		sbf(s, ", #0x%08X", imm);
		break;
	case USP_LOCK:
	case USP_RELEASE:
		if (BF(w0, 5, 4)) sbs(s, "invalid_mutex_number");
		else sbf(s, "lock #%u", BF(w0, 3, 2));
		break;
	case USP_LDR:
	case USP_STR: {
		int b2 = src_bank(w0, w1, 2);
		unsigned n = b2 == 6 ? src2_imm(w0) : BF(w0, 6, 0);
		sbs(s, op == USP_LDR ? "ldr" : "str");
		if (BIT(w1, 23)) sbs(s, ".skipinv");
		sbs(s, " ");
		if (op == USP_LDR) {
			sbf(s, "%s%u, ", BIT(w1, 7) ? "pa" : "r", BF(w0, 27, 21));
			emit_src(s, b2, n, 0, 0, NULL);
			sbf(s, ", drc%u", BF(w1, 1, 0));
		} else {
			emit_src(s, b2, n, 0, 0, NULL);
			sbs(s, ", ");
			emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
		}
		break;
	}
	case USP_WOP:
		sbf(s, "wop #%u", BIT(w0, 0));
		break;
	default:
		sbs(s, "invalid_opcode");
	}
}

/* group 0x1F, sub-group 21:20 == 3: visibility test / coefficient ops */
static void dis_vistest(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const fb[4] = { "fb", "nfb", "optdwd", "?" };
	unsigned sub = BF(w1, 26, 24);
	if (sub == 0) {
		if (BIT(w1, 15)) {
			sbs(s, "ptoff");
			if (BIT(w1, 18)) sbs(s, ".end");
			return;
		}
		sbs(s, "pcoeff");
		if (BIT(w1, 18)) sbs(s, ".end");
		sbs(s, " ");
		sbf(s, "r%u, ", BF(w0, 27, 21));
		emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
		sbs(s, ", ");
		emit_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0), 0, 0, NULL);
		return;
	}
	if (sub != 1 && sub != 3) { sbs(s, "invalid_vistest_op2"); return; }
	sbs(s, pred2[BF(w1, 10, 9)]);
	sbs(s, sub == 1 ? "atst8" : "depthf");
	if (sub == 1 && BIT(w1, 22)) sbs(s, ".c10");
	if (BIT(w1, 23)) sbs(s, ".syncs");
	if (BIT(w1, 11)) sbs(s, ".nosched");
	if (BIT(w1, 18)) sbs(s, ".end");
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	sbs(s, ", ");
	if (sub == 1) {
		sbf(s, "%sp%u, ", BIT(w1, 6) ? "" : "!", BF(w1, 8, 7));
		emit_src0_ext(s, w0, w1);
		sbs(s, ", ");
	}
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0), 0, 0, NULL);
	if (BIT(w1, 5)) sbs(s, ", twosided");
	sbf(s, ", %s", fb[BF(w1, 4, 3)]);
}

/* ------------------------------------------------------------------ */

int usse_disasm(const struct usse_insn *in, char *buf, size_t buflen)
{
	uint32_t w0 = in->w0, w1 = in->w1;
	unsigned g = BF(w1, 31, 27);
	enum usp_opcode op = usse_classify(in);
	struct sb s;

	sb_init(&s, buf, buflen);

	switch (g) {
	case 0x00: dis_mad(&s, w0, w1); break;
	case 0x01: dis_rcp(&s, w0, w1); break;
	case 0x02: dis_dp(&s, w0, w1); break;
	case 0x03:
		switch (BF(w1, 10, 9)) {
		case 0: dis_2src(&s, w0, w1, "fmin", 2); break;
		case 1: dis_2src(&s, w0, w1, "fmax", 2); break;
		default: sbs(&s, "invalid_float_op2");
		}
		break;
	case 0x04:
		switch (BF(w1, 10, 9)) {
		case 0: dis_2src(&s, w0, w1, "fdsx", 2); break;
		case 1: dis_2src(&s, w0, w1, "fdsy", 2); break;
		default: sbs(&s, "invalid_float_op2");
		}
		break;
	case 0x05: dis_movc(&s, w0, w1); break;
	case 0x07: dis_efo(&s, w0, w1); break;
	case 0x06:
		if (BF(w1, 10, 9)) sbs(&s, "invalid_float_op2");
		else dis_fmad16(&s, w0, w1);
		break;
	case 0x08: dis_pck(&s, w0, w1); break;
	case 0x10: dis_sop2(&s, w0, w1); break;
	case 0x11:
		/* LRP1, and SOP3 with the alrp alpha form; the rest stay raw */
		if (BIT(w1, 21) && !BIT(w1, 10)) dis_lrp1(&s, w0, w1);
		else sbf(&s, ".word 0x%08X, 0x%08X /* %s */", w1, w0,
			 sop3_form(w1));
		break;
	case 0x12: dis_sopwm(&s, w0, w1); break;
	case 0x09: dis_test(&s, w0, w1); break;
	case 0x0A: dis_bitwise(&s, w0, w1, BIT(w1, 3) ? "or" : "and"); break;
	case 0x0B:
		if (BIT(w1, 3)) sbs(&s, "invalid_bitwise_op2");
		else dis_bitwise(&s, w0, w1, "xor");
		break;
	case 0x0C: dis_bitwise(&s, w0, w1, BIT(w1, 3) ? "rol" : "shl"); break;
	case 0x0D: dis_bitwise(&s, w0, w1, BIT(w1, 3) ? "asr" : "shr"); break;
	case 0x0E: dis_rlp(&s, w0, w1); break;
	case 0x0F: dis_testmask(&s, w0, w1); break;
	case 0x14: dis_imae(&s, w0, w1, 0); break;
	case 0x15: dis_imae(&s, w0, w1, 1); break;
	case 0x1D: dis_ldst(&s, w0, w1, 0); break;
	case 0x1E: dis_ldst(&s, w0, w1, 1); break;
	case 0x1F:
		switch (BF(w1, 21, 20)) {
		case 0: dis_flow(&s, w0, w1, op); break;
		case 1: dis_moe(&s, w0, w1, op); break;
		case 2: dis_misc(&s, w0, w1, op); break;
		default: dis_vistest(&s, w0, w1); break;
		}
		break;
	default:
		/* Opcode groups whose operand encoding is not modelled are
		 * emitted verbatim so that the assembler can reproduce them. */
		sbf(&s, ".word 0x%08X, 0x%08X /* %s */", w1, w0,
		    usp_opcode_name[op]);
		return 1;
	}
	return s.trunc ? -1 : 0;
}
