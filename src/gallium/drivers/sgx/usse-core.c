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
static int dst_noalias;		/* SMP names r124..r127, it does not alias them */

static void emit_src_f(struct sb *s, int bank, unsigned num, int neg, int ab,
		       const char *suf, int f16)
{
	int half = f16 && BIT(num, 6) && bank != 6 && bank != 5;
	unsigned n = half && bank != 4 ? BF(num, 5, 1) : num;
	int alias = 0;

	if (bank == 0) {		/* temps at the bank top alias i0..i3 */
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
	else if (!bank && num >= 124 && !dst_noalias)
		sbf(s, "i%u", num - 124);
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
	emit_src_f(s, BIT(w1, 2) ? 2 : 0, BF(w0, 20, 14), neg, ab, suf, f16);
}

/* The MOE offsets are 7-bit signed, but the vendor lets the wider field
 * through unmasked when the sign bit is clear. */
static int moe_s7(unsigned v)
{
	return BIT(v, 6) ? (int)BF(v, 5, 0) - 64 : (int)v;
}

static int s10(unsigned v)
{
	return BIT(v, 9) ? (int)v - 1024 : (int)v;
}

static const char swz[4] = { 'x', 'y', 'z', 'w' };

/* The extended bank order {r, pa, o, sa}, shared by the source-0 slot, the
 * destinations ATST8/DEPTHF/PCOEFF put there and the load/store base. */
static void emit_ext(struct sb *s, int bank, unsigned num)
{
	static const int bb[4] = { 0, 2, 1, 4 };
	emit_dst(s, bb[bank], num);
}

/* The opcodes flagged CanUseExtSrc0Banks order the source-0 bank differently */
static void emit_src0_ext(struct sb *s, uint32_t w0, uint32_t w1)
{
	emit_ext(s, (BIT(w1, 19) << 1) | BIT(w1, 2), BF(w0, 20, 14));
}

static void emit_src0(struct sb *s, uint32_t w0, uint32_t w1, int neg, int ab,
		      const char *suf)
{
	emit_src0_f(s, w0, w1, neg, ab, suf, 0);
}

/* The integer/C10 groups - SOP2, the 0x11 group and SOPWM - share one operand
 * form: a 7-bit field whose top bit is a .c10 format flag for the register
 * banks, but the number's high bit for the constant and immediate banks.
 * Registers 60..63 name the four internal registers and the indexed banks use
 * the narrow layout, the same way the F16 operands do. */
static void emit_src_c10(struct sb *s, int bank, unsigned field)
{
	unsigned num = field & 0x3f;

	if (bank == 6) { sbf(s, "#%u", field); return; }
	if (bank == 5) { sbf(s, field < 64 ? "c%u" : "g%u", num); return; }
	if (bank == 4) emit_indexed(s, num, 1);
	else if (!bank && num >= 60) sbf(s, "i%u", num - 60);
	else sbf(s, "%s%u", sbank[bank], num);
	if (BIT(field, 6)) sbs(s, ".c10");
}

static void emit_dst_c10(struct sb *s, int bank, unsigned field)
{
	unsigned num = field & 0x3f;

	if (bank == 6) {
		sbf(s, "i.%s%s", BIT(num, 0) ? "l" : "", BIT(num, 1) ? "h" : "");
		return;
	}
	if (bank == 5) { sbf(s, field < 64 ? "c%u" : "g%u", num); return; }
	if (bank == 3) emit_indexed(s, num, 1);
	else if (!bank && num >= 60) sbf(s, "i%u", num - 60);
	else sbf(s, "%s%u", dbank[bank], num);
	if (BIT(field, 6)) sbs(s, ".c10");
}

/* SOP2 carries a repeat count in w1[14:12]; SOPWM spends those bits on its byte
 * mask and the 0x11 group has no repeat at all. */
static void emit_sop_mods(struct sb *s, uint32_t w1, int rep)
{
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 22)) sbs(s, ".nosched");
	if (BIT(w1, 18)) sbs(s, ".end");
	if (rep && BF(w1, 14, 12)) sbf(s, ".repeat%u", BF(w1, 14, 12) + 1);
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
			case 5: return BIT(w0, 0) ? USP_RELEASE : USP_LOCK;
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
static void efo_src(struct sb *s, int bank, unsigned num, int neg, int ab)
{
	emit_src_f(s, bank, num, neg, ab, NULL, 0);
	if (bank == 0 && num >= 60 && num < 64) {	/* pairs with i0..i3 */
		sbf(s, "/i%u", num - 60);
		if (neg) sbs(s, ".neg");
		if (ab) sbs(s, ".abs");
		return;
	}
	if (BIT(num, 6)) {
		sbs(s, "/");
		if (bank == 0 && num >= 124) {
			sbf(s, "i%u", (num - 124) >> 1);
			if (neg) sbs(s, ".neg");
			if (ab) sbs(s, ".abs");
		}
		else
			emit_src_f(s, bank, BF(num, 5, 1), neg, ab, NULL, 0);
		sbf(s, ".flt16.%u", BIT(num, 0) * 2);
	}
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
	efo_src(s, BIT(w1, 2) ? 2 : 0, BF(w0, 20, 14), BIT(w1, 7), BIT(w1, 8));
	sbs(s, ", ");
	efo_src(s, BF(w0, 31, 30), BF(w0, 13, 7), BIT(w1, 5), BIT(w1, 6));
	sbs(s, ", ");
	efo_src(s, BF(w0, 29, 28), BF(w0, 6, 0), BIT(w1, 3), BIT(w1, 4));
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
	f16 = BIT(w1, 22) ? (sub == 0 && !clip ? 1 : 2) : 0;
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
				   0, 0, NULL, f16);
			return;
		}
		emit_src0_f(s, w0, w1, BIT(w1, 7), BIT(w1, 8), NULL, f16);
		sbs(s, ", ");
		emit_src_f(s, src_bank(w0, w1, 1), BF(w0, 13, 7),
			   BIT(w1, 5), BIT(w1, 6), NULL, f16);
		sbs(s, ", ");
		emit_src_f(s, src_bank(w0, w1, 2), BF(w0, 6, 0),
			   BIT(w1, 3), BIT(w1, 4), NULL, f16);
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
	if (!t && src_bank(w0, w1, 1) == 6)	/* a plain mov prints it in hex */
		sbf(s, "#0x%08X", BF(w0, 13, 7));
	else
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
	emit_repeat(s, w1);
	sbs(s, " ");
	emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	if (bm != 15)
		sbf(s, ".bytemask%u%u%u%u", BIT(bm, 3), BIT(bm, 2),
		    BIT(bm, 1), BIT(bm, 0));
	if (!BIT(w1, 21)) emit_mask(s, BF(w1, 15, 12));
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
	if (!atomic || BF(w0, 17, 16)) sbf(s, ".%u", BF(w0, 17, 16));
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0), 0, 0, NULL);
	if (!atomic || BF(w0, 15, 14)) sbf(s, ".%u", BF(w0, 15, 14));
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
	sbs(s, pred2[BF(w1, 26, 25)]);
	sbs(s, "sop2");
	emit_sop_mods(s, w1, 1);
	sbs(s, " ");
	emit_dst_c10(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	sbs(s, ", ");
	emit_src_c10(s, src_bank(w0, w1, 1), BF(w0, 13, 7));
	sbs(s, ", ");
	emit_src_c10(s, src_bank(w0, w1, 2), BF(w0, 6, 0));
	/* each side may carry a bare "comp" operand ahead of its selects */
	if (BIT(w0, 20)) sbs(s, ", comp");
	sbf(s, ", %s%s", csel1[c1], BIT(w1, 24) ? ".comp" : "");
	sbf(s, ", %s%s", csel2[c2], BIT(w1, 15) ? ".comp" : "");
	sbf(s, ", %s+asop2 ", op[BF(w0, 19, 18)]);
	if (BIT(w0, 15)) sbs(s, "comp, ");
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
 * All three share the register layout. Source 0 is the odd one: it has a single
 * bank bit, w1[2], choosing r or pa, and reaches the internal registers through
 * the 60..63 aliases rather than through a bank code. */
static const char *const sop3_sel[8] = {
	"zero", "asat", "s1", "s1a", "s0", "s0a", "s2", "s2a"
};
static const char *const sop3_asel[4] = { "zero", "s0a", "s1a", "s2a" };

static void emit_sop3_regs(struct sb *s, uint32_t w0, uint32_t w1)
{
	emit_dst_c10(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	sbs(s, ", ");
	emit_src_c10(s, BIT(w1, 2) ? 2 : 0, BF(w0, 20, 14));
	sbs(s, ", ");
	emit_src_c10(s, src_bank(w0, w1, 1), BF(w0, 13, 7));
	sbs(s, ", ");
	emit_src_c10(s, src_bank(w0, w1, 2), BF(w0, 6, 0));
}

/* SOP3's alpha side has four forms in w1[11:10]: asop, alrp, arsop, and alrp
 * again with a negate on the colour operation. Each prints a different operand
 * count, and asop's second factor is the colour select 2 reprinted - the same
 * field, complement and all. */
static void dis_sop3(struct sb *s, uint32_t w0, uint32_t w1)
{
	unsigned form = BF(w1, 11, 10);

	sbs(s, pred2[BF(w1, 26, 25)]);
	sbs(s, "sop3");
	emit_sop_mods(s, w1, 0);
	sbs(s, " ");
	emit_sop3_regs(s, w0, w1);
	sbf(s, ", %s%s", sop3_sel[BF(w1, 8, 6)], BIT(w1, 24) ? ".comp" : "");
	sbf(s, ", %s%s", sop3_sel[BF(w1, 5, 3)], BIT(w1, 15) ? ".comp" : "");
	sbf(s, ", %s", BIT(w1, 20) ? "sub" : "add");
	if (form == 3) sbs(s, ", neg");
	if (form == 1 || form == 3) {
		sbf(s, "+alrp %s%s", BIT(w1, 13) ? "s1a" : "zero",
		    BIT(w1, 9) ? ".comp" : "");
		sbf(s, ", %s%s", BIT(w1, 12) ? "s2a" : "zero",
		    BIT(w1, 14) ? ".comp" : "");
		return;
	}
	sbf(s, "+%s %s%s", form ? "arsop" : "asop", sop3_asel[BF(w1, 13, 12)],
	    BIT(w1, 14) ? ".comp" : "");
	if (!form)
		sbf(s, ", %s%s", sop3_sel[BF(w1, 5, 3)],
		    BIT(w1, 15) ? ".comp" : "");
	sbf(s, ", %s", BIT(w1, 9) ? "sub" : "add");
}

static void dis_lrp1(struct sb *s, uint32_t w0, uint32_t w1)
{
	sbs(s, pred2[BF(w1, 26, 25)]);
	sbs(s, "lrp1");
	emit_sop_mods(s, w1, 0);
	sbs(s, " ");
	emit_sop3_regs(s, w0, w1);
	/* two one-bit selects with their own complements */
	sbf(s, ", %s%s", BIT(w1, 13) ? "s1" : "zero", BIT(w1, 20) ? ".comp" : "");
	sbf(s, ", %s%s", BIT(w1, 12) ? "s2" : "zero", BIT(w1, 14) ? ".comp" : "");
	sbf(s, ", %s+asop ", BIT(w1, 11) ? "s0a" : "s0");
	sbf(s, "%s%s", sop3_sel[BF(w1, 8, 6)], BIT(w1, 24) ? ".comp" : "");
	sbf(s, ", %s%s", sop3_sel[BF(w1, 5, 3)], BIT(w1, 15) ? ".comp" : "");
	sbf(s, ", %s", BIT(w1, 9) ? "sub" : "add");
}

/* LRP2 spends the colour side on four selects and keeps SOP3's alpha lerp. Its
 * third and fourth operands are one 2-bit field, not two independent bits: the
 * code either substitutes "one" for the third or complements one of the pair. */
static const char *const lrp2_cd[4][2] = {
	{ "s1", "s2" }, { "s1", "s2.comp" }, { "one", "s2" }, { "s1.comp", "s2" }
};

static void dis_lrp2(struct sb *s, uint32_t w0, uint32_t w1)
{
	unsigned cd = (BIT(w1, 20) << 1) | BIT(w1, 11);

	sbs(s, pred2[BF(w1, 26, 25)]);
	sbs(s, "lrp2");
	emit_sop_mods(s, w1, 0);
	sbs(s, " ");
	emit_sop3_regs(s, w0, w1);
	sbf(s, ", %s%s", sop3_sel[BF(w1, 8, 6)], BIT(w1, 24) ? ".comp" : "");
	sbf(s, ", %s%s", sop3_sel[BF(w1, 5, 3)], BIT(w1, 15) ? ".comp" : "");
	sbf(s, ", %s, %s+alrp ", lrp2_cd[cd][0], lrp2_cd[cd][1]);
	sbf(s, "%s%s", BIT(w1, 13) ? "s1a" : "zero", BIT(w1, 9) ? ".comp" : "");
	sbf(s, ", %s%s", BIT(w1, 12) ? "s2a" : "zero", BIT(w1, 14) ? ".comp" : "");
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
	sbs(s, pred2[BF(w1, 26, 25)]);
	sbs(s, "sop2wm");
	emit_sop_mods(s, w1, 0);
	sbs(s, " ");
	emit_dst_c10(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	sbf(s, ".bytemask%u%u%u%u", BIT(w1, 11), BIT(w1, 14), BIT(w1, 13),
	    BIT(w1, 12));
	sbs(s, ", ");
	emit_src_c10(s, src_bank(w0, w1, 1), BF(w0, 13, 7));
	sbs(s, ", ");
	emit_src_c10(s, src_bank(w0, w1, 2), BF(w0, 6, 0));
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

/* w1[18] is overloaded by ALU class: F16 operands on the float ops, C10 on the
 * three fp8 ones, and the .partial flag on the bitwise ops. */
static int test_fmt(unsigned a)
{
	if (a <= 14) return 1;
	if (a == 37 || a == 39 || a == 40) return 2;
	return 0;
}

/* fadd, fsubflr, fmul and fsub drop a zero F16 component index */
static int test_drops_comp(unsigned a)
{
	return a == 0 || a == 3 || a == 13 || a == 14;
}

/* only the integer 8-bit ALU ops carry the w1[22] saturate flag */
static int test_has_sat(unsigned a)
{
	return (a >= 32 && a <= 36) || a == 38;
}

/* group 0x09: TEST */
static void dis_test(struct sb *s, uint32_t w0, uint32_t w1)
{
	unsigned a = BF(w0, 19, 14);
	int fmt, f16, ext = BIT(w1, 18);
	char suf[16];
	int r;
	if (!test_alu[a]) { sbs(s, "invalid_test_aluop"); return; }
	r = test_suffix(suf, BF(w1, 11, 7));
	if (r == -1) { sbs(s, "invalid_test_zero_test"); return; }
	if (r == -2) { sbs(s, "invalid_test_sign_test"); return; }
	fmt = ext ? test_fmt(a) : 0;
	f16 = fmt != 1 ? 0 : test_drops_comp(a) ? 2 : 1;
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, test_alu[a]);
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 20)) sbs(s, ".syncs");
	if (ext && a >= 48) sbs(s, ".partial");
	if (BIT(w1, 21)) sbs(s, ".onceonly");
	if (BIT(w1, 22) && test_has_sat(a)) sbs(s, ".sat");
	sbs(s, suf);
	sbf(s, ".%s ", test_chan[BF(w1, 6, 4)]);
	if (!BIT(w0, 20)) sbs(s, "!");
	if (fmt == 2)
		emit_dst_c10(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	else
		emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	emit_mask(s, BF(w1, 15, 12));
	sbf(s, ", p%u, ", BF(w1, 3, 2));
	if (a >= 48 && src_bank(w0, w1, 1) == 6)
		sbf(s, "#0x%08X", BF(w0, 13, 7));
	else if (fmt == 2)
		emit_src_c10(s, src_bank(w0, w1, 1), BF(w0, 13, 7));
	else
		emit_src_f(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL, f16);
	if (test_alu_nsrc(a) == 2) {
		int b = src_bank(w0, w1, 2);
		sbs(s, ", ");
		if (fmt == 2)
			emit_src_c10(s, b, BF(w0, 6, 0));
		else
			emit_src_f(s, b, BF(w0, 6, 0), 0, 0, NULL, f16);
	}
}

/* group 0x0F: TESTMASK - like TEST but writes a mask, no predicate operand */
static void dis_testmask(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const mk[4] = { "bmsk", "wmsk", "dmsk", NULL };
	unsigned a = BF(w0, 19, 14), mt = BF(w1, 5, 4);
	int fmt, f16, ext = BIT(w1, 18);
	char suf[16];
	int r;
	if (!test_alu[a]) { sbs(s, "invalid_test_aluop"); return; }
	r = test_suffix(suf, BF(w1, 11, 7));
	if (r == -1) { sbs(s, "invalid_test_zero_test"); return; }
	if (r == -2) { sbs(s, "invalid_test_sign_test"); return; }
	if (!mk[mt]) { sbs(s, "invalid_test_mask_type"); return; }
	fmt = ext ? test_fmt(a) : 0;
	f16 = fmt != 1 ? 0 : test_drops_comp(a) ? 2 : 1;
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbs(s, test_alu[a]);
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 20)) sbs(s, ".syncs");
	if (ext && a >= 48) sbs(s, ".partial");
	if (BIT(w1, 21)) sbs(s, ".onceonly");
	if (BIT(w1, 22) && test_has_sat(a)) sbs(s, ".sat");
	sbs(s, suf);
	sbf(s, ".%s ", mk[mt]);
	if (!BIT(w0, 20)) sbs(s, "!");
	if (fmt == 2)
		emit_dst_c10(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	else
		emit_dst(s, (BIT(w1, 19) << 2) | BF(w1, 1, 0), BF(w0, 27, 21));
	emit_mask(s, BF(w1, 15, 12));
	sbs(s, ", ");
	if (fmt == 2)
		emit_src_c10(s, src_bank(w0, w1, 1), BF(w0, 13, 7));
	else
		emit_src_f(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL, f16);
	if (test_alu_nsrc(a) == 2) {
		int b = src_bank(w0, w1, 2);
		sbs(s, ", ");
		if (a >= 48 && b == 6)		/* bitwise: a bare 32-bit constant */
			sbf(s, "#0x%08X", BF(w0, 6, 0));
		else if (fmt == 2)
			emit_src_c10(s, b, BF(w0, 6, 0));
		else
			emit_src_f(s, b, BF(w0, 6, 0), 0, 0, NULL, f16);
	}
}

/* groups 0x0A..0x0D: bitwise ops. An immediate source 2 is a 16-bit field
 * scaled by the built-in shifter; the vendor decoder folds the shift into
 * the printed constant, which is why the shift never appears in the text. */
/* SMP and its three variants share one encoding: w1[9:8] picks the variant and
 * w1[11:10] the coordinate dimensionality, so smp1d..smp3d and the bias,
 * replace and grad forms all come out of one case. The operands are
 * destination, coordinate, texture state, then the dependent-read counter.
 *
 * It does not use the operand frame the rest of this group does: there is no
 * source 2, w0[31:30] carries the texture-state bank where the others put
 * source 1's, and w1[18] is a bank bit rather than .end. Field positions were
 * recovered by bit-flip probing Imagination's decoder, see
 * work/usse-unmodelled/. */
static void dis_smp(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const var[4] = { "", "bias", "replace", "grad" };
	static const int s0bank[4] = { 0, 2, 1, 3 };	/* r, pa, o, sa */
	static const char *const s0fmt[4] = { NULL, ".flt16", ".c10", NULL };
	unsigned dim = BF(w1, 11, 10), fmt = BF(w1, 4, 3), v = BF(w1, 9, 8);

	if (dim == 3) { sbs(s, "invalid_smp_lod_mode"); return; }
	if (fmt == 3) { sbs(s, "invalid_smp_data_type"); return; }
	sbs(s, pred3[BF(w1, 26, 24)]);
	sbf(s, "smp%ud%s", dim + 1, var[v]);
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 20)) sbs(s, ".syncs");
	emit_repeat(s, w1);
	sbs(s, " ");
	dst_noalias = 1;		/* SMP names its destination temp */
	emit_dst(s, BIT(w1, 7) ? 2 : 0, BF(w0, 27, 21));
	dst_noalias = 0;
	emit_dstmask(s, w1);
	sbs(s, ", ");
	emit_src(s, s0bank[(BIT(w1, 18) << 1) | BIT(w1, 2)], BF(w0, 20, 14),
		 0, 0, s0fmt[fmt]);
	sbs(s, ", ");
	emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
	if (v) {
		sbs(s, ", ");
		emit_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0), 0, 0, NULL);
	}
	sbf(s, ", drc%u", BF(w1, 1, 0));
}

