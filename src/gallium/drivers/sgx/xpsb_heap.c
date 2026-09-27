/* Synthesising the parameter heap - see xpsb_heap.h.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include "xpsb_heap.h"
#include "xpsb_pds.h"
#include "xpsb_frame.h"


#include <string.h>

#define S1L XPSB_PDS_S1L
#define S1H XPSB_PDS_S1H
#define S2L XPSB_PDS_S2L
#define S2H XPSB_PDS_S2H
#define MOVS XPSB_MOVS
#define HALT XPSB_PDS_HALTW

/* MOVSA and the conditional MOVS the vertex program issues. */
#define MOVSA(src1, src2, s0, s1, s2, s3, dest)				\
	XPSB_PDS_ENC(0, XPSB_PDS_TYPE_MOVSA, XPSB_PDS_CC_ALWAYS,	\
		     src1, src2, s0, s1, s2, s3, dest)
#define MOVS_IF0(src1, src2, s0, s1, s2, s3, dest)			\
	XPSB_PDS_ENC(0, XPSB_PDS_TYPE_MOVS, XPSB_PDS_CC_IF0,		\
		     src1, src2, s0, s1, s2, s3, dest)

/* Instructions outside the MOVS family, still carried as encoded words: their
 * operand layouts are decoded by tools/isa-pds but have no encoder here yet.
 * The disassembly is the comment, so these are instructions rather than
 * anonymous heap dwords. */
#define PDS_MUL_IR0_DS1	   0x67800070u	/* mul ds1[48], ir0.l, ds1[0].l */
#define PDS_AND_IR1_DS1_0  0xcf820030u	/* and ds0[48], ir1, ds1[0] */
#define PDS_AND_IR1_DS1_2  0xcf820830u	/* and ds0[48], ir1, ds1[2] */
#define PDS_TSTZ_P0        0x87600000u	/* tstz p0, ds0[48] */
#define PDS_BRA_5          0x90000005u	/* (p0) bra 0x5 */
#define PDS_BRA_14         0x90000014u	/* (p0) bra 0x14 */

static const uint32_t pds_halt[]  = { HALT };
static const uint32_t pds_use[]   = {
	MOVS(0, 0, S1L, S1H, S2L, S2L, XPSB_PDS_PORT_DOUTU),
	HALT
};
static const uint32_t pds_tex[]   = {
	MOVS(0, 0, S1L, S1H, S2L, S2L, XPSB_PDS_PORT_DOUTU),
	MOVS(1, 0, S2H, S1L, S1H, S1H, XPSB_PDS_PORT_DOUTI),
	MOVS(1, 1, S1L, S1H, S2L, S2H, XPSB_PDS_PORT_DOUTT),
	HALT
};
static const uint32_t pds_const[] = {
	MOVS(0, 24, S1L, S1H, S1L, S1H, XPSB_PDS_PORT_DOUTD),
	MOVS(1, 1, S1L, S1H, S2L, S2L, XPSB_PDS_PORT_DOUTU),
	HALT
};
static const uint32_t pds_vtx[]   = {
	PDS_MUL_IR0_DS1,
	MOVSA(0, 24, S1L, S1H, S2L, S2L, XPSB_PDS_PORT_DOUTD),
	MOVS_IF0(2, 0, S1L, S1H, S2H, S2H, XPSB_PDS_PORT_DOUTU),
	HALT
};
/* The two programs that test a state word before issuing: the clear path picks
 * between them, which is why they branch rather than run straight through. */
static const uint32_t pds_cleara[] = {
	PDS_AND_IR1_DS1_0, PDS_TSTZ_P0, PDS_BRA_5,
	MOVS(0, 0, S1L, S1H, S2H, S2H, XPSB_PDS_PORT_DOUTU),
	HALT
};
static const uint32_t pds_clearb[] = {
	PDS_AND_IR1_DS1_2, PDS_TSTZ_P0, PDS_BRA_14,
	MOVS(1, 1, S1L, S1H, S2L, S2H, XPSB_PDS_PORT_DOUTD),
	0x170086e0u,	/* mov32 ds1[48], ds1[3]   */
	0xf7800b31u,	/* shl   ds0[49], ir0, 11  */
	0xcf621031u,	/* and   ds0[49], ds0[49], ds1[4] */
	0xc762c070u,	/* or    ds1[48], ds0[49], ds1[48] */
	0xf7800b32u,	/* shl   ds0[50], ir0, 11  */
	0xcf641432u,	/* and   ds0[50], ds0[50], ds1[5] */
	0xc764c070u,	/* or    ds1[48], ds0[50], ds1[48] */
	0xf7811933u,	/* shl   ds0[51], ir1, 25  */
	0xcf661833u,	/* and   ds0[51], ds0[51], ds1[6] */
	0xc766c070u,	/* or    ds1[48], ds0[51], ds1[48] */
	MOVS(2, 24, S1L, S1H, S2L, S2L, XPSB_PDS_PORT_DOUTU),
	HALT
};

