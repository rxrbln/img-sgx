/* Open replacement for Xpsb.so - primary (texture-sampling) PDS programs.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _XPSB_PDS_H_
#define _XPSB_PDS_H_

#include <stdint.h>

#define XPSB_PDS_NTEX_MAX  2
/* Issues one primary program may carry. Each costs two ds1 and two ds0 slots,
 * and the code segment sits between the data segment and the vertex PDS
 * program's own data at heap+0x3a0 - which is what caps this at three, not
 * anything in the hardware. A wider list needs the primary program moved the
 * way the driver already moves its per-record copies. */
/* One per coordinate set, plus the dummy texture issue that keeps a
 * textureless pixel task at full rate. */
#define XPSB_PDS_MAX_ISSUE 10
#define XPSB_PDS_MAX_DATA  48
#define XPSB_PDS_MAX_CODE  24  /* 2 + one per issue + one per sampled unit, and the test hook */
/* Data dwords the captured slot holds. The arrays above are sized for the
 * widest list the spare block takes; this is what a program built where the
 * capture had it may use, and it is the default budget so that a frame which
 * fits there is laid out exactly as before. */
#define XPSB_PDS_CAP_DATA  16

/* MOVS: [31:30] group 0, [29:27] type 0, [26:24] cc 7 (always), [23] SRC1SEL,
 * [22:18] SRC1 (a ds0 pair), [17:13] SRC2 (a ds1 pair), [12:11] [10:9] [8:7]
 * [6:5] the four swizzle slots, [4] unused on SGX535, [3:0] destination port.
 * A slot reads dword 2*SRCn + (swiz & 1) of the bank its swizzle names.
 * Shared with xpsb_heap.c, which emits the parameter heap's PDS programs from
 * the same encoder rather than transcribing them. */
/* The general form: [31:30] group, [29:27] type, [26:24] condition. Every
 * MOVS-family word in the captured parameter heap re-encodes exactly through
 * this - plain MOVS, MOVSA, and the conditional MOVS the vertex program uses. */
#define XPSB_PDS_ENC(group, type, cc, src1, src2, s0, s1, s2, s3, dest)	\
	(((uint32_t)(group) << 30) | ((uint32_t)(type) << 27) |		\
	 ((uint32_t)(cc) << 24) | ((uint32_t)(src1) << 18) |		\
	 ((uint32_t)(src2) << 13) | ((uint32_t)(s0) << 11) |		\
	 ((uint32_t)(s1) << 9) | ((uint32_t)(s2) << 7) |		\
	 ((uint32_t)(s3) << 5) | (uint32_t)(dest))

#define XPSB_PDS_CC_ALWAYS 7
#define XPSB_PDS_CC_IF0    3
#define XPSB_PDS_TYPE_MOVS 0
#define XPSB_PDS_TYPE_MOVSA 5

#define XPSB_MOVS(src1, src2, s0, s1, s2, s3, dest)			\
	XPSB_PDS_ENC(0, XPSB_PDS_TYPE_MOVS, XPSB_PDS_CC_ALWAYS,		\
		     src1, src2, s0, s1, s2, s3, dest)

#define XPSB_PDS_S1L 0
#define XPSB_PDS_S1H 1
#define XPSB_PDS_S2L 2
#define XPSB_PDS_S2H 3

#define XPSB_PDS_PORT_DOUTI 2
#define XPSB_PDS_PORT_DOUTD 3
#define XPSB_PDS_PORT_DOUTT 4
#define XPSB_PDS_PORT_DOUTU 5

#define XPSB_PDS_HALTW 0xaf000000u

/* One sampled unit. All four words are payloads of the TAG/USE interface, not
 * of the PDS ISA: ctl/fmt/addr are the three dwords EURASIA_TAG_TEXTURE_STATE
 * defines, itr is the DOUTI control word. The generator only places them. */
struct xpsb_pds_tex {
	uint32_t ctl;
	uint32_t fmt;
	uint32_t addr;
	uint32_t itr;
};

/* DOUTI iterator control word. The fields are the vendor's
 * psb_emit_ps_primary_compiled(): the low nibble is the coordinate set handed
 * to the TAG and the [15:12] nibble is what is delivered to the USE, 15 in
 * either meaning "none". usedim is how many primary-attribute registers the
 * USE issue claims - one when the value is delivered packed, which is how the
 * iterated colour arrives.
 *
 * A varying is texissue 15 with useissue set to its coordinate set; a sampled
 * unit is the reverse; the vendor also merges the two into one word. */