/* group 0x18: unsigned 8- and 16-bit dot products. Register fields are six
 * bits wide here, the seventh bit being a .c10 flag -- except in the constant
 * and immediate banks, which use all seven -- so the indexed form takes the
 * compact layout. w1[21:20] == 3 selects the u16 variant and w1[24] the
 * four-component form; the alpha co-issue is only present for a dot3 with
 * w1[10:9] != 3, and the alpha scale is printed separately when it is not. */
/* Shared operand frame: destination w0[27:21], sources w0[20:14], w0[13:7]
 * and w0[6:0], banks in w0[31:28] plus the extension bits w1[19], w1[17] and
 * w1[16], and the modifier block w1[23:12]. IMA8, FPMA and the dot products
 * spend the top bit of every register field on a .c10 flag instead -- except
 * in the constant and immediate banks, which keep all seven -- which also
 * makes their indexed form take the compact layout. */
static void emit_frame_src(struct sb *s, int bank, unsigned num, int c10,
			   int neg, const char *suf)
{
	if (c10 && bank != 5 && bank != 6) {
		src_tail = BIT(num, 6) ? ".c10" : NULL;
		num = BF(num, 5, 0);
	}
	emit_src_f(s, bank, num, neg, 0, suf, c10);
	src_tail = NULL;
}