/* Still transcribed: everything synthesis has not reached yet. Categories
 * leave this table as they are understood - render-target and texture surface
 * descriptors, the PDS binding triplets, the state blocks, the viewport and
 * size constants, the scene header. */
const struct xpsb_heap_dw xpsb_heap_rest[] = {
	{ 0x00001, 0x804ca000 }, { 0x00010, 0x00000008 }, { 0x00012, 0x00000002 },
	{ 0x00013, 0x10000000 }, { 0x00016, 0x08000000 },
	{ 0x00038, 0x00000020 }, { 0x00050, 0x00000020 },
	{ 0x00051, 0x0000f800 }, { 0x00052, 0x804ca000 }, { 0x00059, 0x00002000 },
	{ 0x00090, 0x00000010 }, { 0x000a8, 0x00000020 }, { 0x000b1, 0x000054c5 },
	/* Measured inert: no single bit of either changes a pixel, nor does
	 * zeroing or filling both, on two different scenes. Kept because the
	 * synthesis reproduces the capture bit for bit, not because they are
	 * required - see work/heap-probe/README.md. */
	{ 0x000b2, 0x01e00100 }, { 0x000b3, 0x0e000000 }, { 0x000b9, 0x04001000 },
	{ 0x000ba, 0x00010000 }, { 0x000d8, 0x00000020 }, { 0x000d9, 0x0fc0aa00 },
	{ 0x000da, 0x804ea000 }, { 0x01128, 0x00000010 }, { 0x01131, 0x00000045 },
	{ 0x01132, 0x07f00100 }, { 0x01133, 0x02000000 }, { 0x01147, 0x00004f41 },
	{ 0x01153, 0x0b001800 }, { 0x01154, 0x358637bd }, { 0x01155, 0x00000005 },
	{ 0x10001, 0x80000000 },
};
const unsigned xpsb_heap_rest_n =
	sizeof xpsb_heap_rest / sizeof xpsb_heap_rest[0];