/* The field names are the DDK's (EURASIA_PDS_DOUTI_*), matched against the
 * dropped gfx_linux_ddk hwdefs. Two long-standing misreadings corrected by
 * them: bits [9:8] are not a coordinate width but TEXPROJ, the TAG's
 * projection - 0 none, 1 divide by the RHW plane, 2 divide by the
 * coordinate's own last component, 3 by its third - so the "texdim 3, always"
 * this driver emits is TEXPROJ 2, the divide the perspective correction rides
 * on; and bit 24 is not a use-enable but USEPERSPECTIVE, correcting the USE
 * issue against the RHW plane the record's fourth position float carries.
 * "texdim 2 stalls the render" was TEXPROJ_RHW waiting on a plane the frame
 * then never declared. */
#define XPSB_DOUTI_NONE		15u
#define XPSB_DOUTI_COLOUR0	10u	/* the packed diffuse colour       */
#define XPSB_DOUTI_COLOUR1	11u
#define XPSB_DOUTI_TEXLAST	(1u << 11)
#define XPSB_DOUTI_USEEN	(1u << 24)	/* USEPERSPECTIVE            */
#define XPSB_DOUTI_USELAST	(1u << 25)
#define XPSB_DOUTI_UNPACKED	(1u << 20)	/* USECOLFLOAT               */
/* [27:26] is EURASIA_PDS_DOUTI_FLATSHADE (sgxdefs.h:3750-3755, the
 * !defined(SGX545) branch this core takes): 0..2 take the value from vertex
 * 0, 1 or 2 of the triangle and 3 interpolates it. Note which end is which -
 * an all-zero field is flat from vertex 0, not gouraud, so GOURAUD is a value
 * that has to be written, which is why XPSB_DOUTI_FMT_DEFAULT carries it.
 *
 * The field belongs to the USE half of the word. The TAG fields are [11:0]
 * and every USE field is above them, this one among them; and where the
 * vendor's own generator folds a sampling iterator into the issue before it,
 * it copies EURASIA_DOUTI_TAG_MASK only - TEXISSUE, TEXCENTROID, TEXWRAP,
 * TEXPROJ and TEXLASTISSUE, not FLATSHADE (codegen/pds/pds.c:152-157,
 * 1176-1177). So a merged word keeps the corner its USE issue asked for, and
 * a word that both samples and iterates may be flat: the vendor produces
 * exactly that for a flat-shaded textured draw. What the hardware does not
 * support is the other direction - the TAG cannot sample a coordinate set the
 * program wants flat, "the hardware doesn't support non-dependent texture
 * samples with flat shaded texture coordinates"
 * (tools/intern/usc2/regpack.c:5722-5726, icvt_core.c:6112-6115) - and a
 * texture coordinate delivered to the USE can be flat like any other varying
 * (usc.h:1053-1055).
 *
 * The vendor gives an iterator VTX2 when the MTE's shade model is
 * EURASIA_MTE_SHADE_VERTEX2 and the issue does not sample, gouraud otherwise:
 * "colours are affected by colour-interpolation, texcoords are always gouraud
 * shaded", opengles1/usegles.c:2240-2252. That test is on the sampler, not on
 * the slot, so it covers a colour routed onto a coordinate set under
 * FIX_HW_BRN_25211 as well as one on USEISSUE_V0. */
#define XPSB_DOUTI_FLAT_SHIFT	26
#define XPSB_DOUTI_FLAT_MASK	(3u << XPSB_DOUTI_FLAT_SHIFT)
#define XPSB_DOUTI_FMT_DEFAULT	(3u << 26)	/* FLATSHADE_GOURAUD         */

/* DOUTI[29:28], EURASIA_PDS_DOUTI_USEFORMAT (sgxdefs.h:3757-3763). The field
 * exists on this core: it is guarded by SGX_FEATURE_EXTENDED_USE_ALU, which
 * SGX535 defines (sgxfeaturedefs.h:215). Code 0 is INT8, which the vendor
 * documents as "backwards compatible with SGX535" - INT8 only for a base or
 * highlight colour with USECOLFLOAT clear, F32 in every other case
 * (opengles2/use.c:2185-2192) - so it is what every frame here has been
 * emitting for a coordinate set. Code 2 delivers the iterated value as half
 * floats instead, two components to a primary attribute register. */
#define XPSB_DOUTI_USEFORMAT_SHIFT	28
#define XPSB_DOUTI_USEFORMAT_INT8	(0u << XPSB_DOUTI_USEFORMAT_SHIFT)
#define XPSB_DOUTI_USEFORMAT_INT10	(1u << XPSB_DOUTI_USEFORMAT_SHIFT)
#define XPSB_DOUTI_USEFORMAT_F16	(2u << XPSB_DOUTI_USEFORMAT_SHIFT)