/* source 0 of the frame; FIRH and FIRV share source 1's bank for it */
static void emit_frame_src0(struct sb *s, uint32_t w0, uint32_t w1, int bank,
			    int c10, int neg, const char *suf)
{
	emit_frame_src(s, bank, BF(w0, 20, 14), c10, neg, suf);
}

static void emit_frame_dst(struct sb *s, uint32_t w0, uint32_t w1, int c10)
{
	int bank = (BIT(w1, 19) << 2) | BF(w1, 1, 0), lo = 0;
	unsigned n = BF(w0, 27, 21), alias = c10 ? 60 : 124;

	if (c10 && bank != 5 && bank != 6) { lo = BIT(n, 6); n = BF(n, 5, 0); }
	if (!bank && n >= alias) sbf(s, "i%u", n - alias);
	else if (bank == 3) emit_indexed(s, n, c10);
	else emit_dst(s, bank, n);
	if (lo) sbs(s, ".c10");
}

/* skipinv / nosched / end / repeat, in the order this group prints them */
static void emit_frame_mods(struct sb *s, uint32_t w1, unsigned rep)
{
	if (BIT(w1, 23)) sbs(s, ".skipinv");
	if (BIT(w1, 22)) sbs(s, ".nosched");
	if (BIT(w1, 18)) sbs(s, ".end");
	if (rep) sbf(s, ".repeat%u", rep + 1);
}