const struct xpsb_heap_dw xpsb_heap_captured[] = {
	{ 0x00000, 0x003f8000 }, { 0x00001, 0x804ca000 }, { 0x00003, 0x0007f07f },
	{ 0x00008, 0x00000225 }, { 0x0000a, 0x20010000 }, { 0x0000b, 0x80000003 },
	{ 0x0000c, 0x00200025 }, { 0x00010, 0x00000008 }, { 0x00012, 0x00000002 },
	{ 0x00013, 0x10000000 }, { 0x00014, 0x0007f800 },
	{ 0x00015, 0x07f00000 }, { 0x00016, 0x08000000 },
	{ 0x00018, 0xcf820030 }, { 0x00019, 0x87600000 },
	{ 0x0001a, 0x90000005 }, { 0x0001b, 0x070003e5 }, { 0x0001c, 0xaf000000 },
	{ 0x0001d, 0xcf820830 }, { 0x0001e, 0x87600000 }, { 0x0001f, 0x90000014 },
	{ 0x00020, 0x07042363 }, { 0x00021, 0x170086e0 }, { 0x00022, 0xf7800b31 },
	{ 0x00023, 0xcf621031 }, { 0x00024, 0xc762c070 }, { 0x00025, 0xf7800b32 },
	{ 0x00026, 0xcf641432 }, { 0x00027, 0xc764c070 }, { 0x00028, 0xf7811933 },
	{ 0x00029, 0xcf661833 }, { 0x0002a, 0xc766c070 }, { 0x0002b, 0x070b0345 },
	{ 0x0002c, 0xaf000000 }, { 0x00030, 0x00000425 }, { 0x00038, 0x00000020 },
	{ 0x0003c, 0x07000345 }, { 0x0003d, 0xaf000000 }, { 0x00040, 0xaf000000 },
	{ 0x00048, 0x00100625 }, { 0x0004a, 0x001e0092 }, { 0x0004b, 0x6c07f07f },
	{ 0x00050, 0x00000020 }, { 0x00051, 0x0000f800 }, { 0x00052, 0x804ca000 },
	{ 0x00054, 0x07000345 }, { 0x00055, 0x070418a2 }, { 0x00056, 0x07042364 },
	{ 0x00057, 0xaf000000 }, { 0x00058, 0xaf000000 }, { 0x00059, 0x00002000 },
	{ 0x0005a, 0x00080008 }, { 0x00060, 0x20010164 }, { 0x00061, 0x80200001 },
	{ 0x00062, 0x00200824 }, { 0x0006c, 0x07030223 }, { 0x0006d, 0x07042345 },
	{ 0x0006e, 0xaf000000 }, { 0x00071, 0x3f800000 }, { 0x00072, 0x3f800000 },
	{ 0x00073, 0x43000000 }, { 0x00075, 0x3f800000 }, { 0x00076, 0x3f800000 },
	{ 0x00078, 0x43000000 }, { 0x00079, 0x3f800000 }, { 0x0007a, 0x3f800000 },
	{ 0x0007b, 0x43000000 }, { 0x0007c, 0x43000000 }, { 0x0007d, 0x3f800000 },
	{ 0x0007e, 0x3f800000 }, { 0x0007f, 0x00010000 }, { 0x00080, 0x00030002 },
	{ 0x00081, 0x00010002 }, { 0x00088, 0x200101bc }, { 0x00089, 0x80600003 },
	{ 0x0008c, 0x00200a24 }, { 0x00090, 0x00000010 }, { 0x00094, 0x67800070 },
	{ 0x00095, 0x2f030343 }, { 0x00096, 0x030803e5 }, { 0x00097, 0xaf000000 },
	{ 0x00098, 0xaf000000 }, { 0x000a0, 0x00000c25 }, { 0x000a8, 0x00000020 },
	{ 0x000ac, 0x07000345 }, { 0x000ad, 0xaf000000 }, { 0x000b0, 0xaf000000 },
	{ 0x000b1, 0x000054c5 }, { 0x000b2, 0x01e00100 }, { 0x000b3, 0x0e000000 },
	{ 0x000b4, 0x0000102c }, { 0x000b5, 0x00030000 }, { 0x000b6, 0x0c001028 },
	{ 0x000b9, 0x04001000 }, { 0x000ba, 0x00010000 }, { 0x000c0, 0x200102c4 },
	{ 0x000c1, 0x8140000a }, { 0x000c2, 0x00200e24 }, { 0x000cc, 0x07030223 },
	{ 0x000cd, 0x07042345 }, { 0x000ce, 0xaf000000 }, { 0x000d0, 0x00181025 },
	{ 0x000d2, 0x03fe0090 }, { 0x000d3, 0x6c03f03f }, { 0x000d8, 0x00000020 },
	{ 0x000d9, 0x0fc0aa00 }, { 0x000da, 0x804ea000 }, { 0x000dc, 0x07000345 },
	{ 0x000dd, 0x070418a2 }, { 0x000de, 0x07042364 }, { 0x000df, 0xaf000000 },
	{ 0x000e0, 0xaf000000 }, { 0x000e8, 0x40047800 }, { 0x000e9, 0x8140000a },
	{ 0x000ec, 0x00201424 }, { 0x000f0, 0x0000002c }, { 0x000f4, 0x67800070 },
	{ 0x000f5, 0x2f030343 }, { 0x000f6, 0x030803e5 }, { 0x000f7, 0xaf000000 },
	{ 0x000f8, 0xaf000000 }, { 0x000f9, 0x00010000 }, { 0x000fa, 0x00010003 },
	{ 0x000fb, 0x00030002 }, { 0x010fb, 0x3f800000 }, { 0x010fc, 0x3f800000 },
	{ 0x010fd, 0x43000000 }, { 0x010ff, 0x3f800000 }, { 0x01100, 0x3f800000 },
	{ 0x01102, 0x43000000 }, { 0x01103, 0x3f800000 }, { 0x01104, 0x3f800000 },
	{ 0x01105, 0x43000000 }, { 0x01106, 0x43000000 }, { 0x01107, 0x3f800000 },
	{ 0x01108, 0x3f800000 }, { 0x0110b, 0x3f800000 }, { 0x0110c, 0x3f800000 },
	{ 0x0110d, 0x43000000 }, { 0x0110f, 0x3f800000 }, { 0x01110, 0x3f800000 },
	{ 0x01112, 0x43000000 }, { 0x01113, 0x3f800000 }, { 0x01114, 0x3f800000 },
	{ 0x01115, 0x43000000 }, { 0x01116, 0x43000000 }, { 0x01117, 0x3f800000 },
	{ 0x01118, 0x3f800000 }, { 0x01119, 0x00010000 }, { 0x0111a, 0x00030002 },
	{ 0x0111b, 0x00010002 }, { 0x01120, 0x200143e4 }, { 0x01121, 0x80600003 },
	{ 0x01124, 0x00201624 }, { 0x01128, 0x00000010 }, { 0x0112c, 0x67800070 },
	{ 0x0112d, 0x2f030343 }, { 0x0112e, 0x030803e5 }, { 0x0112f, 0xaf000000 },
	{ 0x01130, 0xaf000000 }, { 0x01131, 0x00000045 }, { 0x01132, 0x07f00100 },
	{ 0x01133, 0x02000000 }, { 0x01138, 0x200144c4 }, { 0x01139, 0x80a00005 },
	{ 0x0113a, 0x00201824 }, { 0x01144, 0x07030223 }, { 0x01145, 0x07042345 },
	{ 0x01146, 0xaf000000 }, { 0x01147, 0x00004f41 }, { 0x01148, 0x01d00000 },
	{ 0x01149, 0x00001038 }, { 0x0114a, 0x30030002 }, { 0x0114b, 0x0c001034 },
	{ 0x0114c, 0x42800000 }, { 0x0114d, 0x42800000 }, { 0x0114e, 0x42800000 },
	{ 0x0114f, 0xc2800000 }, { 0x01150, 0x3f000000 }, { 0x01151, 0x3f000000 },
	{ 0x01153, 0x0b001800 }, { 0x01154, 0x358637bd }, { 0x01155, 0x00000005 },
	{ 0x01158, 0x2001451c }, { 0x01159, 0x81c0000e }, { 0x0115a, 0x00201a24 },
	{ 0x01164, 0x07030223 }, { 0x01165, 0x07042345 }, { 0x01166, 0xaf000000 },
	{ 0x10000, 0x031f8000 }, { 0x10001, 0x80000000 }, { 0x10002, 0x0005003c },
	{ 0x10003, 0x000cf0bb }, { 0x10008, 0x67676767 }, { 0x1000a, 0x20050000 },
	{ 0x1000b, 0x80000003 }, { 0x1000c, 0x67676767 }, { 0x10010, 0x00000008 },
	{ 0x10012, 0x00000002 }, { 0x10013, 0x10000000 }, { 0x10014, 0x0007f800 },
	{ 0x10015, 0x07f00000 }, { 0x10016, 0x08000000 }, { 0x10018, 0xcf820030 },
	{ 0x10019, 0x87600000 }, { 0x1001a, 0x90000005 }, { 0x1001b, 0x070003e5 },
	{ 0x1001c, 0xaf000000 }, { 0x1001d, 0xcf820830 }, { 0x1001e, 0x87600000 },
	{ 0x1001f, 0x90000014 }, { 0x10020, 0x07042363 }, { 0x10021, 0x170086e0 },
	{ 0x10022, 0xf7800b31 }, { 0x10023, 0xcf621031 }, { 0x10024, 0xc762c070 },
	{ 0x10025, 0xf7800b32 }, { 0x10026, 0xcf641432 }, { 0x10027, 0xc764c070 },
	{ 0x10028, 0xf7811933 }, { 0x10029, 0xcf661833 }, { 0x1002a, 0xc766c070 },
	{ 0x1002b, 0x070b0345 }, { 0x1002c, 0xaf000000 }, { 0x10030, 0x67676767 },
	{ 0x10032, 0x001e0092 }, { 0x10033, 0x6c07f07f }, { 0x10038, 0x00000020 },
	{ 0x10039, 0x0000f800 }, { 0x1003a, 0x804ca000 }, { 0x1003c, 0x07000345 },
	{ 0x1003d, 0x070418a2 }, { 0x1003e, 0x07042364 }, { 0x1003f, 0xaf000000 },
	{ 0x10040, 0xaf000000 },
};
const unsigned xpsb_heap_captured_n =
	sizeof xpsb_heap_captured / sizeof xpsb_heap_captured[0];

