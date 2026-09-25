/*
 * usse_isa.h - SGX535 USSE instruction encoder/decoder
 *
 * Field layout recovered by exhaustive single-bit differential disassembly
 * against Imagination's own USSE disassembler at SGX535 rev 1.2.1; see
 * backend/README.md for the derivation and the residual unknowns.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef USSE_ISA_H
#define USSE_ISA_H

#include <stdint.h>
#include <stddef.h>

/* Logical register banks. The hardware numbers them differently for the
 * destination and for sources (slots 3 and 4 are swapped), so callers use
 * this enum and the encoder maps it. */
enum usse_bank {
	USSE_TEMP = 0,
	USSE_OUT,
	USSE_PA,
	USSE_SA,
	USSE_CONST,
	USSE_IMMB,
	USSE_INTERNAL,
	USSE_INDEX,
	USSE_BANK_COUNT
};

/* Hardwired float constants, confirmed from vendor codegen: c48..c51 read
 * 0.0 and c52..c55 read 1.0. See README "hardware constants". */
#define USSE_C_ZERO	48
#define USSE_C_ONE	52

/* The upper half of the special bank is the global registers (useasm.c
 * CheckAndEncodeGlobalRegisterNumber: g<n> encodes as the SPECIAL bank with
 * EURASIA_USE_SPECIAL_INTERNALDATA, 0x40, set). g16 is BFCONTROL, whose bit 0
 * the ISP sets by the triangle's winding - measured set for GL's front face
 * under GL_CCW with no flip, see sgx_face_swap_of(). */
#define USSE_G_BASE		0x40
#define USSE_G_BFCONTROL	(USSE_G_BASE + 16)

enum usse_op {
	USSE_MAD = 0,	/* dst = s0 * s1 + s2                       */
	USSE_ADM,	/* semantics not determined                 */
	USSE_MSA,	/* semantics not determined                 */
	USSE_SUBFLR,	/* dst = s1 - floor(s2)                     */
	USSE_RCP, USSE_RSQ, USSE_LOG, USSE_EXP,
	USSE_DP,	/* iteration count = term count             */
	USSE_MIN, USSE_MAX,
	USSE_DSX, USSE_DSY,	/* screen-space derivatives, group 0x04 */
	USSE_MOV,
	USSE_MOVC,	/* dst = test(s0) ? s1 : s2                 */
	USSE_PCKU8F32,
	USSE_UNPCKF32U8,	/* one byte of a packed dword to a float */
	USSE_SMP,
	USSE_LIMM,
	USSE_SMLSI,
	USSE_EMIT,
	USSE_NOP,
	USSE_BA, USSE_BR,
	USSE_TEST,	/* set a predicate from an ALU result       */
	USSE_WDF,	/* wait for a dependent read to land        */
	USSE_PCKF16F32,	/* two floats to an f16 pair in one register */
	/* One half, u16 or s16 of a register to a float; the source's comp
	 * selects the half. The same group as the byte unpack with the
	 * source-format field set to F16 (5), U16 (3) or S16 (4) - the
	 * DDK's EURASIA_USE1_PCK_FMT_* (sgxdefs.h:5455-5462). */
	USSE_UNPCKF32F16,
	USSE_UNPCKF32U16,
	USSE_UNPCKF32S16,
	/* The extended float operation: two multipliers and two adders in one
	 * instruction, one result to the unified store and the other two to
	 * the internal registers i0 and i1. sgxdefs.h:5141 EURASIA_USE1_OP_EFO
	 * and the EURASIA_USE1_EFO_* fields at 5398-5427. */
	USSE_EFO,
	/* Sum of products on four 8-bit channels with a channel write mask:
	 * dst = src1 * sel1 cop src2 * sel2, alpha through aop. sgxdefs.h
	 * EURASIA_USE1_OP_SOPWM and the EURASIA_USE1_SOP2WM_* fields. */
	USSE_SOPWM,
	/* A word taken as it stands, imm and raw_w1 - for the visibility-test
	 * group (PCOEFF, ATST8), which nothing else here builds. */
	USSE_RAW,
	USSE_OP_COUNT
};