/* group 0x18: unsigned 8- and 16-bit dot products. w1[21:20] == 3 selects the
 * u16 variant and w1[24] the four-component form; the alpha co-issue is only
 * present for a dot3 with w1[10:9] != 3, and the alpha scale is then printed
 * as part of it rather than as an operand of its own. */
static void dis_dot(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const scale[4] = { "x1", "x2", "x4", "x8" };
	static const char *const sel[4] = { "zero", "s1a", "s2a", "" };
	static const char *const aop[4] = { "aadd", "asub", "aintrp1", "aintrp2" };
	unsigned o1 = BF(w1, 21, 20), o3 = BF(w1, 10, 9), a = BF(w1, 5, 4);
	int u16 = o1 == 3, dot4 = BIT(w1, 24);
	int co = !dot4 && !u16 && o3 != 3;

	sbs(s, pred2[BF(w1, 26, 25)]);
	sbf(s, "u%ddot%d%s", u16 ? 16 : 8, dot4 ? 4 : 3, BIT(w1, 6) ? "off" : "");
	emit_frame_mods(s, w1, BF(w1, 14, 12));
	sbs(s, " ");
	emit_frame_dst(s, w0, w1, 1);
	sbf(s, ", C%s", scale[BF(w1, 8, 7)]);
	if (dot4 || o3 == 3) sbf(s, ", A%s", scale[BF(w0, 17, 16)]);
	sbs(s, ", ");
	emit_frame_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 1, 0,
		       BIT(w1, 11) ? ".comp" : NULL);
	sbs(s, ", ");
	emit_frame_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0), 1, 0,
		       BIT(w1, 15) ? ".comp" : NULL);
	if (!co) return;
	sbf(s, "+%s ", aop[a]);
	if (a >= 2) {
		emit_frame_src0(s, w0, w1, BIT(w1, 2) ? 2 : 0, 1, 0, NULL);
		sbf(s, ", %s, %s%s", sel[o1], sel[o3], BIT(w1, 3) ? ".comp" : "");
	} else {
		sbf(s, "A%s, %s%s, s1a%s, %s%s, s2a", scale[BF(w0, 17, 16)],
		    sel[o1], BIT(w1, 2) ? ".comp" : "",
		    BIT(w0, 15) ? ".comp" : "",
		    sel[o3], BIT(w1, 3) ? ".comp" : "");
	}
}