static const struct { const uint32_t *w; unsigned n; } pds_prog[] = {
	{ pds_halt,   sizeof pds_halt   / 4 },
	{ pds_use,    sizeof pds_use    / 4 },
	{ pds_tex,    sizeof pds_tex    / 4 },
	{ pds_const,  sizeof pds_const  / 4 },
	{ pds_vtx,    sizeof pds_vtx    / 4 },
	{ pds_cleara, sizeof pds_cleara / 4 },
	{ pds_clearb, sizeof pds_clearb / 4 },
};

unsigned xpsb_heap_pds_emit(uint32_t *p, enum xpsb_heap_pds which)
{
	if ((unsigned)which >= XPSB_HEAP_PDS_COUNT)
		return 0;
	memcpy(p, pds_prog[which].w, pds_prog[which].n * 4);
	return pds_prog[which].n;
}

/* Each PDS program's data segment is loaded by a DOUTD: a source address and
 * a control word. Seven of the nine are the ordinary contiguous form
 * XPSB_DMA_CTL() builds, where the stride field comes out as bsize - 1; two
 * ask for four dwords with a zero stride instead, so those carry their control
 * word explicitly rather than being forced into the same helper.
 *
 * The vertex fetch's source is a placeholder: a relocation rewrites it to the
 * vertex buffer, so what matters here is only that synthesis reproduces the
 * word the relocation expects to find. */
