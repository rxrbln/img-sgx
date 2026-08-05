/*
 * usse.h - shared definitions for the USSE (PowerVR SGX Series5) toolchain
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef USSE_H
#define USSE_H

#include <stdint.h>
#include <stddef.h>

/* A USSE instruction is 64 bit, stored little-endian as word0 then word1.
 * The archived encoding tables address bits as "1:31-27" = w1 bits 31..27. */
struct usse_insn {
	uint32_t w0;
	uint32_t w1;
};

#define BF(w, hi, lo)	(((w) >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1))
#define BIT(w, b)	(((w) >> (b)) & 1u)

/* USP_OPCODE enumeration, upstream/usse-docs/USP_OPCODE.txt */
enum usp_opcode {
	USP_INVALID = 0, USP_MAD, USP_ADM, USP_MSA, USP_FRC, USP_RCP, USP_RSQ,
	USP_LOG, USP_EXP, USP_DP, USP_DDP, USP_DDPC, USP_MIN, USP_MAX, USP_DSX,
	USP_DSY, USP_MOVC, USP_FMAD16, USP_EFO, USP_PCKUNPCK, USP_TEST, USP_AND,
	USP_OR, USP_XOR, USP_SHL, USP_ROL, USP_SHR, USP_ASR, USP_RLP,
	USP_TESTMASK, USP_SOP2, USP_SOP3, USP_SOPWM, USP_IMA8, USP_IMA16,
	USP_IMAE, USP_ADIF, USP_BILIN, USP_FIRV, USP_FIRH, USP_DOT3, USP_DOT4,
	USP_FPMA, USP_SMP, USP_SMPBIAS, USP_SMPREPLACE, USP_SMPGRAD, USP_LD,
	USP_ST, USP_BA, USP_BR, USP_LAPC, USP_SETL, USP_SAVL, USP_NOP, USP_SMOA,
	USP_SMR, USP_SMLSI, USP_SMBO, USP_IMO, USP_SETFC, USP_IDF, USP_WDF,
	USP_SETM, USP_EMIT, USP_LIMM, USP_LOCK, USP_RELEASE, USP_LDR, USP_STR,
	USP_WOP, USP_PCOEFF, USP_PTOFF, USP_ATST8, USP_DEPTHF,
	USP_OPCODE_COUNT		/* 75 */
};

extern const char *const usp_opcode_name[USP_OPCODE_COUNT];

/* Classify a raw instruction word pair into a USP_OPCODE. Returns
 * USP_INVALID for encodings the tables mark invalid. */
enum usp_opcode usse_classify(const struct usse_insn *in);

/* Disassemble into buf (vendor-compatible text). Returns 0 on success. */
int usse_disasm(const struct usse_insn *in, char *buf, size_t buflen);

/* Assemble one line of text. Returns 0 on success, -1 on parse error with
 * an English message in err. */
int usse_asm(const char *line, struct usse_insn *out, char *err, size_t errlen);

/* Register banks as the vendor disassembler names them. Source operands and
 * destination operands use different orderings of the same 3-bit field. */
enum usse_bank {
	BK_TEMP = 0, BK_OUTPUT, BK_PRIMATTR, BK_SECATTR,
	BK_INDEX, BK_SPECIAL, BK_IMMEDIATE, BK_FPINTERNAL,
	BK_IREG				/* index-register write, dest only */
};

extern const char *const usse_bank_name[9];

#endif /* USSE_H */
