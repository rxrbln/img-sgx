/* Open replacement for Xpsb.so - primary (texture-sampling) PDS programs.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 *
 * The program a fragment draw needs on the pixel side: launch the USE task,
 * then for each sampled unit issue one iterator (DOUTI) and one texture sample
 * (DOUTT). Field positions are those of tools/isa-pds (README section 2, "Word
 * layout" and "Opcode table"), which decodes the whole SGX535 capture corpus.
 *
 * Both shapes this file emits exist in that corpus verbatim: one unit as
 * P_mt2, two units as P_mt3. Every word below is checked against them by
 * test_pds.c, so nothing here is inferred from a shape that was never seen.
 *
 * Data segment layout, taken from those two captures:
 *
 *	ds0[0]     USE task control word 0	ds1[0]     USE task control word 2
 *	ds0[1]     USE task control word 1	ds1[1+2t]  unit t iterator control
 *	ds0[2+2t]  unit t texture state 0	ds1[2+2t]  unit t texture address
 *	ds0[3+2t]  unit t texture state 1
 *
 * The closed Xpsb.so swaps the two ds1 slots - address at ds1[1+2t], iterator
 * at ds1[2+2t] (disasm/emit-pixel-shader.md section 2). Both are self
 * consistent because each driver's DOUTT selects the matching slot; this file
 * follows the capture, which is what the existing stream replays and what the
 * relocations at heap+0x368 / +0x370 already target.
 *
 * Disassembly of the generated ntex == 2 program, so the bytes are auditable
 * (tools/isa-pds/pds-dis -b 0x20010340 -d 16), byte-identical to P_mt3:
 *
 *	DATA @20010340  16 dwords
 *	  20010340: 0018102c 00000000 03fe0090 6c01f01f 03fe0090 6c00f00f 00000000 00000000
 *	  20010360: 00000020 0fc0a201 804ee000 0c00fa02 804ef000 00000000 00000000 00000000
 *	CODE @20010380  6 dwords
 *	  20010380: 07000345  movs doutu, ds0[0], ds0[1], ds1[0], ds1[0]
 *		; doutu: exe=+0x100 coff=0x10000 iterdep texdep | mode=parallel | trc=0 sdsoft
 *	  20010384: 070418a2  movs douti, ds1[1], ds0[2], ds0[3], ds0[3]
 *		; douti: texissue=1 useissue=10 uselast dim=4D
 *	  20010388: 07042364  movs doutt, ds0[2], ds0[3], ds1[2], ds1[3]
 *		; doutt: texture state {03fe0090 6c01f01f 804ee000} tex@0x804ee000
 *	  2001038c: 070438a2  movs douti, ds1[3], ds0[2], ds0[3], ds0[3]
 *		; douti: texissue=2 useissue=15 texlast dim=1D
 *	  20010390: 07084364  movs doutt, ds0[4], ds0[5], ds1[4], ds1[5]
 *		; doutt: texture state {03fe0090 6c00f00f 804ef000} tex@0x804ef000
 *	  20010394: af000000  halt
 *
 * The ntex == 1 program is the same minus the second DOUTI/DOUTT pair, and is
 * byte-identical to what the working stream carries at heap+0x340.
 */
#include "xpsb_pds.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* The MOVS encoder and its operand names now live in xpsb_pds.h. */
#define MOVS  XPSB_MOVS

#define S1L XPSB_PDS_S1L
#define S1H XPSB_PDS_S1H
#define S2L XPSB_PDS_S2L
#define S2H XPSB_PDS_S2H

#define DOUTI XPSB_PDS_PORT_DOUTI
#define DOUTT XPSB_PDS_PORT_DOUTT
#define DOUTU XPSB_PDS_PORT_DOUTU

#define HALT XPSB_PDS_HALTW

static void put(uint32_t *data, unsigned *n, unsigned bank, unsigned idx,
		uint32_t v)
{
	unsigned d = xpsb_pds_ds_dword(bank, idx);

	data[d] = v;
	if (d + 1 > *n)
		*n = d + 1;
}

unsigned xpsb_pds_issue_regs(unsigned nissue, const struct xpsb_pds_issue *issue)
{
	unsigned i, n = 0;

	for (i = 0; i < nissue; i++) {
		if (issue[i].useissue != XPSB_DOUTI_NONE)
			n += issue[i].unpacked ?
			     xpsb_douti_regs(issue[i].usedim,
					     issue[i].usef16) : 1u;
		if (issue[i].texissue != XPSB_DOUTI_NONE)
			n++;
	}
	return n;
}

int xpsb_pds_gen_primary_issues(unsigned nissue,
				const struct xpsb_pds_issue *issue,
				const uint32_t use[3],
				uint32_t *data, unsigned *ndata,
				uint32_t *code, unsigned *ncode,
				unsigned *code_off)
{
	return xpsb_pds_gen_primary_issues_max(nissue, issue, use, data, ndata,
					       code, ncode, code_off,
					       XPSB_PDS_CAP_DATA);
}