#define HEAPA(off) (XPSB_HEAP_ADDR + (off))

static const struct { uint32_t at, src; unsigned n; uint32_t ctl; } pds_desc[] = {
	{ 0x0000a, HEAPA(0x00000),  4, 0x80000003 },
	{ 0x00060, HEAPA(0x00164),  2, 0 },
	{ 0x00088, HEAPA(0x001bc),  4, 0 },
	{ 0x000c0, HEAPA(0x002c4), 11, 0 },
	{ 0x000e8, 0x40047800,     11, 0 },	/* relocated to the vertex buffer */
	{ 0x01120, HEAPA(0x043e4),  4, 0 },
	{ 0x01138, HEAPA(0x044c4),  6, 0 },
	{ 0x01158, HEAPA(0x0451c), 15, 0 },
	{ 0x1000a, HEAPA(0x40000),  4, 0x80000003 },
};

/* The DOUTU payload word each state block carries: the USE program to run and
 * how it is sequenced. Bits [18:8] are the program address >> 4, [7:4] a
 * constant offset in 32 KiB units, and [21] the DMA dependency. Every one of
 * the eight decodes with its address equal to the pre_add of the relocation
 * that patches it, which is the cross-check that this reading is right.
 *
 * The low nibble is 4 everywhere except the first block, which uses 5; what it
 * selects is NOT established, so it is carried per block rather than assumed. */
#define DOUTU_W(exe, dep, low)						\
	((dep) | (2u << 4) | ((((uint32_t)(exe)) >> 4) << 8) | (low))

#define DOUTU_ITER 0x00080000u	/* [19] wait on the iterators   */
#define DOUTU_TEX  0x00100000u	/* [20] wait on the texture unit */
#define DOUTU_DMA  0x00200000u	/* [21] wait on the DMA          */

static const struct { uint32_t at, exe, dep, low; } doutu_at[] = {
	{ 0x00008, 0x020, 0,                      5 },
	{ 0x0000c, 0x000, DOUTU_DMA,              5 },
	{ 0x00030, 0x040, 0,                      5 },
	{ 0x00048, 0x060, DOUTU_TEX,              5 },
	{ 0x00062, 0x080, DOUTU_DMA,              4 },
	{ 0x0008c, 0x0a0, DOUTU_DMA,              4 },
	{ 0x000a0, 0x0c0, 0,                      5 },
	{ 0x000c2, 0x0e0, DOUTU_DMA,              4 },
	{ 0x000d0, 0x100, DOUTU_ITER | DOUTU_TEX, 5 },
	{ 0x000ec, 0x140, DOUTU_DMA,              4 },
	{ 0x01124, 0x160, DOUTU_DMA,              4 },
	{ 0x0113a, 0x180, DOUTU_DMA,              4 },
	{ 0x0115a, 0x1a0, DOUTU_DMA,              4 },
};

/* Three DOUTU words the relocations overwrite outright. The capture holds a
 * fill pattern there, which is the clearest possible evidence that nothing
 * reads them before the relocation runs. */
#define DOUTU_FILL 0x67676767u
static const uint32_t doutu_fill_at[] = { 0x10008, 0x1000c, 0x10030 };