/* SOPWM selectors, operators and the channel write mask. On this core the
 * mask's bits are A, B, G, R from bit 0 (not SGX_FEATURE_USE_VEC34). */
enum usse_sop_sel { USSE_SOP_ZERO = 0, USSE_SOP_SRCALPHASAT, USSE_SOP_SRC1,
		    USSE_SOP_SRC1ALPHA, USSE_SOP_SRC2 = 6,
		    USSE_SOP_SRC2ALPHA };
enum usse_sop_op { USSE_SOP_ADD = 0, USSE_SOP_SUB, USSE_SOP_MIN,
		   USSE_SOP_MAX };
#define USSE_SOP_WM_A	1u
#define USSE_SOP_WM_B	2u
#define USSE_SOP_WM_G	4u
#define USSE_SOP_WM_R	8u

/* EFO wiring. The four selects name what feeds the two multipliers, the two
 * adders, the two internal registers and the unified-store destination; the
 * names are Imagination's own (sgxdefs.h:5402-5427). */
/* Which result the unified-store destination takes, w1[21:20]. */
enum usse_efo_dsrc { USSE_EFO_D_I0 = 0, USSE_EFO_D_I1, USSE_EFO_D_A0,
		     USSE_EFO_D_A1 };
/* What i0 and i1 take, w1[19:18]. */
enum usse_efo_isrc { USSE_EFO_I_A0A1 = 0, USSE_EFO_I_A1A0, USSE_EFO_I_M0M1,
		     USSE_EFO_I_A0M1 };
/* The adders, w1[17:16]. A1LNEG negates the left-hand input of a1. */
enum usse_efo_asrc { USSE_EFO_A_M0M1_I1I0 = 0, USSE_EFO_A_M0S2_I1I0,
		     USSE_EFO_A_M0I0_I1M1, USSE_EFO_A_S0S1_S2S0 };
/* The multipliers, w1[15:14]. */
enum usse_efo_msrc { USSE_EFO_M_S0S1_S0S2 = 0, USSE_EFO_M_S0S1_S0S0,
		     USSE_EFO_M_S1S2_S0S0, USSE_EFO_M_S1I0_S0I1 };

/* Iterations one EFO can run, w1[13:12] holding count - 1
 * (sgxdefs.h:5425 EURASIA_USE1_EFO_RCOUNT_MAX). */
#define USSE_EFO_MAX_REPEAT	4

/* TEST condition, w1[11:7]: the sign term in [11:10] and the zero term in
 * [9:7]. "poz" is positive or zero, which is the survive condition for a
 * discard written as "kill where the value is negative". */
#define USSE_TEST_POZ	18u

/* TEST ALU sub-operation, w0[19:14]. */
#define USSE_TEST_FADD	0u

/* MOVC test on src0, float form. */
enum usse_movc_test { USSE_MOVC_TZ = 0, USSE_MOVC_TNZ, USSE_MOVC_TN };

enum usse_emit_target { USSE_EMIT_PIX2 = 0, USSE_EMIT_STATE = 4,
			USSE_EMIT_VTX = 5, USSE_EMIT_PRIM = 6 };

struct usse_operand {
	uint8_t bank;
	uint8_t num;
	uint8_t neg;
	uint8_t abs;
	uint8_t comp;	/* PCK only: which f32 of the source pair */
};

struct usse_insn {
	uint8_t op;
	struct usse_operand dst;
	struct usse_operand src[3];

	uint8_t mask;		/* iteration mask, used when repeat == 0 */
	uint8_t repeat;		/* 1..16 iterations; 0 selects mask mode */
	uint8_t skipinv, nosched, end, syncstart;
	uint8_t pred;		/* 0 none, 1..4 = p0..p3, 5..6 = !p0,!p1 */