/* groups 0x13 and 0x19: IMA8 and FPMA share one encoding -- three sources in
 * the c10 frame followed by six operand selectors, each with its own .comp. */
static void dis_ima8(struct sb *s, uint32_t w0, uint32_t w1, const char *name)
{
	static const char *const sel5[4] = { "s0", "s1", "s0a", "s1a" };

	sbs(s, pred2[BF(w1, 26, 25)]);
	sbs(s, name);
	emit_frame_mods(s, w1, BF(w1, 14, 12));
	if (BIT(w1, 11)) sbs(s, ".sat");
	sbs(s, " ");
	emit_frame_dst(s, w0, w1, 1);
	sbs(s, ", ");
	emit_frame_src0(s, w0, w1, BIT(w1, 2) ? 2 : 0, 1, BIT(w1, 3), NULL);
	sbs(s, ", ");
	emit_frame_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 1, 0, NULL);
	sbs(s, ", ");
	emit_frame_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0), 1, 0, NULL);
	sbf(s, ", %s%s", sel5[BF(w1, 21, 20)], BIT(w1, 10) ? ".comp" : "");
	sbf(s, ", %s%s", BIT(w1, 5) ? "s1a" : "s1", BIT(w1, 24) ? ".comp" : "");
	sbf(s, ", %s%s", BIT(w1, 4) ? "s2a" : "s2", BIT(w1, 15) ? ".comp" : "");
	sbf(s, ", %s%s", BIT(w1, 9) ? "s1a" : "s0a", BIT(w1, 6) ? ".comp" : "");
	sbf(s, ", s1a%s", BIT(w1, 7) ? ".comp" : "");
	sbf(s, ", s2a%s", BIT(w1, 8) ? ".comp" : "");
}

