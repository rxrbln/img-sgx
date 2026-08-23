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
#define XPSB_PDS_MAX_DATA  16
#define XPSB_PDS_MAX_CODE  8   /* 6 emitted + room for the XPSB_PDS_INJECT test hook */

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

/* PDS state descriptor word: size in [31:24], (addr - PSB_MEM_PDS_START) >> 4
 * in [23:0]. */
static inline uint32_t xpsb_pds_desc_word(uint32_t gpu_addr, unsigned size)
{
	return ((uint32_t)size << 24) |
	       (((gpu_addr - 0x20000000u) >> 4) & 0x00ffffffu);
}

#endif /* _XPSB_PDS_H_ */