/* A PDS binding triplet: the secondary program, a control word, the primary
 * program. Each program is named by xpsb_pds_desc_word() - its address in bits
 * 23:0 as a 16-byte unit, its data segment size in dwords in 31:24.
 *
 * The control word's secondary-attribute allocation (bits 24:18) is zero in
 * both of these because this frame binds no secondary attributes, and bits
 * 3:0 are the iterated varyings besides position. Bits 17:16 are 3 in both and
 * bits 31:28 differ between them; neither field is decoded, so they are
 * carried rather than computed. */
static const struct {
	uint32_t at, sec_off, sec_size, pri_off, pri_size, ctl;
} pds_bind[] = {
	{ 0x000b4, 0x2c0, 0, 0x280, 12, 0x00030000 },
	{ 0x01149, 0x380, 0, 0x340, 12, 0x30030002 },
};

/* The three full-screen quads and their index lists.
 *
 * Each is four vertices of (x, y, 1.0, 1.0) at the corners (0,0), (w,0),
 * (0,h), (w,h) - sixteen floats - and the pair at heap+0x1bc and +0x4424 is
 * followed by six 16-bit indices packed three to a dword. The quad at
 * heap+0x43e4 has none of its own: heap+0x4424 begins immediately after its
 * last vertex, so the two share the list that follows the second.
 *
 * Only the x and y of these were generated before; the z and w were 1.0 in the
 * literal table and the index lists were literals too. */
static void heap_quad(uint32_t *h, unsigned dw, float w, float hgt)
{
	static const float corner[4][2] = { {0,0}, {1,0}, {0,1}, {1,1} };
	const float one = 1.0f;
	unsigned v;

	for (v = 0; v < 4; v++) {
		float x = corner[v][0] * w, y = corner[v][1] * hgt;

		memcpy(&h[dw + v * 4 + 0], &x, 4);
		memcpy(&h[dw + v * 4 + 1], &y, 4);
		memcpy(&h[dw + v * 4 + 2], &one, 4);
		memcpy(&h[dw + v * 4 + 3], &one, 4);
	}
}

static void heap_indices(uint32_t *h, unsigned dw, const uint16_t *idx)
{
	unsigned i;

	for (i = 0; i < 3; i++)
		h[dw + i] = (uint32_t)idx[2 * i] | ((uint32_t)idx[2 * i + 1] << 16);
}

static void heap_size_fields(uint32_t *h, int w, int hgt, unsigned sp,
			     uint32_t fmt)
{
	/* The two windings the heap carries: the full-screen quads use the
	 * first, the vertex-fetch descriptor at heap+0x3e4 the second. */
	static const uint16_t quad_idx[6] = { 0, 1, 2, 3, 2, 1 };
	static const uint16_t tri_idx[6]  = { 0, 1, 3, 1, 2, 3 };
	float fw = (float)w, fh = (float)hgt;
	float hw2 = fw * 0.5f, hh2 = fh * 0.5f, nh2 = -hh2;
	uint32_t *vp;

	h[0x000] = xpsb_pbe_packmode(fmt) << 28 | (sp - 1u) << 15;
	h[0x003] = ((unsigned)(hgt - 1) << 12) | (sp - 1u);
	h[0x04b] = XPSB_SURF_FMT(fmt) |
		   ((unsigned)(w - 1) << 12) | (unsigned)(hgt - 1);
	h[0x05a] = ((((unsigned)w + 15u) / 16u) << 16) |
		   (((unsigned)hgt + 15u) / 16u);

	heap_quad(h, 0x0006f, fw, fh);
	heap_quad(h, 0x010f9, fw, fh);
	heap_quad(h, 0x01109, fw, fh);
	heap_indices(h, 0x0007f, quad_idx);
	heap_indices(h, 0x01119, quad_idx);
	heap_indices(h, 0x000f9, tri_idx);

	/* Present destination: origin, extent and surface size. The tile range
	 * that actually bounds the blit is in the raster stream. */
	h[0x10002] = ((unsigned)XPSB_PRESENT_Y << 12) | (unsigned)XPSB_PRESENT_X;
	h[0x10003] = (((unsigned)(XPSB_PRESENT_Y + hgt) - 1u) << 12) |
		     ((unsigned)(XPSB_PRESENT_X + w) - 1u);
	h[0x10033] = XPSB_SURF_FMT(fmt) |
		     ((unsigned)(w - 1) << 12) | (unsigned)(hgt - 1);
	/* Group 8 of the state block: x centre and scale, y centre and scale. */
	vp = h + xpsb_heap_state_off(h, XPSB_STATE_VIEWPORT);
	memcpy(&vp[0], &hw2, 4);
	memcpy(&vp[1], &hw2, 4);
	memcpy(&vp[2], &hh2, 4);
	memcpy(&vp[3], &nh2, 4);
}