/* group 0x16: ADIF, BILIN and FIRV, picked by w1[21:20]; and group 0x17,
 * FIRH. All four use the plain seven-bit frame. FIRH and FIRV have no bank
 * of their own for source 0 and borrow source 1's. */
static void dis_adif(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const fmt[4] = { "u8", "s8", "o8", NULL };
	unsigned sel = BF(w1, 21, 20), f = BF(w1, 9, 8);
	int s1bank = src_bank(w0, w1, 1);

	if (sel == 1) { sbs(s, "invalid_adiffirvbilin_opsel"); return; }
	if (sel >= 2 && f == 3) {
		sbs(s, sel == 2 ? "invalid_bilin_source_format"
				: "invalid_firv_flag");
		return;
	}
	sbs(s, pred2[BF(w1, 26, 25)]);
	sbs(s, sel == 2 ? "bilin" : sel == 3 ? "firv" :
	       BIT(w1, 6) ? "adifsum" : "adif");
	emit_frame_mods(s, w1, BF(w1, 14, 12));
	sbs(s, " ");
	if (sel == 3 && !BIT(w1, 15)) sbs(s, "!");
	emit_frame_dst(s, w0, w1, 0);
	if (sel || BIT(w1, 6)) {
		sbs(s, ", ");
		emit_frame_src0(s, w0, w1,
				sel == 3 ? s1bank : BIT(w1, 2) ? 2 : 0, 0, 0,
				sel ? NULL : BIT(w1, 15) ? ".high" : ".low");
	}
	sbs(s, ", ");
	emit_frame_src(s, s1bank, BF(w0, 13, 7), 0, 0, NULL);
	sbs(s, ", ");
	emit_frame_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0), 0, 0, NULL);
	if (sel < 2) return;
	sbf(s, ", %s", fmt[f]);
	if (sel == 2) {
		sbf(s, ", %s", BIT(w1, 24) ? "interleaved" : "planar");
		sbf(s, ", %s", BIT(w1, 11) ? "src23" : "src01");
		sbf(s, ", %s", BIT(w1, 10) ? "dst23" : "dst01");
		if (BIT(w1, 15)) sbs(s, ", rnd");
	} else {
		if (BIT(w1, 24)) sbs(s, ", +src2.2");
		if (BIT(w1, 7)) sbs(s, ", iadd");
		if (BIT(w1, 10)) sbs(s, ", scale");
	}
}

