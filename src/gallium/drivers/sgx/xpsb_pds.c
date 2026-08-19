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

/* MOVS: [31:30] group 0, [29:27] type 0, [26:24] cc 7 (always), [23] SRC1SEL,
 * [22:18] SRC1 (a ds0 pair), [17:13] SRC2 (a ds1 pair), [12:11] [10:9] [8:7]
 * [6:5] the four swizzle slots, [4] unused on SGX535, [3:0] destination port.
 * A slot reads dword 2*SRCn + (swiz & 1) of the bank its swizzle names. */
#define MOVS(src1, src2, s0, s1, s2, s3, dest)				\
	(0x07000000u | ((uint32_t)(src1) << 18) | ((uint32_t)(src2) << 13) | \
	 ((uint32_t)(s0) << 11) | ((uint32_t)(s1) << 9) |		\
	 ((uint32_t)(s2) << 7) | ((uint32_t)(s3) << 5) | (uint32_t)(dest))

#define S1L 0
#define S1H 1
#define S2L 2
#define S2H 3

#define DOUTI 2
#define DOUTT 4
#define DOUTU 5

#define HALT 0xaf000000u

static void put(uint32_t *data, unsigned *n, unsigned bank, unsigned idx,
		uint32_t v)
{
	unsigned d = xpsb_pds_ds_dword(bank, idx);

	data[d] = v;
	if (d + 1 > *n)
		*n = d + 1;
}

int xpsb_pds_gen_primary(unsigned ntex, const struct xpsb_pds_tex *tex,
			 const uint32_t use[3],
			 uint32_t *data, unsigned *ndata,
			 uint32_t *code, unsigned *ncode,
			 unsigned *code_off)
{
	unsigned n = 0, c = 0, t;

	/* Three or more units continue the same pattern, but no capture shows
	 * one, so it is not emitted. */
	if (ntex < 1 || ntex > XPSB_PDS_NTEX_MAX || !tex || !use) {
		errno = EINVAL;
		return -1;
	}

	memset(data, 0, XPSB_PDS_MAX_DATA * sizeof *data);
	put(data, &n, 0, 0, use[0]);
	put(data, &n, 0, 1, use[1]);
	put(data, &n, 1, 0, use[2]);

	/* Test hook, pre-DOUTU half: XPSB_PDS_INJECT_PRE runs *before* the
	 * DOUT* instructions consume the data store, so an injected ALU op can
	 * be observed in the rendered image. */
	{
		const char *inj = getenv("XPSB_PDS_INJECT_PRE");
		while (inj && *inj && c < XPSB_PDS_MAX_CODE - 1) {
			char *end;
			unsigned long v = strtoul(inj, &end, 16);

			if (end == inj)
				break;
			code[c++] = (uint32_t)v;
			inj = end;
			while (*inj == ' ' || *inj == ',')
				inj++;
		}
	}
	code[c++] = MOVS(0, 0, S1L, S1H, S2L, S2L, DOUTU);

	for (t = 0; t < ntex; t++) {
		put(data, &n, 0, 2 + 2 * t, tex[t].ctl);
		put(data, &n, 0, 3 + 2 * t, tex[t].fmt);
		put(data, &n, 1, 1 + 2 * t, tex[t].itr);
		put(data, &n, 1, 2 + 2 * t, tex[t].addr);
		/* DOUTI is one dword, so only slot 0 is live; the capture
		 * leaves the other three pointing at unit 0's state words for
		 * every unit, and SRC1 stays 1 here to reproduce that. */
		code[c++] = MOVS(1, t, S2H, S1L, S1H, S1H, DOUTI);
		code[c++] = MOVS(1 + t, 1 + t, S1L, S1H, S2L, S2H, DOUTT);
	}
	/* Test hook. XPSB_PDS_INJECT is a space-separated list of hex dwords
	 * spliced in ahead of the HALT, so PDS opcodes this driver never emits
	 * can be executed on real hardware. Off unless the variable is set. */
	{
		const char *inj = getenv("XPSB_PDS_INJECT");
		while (inj && *inj && c < XPSB_PDS_MAX_CODE - 1) {
			char *end;
			unsigned long v = strtoul(inj, &end, 16);

			if (end == inj)
				break;
			code[c++] = (uint32_t)v;
			inj = end;
			while (*inj == ' ' || *inj == ',')
				inj++;
		}
	}
	code[c++] = HALT;

	/* PDS addresses are 16-byte aligned (EURASIA_PDS_BASEADD_ALIGNSHIFT) and
	 * the code segment starts at data + 4*size, so the data segment is
	 * padded to a multiple of four dwords. */
	n = (n + 3) & ~3u;

	*ndata = n;
	*ncode = c;
	*code_off = n * 4;
	return 0;
}