/* The heap's default texture state: the sampler the texreplace object uses to
 * read the render target back, and the sampler for the frame's own texture.
 * Both come out of xpsb_tex_state_mode(), which is what binding a real texture
 * calls too - so these are defaults rather than a separate encoding. */
static void heap_tex_fields(uint32_t *h)
{
	struct xpsb_surface_desc s;
	uint32_t w0, w1;

	memset(&s, 0, sizeof s);
	s.format = XPSB_FMT_8888;
	s.umode = 1; s.vmode = 1;
	s.w = 64; s.h = 64; s.stride = 64 * 4;

	/* The load-back sampler, in the mode this driver emits. Its surface
	 * word is the render target's and heap_size_fields() writes it. */
	if (!xpsb_tex_state_mode(&w0, &w1, &s, XPSB_TEXCTL_XPSB)) {
		h[0x0004a] = w0;
		h[0x10032] = w0;
	}
	/* The frame's texture unit, in the captured mode. Binding a texture
	 * through xpsb_frame_set_texture() overwrites both words. */
	if (!xpsb_tex_state_mode(&w0, &w1, &s, XPSB_TEXCTL_CAPTURE)) {
		h[XPSB_TEXCTL_OFF / 4] = w0;
		h[XPSB_TEXSTATE_OFF / 4] = w1;
	}
}

/* The third scene block repeats three runs of the first verbatim. Emitting the
 * copy from the original rather than listing the same words twice records that
 * they are the same thing - whatever they turn out to mean. The blocks are not
 * a uniform +0x10000 copy of each other, so only these three runs mirror. */
static const struct { uint32_t dst, src, n; } mirror[] = {
	{ 0x10010, 0x00010, 1 },	/* the count word              */
	{ 0x10012, 0x00012, 5 },	/* the scene header run        */
	{ 0x10038, 0x00050, 3 },	/* the load-back state block   */
};

/* The remaining fields whose encoding is known.
 *
 * XPSB_PRESENT_STRIDE is the panel surface the present blit targets, which is
 * why it is 1600 rather than the render size: (stride - 1) << 15 is the same
 * surface-descriptor field heap_size_fields() writes for the render target.
 *
 * The per-draw ISP word is the captured default - compare function ALWAYS in
 * bits 24:22 with depth write-disable in bit 20 - which xpsb_gen_heap() then
 * rewrites for the depth and blend state the caller asked for.
 *
 * The vertex stride is the eleven-float record; xpsb_gen_vtxdma() overwrites it
 * when a different number of sampled units is configured. */
#define XPSB_PRESENT_STRIDE 1600u
#define ISP_FUNC_ALWAYS     (7u << 22)
#define ISP_DEPTH_WRITE_OFF (1u << 20)

static void heap_misc_fields(uint32_t *h)
{
	/* The two rasterised-extent controls: X at [17:12] of dword 0x14, Y at
	 * [24:20] of dword 0x15. Each set bit doubles the extent covered, from
	 * a base of 16 pixels - measured as cols = 16 * 2^popcount(field) and
	 * rows likewise, at four heights and two widths. Anything past the
	 * extent is left black rather than clipped or wrapped.
	 *
	 * All ones is what a driver wants and what the capture holds: it is the
	 * maximum, so one value serves every render size. The bits outside each
	 * field are set in the capture and inert, and are preserved. */
	h[0x014] = XPSB_EXT_X_REST | XPSB_EXT_X(0x3fu);
	h[0x015] = XPSB_EXT_Y_REST | XPSB_EXT_Y(0x1fu);

	const float half = 0.5f;
	uint32_t *vp = h + xpsb_heap_state_off(h, XPSB_STATE_VIEWPORT);

	h[0x10000] = (XPSB_PRESENT_STRIDE - 1u) << 15;
	h[xpsb_heap_state_off(h, XPSB_STATE_ISP_A)] =
		ISP_FUNC_ALWAYS | ISP_DEPTH_WRITE_OFF;
	h[XPSB_VTXSTRIDE_DW] = 11u * 4u;
	/* z centre and scale, the last pair of group 8 */
	memcpy(&vp[4], &half, 4);
	memcpy(&vp[5], &half, 4);
}

/* Where each program sits. The heap carries several copies of most of them,
 * one per state block. */