static void dis_firh(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const fmt[4] = { "u8", "s8", "o8", NULL };
	static const char *const mode[4] = { "rep", "msc", "mdc", "reserved" };
	unsigned f = BF(w1, 9, 8);
	int s1bank = src_bank(w0, w1, 1);
	int imm = BIT(w1, 10) | (BIT(w1, 11) << 1) | (BIT(w1, 14) << 2) |
		  (BIT(w1, 15) << 3) | (BIT(w1, 24) << 4);

	if (f == 3) { sbs(s, "invalid_firh_source_format"); return; }
	sbs(s, pred2[BF(w1, 26, 25)]);
	sbs(s, "firh");
	emit_frame_mods(s, w1, BF(w1, 13, 12));
	sbs(s, " ");
	emit_frame_dst(s, w0, w1, 0);
	sbs(s, ", ");
	emit_frame_src0(s, w0, w1, s1bank, 0, 0, NULL);
	sbs(s, ", ");
	emit_frame_src(s, s1bank, BF(w0, 13, 7), 0, 0, NULL);
	sbs(s, ", ");
	emit_frame_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0), 0, 0, NULL);
	sbf(s, ", %s, %s, fcs%u, #%d, #%u", fmt[f], mode[BF(w1, 7, 6)],
	    BF(w1, 5, 3), imm >= 16 ? imm - 32 : imm, BF(w1, 21, 20));
}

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
	sbs(s, "[");
	emit_ext(s, base_bank, BF(w0, 20, 14));
	sbs(s, ",");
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
		if (BIT(w1, 23)) sbs(s, ".syncs");
		if (BIT(w1, 11)) sbs(s, ".nosched");
		if (BIT(w1, 18)) sbs(s, ".end");
		if (BIT(w0, 0)) sbs(s, ".tog");
		return;
	}
	if (op < USP_BA || op > USP_NOP) {
		sbs(s, "invalid_flow_control_op2");
		return;
	}
	sbs(s, pred3[BF(w1, 26, 24)]);
	switch (op) {
	case USP_BA:
	case USP_BR:
		sbs(s, op == USP_BA ? "ba" : "br");
		if (BIT(w1, 23)) sbs(s, ".synce");
		if (BIT(w1, 9)) sbs(s, ".savelink");
		if (op == USP_BR && BIT(w0, 11))	/* relative, signed */
			sbf(s, " -#0x%08X", 0x1000 - BF(w0, 11, 0));
		else
			sbf(s, " #0x%08X", BF(w0, 11, 0));
		break;
	case USP_LAPC:
		sbs(s, "lapc");
		if (BIT(w1, 23)) sbs(s, ".synce");
		break;
	case USP_SETL:
		sbs(s, "mov pclink, ");
		if (src_bank(w0, w1, 1) == 6)
			sbf(s, "#0x%08X", BF(w0, 13, 7));
		else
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
	case USP_SMOA: {
		static const char *const wm[4] = { "none", "repeat", "clamp",
						   "mirror" };
		sbs(s, "smoa ");
		sbf(s, "#%d, ", s10(BF(w0, 31, 30) | (BF(w1, 7, 0) << 2)));
		sbf(s, "#%d, ", s10(BF(w0, 29, 20)));
		sbf(s, "#%d, ", s10(BF(w0, 19, 10)));
		sbf(s, "#%d, ", s10(BF(w0, 9, 0)));
		for (i = 0; i < 4; i++)
			sbf(s, "%s%s", wm[BF(w1, 15 - i * 2, 14 - i * 2)],
			    i < 3 ? ", " : "");
		break;
	}
	case USP_SMR:
		sbf(s, "smr #%u, #%u, #%u, #%u", BF(w1, 15, 4),
		    BF(w0, 31, 24) | (BF(w1, 3, 0) << 8),
		    BF(w0, 23, 12), BF(w0, 11, 0));
		break;
	case USP_SMLSI:
		sbs(s, "smlsi ");
		for (i = 0; i < 4; i++) {
			unsigned b = BF(w0, 31 - i * 8, 24 - i * 8);
			if (BIT(w1, 3 - i))
				sbf(s, "swizzle(%c%c%c%c), ", swz[BF(b, 1, 0)],
				    swz[BF(b, 3, 2)], swz[BF(b, 5, 4)],
				    swz[BF(b, 7, 6)]);
			else sbf(s, "#%d, ", (int)(signed char)b);
		}
		for (i = 0; i < 4; i++)
			sbf(s, "%s, ", BIT(w1, 3 - i) ? "swizzlemode"
						     : "incrementmode");
		sbf(s, "#%u, #%u, #%u", BF(w1, 15, 12) * 4,
		    BF(w1, 11, 8) * 4, BF(w1, 7, 4) * 4);
		break;
	case USP_SMBO:
		sbf(s, "smbo #%u, #%u, #%u, #%u",
		    BF(w1, 15, 4), BF(w0, 31, 24) | (BF(w1, 3, 0) << 8),
		    BF(w0, 23, 12), BF(w0, 11, 0));
		break;
	case USP_IMO:
		sbf(s, "imo #%d, #%d, #%d, #%d", moe_s7(BF(w1, 15, 4)),
		    moe_s7(BF(w0, 31, 24) | (BF(w1, 3, 0) << 8)),
		    moe_s7(BF(w0, 23, 12)), moe_s7(BF(w0, 11, 0)));
		break;
	case USP_SETFC:
		sbf(s, "setfc #%u, #%u", BIT(w0, 0), BIT(w0, 8));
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
		int s0 = 1, s1 = 1, s2 = 1, wimm = 1;
		if (tgt == 3) { sbs(s, "invalid_emit_target"); break; }
		if (tgt == 0) {
			sbs(s, BIT(w0, 26) ? "emitpix1" : "emitpix2");
			if (BIT(w0, 26)) { s2 = 0; wimm = 0; }
		} else if (tgt == 1) {
			s0 = 0; wimm = 0;
			switch (BF(w1, 13, 12)) {
			case 0: sbs(s, "emitst"); s2 = 0; break;
			case 1: sbs(s, "emitvtx"); s1 = 0; break;
			case 2: sbs(s, "emitprimitive"); wimm = 1; break;
			default: sbs(s, "invalid_emit_mte_control"); break;
			}
			if (BF(w1, 13, 12) == 3) break;
		} else {
			sbs(s, "emitpds");
		}
		if (BIT(w1, 18)) sbs(s, ".end");
		if (tgt == 2) {
			if (BIT(w1, 13)) sbs(s, ".tasks");
			if (BIT(w1, 12)) sbs(s, ".taske");
		}
		if (BIT(w0, 21)) sbs(s, ".freep");
		sbf(s, " #%u /* incp */", BF(w1, 1, 0));
		if (s0) {
			sbs(s, ", ");
			emit_src0_ext(s, w0, w1);
		}
		if (s1) {
			sbs(s, ", ");
			emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
		}
		if (s2) {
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
		if (BF(w0, 7, 4)) sbs(s, "invalid_mutex_number");
		else sbf(s, "%s #0", op == USP_LOCK ? "lock" : "release");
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
		sbf(s, "wop #%u", BF(w0, 1, 0));
		break;
	default:
		sbs(s, "invalid_opcode");
	}
}