	uint8_t movc_test;
	uint8_t test_type;	/* TEST: condition, w1[11:7]             */
	/* The condition is named test<sign><combine><zero> by Imagination's
	 * own disassembler: sign is t/n/p (always, negative, positive),
	 * combine is o/a (or, and), zero is t/z/nz. So "and" of an always-true
	 * sign test with a zero test is a plain comparison against zero. */
#define USSE_TEST_TAZ	0x03	/* result == 0  (testtaz)  */
#define USSE_TEST_TANZ	0x05	/* result != 0  (testtanz) */
#define USSE_TEST_NAT	0x09	/* result <  0  (testnat)  */
#define USSE_TEST_ALU_FADD	0x00
	/* The ALU select in w0[19:18] (sgxdefs.h EURASIA_USE0_TEST_ALUSEL_*)
	 * above the op in w0[17:14]: 3 is the bitwise unit and its AND is 0,
	 * which is the form the vendor's compiler reads the face bit with
	 * (usc2/icvt_core.c CheckFaceType: and.testnz on g16 and #1). */
#define USSE_TEST_ALU_AND	0x30
	uint8_t test_chan;	/* TEST: channel select, w1[6:4]         */
	uint8_t test_alu;	/* TEST: ALU sub-operation, w0[19:14]    */
	uint8_t test_pdst;	/* TEST: predicate written, p0..p3       */
	/* TEST: the ALU result is written as well as the predicate, w0[20].
	 * The vendor's assembler refuses the suppressed form for a bitwise
	 * ALU, so that form always carries it. */
	uint8_t test_wr;
	uint8_t smp_dim;	/* 1,2,3 */
	uint8_t smp_drc;
	uint8_t smp_f16;	/* coordinate is an f16 pair, w1[3]      */
	/* The LOD mode, w1[9:8]: EURASIA_USE1_SMP_LODM_* (sgxdefs.h:6339).
	 * BIAS and REPLACE take the value from src[2], in the coordinate's
	 * format. GRADIENTS is not modelled. */
#define USSE_SMP_LODM_NONE	0
#define USSE_SMP_LODM_BIAS	1
#define USSE_SMP_LODM_REPLACE	2
	uint8_t smp_lodm;
	uint8_t bytemask;	/* PCK destination byte mask             */
	uint8_t scale;		/* PCK: scale f32 [0,1] to the byte range */
	uint8_t emit_target;
	uint8_t emit_freep;

	/* EFO: the four selects, the two internal-register write enables and
	 * the a1 left-input negate. */
	uint8_t efo_dsrc, efo_isrc, efo_asrc, efo_msrc;
	uint8_t efo_wi0, efo_wi1;
	uint8_t efo_a1lneg;

	/* SOPWM: the two selectors, their complement modifiers, the colour
	 * and alpha operators and the channel write mask. */
	uint8_t sop_sel1, sop_sel2, sop_mod1, sop_mod2;
	uint8_t sop_cop, sop_aop, sop_wmask;

	uint32_t imm;		/* LIMM; RAW's w0 */
	uint32_t raw_w1;	/* RAW's w1 */
	int32_t offset;		/* BA/BR, in instructions */

	int8_t moe_inc[4];	/* SMLSI: dst, s0, s1, s2                */
	uint8_t moe_swz[4];
	uint8_t moe_isswz[4];
};

/* Encode one instruction. Returns 0, or -1 with *err set to a static string
 * when the request cannot be represented. */
int usse_encode(const struct usse_insn *in, uint64_t *out, const char **err);

/* Decode. Returns 0 when the word is one of the forms modelled here, -1 when
 * the opcode is outside that subset (not an error, just unmodelled). */
int usse_decode(uint64_t word, struct usse_insn *out);
int usse_op_has_dst(unsigned op);

/* Render in Imagination's disassembly syntax, for oracle comparison. */
void usse_text(const struct usse_insn *in, char *buf, size_t n);

const char *usse_op_name(unsigned op);
int usse_op_has_skipinv(unsigned op);
unsigned usse_op_srcs(unsigned op);	/* bitmask of source slots used */
int usse_op_has_srcmod(unsigned op);	/* form carries negate/absolute bits */

#endif /* USSE_ISA_H */
