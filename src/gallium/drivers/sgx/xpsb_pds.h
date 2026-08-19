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