static const struct { uint32_t at; enum xpsb_heap_pds prog; } pds_at[] = {
	{ 0x00018, XPSB_HEAP_PDS_CLEARA }, { 0x0001d, XPSB_HEAP_PDS_CLEARB },
	{ 0x0003c, XPSB_HEAP_PDS_USE    }, { 0x00040, XPSB_HEAP_PDS_HALT   },
	{ 0x00054, XPSB_HEAP_PDS_TEX    }, { 0x00058, XPSB_HEAP_PDS_HALT   },
	{ 0x0006c, XPSB_HEAP_PDS_CONST  },
	{ 0x00094, XPSB_HEAP_PDS_VTX    }, { 0x00098, XPSB_HEAP_PDS_HALT   },
	{ 0x000ac, XPSB_HEAP_PDS_USE    }, { 0x000b0, XPSB_HEAP_PDS_HALT   },
	{ 0x000cc, XPSB_HEAP_PDS_CONST  },
	{ 0x000dc, XPSB_HEAP_PDS_TEX    }, { 0x000e0, XPSB_HEAP_PDS_HALT   },
	{ 0x000f4, XPSB_HEAP_PDS_VTX    }, { 0x000f8, XPSB_HEAP_PDS_HALT   },
	{ 0x0112c, XPSB_HEAP_PDS_VTX    }, { 0x01130, XPSB_HEAP_PDS_HALT   },
	{ 0x01144, XPSB_HEAP_PDS_CONST  },
	{ 0x01164, XPSB_HEAP_PDS_CONST  },
	{ 0x10018, XPSB_HEAP_PDS_CLEARA }, { 0x1001d, XPSB_HEAP_PDS_CLEARB },
	{ 0x1003c, XPSB_HEAP_PDS_TEX    }, { 0x10040, XPSB_HEAP_PDS_HALT   },
};

void xpsb_heap_synth(uint32_t *heap, const struct xpsb_heap_cfg *cfg)
{
	static const struct xpsb_heap_cfg captured = { 128, 128, 128, XPSB_FMT_8888 };
	unsigned i;

	if (!cfg)
		cfg = &captured;

	for (i = 0; i < xpsb_heap_rest_n; i++)
		heap[xpsb_heap_rest[i].at] = xpsb_heap_rest[i].v;
	for (i = 0; i < sizeof pds_at / sizeof pds_at[0]; i++)
		xpsb_heap_pds_emit(heap + pds_at[i].at, pds_at[i].prog);
	for (i = 0; i < sizeof pds_desc / sizeof pds_desc[0]; i++) {
		heap[pds_desc[i].at]     = pds_desc[i].src;
		heap[pds_desc[i].at + 1] = pds_desc[i].ctl ? pds_desc[i].ctl
					 : XPSB_DMA_CTL(pds_desc[i].n);
	}
	for (i = 0; i < sizeof doutu_at / sizeof doutu_at[0]; i++)
		heap[doutu_at[i].at] = DOUTU_W(doutu_at[i].exe, doutu_at[i].dep,
					       doutu_at[i].low);
	for (i = 0; i < sizeof doutu_fill_at / sizeof doutu_fill_at[0]; i++)
		heap[doutu_fill_at[i]] = DOUTU_FILL;
	for (i = 0; i < sizeof pds_bind / sizeof pds_bind[0]; i++) {
		heap[pds_bind[i].at] =
			xpsb_pds_desc_word(HEAPA(pds_bind[i].sec_off),
					   pds_bind[i].sec_size);
		heap[pds_bind[i].at + 1] = pds_bind[i].ctl;
		heap[pds_bind[i].at + 2] =
			xpsb_pds_desc_word(HEAPA(pds_bind[i].pri_off),
					   pds_bind[i].pri_size);
	}
	heap_tex_fields(heap);
	heap_misc_fields(heap);
	for (i = 0; i < sizeof mirror / sizeof mirror[0]; i++)
		memcpy(heap + mirror[i].dst, heap + mirror[i].src,
		       mirror[i].n * 4);
	heap_size_fields(heap, cfg->w, cfg->h, cfg->stride, cfg->fmt);
}

/* How many of the captured dwords synthesis now produces. Derived rather than
 * counted by hand: the generators also write dwords the capture never listed,
 * because the capture only recorded the non-zero ones, and counting those as
 * progress would flatter the number. test_heap checks the whole heap either
 * way, zeros included. */
unsigned xpsb_heap_synthesised(void)
{
	return xpsb_heap_captured_n - xpsb_heap_rest_n;
}

unsigned xpsb_heap_literals(void)
{
	return xpsb_heap_rest_n;
}