/* Primary attribute registers an iterated value of ncomp components claims.
 * The USEDIM field always counts components - the vendor writes uCoordDim - 1
 * into it whatever the format (opengles2/use.c:2179), and its own dummy
 * iteration pairs a four-component F16 load with a two-register data size
 * (usp/finalise.c:3646-3652) - so the register count follows from the format:
 * one component to a register as F32, two as F16 (usp_inputdata.c:1401-1409,
 * uCompsPerReg 2 and uRegChansPerComp 2). */
static inline unsigned xpsb_douti_regs(unsigned ncomp, int f16)
{
	unsigned n = ncomp ? ncomp : 1u;

	return f16 ? (n + 1u) / 2u : n;
}

/* DOUTU word 0's dependency bits: the task waits for the issues it is told to
 * expect, so they have to match the DOUTI/DOUTT list exactly. */
/* DOUTU word 1's punch-through field, EURASIA_PDS_DOUTU1_PUNCHTHROUGH: 0 is
 * disabled, 1 is phase one, 2 phase two. The vendor sets phase one whenever
 * the program can discard. */
#define XPSB_DOUTU1_PUNCHTHROUGH	(3u << 24)
#define XPSB_DOUTU1_PUNCHTHROUGH_PHASE1	(1u << 24)
/* Phase 1's code address and its valid bit; set per program by the driver. */
#define XPSB_DOUTU1_EXE1		0xfffu

#define XPSB_DOUTU_ITERDEP	(1u << 19)
#define XPSB_DOUTU_TEXDEP	(1u << 20)

static inline uint32_t xpsb_pds_douti(unsigned texissue, unsigned texdim,
				      unsigned useissue, unsigned usedim,
				      uint32_t flags)
{
	uint32_t w = (texissue & 0xfu) | ((useissue & 0xfu) << 12) |
		     XPSB_DOUTI_FMT_DEFAULT | flags;


	if (texissue != XPSB_DOUTI_NONE && texdim)
		w |= ((texdim - 1u) & 3u) << 8;
	if (useissue != XPSB_DOUTI_NONE)
		w |= (((usedim ? usedim : 1u) - 1u) & 3u) << 22 |
		     XPSB_DOUTI_USEEN;
	return w;
}

/* One issue of the primary program: what it hands the TAG, what it hands the
 * USE, and how many registers the latter claims. */
struct xpsb_pds_issue {
	uint8_t texissue;	/* coordinate set to sample, or 15       */
	uint8_t texdim;		/* 2 or 3; only read when sampling       */
	uint8_t useissue;	/* what to iterate, or 15                */
	uint8_t usedim;		/* components iterated                   */
	uint8_t unpacked;	/* delivered as floats rather than packed */
	/* Which coordinate set this issue iterates, or 0xff. The useissue
	 * field cannot say: a set carried on a colour iterator names V0 or
	 * V1 there, and the caller's base array is indexed by set. */
	uint8_t useset;
	/* Zero interpolates; 1..3 take the value from vertex 0, 1 or 2 - the
	 * hardware field offset by one, so it shares an encoding with the
	 * MTE's shade model. Only the USE side of the issue is affected; what
	 * the issue samples is iterated gouraud whatever this says. */
	uint8_t flatshade;
	/* Delivered as half floats: usedim still counts components, but two
	 * of them share a register, so the issue claims half as many. Only
	 * read for an unpacked issue - the packed colour is one dword and the
	 * field is not honoured for it. */
	uint8_t usef16;
	/* A texture issue added only so the frame has one - a pixel task with
	 * no TAG issue runs an order of magnitude slower on this part, and the
	 * vendor driver never submits one - so it is the first thing dropped
	 * when the program does not fit. */
	uint8_t dummy;
	uint32_t word;		/* control word verbatim; 0 = build one   */
	uint32_t ctl, fmt, addr; /* texture state, when sampling         */
};

/* As xpsb_pds_gen_primary(), but from an explicit issue list: one DOUTI per
 * issue and a DOUTT only for those that sample. The last-issue flags are
 * applied to the last of each kind. */
/* As xpsb_pds_gen_primary_issues(), with the data budget named: the region the
 * program is being built in bounds the list, not the caller's array. */
int xpsb_pds_gen_primary_issues_max(unsigned nissue,
				    const struct xpsb_pds_issue *issue,
				    const uint32_t use[3],
				    uint32_t *data, unsigned *ndata,
				    uint32_t *code, unsigned *ncode,
				    unsigned *code_off, unsigned max_data);
int xpsb_pds_gen_primary_issues(unsigned nissue,
				const struct xpsb_pds_issue *issue,
				const uint32_t use[3],
				uint32_t *data, unsigned *ndata,
				uint32_t *code, unsigned *ncode,
				unsigned *code_off);