int xpsb_pds_gen_primary_issues_max(unsigned nissue,
				    const struct xpsb_pds_issue *issue,
				    const uint32_t use[3],
				    uint32_t *data, unsigned *ndata,
				    uint32_t *code, unsigned *ncode,
				    unsigned *code_off, unsigned max_data)
{
	unsigned n = 0, c = 0, i, t = 0, ntex = 0;
	int lastuse = -1, lasttex = -1;

	if (!nissue || nissue > XPSB_PDS_MAX_ISSUE || !issue || !use) {
		errno = EINVAL;
		return -1;
	}
	for (i = 0; i < nissue; i++) {
		if (issue[i].useissue != XPSB_DOUTI_NONE)
			lastuse = (int)i;
		if (issue[i].texissue != XPSB_DOUTI_NONE) {
			lasttex = (int)i;
			ntex++;
		}
	}
	/* Sized before anything is written: the last issue's address slot is
	 * the highest data dword and the code is one word an issue, one a
	 * sampled unit, the launch and the halt. Four issues reach ds1[8],
	 * memory dword 24, past the caller's sixteen. */
	{
		/* Sized by the slots each issue really reaches. A DOUTI reads
		 * only ds1[1 + 2i] - the three ds0 operands beside it are the
		 * same fixed pair every time and are ignored when it samples
		 * nothing. The address and state slots at 2 + 2i belong to the
		 * DOUTT, so only a texture issue needs them.
		 *
		 * Reserving them for every issue put the ceiling at three,
		 * because a fourth reaches ds1[8] and so memory dword 24 of
		 * sixteen - and a whole configuration was refused for slots it
		 * would never have read. */
		unsigned hi = xpsb_pds_ds_dword(1, 1 + 2 * (nissue - 1));

		if (lasttex >= 0) {
			unsigned t = xpsb_pds_ds_dword(1,
						 2 + 2 * (unsigned)lasttex);
			unsigned u = xpsb_pds_ds_dword(0,
						 3 + 2 * (unsigned)lasttex);

			if (t > hi)
				hi = t;
			if (u > hi)
				hi = u;
		}
		if (hi >= max_data || hi >= XPSB_PDS_MAX_DATA ||
		    2 + nissue + ntex > XPSB_PDS_MAX_CODE) {
			errno = ENOSPC;
			return -1;
		}
	}

	memset(data, 0, max_data * sizeof *data);
	put(data, &n, 0, 0, use[0]);
	put(data, &n, 0, 1, use[1]);
	put(data, &n, 1, 0, use[2]);
	code[c++] = MOVS(0, 0, S1L, S1H, S2L, S2L, DOUTU);

	/* ds1[1 + 2i] is the issue's control word and ds1[2 + 2i] the texture
	 * address, with the state pair in ds0 - the layout the captured
	 * program uses, extended one slot pair per issue. */
	for (i = 0; i < nissue; i++) {
		uint32_t w = issue[i].word ? issue[i].word :
			     xpsb_pds_douti(issue[i].texissue, issue[i].texdim,
					    issue[i].useissue, issue[i].usedim,
					    (issue[i].unpacked ?
					     XPSB_DOUTI_UNPACKED : 0u) |
					    (issue[i].unpacked &&
					     issue[i].usef16 ?
					     XPSB_DOUTI_USEFORMAT_F16 : 0u) |
					    ((int)i == lasttex ?
					     XPSB_DOUTI_TEXLAST : 0u) |
					    ((int)i == lastuse ?
					     XPSB_DOUTI_USELAST : 0u));

		if (issue[i].flatshade && !issue[i].word)
			w = (w & ~XPSB_DOUTI_FLAT_MASK) |
			    ((uint32_t)(issue[i].flatshade - 1u) <<
			     XPSB_DOUTI_FLAT_SHIFT);
		put(data, &n, 1, 1 + 2 * i, w);
		/* Only a texture issue's DOUTT reads these, and writing them
		 * for one that samples nothing grew the segment past what the
		 * region holds. */
		if (issue[i].texissue != XPSB_DOUTI_NONE) {
			put(data, &n, 0, 2 + 2 * i, issue[i].ctl);
			put(data, &n, 0, 3 + 2 * i, issue[i].fmt);
			put(data, &n, 1, 2 + 2 * i, issue[i].addr);
		}
		code[c++] = MOVS(1, i, S2H, S1L, S1H, S1H, DOUTI);
		if (issue[i].texissue != XPSB_DOUTI_NONE) {
			code[c++] = MOVS(1 + i, 1 + i, S1L, S1H, S2L, S2H,
					 DOUTT);
			t++;
		}
	}
	(void)t;
	code[c++] = HALT;
	n = (n + 3) & ~3u;

	*ndata = n;
	*ncode = c;
	*code_off = n * 4;
	return 0;
}

int xpsb_pds_gen_primary(unsigned ntex, const struct xpsb_pds_tex *tex,
			 const uint32_t use[3],
			 uint32_t *data, unsigned *ndata,
			 uint32_t *code, unsigned *ncode,
			 unsigned *code_off)
{
	struct xpsb_pds_issue issue[XPSB_PDS_NTEX_MAX];
	unsigned t;

	/* The captured shape as an issue list: every unit samples its own
	 * coordinate set, and the iterated colour rides on the first one's
	 * issue. The words this produces are the captured words. */
	if (ntex < 1 || ntex > XPSB_PDS_NTEX_MAX || !tex || !use) {
		errno = EINVAL;
		return -1;
	}
	memset(issue, 0, sizeof issue);
	for (t = 0; t < ntex; t++) {
		issue[t].texissue = (uint8_t)t;
		issue[t].texdim = 3;
		issue[t].useissue = t ? XPSB_DOUTI_NONE : XPSB_DOUTI_COLOUR0;
		issue[t].usedim = t ? 1 : 4;
		issue[t].word = tex[t].itr;
		issue[t].ctl = tex[t].ctl;
		issue[t].fmt = tex[t].fmt;
		issue[t].addr = tex[t].addr;
	}
	return xpsb_pds_gen_primary_issues(ntex, issue, use, data, ndata,
					   code, ncode, code_off);
}