/* group 0x1F, sub-group 21:20 == 3: visibility test / coefficient ops */
static void dis_vistest(struct sb *s, uint32_t w0, uint32_t w1)
{
	static const char *const fb[4] = { "fb", "nfb", "optdwd", "optdwd" };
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
		emit_src0_ext(s, w0, w1);
		sbs(s, ", ");
		emit_src(s, src_bank(w0, w1, 1), BF(w0, 13, 7), 0, 0, NULL);
		sbs(s, ", ");
		emit_src(s, src_bank(w0, w1, 2), BF(w0, 6, 0), 0, 0, NULL);
		return;
	}
	if (sub != 1 && sub != 3) { sbs(s, "invalid_vistest_op2"); return; }
	sbs(s, pred2[BF(w1, 10, 9)]);
	sbs(s, sub == 1 ? "atst8" : "depthf");
	if (BIT(w1, 23)) sbs(s, ".syncs");
	if (BIT(w1, 11)) sbs(s, ".nosched");
	if (BIT(w1, 18)) sbs(s, ".end");
	if (sub == 1 && BIT(w1, 22)) sbs(s, ".c10");
	sbs(s, " ");
	if (sub == 1)
		emit_dst(s, BF(w1, 1, 0), BF(w0, 27, 21));
	else
		emit_src0_ext(s, w0, w1);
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
		if (!BIT(w1, 21)) dis_sop3(&s, w0, w1);
		else if (BIT(w1, 10)) dis_lrp2(&s, w0, w1);
		else dis_lrp1(&s, w0, w1);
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
	case 0x13: dis_ima8(&s, w0, w1, "ima8"); break;
	case 0x16: dis_adif(&s, w0, w1); break;
	case 0x17: dis_firh(&s, w0, w1); break;
	case 0x18: dis_dot(&s, w0, w1); break;
	case 0x19: dis_ima8(&s, w0, w1, "fpma"); break;
	case 0x1C: dis_smp(&s, w0, w1); break;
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