/* How many primary-attribute registers an issue list claims: a packed value
 * occupies one register whatever its usedim says, an unpacked one as many as
 * xpsb_douti_regs() gives for its format, and every sampled unit's texel
 * occupies one more. */
unsigned xpsb_pds_issue_regs(unsigned nissue, const struct xpsb_pds_issue *issue);

/* Build the primary PDS program for ntex sampled units. use[] is the 3-dword
 * USE task control block. data and code must have room for XPSB_PDS_MAX_DATA
 * and XPSB_PDS_MAX_CODE dwords; *code_off is the byte offset of the code
 * segment from the start of the data segment. Returns 0, or -1 with EINVAL. */
int xpsb_pds_gen_primary(unsigned ntex, const struct xpsb_pds_tex *tex,
			 const uint32_t use[3],
			 uint32_t *data, unsigned *ndata,
			 uint32_t *code, unsigned *ncode,
			 unsigned *code_off);

/* Memory dword backing ds<bank>[idx]: SGX535 has no PDS_DATA_INTERLEAVE_2DWORDS,
 * so PDS_NUM_DWORDS_PER_ROW is 8 and the banks alternate every 8 dwords. */
static inline unsigned xpsb_pds_ds_dword(unsigned bank, unsigned idx)
{
	return (idx / 8) * 16 + bank * 8 + idx % 8;
}

/* ---- the primary PDS data segment's layout, in one place ----
 *
 * Every slot an issue owns, named rather than stepped. Each of these was open
 * coded at some call site once, with a stride that is right for the first
 * three issues and wrong for the fourth - ds0[8] is memory dword 16, not 8 -
 * and each wrong one showed up as a core stall with no MMU fault rather than
 * as anything a reader could see. There is one definition now and the callers
 * ask it. */
static inline unsigned xpsb_pds_ctl_dw(unsigned issue)
{
	return xpsb_pds_ds_dword(0, 2 + 2 * issue);
}
static inline unsigned xpsb_pds_fmt_dw(unsigned issue)
{
	return xpsb_pds_ds_dword(0, 3 + 2 * issue);
}
static inline unsigned xpsb_pds_addr_dw(unsigned issue)
{
	return xpsb_pds_ds_dword(1, 2 + 2 * issue);
}
static inline unsigned xpsb_pds_douti_dw(unsigned issue)
{
	return xpsb_pds_ds_dword(1, 1 + 2 * issue);
}

/* The highest data dword a list of n issues reaches. `samples` says whether
 * the last issue's DOUTT slots count: an iterating issue reads only its DOUTI
 * word, and reserving the texture slots for it put the ceiling at three when
 * the part would take four. */
static inline unsigned xpsb_pds_list_high_dw(unsigned n, int samples)
{
	unsigned hi, q;

	if (!n)
		return 0;
	hi = xpsb_pds_douti_dw(n - 1);
	if (!samples)
		return hi;
	q = xpsb_pds_addr_dw(n - 1);
	if (q > hi)
		hi = q;
	q = xpsb_pds_fmt_dw(n - 1);
	if (q > hi)
		hi = q;
	return hi;
}

/* Whether that list fits a segment of max_data dwords. One test, so the
 * builder and everything that asks before building cannot disagree - they did,
 * and the disagreement appended an issue that was then shed while the register
 * bases went on counting it. */
static inline int xpsb_pds_list_fits(unsigned n, int samples, unsigned max_data)
{
	return n && n <= XPSB_PDS_MAX_ISSUE &&
	       xpsb_pds_list_high_dw(n, samples) < max_data;
}

/* Issues the generator can actually build. The data segment lays issue i's
 * texture address at ds1[2 + 2i], and ds1[8] is memory dword 24 - past the
 * sixteen the heap's primary PDS region holds before the vertex descriptor at
 * XPSB_PDS_VTXDESC_OFF - so a fourth issue overruns however it is filled.
 * XPSB_PDS_MAX_ISSUE bounds the caller's array; this bounds the program. */
static inline int xpsb_pds_issues_fit(unsigned n)
{
	/* What this bounds is the dummy TAG appended to a list, and that is a
	 * texture issue - so its DOUTT slots count, not the DOUTI alone. */
	return xpsb_pds_list_fits(n, 1, XPSB_PDS_CAP_DATA);
}

/* PDS state descriptor word: size in [31:24], (addr - PSB_MEM_PDS_START) >> 4
 * in [23:0]. */
static inline uint32_t xpsb_pds_desc_word(uint32_t gpu_addr, unsigned size)
{
	return ((uint32_t)size << 24) |
	       (((gpu_addr - 0x20000000u) >> 4) & 0x00ffffffu);
}

#endif /* _XPSB_PDS_H_ */
