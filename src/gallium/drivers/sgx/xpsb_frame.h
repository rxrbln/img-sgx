/* Open replacement for Xpsb.so - the SGX frame renderer.
 *
 * Extracted from test/drmcube.c, which renders a textured cube on this
 * hardware today. The buffer set, the parameter heap, the rastgeom records,
 * the draw records, the four register/value streams, the relocation lists and
 * the two-pass submission are all the same words that program produces.
 * Parameterised beyond it: the render-target geometry, a caller-supplied
 * destination and texture, a single quad, and dropping the two clearing draws.
 *
 * The DRM ABI below is the poulsbo TTM and psb ioctl interface, reproduced so
 * this module builds without libdrm-poulsbo in the include path. Failing
 * entry points return -1 with errno left from the ioctl that failed.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _XPSB_FRAME_H_
#define _XPSB_FRAME_H_

#include <stdint.h>
#include <stdio.h>

#include "xpsb_shader.h"
#include "xpsb_vidshader.h"
#include "xpsb_pds.h"

#define XPSB_FRAME_NBUF   8
#define XPSB_FRAME_SUBST  XPSB_FRAME_NBUF	/* stands in for the X-owned dest */

#define XPSB_BUF_HEAP     0
#define XPSB_BUF_RT       1
#define XPSB_BUF_USSE     2
#define XPSB_BUF_RASTGEOM 3
#define XPSB_BUF_CMD      4
#define XPSB_BUF_VTX      5
#define XPSB_BUF_DEPTH    6
#define XPSB_BUF_TEX      7

/* Buffer 7 is 16 KB in the capture; drmcube grows it to hold its 64x384
 * texture atlas, and that is the largest texture a frame can carry. */
#define XPSB_TEX_BYTES    ((uint32_t)64 * 384 * 4)

/* Vertex block and draw command, decoded by differential capture: 11 floats
 * per vertex at XPSB_VTX_OFF in buffer 5, index count in word 2 of the third
 * draw record. Indices are retargeted out of the heap into buffer 5, which
 * has room; heap+0x3e4 holds only 14. */
#define XPSB_VTX_OFF      0x45800
#define XPSB_VTX_STRIDE   11
/* Each sampled unit adds a three-float coordinate set, so the record is
 * 8 + 3n floats: 44 bytes at one unit, 56 at two. */
#define XPSB_NTEX_MAX     2
#define XPSB_VTX_STRIDE_MAX (8 + 3 * XPSB_NTEX_MAX)
#define XPSB_DRAW_CMD_OFF 0x40
#define XPSB_DRAW_CMD_TAG 0x81400000u

/* The primitive type the VDM assembles from the index list, bits [29:26] of
 * that command word - the DDK's EURASIA_VDM_TYPE. The captured tag above
 * carries TRIS, which is zero, so a triangle stream is the tag unchanged.
 *
 * Only this field varies with the primitive: the index-presence bits beside
 * it are written the same for every type (the vendor sets IDXPRES2, 3 and 45
 * unconditionally), so they are part of the tag rather than something to
 * compute. What changes with the type is how many indices the VDM consumes -
 * one for a point, two for a line, three for a triangle - and that it works
 * out for itself. */
#define XPSB_VDM_TYPE_SHIFT 26
/* Index presence, [25:22]: the DDK's IDXPRES2, IDXPRES3, IDXPRES45 and
 * IDXPRES67. The captured tag has 2 and 45 set, which is the triangle it
 * was capturing. */
#define XPSB_VDM_IDXPRES_MASK 0x03c00000u
#define XPSB_VDM_TRIS       0u
#define XPSB_VDM_LINES      1u
#define XPSB_VDM_POINTS     2u
#define XPSB_VDM_TYPE(t)    ((uint32_t)(t) << XPSB_VDM_TYPE_SHIFT)
#define XPSB_DRAW_TERM_CMD 0xc0000000u	/* word 2 of the terminator record */

/* Dword 4 of a draw record is the DDK's index list word 2 - the block is
 * header, list 1, list 2, list 4, list 5, list 3 being absent because the
 * captured tag leaves EURASIA_VDM_IDXPRES3 clear. [26:25] of it is
 * EURASIA_VDM_FLATSHADE, the corner the vertex data master takes a flat value
 * from: 0 vertex 0, 1 vertex 1, 2 vertex 2, 3 reserved
 * (sgxdefs.h:1042-1047). There is no gouraud code - the field is the default
 * VERTEX0 when nothing is flat, which is what
 * EURASIA_VDM_WORD2_DEFAULT carries (sgxdefs.h:1056-1059) - so it is written
 * only for a flat-shaded draw, as the vendor writes it
 * (opengles1/validate.c:5013-5025). */
#define XPSB_DRAW_IDX_WORD 4
#define XPSB_VDM_FLAT_SHIFT 25
#define XPSB_VDM_FLAT_MASK  (3u << XPSB_VDM_FLAT_SHIFT)

/* The index list word for a triangle corner named as 1 + the corner, or 0 to
 * leave the record gouraud - the encoding struct xpsb_attribs::flatshade uses,
 * so one value drives the MTE, the iterator and the vertex data master. */
static inline uint32_t xpsb_vdm_idx_word(uint32_t w, unsigned flatshade)
{
	w &= ~XPSB_VDM_FLAT_MASK;
	if (flatshade)
		w |= ((flatshade - 1u) << XPSB_VDM_FLAT_SHIFT) &
		     XPSB_VDM_FLAT_MASK;
	return w;
}

#define XPSB_DRAW_STRIDE  7		/* dwords per draw record */
#define XPSB_NUM_DRAW     3		/* real records, terminator excluded */
#define XPSB_USER_DRAW    2		/* the one carrying caller geometry */

/* Dword 6 of a draw record counts the vertex record in four-dword granules,
 * in bits [15:8] and again in bits [31:25]. Derived, not captured: the three
 * records available are 4 dwords -> 0x02000103 and 11 -> 0x06000303 in the
 * working stream and 8 -> 0x04000203 in GL-IMPLEMENTATION.md:217. */
#define XPSB_DRAW_KIND(g) (0x3u | ((uint32_t)(g) << 8) | ((uint32_t)(g) << 25))

/* GPU address the captured heap sat at. Only ever a placeholder: every dword
 * built from it is overwritten by a relocation. */
#define XPSB_HEAP_ADDR    0x20010000u
#define XPSB_IDX_OFF      0x300000
/* How many vertices of a given record width fit before the index buffer.
 *
 * The unparameterised form derived this from the captured eleven-float record
 * while the live record is 8 + 3n floats, or the attribute stride - so a mesh
 * that passed the test still ran its vertex records over the indices at two
 * sampled units. Callers that know their stride should use the parameterised
 * form; XPSB_MAX_VTX now assumes the widest record the frame can describe and
 * is therefore safe for any of them. */
#define XPSB_MAX_VTX_AT(stride) \
	((XPSB_IDX_OFF - XPSB_VTX_OFF) / ((unsigned)(stride) * 4u))
/* Eight fixed floats plus the widest coordinate sets the frame can carry. */
#define XPSB_VTX_STRIDE_WIDEST (8 + XPSB_NSET_MAX * 4)
#define XPSB_MAX_VTX      XPSB_MAX_VTX_AT(XPSB_VTX_STRIDE_WIDEST)

/* Texture state words in the heap: unit 0's filter and wrap, then its format
 * and size. They are the primary PDS program's own ds0[2] and ds0[3], so they
 * move with it - use xpsb_texctl_dw() for a unit other than the first, whose
 * dwords are not a fixed stride apart past the third. */
#define XPSB_TEXCTL_OFF   (XPSB_PRI_PDS_OFF + 8)
#define XPSB_TEXSTATE_OFF (XPSB_PRI_PDS_OFF + 0xc)

#define XPSB_TEX_UNIT_STEP 8
#define XPSB_MAX_TEX      8

/* Texture address list at heap+0x360: a constant, then (control, address)
 * pairs at stride 8. Unit n's address is dword 0xda + 2n, which is where its
 * relocation points. The vertex-fetch DMA descriptor is a separate block:
 * dword 0xe9 is its control word and dword 0xf0 the vertex stride in bytes.
 *
 * The control word carries dwords - 1 twice, in bits [7:0] and bits [30:21];
 * every DOUTD descriptor in tools/isa-pds/pds_corpus.txt obeys that, and it is
 * the same word xpsb_vidshader_emit_sa_pds() already builds.
 *
 * This form describes ONE line and is only valid up to sixteen dwords: the
 * burst-size field is four bits, so seventeen and above wrap silently -
 * twenty came out as burst 4 over two lines and the DMA delivered nothing
 * usable (measured, see tools/baremetal/sgxtri.c). Use xpsb_dma_ctl() for a
 * count that may exceed sixteen. */
#define XPSB_TEXADDR_DW   (XPSB_PRI_PDS_DW + 10)
#define XPSB_VTXDMA_DW    0xe9
#define XPSB_VTXSTRIDE_DW 0xf0
#define XPSB_DMA_CTL(n)   (0x80000000u | ((uint32_t)((n) - 1) << 21) | \
			   ((uint32_t)((n) - 1) & 0xffu))

/* A DOUTD control word for d dwords at attribute offset ao, splitting the
 * transfer into lines when it is longer than one burst can carry. Returns 0
 * when no burst size divides it. */
uint32_t xpsb_dma_ctl(unsigned d, unsigned ao);

/* The narrowest record of at least n floats one DOUTD can fetch: 17, 34 and
 * other counts no burst divides are padded at the end. 0 past the largest. */
unsigned xpsb_record_floats(unsigned n);

/* Describe the vertex record as nfloat floats wide, in every field that says
 * so. */
int xpsb_heap_set_record_width(uint32_t *h, unsigned nfloat,
			       int offset_colour);

/* The per-draw MTE state block: a EURASIA_TACTLPRES_* presence mask (DDK
 * sgxdefs.h:1240-1255) followed by the groups it names, in bit order. Nothing
 * in it has a fixed position but the mask: a group's dword is the sum of the
 * groups present below it, so every user goes through xpsb_heap_state_off().
 *
 * The capture carries 0, 6, 8, 9, 10, 11 and 14 - fifteen dwords with the
 * mask - at 0x1147, seventeen dwords short of the descriptor at 0x1158 that
 * DMAs it. A block that outgrows that room moves past the descriptor to
 * 0x1167, the last free run of the 0x100-byte window a record copies, and the
 * descriptor's pointer follows it; xpsb_heap_state_base() says where it is
 * from the descriptor's own dword count. */
#define XPSB_HEAP_STATE      0x1147	/* the captured position          */
#define XPSB_HEAP_STATE_ALT  0x1167	/* where it goes when it outgrows */
#define XPSB_HEAP_STATE_DESC 0x1158	/* address, then the DMA control  */
#define XPSB_HEAP_STATE_USE  0x115a	/* the DOUTU of the copy program  */
#define XPSB_HEAP_STATE_END  0x1180	/* the window's end               */
#define XPSB_STATE_HOME_ROOM (XPSB_HEAP_STATE_DESC - XPSB_HEAP_STATE)
#define XPSB_STATE_ALT_ROOM  (XPSB_HEAP_STATE_END - XPSB_HEAP_STATE_ALT)
#define XPSB_STATE_DWORDS    15		/* the captured block, mask included */
#define XPSB_STATE_MASK_CAPTURED 0x00004f41u

/* The groups, by presence bit. TERMINATE (13) carries no dwords: the DDK's
 * EURASIA_TACTL_ALL_SIZEINDWORDS is 23 for this core (sgxdefs.h:1265), which
 * is every other group's size summed. */
#define XPSB_STATE_ISP_A     0		/* ISPCTLFF0: ISP word A            */
#define XPSB_STATE_ISP_B     1		/* ISPCTLFF1: word B, under BPRES   */
#define XPSB_STATE_ISP_C     2		/* ISPCTLFF2: word C, under CPRES   */
#define XPSB_STATE_ISP_BF_A  3		/* ISPCTLBF0-2: the back-face set,  */
#define XPSB_STATE_ISP_BF_B  4		/*   all three, under word A 2SIDED */
#define XPSB_STATE_ISP_BF_C  5
#define XPSB_STATE_PDS       6		/* PDSSTATEPTR: three dwords        */
#define XPSB_STATE_RGNCLIP   7		/* two dwords                       */
#define XPSB_STATE_VIEWPORT  8		/* six floats, centre then scale    */
#define XPSB_STATE_WRAP      9
#define XPSB_STATE_OUTSEL    10		/* output selects, the G10 word     */
#define XPSB_STATE_WCLAMP    11
#define XPSB_STATE_CULL      12		/* MTECTRL: cull, shade, clip mode  */
#define XPSB_STATE_TERMINATE 13
#define XPSB_STATE_TEXSIZE   14		/* the coordinate-set word          */
#define XPSB_STATE_TEXFLOAT  15
#define XPSB_STATE_NGROUPS   16
#define XPSB_STATE_MAX_DWORDS 24	/* mask + EURASIA_TACTL_ALL_SIZEINDWORDS */
#define XPSB_STATE_CULL_BIT  (1u << XPSB_STATE_CULL)

/* Dwords a group takes, or 0 for one the block does not know. */
unsigned xpsb_state_size(unsigned group);
/* Dwords a block with this mask takes, the mask dword included. */
unsigned xpsb_state_dwords(uint32_t mask);
/* Heap dword of the block's presence mask: home while a mask is there, else
 * the alternate - a move zeroes the dwords it leaves, and a mask is never
 * zero (ISP word A is always present). A block goes home while what the DMA
 * carries for it fits before the descriptor: a seventeen-dword block is
 * carried as eighteen, and the part did not take that from home (the first
 * booklet run after the DMA fix), so it goes to the alternate like eighteen. */
unsigned xpsb_heap_state_base(const uint32_t *h);
/* Dwords a DOUTD control word transfers: bursts times lines. */
unsigned xpsb_dma_ctl_dwords(uint32_t ctl);
/* The primary attribute registers the state task is given, in the TA PDS
 * state command's USEATTRIBUTESIZE unit of four (EURASIA_TAPDSSTATE_-
 * USEATTRIBUTESIZE_ALIGNSHIFT 4 bytes-log2, sgxdefs.h:919-921): what the
 * block's DMA carries, rounded up, as the vendor sizes it from its state
 * dword count (opengles2/validate.c:2925, 3075). The draw record's word 1
 * carries it in [7:0]; the capture's four covered fifteen. */
unsigned xpsb_heap_state_regs(const uint32_t *h);
/* The DOUTD control word that carries a block of n dwords into the primary
 * attributes. A burst is at most sixteen dwords and a transfer at most
 * sixteen bursts (EURASIA_PDS_DOUTD1_BSIZE_MAX, BLINES_MAX, sgxdefs.h:4226-
 * 4235), so a count without a factor of sixteen or less - 17, 19, 23 - is
 * carried as the next count that has one, and *carried says how many that
 * is. The vendor's EncodeDmaBurst() (opengles2/validate.c:255-300) splits
 * such a count into a second transfer instead; the state descriptor here
 * has room for one, and the extra dword lands in an attribute the copy
 * program never reads. */
uint32_t xpsb_state_dma_ctl(unsigned n, unsigned *carried);
/* Heap dword of a group's first word, or -1 when the mask does not name it. */
int xpsb_heap_state_off(const uint32_t *h, unsigned group);
/* Put a group in (on, from words[]) or take it out, moving every later group,
 * the descriptor's count and, when the room runs out, the block itself. A
 * group already present is overwritten in place. Returns -ENOSPC when it
 * cannot fit and -EINVAL for a group the block does not know; the heap is
 * untouched on either. */
int xpsb_heap_state_set(uint32_t *h, unsigned group, int on,
			const uint32_t *words);

/* ISP word A (EURASIA_ISPA_*, sgxdefs.h:1360-1381). Bits 24:22 are the depth
 * compare function and bit 20 the depth write-disable; bit 25 enables
 * blending. The three bits below say which further words follow it in the
 * block, and xpsb_heap_set_isp() lays them out from them. */
#define XPSB_ISP_BLEND    (1u << 25)
#define XPSB_ISP_2SIDED   (1u << 11)	/* EURASIA_ISPA_2SIDED, :1375 */
#define XPSB_ISP_BPRES    (1u << 9)	/* EURASIA_ISPA_BPRES, :1377  */
#define XPSB_ISP_CPRES    (1u << 8)	/* EURASIA_ISPA_CPRES, :1378  */

/* The USE program the vertex data master runs to hand the block to the MTE:
 * "mov o0, pa0" repeated for the block's dwords - a second one from o16 past
 * sixteen, the repeat's limit (EURASIA_USE_MAXIMUM_REPEAT) - then "emitst
 * #n" naming the count, as the vendor's USEGenWriteStateEmitProgram() writes
 * it (codegen/usegen/usegen.c:109-150, 592-700). The count is exact: the
 * captured program copies and emits the captured fifteen, and a block one
 * dword longer was handed over one dword short. One program per count lives
 * in the USSE image from XPSB_USSE_STATE_OFF, a slot each; the frame's and
 * each record's DOUTU name the one their block needs. */
#define XPSB_USSE_STATE_OFF  0x2060
#define XPSB_USSE_STATE_SLOT 0x20
#define XPSB_USSE_STATE_MAX  XPSB_STATE_MAX_DWORDS
#define XPSB_USSE_STATE_END  (XPSB_USSE_STATE_OFF + \
			      XPSB_USSE_STATE_MAX * XPSB_USSE_STATE_SLOT)
/* Write the program for n dwords at slot; returns its size in bytes, 0 for
 * a count the block cannot have. */
unsigned xpsb_usse_state_copy(uint32_t *slot, unsigned n);
/* Where the program for n dwords is in the USSE image, and its size. */
unsigned xpsb_usse_state_copy_off(unsigned n);
unsigned xpsb_usse_state_copy_size(unsigned n);

/* Install one ISP state: ff[0..2] are words A, B and C of the front set, bf
 * the back set's, read only under 2SIDED. B goes in under BPRES and C under
 * CPRES; a back set carries all three, which is what the vendor emits
 * (opengles2/validate.c:2644-2677). Groups the words do not call for are
 * taken out. */
int xpsb_heap_set_isp(uint32_t *h, const uint32_t *ff, const uint32_t *bf);

/* The PDS state pointer group: the secondary program's binding, the pixel
 * data-master control word and the primary program's binding. */
#define XPSB_PDS_W_SEC       0
#define XPSB_PDS_W_CTL       1
#define XPSB_PDS_W_PRI       2
unsigned xpsb_heap_pds_dw(const uint32_t *h, unsigned w);

/* Group 10 is the MTE's output selects. The vertex size is
 * EURASIA_MTE_VTXSIZE, whose clear mask on this core is 0x80FFFFFF - seven
 * bits at 24, not the five this once masked. Five truncated any record of
 * thirty-two floats or more, which nothing has reached yet but which the
 * field plainly allows. */
#define XPSB_STATE_G10_DW    0x7f000000u	/* record dwords in [30:24] */
#define XPSB_STATE_G10_SHIFT 24
/* Bit 8 of the same word is the DDK's EURASIA_MTE_SIZE: the record
 * carries a point size for the MTE to read, beside WPRESENT at 12, the
 * base colour at 11, the offset colour at 10 and the fog at 9. Only the
 * width field above was ever written here, so every presence bit in this
 * word is still whatever the captured frame carried. */
#define XPSB_STATE_G10_SIZE  (1u << 8)
#define XPSB_STATE_G10_OFFSET (1u << 10)	/* EURASIA_MTE_OFFSET */

/* USSE programs live in 32-byte slots in buffer 2. Slot 0x0100 is the
 * fragment program - one instruction in the captured frame, four slots' worth
 * of room for the composite shader's two. */
#define XPSB_USSE_FRAG_OFF   0x0100
#define XPSB_USSE_SLOT_DW    8
/* What xpsb_composite_shader() builds: two instructions. */
#define XPSB_COMPOSITE_DW    4
/* the slots, then the state copies, then the vertex copies */
#define XPSB_USSE_DW         (XPSB_USSE_VTXCOPY_END / 4)
#define XPSB_USSE_NSLOT      16
#define XPSB_FRAG_DEFAULT_LO 0xa0000080u
#define XPSB_FRAG_DEFAULT_HI 0x81840005u
#define XPSB_CLEAR_DEFAULT   0xff1a1a26u

/* Slot for the precompiled YUV program of one FOURCC, past the sixteen the
 * captured frame carries. 0x80 bytes holds the longest of them, packed YUV's
 * fourteen instructions. */
#define XPSB_USSE_VID_OFF    0x0200
#define XPSB_USSE_VID_SLOT   (0x80 / 4)

/* Source register field of a PCKUNPCK instruction, w0[13:7]. The packed YUV
 * program reads its texel from pa0, which is the texture sample only under the
 * closed module's iterator-free plumbing; this frame layer iterates a colour
 * into pa0 and the sample lands at pa1. Route B of
 * disasm/video-integration.md section 1. */
#define XPSB_PCK_SRC1_MASK   0x00003f80u
#define XPSB_PCK_SRC1_SHIFT  7
#define XPSB_VID_SRC_PA      1

/* ds0[1] of the primary PDS program: the USE task's temporary-register
 * allocation, at [31:27], with the rest of the count in XPSB_HEAP_USE_TEMPS_HI.
 *
 * [corrected 2026-08] An earlier note here read this field as gating access to
 * the register file - "at 1 << 27 a three-register program sees r2 alias r0".
 * That measurement is retracted: re-run with a known-good frame before each
 * reading, r0..r31 are writable at ds0[1] = 0 exactly as at 4, and the original
 * numbers were each reading what the previous measurement left behind. See
 * work/usse-hwexec/README.md, "A claim that did not survive checking".
 * What the pair does do is carry a count past 31: a fragment program needing
 * exactly 32 - low five bits zero, so the whole count is in the high word -
 * renders correctly, which it cannot do if the high word is ignored. */
#define XPSB_HEAP_USE_TEMPS  0xd1
#define XPSB_HEAP_USE_TEMPS_HI 0xd8
#define XPSB_VID_TEMPS       0x30000000u

/* The eleven conversion floats, in the free 64-byte block after the secondary
 * PDS program: heap dwords 0x110..0x11a. heap_init[]'s first block stops at
 * 0xfb, XPSB_SEC_PDS_OFF occupies 0x100..0x10d, and no relocation names any
 * heap offset between 0x400 and 0x43e4. */
#define XPSB_VID_CONST_OFF   0x440
#define XPSB_VID_CONST_DW    (XPSB_VID_CONST_OFF / 4)
#define XPSB_VID_CONST_N     XPSB_VIDSHADER_SA_PACKED

/* Secondary attributes. The pixel PDS binding at heap dword 0x1149 names a
 * secondary PDS program, whose job is to load the USE secondary attribute
 * bank; the captured stream points it at heap+0x380 with a data size of 0,
 * which is the bare HALT sitting there. A program that carries constants needs
 * a data segment, and the code segment starts at data + 4 * size - which from
 * 0x380 would land on the vertex-fetch descriptor at heap+0x3a0. So a loading
 * program moves to XPSB_SEC_PDS_OFF, the first 64-byte block past the heap's
 * index buffer and named by nothing else in the heap or the relocations.
 *
 * A second sampled unit grows the primary program's data segment to 16 dwords,
 * so its code segment starts at heap+0x380 as well and the bare HALT moves to
 * the same free block. The capture did the same thing, relocating the
 * secondary program from 0x20010380 to 0x200103a0 between P_mt2 and P_mt3.
 *
 * Binding word 0 carries the program address in bits 23:0 and its data size in
 * dwords in bits 31:24; word 1 carries the secondary attribute allocation in
 * bits 24:18, in blocks of 128 - XpsbFlushParamblock's (n + 0x7f) >> 7 - and
 * in bits 3:0 the number of iterated varyings besides position, which is the
 * iterated colour plus one texture coordinate set per sampled unit. Word 2 is
 * the primary program: address in bits 23:0, data size in dwords in 31:24. */
#define XPSB_SEC_PDS_NULL    0x380
#define XPSB_SEC_PDS_OFF     0x400
#define XPSB_SEC_PDS_MAX     XPSB_VIDSHADER_SA_PDS_MAX
#define XPSB_SA_BLOCK_MASK   0x01fc0000u
/* The pixel data-master control word's fields, as the DDK names them:
 * EURASIA_PDS_PIXELSIZE [6:0], SECATTRSIZE [24:18], USETASKSIZE [17:16] and
 * PDSTASKSIZE [29:25]. The pixel size is the primary attribute registers one
 * pixel costs, unscaled on this core (its align shift is zero). */
#define XPSB_VARYING_MASK    0x0000007fu
#define XPSB_DMS_PIXELSIZE_MASK	0x0000007fu
#define XPSB_DMS_USETASK_MASK	0x00030000u
#define XPSB_DMS_USETASK_SHIFT	16
#define XPSB_DMS_PDSTASK_MASK	0x3e000000u
#define XPSB_DMS_PDSTASK_SHIFT	25

/* Build that word for a shader costing pixel_regs primary attribute registers
 * and temps temporaries, with sa_dwords of secondary attributes. */
uint32_t xpsb_pds_dms_word(uint32_t cur, unsigned pixel_regs, unsigned temps,
			   unsigned sa_dwords);
#define XPSB_PDS_HALT        0xaf000000u

/* The primary (texture-sampling) PDS program: data segment at its own base,
 * code at data + 4 * size. The texture state words above are its ds0[2 + 2u]
 * and ds0[3 + 2u], and the address slots the relocations target its
 * ds1[2 + 2u].
 *
 * The capture put it at 0x340, where the vertex-fetch descriptor at 0x3a0
 * left it 96 bytes for data and code together - three sampled units, and a
 * fourth issue's address slot lands on memory dword 24 of the sixteen that
 * fits. It lives instead in the block above the video constants, which no
 * relocation and nothing else in the heap names (see the secondary-attribute
 * note above), so the list is bounded by the program and not by where the
 * capture happened to put it. RC_PRI carries the address. */
#define XPSB_PRI_PDS_OFF     0x340
#define XPSB_PRI_PDS_END     0x3a0
#define XPSB_PRI_PDS_DW      (XPSB_PRI_PDS_OFF / 4)
/* Where a list that does not fit the captured slot goes instead, and how far
 * it may run. A frame that fits stays byte-identical to the capture. */
/* Past the state window at 0x4500..0x4600, in heap nothing else names: at 0x480
 * it shared its bytes with the hardware transform's uniforms and secondary
 * program. Ten issues reach data dword 44 and 23 code words, 280 bytes; the
 * per-record copies step by this size. */
#define XPSB_PRI_PDS_ALT     0x4600
#define XPSB_PRI_PDS_ALT_END 0x4800

/* Unit u's state and address dwords, from the base the frame's program is
 * built at. The data segment's banks alternate every eight dwords, so these
 * are not a fixed stride apart once u reaches three - stepping them by two
 * put unit 3's words on top of unit 1's. */
/* Where unit u's state words are staged. The captured slot has room for three
 * units before ds0[8] lands on the bare HALT at XPSB_SEC_PDS_NULL and the
 * vertex descriptor behind it - writing unit 3 there left the secondary
 * program running a texture control word, which stalls the core with no MMU
 * fault. A unit past the third only exists on a program too wide for that slot
 * anyway, so its words go where that program does. */
static inline unsigned xpsb_tex_unit_base(unsigned u)
{
	return u < 3u ? XPSB_PRI_PDS_OFF : XPSB_PRI_PDS_ALT;
}

static inline unsigned xpsb_texctl_dw_at(unsigned base, unsigned u)
{
	return base / 4 + xpsb_pds_ctl_dw(u);
}
static inline unsigned xpsb_texstate_dw_at(unsigned base, unsigned u)
{
	return base / 4 + xpsb_pds_fmt_dw(u);
}
static inline unsigned xpsb_texaddr_dw_at(unsigned base, unsigned u)
{
	return base / 4 + xpsb_pds_addr_dw(u);
}

/* The vertex-fetch descriptor, the first thing in use past the primary PDS
 * program's own 64-byte block (see the secondary-attribute note above). It is
 * what bounds how far the primary program may grow once the bare HALT at
 * XPSB_SEC_PDS_NULL has been moved out of the way. */
#define XPSB_PDS_VTXDESC_OFF 0x3a0

/* The vertex USE program emits the record the vertex DMA fetched, and its
 * dword count less one sits in bits [47:44] of the first instruction: all
 * seven DMA-and-program pairs the captured heap carries agree. */
#define XPSB_USSE_VTX_OFF    0x0140
#define XPSB_USSE_VTX_MASK   0x0000f000u

/* Where the present blit puts the frame on the panel, from the capture. */
#define XPSB_PRESENT_X    60
#define XPSB_PRESENT_Y    80

/* Hardware surface formats, from disasm/emit-pixel-shader.md section 3.1. The
 * same five-bit code selects the render target and the sampled texture. */
#define XPSB_FMT_A8       0x00
#define XPSB_FMT_4444     0x02
/* Two interleaved 8-bit channels - gl-re/textures.md's al88. */
#define XPSB_FMT_AL88     0x07
#define XPSB_FMT_1555     0x04
#define XPSB_FMT_565      0x05
/* The 16-bit and float texel codes, EURASIA_PDS_DOUTT1_TEXFORMAT_*
 * (sgxdefs.h:4586-4598), one or two channels a plane; sampled only. */
#define XPSB_FMT_U16      0x09
#define XPSB_FMT_S16      0x0a
#define XPSB_FMT_F16      0x0b
#define XPSB_FMT_8888     0x0c
#define XPSB_FMT_BGR8888  0x0d
#define XPSB_FMT_U1616    0x0f
#define XPSB_FMT_S1616    0x10
#define XPSB_FMT_F1616    0x11
#define XPSB_FMT_F32      0x12
/* ETC1: EURASIA_PDS_DOUTT1_TEXFORMAT_PVRTIII (sgxdefs.h:4639), eight bytes a
 * 4x4 block in the twiddled layout only, so it has no bytes-per-pixel. */
#define XPSB_FMT_ETC1     0x1b
#define XPSB_FMT_YUY2     0x1c
#define XPSB_FMT_UYVY     0x1d

/* Top byte of the generic surface descriptors at heap 0x04b/0x10033/0x34c:
 * bits 31:29 are 0b011, non-mipmapped and untwiddled. */
#define XPSB_SURF_FMT(f)   (0x60000000u | ((uint32_t)(f) << 24))
#define XPSB_SURF_FMT_8888 XPSB_SURF_FMT(XPSB_FMT_8888)

/* Sampler modes, in XpsbAddrModes / XpsbFilterFormats order. */
#define XPSB_WRAP_REPEAT    0
#define XPSB_WRAP_CLAMP     1
#define XPSB_WRAP_CLAMPGL   2
#define XPSB_WRAP_MIRROR    3
/* The three border forms, EURASIA_PDS_DOUTT0_ADDRMODE_CLAMPBDR (5),
 * CLAMPBDRMEM (6) and REPEATBDRMEM (4), sgxdefs.h:4411-4413. The two MEM
 * forms read a border map laid out in front of the texture -
 * xpsb_border_map_texels() - and are refused without one; CLAMPBDR carries no
 * MEM suffix, reads no map, and what it clamps to is not stated anywhere.
 *
 * Nowhere in the DDK is any of the three selected: the constants above are
 * the only lines in the whole tree that name them, and the ES1 and ES2
 * drivers translate every GL wrap into REPEAT, FLIP or CLAMP
 * (opengles2/tex.c:1755-1815). So the colour CLAMPBDR supplies has no source
 * in the DDK, and neither does which end of the map the unit is handed. It
 * cannot come from state: DOUTT0 is allocated bit for bit, DOUTT2 is the
 * address, and this core has three texture words and not the four later
 * cores use (EURASIA_TAG_TEXTURE_STATE_SIZE, sgxdefs.h:5047-5053) - whose
 * fourth word is a swizzle and a LOD adjust, not a colour. A hardware
 * constant was what was left - and the part does not supply one: measured
 * 2026-09-03, a frame with CLAMPBDR selected and no map comes back with
 * neither the draw nor the clear in it, which is what code 7 does too.
 *
 * The displacement was then measured at 2x2, 4x4 and 8x8: it is the DDK's own
 * xpsb_border_map_face_offset() for the texture's size, the last of the three
 * to the byte. So the address in DOUTT2 is the map's base and the texels
 * begin at that offset - and with them laid there the part renders the
 * texture correctly and then clamps to the edge. No border texel is fetched,
 * from the map or from anywhere else, and no field beside the address mode
 * could enable one. The codes are an address, not a border;
 * work/fix-border/README.md has the runs. */
#define XPSB_WRAP_CLAMP_BORDER      5
#define XPSB_WRAP_CLAMP_BORDER_MAP  6
#define XPSB_WRAP_REPEAT_BORDER_MAP 7
#define XPSB_FILTER_NEAREST 0	/* the unit's POINT, below */

/* Between levels, word 0 bit 9: nearest picks one level, linear blends two.
 * Orthogonal to the within-level and magnification filters. */
#define XPSB_MIPFILTER_NEAREST 0
#define XPSB_MIPFILTER_LINEAR  1

/* hwtextype, word 1 bits 31:29 - the target class and the layout. */
#define XPSB_SURF_2D_TWIDDLED 0x00000000u
#define XPSB_SURF_2D_LINEAR   0x60000000u

/* Sampler word 0 base. The two drivers disagree on bits 25:21 and bit 1; see
 * xpsb_tex_state_mode() for which one is the default and why. */
#define XPSB_TEXCTL_CAPTURE 0
#define XPSB_TEXCTL_XPSB    1

/* Texture types, DOUTT1[31:29] - the DDK's EURASIA_PDS_DOUTT1_TEXTYPE_*.
 * 2D, 3D and CEM are log2-size (twiddled) encodings; STRIDE is the linear one
 * the non-twiddled branch builds. 3D is sgxdefs.h:4557, inside
 * SGX_FEATURE_VOLUME_TEXTURES, which the SGX535 block at
 * sgxfeaturedefs.h:193 defines; its depth is SSIZE, DOUTT1[15:12]. */
#define XPSB_TEXTYPE_2D     0u
#define XPSB_TEXTYPE_3D     1u
#define XPSB_TEXTYPE_CEM    2u
#define XPSB_TEXTYPE_STRIDE 3u

/* Submission parameters, all from the captured frame. Sizes are dword counts,
 * not bytes - psb_submit_copy_cmdbuf() computes cmd_offset + (cmd_size << 2). */
#define XPSB_SCENE_NB      4
#define XPSB_TA_ENGINE     3
#define XPSB_TA_TAFLAGS    3
#define XPSB_TA_CMD_OFF    56
#define XPSB_TA_TA_OFF     0
#define XPSB_TA_OOM_OFF    264
#define XPSB_TA_RELOC_OFF  0
#define XPSB_RAS_ENGINE    2
#define XPSB_RAS_TAFLAGS   3
#define XPSB_RAS_CMD_OFF   131072
#define XPSB_RAS_TA_OFF    131072
#define XPSB_RAS_TA_SIZE   0
#define XPSB_RAS_OOM_OFF   131072
#define XPSB_RAS_OOM_SIZE  0
#define XPSB_RAS_RELOC_OFF 0x8000

#define XPSB_RELOC_OP_OFFSET     0
#define XPSB_RELOC_OP_USE_OFFSET 4
#define XPSB_RELOC_OP_USE_REG    5

#define XPSB_NUM_TA_RELOCS  77
/* one more record per address slot past the first, and one for the secondary
 * PDS program's constant block. Sized by the issue list rather than by the two
 * units the capture sampled: a slot left unrelocated keeps the placeholder
 * address, which nothing is bound at, and the render faults on it. */
#define XPSB_MAX_TA_RELOCS  (XPSB_NUM_TA_RELOCS + XPSB_MAX_TEX)
#define XPSB_NUM_RAS_RELOCS 16
#define XPSB_RAS_LIST_LEN   6

/* The level-of-detail adjust the TAG adds to the computed LOD: DOUTT0[26:21],
 * signed 3.3 fixed point biased by 31, so -3.875 to +4.0 in eighths. The name
 * and the encoding are the DDK's EURASIA_PDS_DOUTT0_DADJUST, whose _ZERO_UINT
 * is the 31 below; the 8-bit form the defines also carry belongs to cores with
 * SGX_FEATURE_8BIT_DADJUST, which this one is not. */
#define XPSB_LOD_BIAS_ZERO	31u
#define XPSB_LOD_BIAS_MIN	(-3.875f)
#define XPSB_LOD_BIAS_MAX	(4.0f)
uint32_t xpsb_lod_bias_code(float bias);

/* The texture unit's filter encodings. ANISO is not a ratio - the ratio is
 * its own field - but the filter mode that makes the unit read that ratio. */
#define XPSB_FILTER_POINT      0u
#define XPSB_FILTER_LINEAR     1u
#define XPSB_FILTER_ANISO      2u
#define XPSB_FILTER_ANISOPOINT 3u

/* Mirrors XpsbSurface: stride is in BYTES, format is one of XPSB_FMT_*, and
 * the sampler fields are only read for a texture. */
struct xpsb_surface_desc {
	uint32_t handle, offset, w, h, stride, format;
	uint32_t umode, vmode, minfilter, magfilter;
	/* Mipmapping. nlevels 0 and 1 both mean a single level, so a
	 * zero-initialised descriptor keeps the non-mipmapped encoding.
	 * A twiddled surface has no pitch and must be power of two. */
	uint32_t nlevels, mipfilter, twiddled;
	/* The LOD adjust, already encoded by xpsb_lod_bias_code(). Zero is
	 * left as the field's own zero so a zero-initialised descriptor keeps
	 * the captured word. */
	uint32_t lod_bias;
	/* The anisotropic ratio, DOUTT0[16:14]: 0 none, then 2x, 4x, 8x, 16x.
	 * The ratio alone does nothing - the min and mag filter fields have to
	 * name an anisotropic mode as well, which this does for them. */
	uint32_t aniso;
	/* The texture type, DOUTT1[31:29], as the DDK's
	 * EURASIA_PDS_DOUTT1_TEXTYPE_*. Zero keeps what the twiddled and
	 * linear branches below already encode, so an ordinary descriptor
	 * need not set it. */
	uint32_t textype;
	/* The highest level the TAG may sample. Only read when max_level_set
	 * is non-zero, because zero is a legal clamp - it is the vendor's own
	 * MIPMAPCLAMP_MIN - and could not otherwise be told from "unset". */
	uint32_t max_level, max_level_set;
	/* A volume: depth slices behind each level, log2 in DOUTT1 SSIZE
	 * [15:12] (sgxdefs.h:4730-4744) with the texture type 3D, and the
	 * third axis wrapped by DOUTT0 SADDRMODE [2:0] (sgxdefs.h:4440-4449).
	 * 0 and 1 are a 2D texture, whose [2:0] stay at the captured word's.
	 * smode is an XPSB_WRAP_* index like umode. Twiddled only: every
	 * volume encoding is a log2 one. */
	uint32_t depth, smode;
	/* DOUTT0 bit 27, EURASIA_PDS_DOUTT0_GAMMA (sgxdefs.h:4344): the unit
	 * converts the texel from sRGB before it filters. SGX535 has the
	 * feature (SGX_FEATURE_GAMMACORRECT_TEXTURES, sgxfeaturedefs.h:192),
	 * whose own description is "Gamma correction is supported on texture
	 * reads" (:44-46). One bit here; on 543 the same position is a
	 * two-value field, GAMMA_R and GAMMA_GR (sgxdefs.h:4322-4326), which
	 * names channels from R upwards and never alpha. No vendor code path
	 * sets the bit on this core. */
	uint32_t gamma;
	/* DOUTT0 bit 30, CHANREPLICATE (sgxdefs.h:4335), on a format the
	 * one-byte rule below does not already set it for. The vendor sets it
	 * for A8L8 too (sgx535pixfmts.h:603, opengles2/texmgmt.c:3466). */
	uint32_t chanrep;
	/* A border map is laid out in front of the texels: offset names the
	 * map and the texels are xpsb_border_map_face_offset(w) texels further
	 * on - the offset the unit itself adds, measured 2026-09-03 at three
	 * sizes (EURASIA_TAG_BORDERMAP_*, sgxdefs.h:5061-5077). Needed by the
	 * two *_BORDER_MAP address modes, refused without. */
	uint32_t border_map;
};

/* Where the map's face for a square power-of-two texture of that top-level
 * size starts, in texels: EURASIA_TAG_BORDERMAP_OFFSET_<n>x<n> on this core
 * (sgxdefs.h:5064-5075), which is 48 + 8 * size in closed form. Zero for a
 * size the table has no entry for - anything above EURASIA_TEXTURESIZE_MAX,
 * which is 2048 here (sgxdefs.h:423), and anything not a power of two. */
uint32_t xpsb_border_map_face_offset(uint32_t size);

/* The table's whole extent for that size, 48 + 16 * size texels: its own face
 * is 8 * size and sits at the offset above. Not the layout - the unit fetches
 * at the face offset, measured - and kept for the prefix-sum checks. */
uint32_t xpsb_border_map_texels(uint32_t size);

/* The 3D twiddle. The DDK names the type and the size field and nothing
 * about the order of texels in a volume; the two orders below are the
 * candidates, and which the unit walks is settled on hardware
 * (work/feat-texunit/TESTPLAN.md). MORTON interleaves the three axes a bit
 * at a time, y then x then z, exactly as the 2D order interleaves y and x,
 * with an axis that runs out of bits dropping out of the rotation and the
 * last one's excess linear on top - the 2D rule with a third axis. SLICES is
 * the 2D twiddle per slice, slices consecutive. */
enum xpsb_twiddle3 {
	XPSB_TWIDDLE3_MORTON = 0,
	XPSB_TWIDDLE3_SLICES
};
uint32_t xpsb_twiddle3_index(uint32_t x, uint32_t y, uint32_t z,
			     uint32_t log2w, uint32_t log2h, uint32_t log2d,
			     enum xpsb_twiddle3 order);
/* Texels from the start of a chain to the given level of a volume: each
 * level is w*h*d texels and every axis halves to a floor of one. */
uint32_t xpsb_twiddle3_level_offset(uint32_t w, uint32_t h, uint32_t d,
				    uint32_t level);
/* A whole level between its twiddled form and a linear volume of
 * src_stride bytes per row and src_slice bytes per slice. */
int xpsb_twiddle3_level(void *dst, const void *src, uint32_t w, uint32_t h,
			uint32_t d, uint32_t src_stride, uint32_t src_slice,
			unsigned bpp, enum xpsb_twiddle3 order);
int xpsb_untwiddle3_level(void *dst, const void *src, uint32_t w, uint32_t h,
			  uint32_t d, uint32_t dst_stride, uint32_t dst_slice,
			  unsigned bpp, enum xpsb_twiddle3 order);

struct xpsb_reloc {
	uint32_t reloc_op, where, buffer, mask, shift;
	uint32_t pre_add, background, dst_buffer, arg0, arg1;
};

struct xpsb_fb_desc {
	uint64_t size, create, vflags, vmask;
};

struct xpsb_scene_arg {
	int handle_valid;
	uint32_t handle, w, h, num_buffers;
};

struct xpsb_bo {
	uint32_t handle;
	uint64_t size, create, gpu, token, start;
	void *base, *cpu;
};

/* One draw block. The three heap byte offsets are both the placeholder words
 * written into the draw record and the pre_add of its three relocations, so
 * record and relocation cannot drift apart. */
struct xpsb_draw_desc {
	uint32_t hdr_bg, state, seq, idx, prim, kind, nidx;
};

/* What the relocation emitter has to vary. first_draw drops that many leading
 * draw blocks - 0 is the captured frame, 2 is the quad without the clear. */
struct xpsb_reloc_cfg {
	unsigned first_draw, ntex;
	uint32_t dest_offset;
	uint32_t tex_offset[XPSB_MAX_TEX];
	uint32_t sec_pds_off;		/* 0 keeps the captured bare HALT */
	unsigned sec_pds_dwords;
	/* Where the state block is: the byte offset its descriptor names and
	 * the dword its PDS pointer group starts at, both from the heap as
	 * laid out (xpsb_heap_state_base(), xpsb_heap_pds_dw()). Zero keeps
	 * the captured positions. */
	uint32_t state_off;
	unsigned pds_dw;
	/* The state-copy program the block's size calls for: its byte offset
	 * in the USSE image and its size, for the DOUTU's three relocations.
	 * Zero keeps the captured fifteen-dword program. */
	uint32_t state_use_off;
	unsigned state_use_size;
	/* Heap offset the secondary program's DOUTD reads its constants from,
	 * 0 when it carries none. Like every other heap-internal address in the
	 * heap it is a placeholder the kernel relocates. */
	uint32_t sec_const_off;
	/* Fragment USE program: 0 keeps the captured slot at 0x100. size is the
	 * byte count psb_grab_use_base() reserves. */
	uint32_t frag_use_off;
	unsigned frag_use_size;
	/* Point the ISP's background object at the load-back record instead of
	 * the clearing one, so a tile the tiler did not bin comes back holding
	 * what the colour buffer already had rather than the clear. It is the
	 * same swap the out-of-memory chunk does - gl-re/scene-management.md
	 * section 5 - and it is what lets a caller draw over an existing
	 * picture instead of replacing it. */
	unsigned bg_load;
	/* Where each sampled unit's address slot is, and how many issues the
	 * primary program carries. Two units may share one coordinate set and
	 * an iterated varying takes an issue of its own, so neither follows
	 * the unit count. Zero keeps one issue per unit, which is what the
	 * captured frames have. */
	unsigned nissue;
	unsigned char tex_issue[XPSB_MAX_TEX];
	/* The unit each of those texture issues samples, when tex_unit_set;
	 * otherwise issue t is unit t (xpsb_attribs::issue_unit). */
	unsigned char tex_unit[XPSB_MAX_TEX];
	unsigned tex_unit_set;
	/* How many of those slots carry a texture address. The generator binds
	 * the first ntex to the caller's units; the rest are issues no unit
	 * patches - the dummy a textureless program carries, or a third unit
	 * past the two the capture had - and they take unit 0's buffer so that
	 * they name mapped memory. Zero relocates ntex slots, as before. */
	unsigned ntexslot;
	/* Where the primary program was built, when that is not the captured
	 * slot: the address RC_PRI names, and the base RC_FRAG's DOUTU words
	 * and RC_TEX's address slots are counted from. Zero is the capture. */
	uint32_t pri_pds_off;
	/* Dword count of the primary program the issue list actually built.
	 * Zero sizes it from ntex instead, which is right only while the plain
	 * generator is the one that built it. */
	unsigned pri_pds_dwords;
};

/* Screen-space rectangle with its texture rectangle, drmquad.c:748-758's four
 * vertices reduced to the tuple the composite entry points hand over. */
struct xpsb_quad {
	float x0, y0, x1, y1;
	float u0, v0, u1, v1;
	float r, g, b, a;
	float m0, n0, m1, n1;		/* mask coordinates, texture unit 1 */
};

struct xpsb_frame {
	int fd;
	int w, h;
	uint32_t stride;		/* destination stride in pixels */
	int depth_test;
	int texctl_mode;
	int blend, blend_op;
	int scalar_on;
	uint32_t scalar;
	int video_on;
	uint32_t video_fourcc;
	float video_conv[XPSB_VID_CONST_N];
	struct xpsb_shader_flags blend_flags;
	unsigned nta, ncmd, noom, nras;	/* stream lengths in dwords */
	unsigned nta_reloc, nras_reloc;
	unsigned ndraw, draw_cmd_off, nidx;
	struct xpsb_bo bo[XPSB_FRAME_NBUF + 1];
	struct xpsb_bo relbo;
	uint32_t vhandle[XPSB_FRAME_NBUF + XPSB_NTEX_MAX - 1];
	struct xpsb_surface_desc dest, tex[XPSB_MAX_TEX];
	struct xpsb_reloc_cfg rcfg;
	struct xpsb_scene_arg scene;
};

int xpsb_frame_init(struct xpsb_frame *f, int drmfd, int w, int h);
void xpsb_frame_fini(struct xpsb_frame *f);
int xpsb_frame_submit(struct xpsb_frame *f);

/* Caller-supplied surfaces. Both refuse, with EINVAL, a surface whose stride
 * is not bpp * ALIGN(w,32) - that refusal is what makes the caller fall back
 * to the CPU path, so it must never be ignored. Neither rebuilds the frame's
 * geometry-dependent streams; call xpsb_frame_set_geometry() first if the
 * destination changes size. */
int xpsb_frame_set_dest(struct xpsb_frame *f, const struct xpsb_surface_desc *d);
int xpsb_frame_set_texture(struct xpsb_frame *f, int unit,
			   const struct xpsb_surface_desc *t);

/* Which sampler word 0 the setters build. XPSB_TEXCTL_CAPTURE, the default,
 * is the word the working stream carries; XPSB_TEXCTL_XPSB is the blob's. */
int xpsb_frame_set_texctl_mode(struct xpsb_frame *f, int mode);

/* Number of sampled texture units. Only 1 can be submitted - see the comment
 * on xpsb_frame_set_ntex() in xpsb_frame.c - so 2 exists to build and check
 * the tables, and xpsb_frame_submit() refuses while it is selected. */
int xpsb_frame_set_ntex(struct xpsb_frame *f, unsigned n);

/* One quad into the user draw record. */
int xpsb_frame_set_quad(struct xpsb_frame *f, const struct xpsb_quad *q);

/* Blending. Absent from the captured stream, which leaves the ISP word at
 * 0x01d00000 with enable bit 25 clear and a one-instruction fragment program.
 * set_composite sets the bit and writes xpsb_composite_shader()'s two SOP2
 * words into the fragment slot; set_blend(f, 0) restores both. Unblended is
 * the default. */
int xpsb_frame_set_composite(struct xpsb_frame *f, int op,
			     const struct xpsb_shader_flags *fl);
int xpsb_frame_set_blend(struct xpsb_frame *f, int on);

/* The constant operand of a scalar source or a scalar mask: the caller's
 * ARGB8888 pixel, verbatim, in sa0. It is the composite shader's other operand
 * whenever xpsb_composite_shader() emits one of the sa0 modulate words, so it
 * has to be set for exactly those and cleared for the rest; off restores the
 * captured no-constant binding. */
int xpsb_frame_set_scalar(struct xpsb_frame *f, int on, uint32_t argb);

/* The packed YUV path: the FOURCC's precompiled program in place of the
 * fragment shader, its temporary-register count, and psbSetupConversionData's
 * eleven floats in sa0..sa10. Only YUY2 and UYVY have a program this layer can
 * submit; every other FOURCC fails with ENOSYS. fourcc 0 restores the captured
 * fragment binding. Refuses while a scalar constant is bound, because both
 * want the same secondary attribute bank. */
int xpsb_frame_set_video(struct xpsb_frame *f, uint32_t fourcc,
			 const float *conv);

/* Clearing draws. On (the default) is the captured frame; off drops draw
 * records 0 and 1, the two clearing rastgeom records and their relocations,
 * so the destination's prior contents survive outside the quad. Never
 * exercised on hardware - see the note in xpsb_frame.c. */
int xpsb_frame_set_clear(struct xpsb_frame *f, int on);

/* Regenerate the size-dependent buffers. stride is in pixels, 0 selects the
 * round_up(w, 32) the vendor driver uses; depth_test enables the hardware
 * depth compare in the per-draw ISP word. */
int xpsb_frame_set_geometry(struct xpsb_frame *f, int w, int h,
			    uint32_t stride, int depth_test);

/* CPU access to a buffer object, bracketed by the BO_MAP/BO_UNMAP ioctls
 * separately from the mmap. bo[idx].cpu is valid between the two. */
int xpsb_frame_map(struct xpsb_frame *f, unsigned idx);
void xpsb_frame_unmap(struct xpsb_frame *f, unsigned idx);

/* Copy the rendered surface out row by row at the render-target stride.
 * dst_stride is in bytes, 0 means w * 4. */
int xpsb_frame_readback(struct xpsb_frame *f, void *dst, uint32_t dst_stride);

/* Generators. Pure functions of the geometry, so they can be checked against
 * drmcube's originals without a device. Counts are returned in dwords. */
void xpsb_gen_heap(uint32_t *h, int w, int hgt, uint32_t stride, int depth_test);
void xpsb_gen_rastgeom(uint32_t *b, int w, int h);
/* Collapse the two clearing records to zero area. The frame keeps its shape -
 * the state blocks the records carry are still walked, which the user draw
 * turns out to need - but they cover no pixel, so what is already in the
 * target survives. It is what a caller drawing over an existing picture
 * needs, and dropping the records instead leaves the tiler unfinished. */
void xpsb_rastgeom_clear_none(uint32_t *b);
/* The three records decoded, from the mapped buffer at submit: positions in
 * pixels, the (u,v) they carry, and the header words. What reached memory,
 * not what the generator meant to write. */
void xpsb_rastgeom_dump(FILE *f, const uint32_t *b);
void xpsb_gen_draw_records(uint32_t *b);
unsigned xpsb_gen_ta_stream(uint32_t *p);
unsigned xpsb_gen_ta_raster_stream(uint32_t *p, int w, int h);

/* Multisampling.
 *
 * The core reaches one sample per pixel and 2x2, and nothing between.
 * SGXAddRenderTarget() accepts 1x1, 2x1, 1x2 and 2x2
 * (sgxrender_targets.c:740-751), but the two two-sample forms are behind
 * SGX_FEATURE_MSAA_2X_IN_X and SGX_FEATURE_MSAA_2X_IN_Y, and the SGX535 block
 * of sgxfeaturedefs.h (lines 189-232) defines neither - only SGX543, SGX544,
 * SGX545 and SGX554 do. So two samples a pixel is not reachable on this part
 * and XPSB_MSAA_2X does not exist; four is.
 *
 * Sample positions are programmable, four of them, one nibble an axis in
 * sixteenths of a pixel: EUR_CR_ISP_MULTISAMPLECTL (0x04c8) and its MTE twin
 * EUR_CR_MTE_MULTISAMPLECTL (0x0250) carry X0 at [3:0], Y0 at [7:4], X1 at
 * [11:8] and so on to Y3 at [31:28] (sgx535defs.h:874-898, 1441-1465). The
 * two must agree: the MTE iterates at the positions the ISP tested.
 *
 * The values are the vendor's, not invented here. One sample under
 * SGX_ADDRTFLAGS_USEOGLMODE is the pixel centre, (8,8)
 * (sgxrender_targets.c:904-907) - which is what the captured stream already
 * carries as 0x00000088. Four is the rotated grid (6,2) (14,6) (2,10)
 * (10,14) (sgxrender_targets.c:1015-1030), the non-upscaled branch, since
 * nothing here asks for SGX_UPSCALING. */
#define XPSB_MSAA_1X		1u
#define XPSB_MSAA_4X		4u

/* Samples along one axis: 1 for XPSB_MSAA_1X, 2 for XPSB_MSAA_4X. Zero for a
 * count the part cannot reach, which is every other value. */
unsigned xpsb_msaa_axis(unsigned samples);
/* The MULTISAMPLECTL word for a sample count, or 0 for an unreachable one. */
uint32_t xpsb_msaa_positions(unsigned samples);

/* Apply a sample count to the two streams. Both scan by register number, as
 * the other setters do, so an edit to a stream cannot move a field silently.
 * A count xpsb_msaa_axis() refuses leaves both streams untouched and returns
 * -1: a frame must not be fired at a sample count the part will not tile.
 *
 * The TA half is EUR_CR_TE_AA (0x0204) bit 31 for two samples in x and bit 30
 * for two in y (sgx535defs.h:710-716, set in sgxkick_client.c:1067-1077), and
 * the MTE's copy of the positions.
 *
 * The raster half is the ISP's copy of the positions, EUR_CR_3D_AA_MODE
 * (0x042c) whose only field on this core is ENABLE
 * (sgx535defs.h:1238-1241 - the VALUE_2X and VALUE_4X encodings other cores
 * have do not exist here, and sgxrender_targets.c:988-991 falls back to the
 * plain enable mask exactly for that), the ISP's render box and the ZLS
 * extent. */
int xpsb_ta_set_msaa(uint32_t *p, unsigned n, unsigned samples);
int xpsb_ta_raster_set_msaa(uint32_t *p, unsigned n, int w, int h,
			    unsigned samples);

/* The largest render target the core will take, from EURASIA_RENDERSIZE_MAXX
 * and MAXY. sgxdefs.h:390-424 gives 8192 for SGX545, 4096 for the SGX543
 * family and 2048 for everything else, which is the arm this part takes;
 * SGXAddRenderTarget() refuses anything larger outright
 * (sgxrender_targets.c:701-708). The scene cookie's twelve-bit extent fields
 * would encode 4096, which is where the driver's old claim came from, but the
 * ISP will not render it. */
#define XPSB_RENDER_SIZE_MAX	2048u

/* Tell the render pass whether its background object loads the tile back or
 * clears it; goes with the RC_BG relocation. */
void xpsb_ta_raster_set_bg_load(uint32_t *p, unsigned n, int on);

/* The same question for depth: whether the pass loads the depth buffer back
 * or starts every tile at the background depth. Rewrites register 0x0480,
 * the ISP's Z load/store control - see the function's comment for the field
 * map and how the load half was found.
 *
 * The enable is two-level: a master enable per plane, and a FORCE bit that
 * applies it to every region whether or not the tiler marked its header.
 * Either alone does nothing, which is what hid the load from a bit sweep. */
#define XPSB_ZLS_LOADTILED	0x00000001u	/* Z/S in memory is tiled */
#define XPSB_ZLS_SLOADEN	0x00000002u	/* master stencil load */
#define XPSB_ZLS_ZLOADEN	0x00000004u	/* master depth load */
#define XPSB_ZLS_STORETILED	0x00000008u
#define XPSB_ZLS_ZSTOREEN	0x00000010u	/* master depth store */
#define XPSB_ZLS_FORCEZLOAD	0x00000020u	/* load every region */
#define XPSB_ZLS_FORCEZSTORE	0x00000040u	/* store every region */
#define XPSB_ZLS_SSTOREEN	0x00000080u	/* master stencil store */
#define XPSB_ZLS_LOAD_AND	0xffffffffu
#define XPSB_ZLS_LOAD_OR	(XPSB_ZLS_ZLOADEN | XPSB_ZLS_SLOADEN | \
				 XPSB_ZLS_FORCEZLOAD)
/* EUR_CR_ISP_BGOBJ bit 8: the background object's SPM mask plane, which a load
 * pass must not use or it resets the depth the ZLS loaded. Bit 9 (ENABLEBGTAG)
 * stays so the object still runs its colour load-back. */
#define XPSB_BGOBJ_MASK		0x00000100u
void xpsb_ta_raster_set_z_load(uint32_t *p, unsigned n, int on);
/* Off drops the depth and stencil store, for a frame whose depth nobody reads
 * again. */
#define XPSB_ZLS_STORE		(XPSB_ZLS_ZSTOREEN | XPSB_ZLS_FORCEZSTORE | \
				 XPSB_ZLS_SSTOREEN)
void xpsb_ta_raster_set_z_store(uint32_t *p, unsigned n, int on);

/* The values a frame begins from where nothing is loaded: the background
 * object's depth (EUR_CR_ISP_BGOBJDEPTH, 0x04b8, a float) and its stencil
 * (EUR_CR_ISP_BGOBJ 0x04bc bits [7:0]; bits 8 and 9 are left as the stream
 * carries them). */
void xpsb_ta_raster_set_bg(uint32_t *p, unsigned n, uint32_t depth,
			   unsigned stencil);
/* The depth the clearing records' vertices carry, as float bits: records
 * first..1 are the ones that clear, and the present blit's is left alone. */
void xpsb_rastgeom_set_z(uint32_t *b, unsigned first, uint32_t z);

/* The pixel extent the ISP iterates is SGX_S_TA_PIXEL_EXTENT (0x0248), which
 * the kernel programs from the scene cookie - it is not in this stream, so
 * there is nothing here to patch. It follows the width and height the submit
 * carries. */

/* Narrow the tiler and the ISP to a rectangle of tiles, first and last. Both
 * ends are inclusive tile indices - registers 0x040c and 0x0410 are
 * EUR_CR_ISP_RENDBOX1 and RENDBOX2 (sgx535defs.h:1180-1194), and the vendor
 * writes the last as ceil(x1 / 16) - 1 (sgxtransfer_utils.c:3259-3273). */
void xpsb_ta_raster_set_range(uint32_t *p, unsigned n, unsigned tx0,
			      unsigned ty0, unsigned tx1, unsigned ty1);
/* The last tile a dimension of dim pixels reaches, which is what RENDBOX2
 * takes. */
#define XPSB_LAST_TILE(dim)	((((unsigned)(dim) + 15u) / 16u) - 1u)
unsigned xpsb_gen_oom_stream(uint32_t *p);
unsigned xpsb_gen_raster_stream(uint32_t *p, int w, int h);

/* The 3D raster register list with the planar video route's ten coefficient
 * pairs appended; sgx_coeffs NULL leaves it as it was. */
unsigned xpsb_gen_ta_raster_stream_coeffs(uint32_t *p, int w, int h,
					  const uint32_t *sgx_coeffs);

/* The sixteen USSE programs of the captured frame, clear being the 21-bit
 * immediate of the clear-colour program. Returns the dword count written. */
unsigned xpsb_gen_usse(uint32_t *u, uint32_t clear);
void xpsb_usse_set_clear(uint32_t *u, uint32_t clear);
/* The byte of the pixel the pixel back end stores for a one-byte target */
void xpsb_usse_set_emit(uint32_t *u, unsigned srcsel);

/* Fragment slot, eight dwords. The composite form writes the shader's two
 * instructions and zeroes the rest of the slot; the default form restores the
 * captured single-instruction program. */
int xpsb_usse_composite(uint32_t *slot, int op,
			const struct xpsb_shader_flags *fl);
void xpsb_usse_default_frag(uint32_t *slot);

/* The precompiled YUV program for a FOURCC into the video slot. Returns the
 * dword count, 0 for a FOURCC xpsb_vidshader() has no program for. The words
 * are the blob's, verbatim. */
unsigned xpsb_usse_video(uint32_t *u, uint32_t fourcc);

/* Move the packed program's three PCKUNPCK reads to primary attribute pa.
 * Returns -1 for a FOURCC with no packed program, or a pa the field cannot
 * hold. */
int xpsb_usse_video_pa(uint32_t *u, uint32_t fourcc, unsigned pa);

/* The two heap blocks the packed video path adds: the USE task's temporary
 * register count and the eleven conversion floats. conv NULL clears both. */
void xpsb_heap_set_video(uint32_t *h, const float *conv);

/* Byte offset of the fragment USE program in the user draw's task control
 * word, bits [18:8] as offset / 16. Three relocations overwrite the whole
 * field, so this only keeps the placeholder and the relocation in step. */
void xpsb_heap_set_frag_use(uint32_t *h, uint32_t off);

/* The secondary PDS program that loads n constants into sa0 upwards, and the
 * data-segment size the binding must declare for it. n == 1 puts the constant
 * in the program itself; above that it is a DMA from const_addr. Returns the
 * program length in dwords, 0 for an n the emitter cannot build. */
unsigned xpsb_gen_sec_pds(uint32_t *out, const float *consts, unsigned n,
			  uint32_t const_addr, unsigned *dsize);

/* Point the pixel PDS binding at a secondary program of dsize dwords at heap
 * byte offset off, allocating nattr secondary attributes. All zero restores
 * the captured binding. */
void xpsb_heap_set_sec_pds(uint32_t *h, uint32_t off, unsigned dsize,
			   unsigned nattr);

/* Blend enable, the only part of blending that lives in the heap. */
void xpsb_heap_set_blend(uint32_t *h, int on);

/* The extent the pixel back end is allowed to write, heap dword 0x003: the
 * pixel-emit clip, XMAX in [11:0] and YMAX in [23:12], inclusive
 * (EURASIA_PIXELBE1S1_XMAX_SHIFT 0, _YMAX_SHIFT 12, sgxdefs.h:7159-7164). The
 * line stride is a separate word at 0x000 and always the surface's, so a frame
 * built for a sub-rectangle names the rectangle here and leaves the stride
 * alone - the vendor's own sub-rectangle render does exactly that
 * (sgx_render_flip_test.c:1771-1785 against :4410-4412). Read it before
 * narrowing it; put back what was read. */
#define XPSB_HEAP_EXTENT	0x003u
uint32_t xpsb_heap_extent(const uint32_t *h);
void xpsb_heap_set_extent(uint32_t *h, unsigned w, unsigned hgt);
/* Put the cull/front-face/shade-model group into the per-draw state block, or
 * take it back out. With on == 0 the block is left exactly as captured. */
void xpsb_heap_set_cull(uint32_t *h, uint32_t word, int on);

/* Vertex-record size in floats, and everything in the heap that has to agree
 * with a sampled-unit count: the vertex DMA dword count and byte stride, the
 * primary PDS program, and the two binding words that carry its data size and
 * the iterated varying count. */
unsigned xpsb_vtx_stride(unsigned ntex);
void xpsb_heap_set_ntex(uint32_t *h, unsigned ntex);

/* Coordinate sets one draw may carry. Two, which is what the captures
 * exercise: every frame that samples two units names sets 0 and 1, and both
 * a texissue of 2 and a useissue of 2 were measured delivering nothing at
 * all - ioquake3's lit surfaces rendered black either way round. A third
 * varying does not need a third set; it comes over as the packed colour,
 * which is how the captured two-unit frame carries its iterated colour while
 * both sets go to the two units. */
/* Three. The captured frame carries two because it binds two texture units,
 * and a third varying was expected to ride as the packed colour - but that is
 * eight bits a channel, so a float varying loses its value there. glmark2's
 * ideas logo is the case: ideas-logo.frag reads vertex_normal, vertex_position
 * and eye_direction, ten components across three sets, and with only two the
 * third never arrived, its lighting saturated and the logo and its cast shadow
 * rendered white instead of purple. The part addresses TC0..TC9. */
/* Coordinate sets the part iterates. */
#define XPSB_NCOORD_MAX	8
/* Set entries a program may hold: the coordinate sets and one more
 * carried on the V0 colour iterator, which is not a coordinate set and
 * rides in the record's colour quad rather than widening it. */
#define XPSB_NSET_MAX	(XPSB_NCOORD_MAX + 1)

/* What a draw hands the fragment stage. The record is position, colour, then
 * each coordinate set in order at its own width; a set may be sampled by a
 * texture unit, delivered to the program as floats, or both.
 *
 * The iterated colour always rides on the first issue, packed, which is the
 * shape every capture has. */
struct xpsb_attribs {
	unsigned nset;
	unsigned colour;	/* the program reads the packed colour */
	struct {
		uint8_t width;		/* floats in the record, 2..4      */
		uint8_t sampled;	/* texture units reading it        */
		/* Texture units reading it that the record does not carry a
		 * coordinate for - a program that computes its own coordinate
		 * and samples from a register. They take no float out of the
		 * set, so `sampled` stays zero and the set keeps its full
		 * width, but each still needs an issue of its own: SMP reads
		 * the unit's texture state out of the primary attributes the
		 * DOUTT wrote, so a unit with no issue samples state nothing
		 * set up and stalls the core. */
		uint8_t units;
		uint8_t iterated;	/* the program reads it as floats  */
		/* The program reads components of it past the coordinate, so
		 * a texture issue must not take a register out of the set. */
		uint8_t values;
		/* The iterator divides by the set's third float before it
		 * delivers the coordinate. A projected sample cannot be done
		 * in the shader - SMP reads its coordinate from the iterator
		 * and never from the register file - so the divide has to
		 * happen on the way in. */
		uint8_t projected;
		/* The third float is a volume's slice coordinate, not a
		 * divisor: the set goes to the unit as UVS
		 * (EURASIA_MTE_TEXDIM_UVS, sgxdefs.h:2064) rather than UVT. */
		uint8_t volume;
		/* Deliver the set to the USE as half floats. The record is
		 * unaffected - the MTE reads a coordinate set as F32 and has
		 * no format field for it, only the component count of group
		 * 14 - so this is the iterator's delivery format alone, and
		 * what it halves is the primary attribute space and the
		 * per-pixel iteration into it: four components arrive in two
		 * registers instead of four. The program then reads two
		 * components per register at byte offsets 0 and 2. */
		uint8_t f16;
		/* Carried by a colour iterator rather than a coordinate set:
		 * 1 for V0, 2 for V1. The group-14 rule reaches only the
		 * coordinate sets - a frame renders nothing once more than one
		 * set precedes the last and it is wider than a UV pair - and
		 * V0/V1 are not named there, so a set moved onto one is
		 * capacity that rule does not cost. Its floats then live in
		 * the record's colour quad rather than behind them. */
		uint8_t on_colour;
	} set[XPSB_NSET_MAX];
	/* Temporaries the fragment program needs. Only the pixel data-master
	 * word reads this - a task holding more temporaries holds fewer
	 * pixels - and zero means the caller does not know, which leaves the
	 * task size bounded by the attribute space alone. */
	unsigned ntemps;
	/* The program can discard. The vendor sets DOUTU1's punch-through
	 * field to phase 1 for exactly this - validate.c, beside the ISP pass
	 * type that already knows about it - and a punch-through object is
	 * shaded in two passes, so the task has to be told which it is. */
	unsigned uses_kill;
	/* No dummy texture issue: a program iterating a set that loads no
	 * secondary attributes stops the core with one (piglit
	 * vs-float-main-return, any move-only program reading a float
	 * varying), where the same list with a single constant renders. */
	unsigned no_dummy;
	/* The sampler unit whose texture state each texture issue carries,
	 * in issue order, when issue_unit_set; otherwise issue t is unit t.
	 * A program sampling only unit 1 has one issue, and it is unit 1's. */
	uint8_t issue_unit[XPSB_MAX_TEX];
	uint8_t issue_unit_set;
	/* The program is punch-through with visibility feedback: the list
	 * ends in the plane-coefficient iteration its PCOEFF reads, three
	 * primary attributes at xpsb_attrib_pt_base(). */
	unsigned pt_coeff;
	/* Which triangle corner a flat-shaded colour comes from, as 1 + the
	 * corner, or 0 to interpolate. It reaches the DOUTI FLATSHADE field of
	 * whichever issue carries the colour - the packed one, or the
	 * coordinate set it rides in under FIX_HW_BRN_25211 - because the
	 * MTE's own shade model only selects a base colour, and the routed
	 * form has none. */
	unsigned flatshade;
	/* 1 + the set carrying the vertex colour under the FIX_HW_BRN_25211
	 * routing, or 0 when the colour is on the base slot. SGX535 rev 1.2.1
	 * carries that erratum (hwdefs/sgxerrata.h:785) and the vendor's
	 * workaround takes the colour off EURASIA_MTE_BASE and onto a texture
	 * coordinate set (opengles1/fftnlgles.c:900-975). */
	unsigned colour_set;
	/* The sets flatshade reaches (bit per set), and the packed colour
	 * kept interpolated when it carries a varying that is not a colour */
	uint32_t flat_sets;
	unsigned colour_smooth;
};
/* Which base this program's frame uses: the captured slot while the issue
 * list fits in it, the free block above the video constants when it does not.
 * A pure function of the attribs, so the driver writing the unit state and
 * the builder laying the segment out agree without passing it around. */
unsigned xpsb_pri_pds_off(const struct xpsb_attribs *a);


/* Install an attribute configuration: the primary PDS program's issue list,
 * the primary-attribute register count, the vertex record stride and its DMA
 * descriptor, and the MTE words that tell the tiler the record's shape.
 * Returns 0, or -1 when the configuration does not fit. */
int xpsb_heap_set_attribs(uint32_t *h, const struct xpsb_attribs *a,
			  unsigned *pri_dwords);


/* Where each quantity lands in the primary attribute bank, in issue order:
 * the packed colour first, then each set's iterated floats and each sampled
 * unit's texel. Any of the out pointers may be NULL. set_base is XPSB_NSET_MAX
 * entries and tex_base is XPSB_MAX_TEX - one per texture issue, since several
 * units can sample one coordinate set. Bases past those are not reported. */
void xpsb_attrib_bases(const struct xpsb_attribs *a, unsigned *colour,
		       unsigned *set_base, unsigned *tex_base);

/* The first primary attribute of the plane-coefficient iteration a
 * pt_coeff configuration ends with. */
unsigned xpsb_attrib_pt_base(const struct xpsb_attribs *a);

/* Floats in the record an attribute configuration describes. */
unsigned xpsb_attrib_stride(const struct xpsb_attribs *a);
unsigned xpsb_attrib_set_base(const struct xpsb_attribs *a);
unsigned xpsb_attrib_tc_index(const struct xpsb_attribs *a,
			      unsigned set);

/* The DOUTI TEXPROJ code (EURASIA_PDS_DOUTI_TEXPROJ_*: 0 none, 1 RHW, 2 T,
 * 3 S) the given sampled unit's issue carries. */
unsigned xpsb_attrib_texproj(const struct xpsb_attribs *a, unsigned unit);

/* Which float of a set the TAG's projection divides the coordinate by, or -1
 * for a set it does not project. TEXPROJ_T divides by T, and the declared
 * dimension says which float that is - the third of a UVT set, the fourth of
 * a UVST one - so whoever fills the record must put the divisor there. */
int xpsb_attrib_proj_float(const struct xpsb_attribs *a, unsigned set);

/* Issues the primary program carries, and where each sampled unit's issue is.
 * Returns the number of sampled units; issue_of may be NULL. */
unsigned xpsb_attrib_issues(const struct xpsb_attribs *a, unsigned *nissue,
			    unsigned char *issue_of);

/* The sampler unit texture issue t carries, and the texture issue sampling
 * unit u, or -1 when no issue does. */
static inline unsigned xpsb_attrib_issue_unit(const struct xpsb_attribs *a,
					      unsigned t)
{
	return a && a->issue_unit_set && t < XPSB_MAX_TEX ? a->issue_unit[t] : t;
}

static inline int xpsb_attrib_unit_issue(const struct xpsb_attribs *a,
					 unsigned u, unsigned nissue)
{
	unsigned t;

	for (t = 0; t < nissue && t < XPSB_MAX_TEX; t++)
		if (xpsb_attrib_issue_unit(a, t) == u)
			return (int)t;
	return -1;
}

/* The vertex USE program's emit count, which follows the same record. */
void xpsb_usse_set_vtx_dwords(uint32_t *u, unsigned dwords);

/* A pass-through vertex program per record width, so each record's vertex
 * PDS copy can name the one that emits its own width: records of different
 * widths then share a frame. A slot each from XPSB_USSE_VTXCOPY_OFF. */
#define XPSB_USSE_VTXCOPY_OFF  XPSB_USSE_STATE_END
#define XPSB_USSE_VTXCOPY_SLOT 0x20
#define XPSB_USSE_VTXCOPY_MAX  48
#define XPSB_USSE_VTXCOPY_END  (XPSB_USSE_VTXCOPY_OFF + \
				XPSB_USSE_VTXCOPY_MAX * XPSB_USSE_VTXCOPY_SLOT)
unsigned xpsb_usse_vtx_copy(uint32_t *slot, unsigned dwords);
unsigned xpsb_usse_vtx_copy_off(unsigned dwords);

/* first_draw > 0 drops that many leading draw blocks and, with it, the same
 * number of clearing rastgeom records. Returns the record count, terminator
 * included, or 0 if first_draw leaves no user draw. The _n form also sizes the
 * user draw's vertex record; the plain one is its ntex == 1 case. */
unsigned xpsb_gen_draw_records_from(uint32_t *b, unsigned first_draw);
unsigned xpsb_gen_draw_records_n(uint32_t *b, unsigned first_draw,
				 unsigned ntex);
void xpsb_gen_rastgeom_from(uint32_t *b, int w, int h, unsigned first_draw);
unsigned xpsb_draw_cmd_off(unsigned first_draw);

/* Four vertices of XPSB_VTX_STRIDE floats and six indices. Returns the index
 * count; *nvtx, if given, receives the vertex count. */
unsigned xpsb_gen_quad(float *vtx, uint16_t *idx, const struct xpsb_quad *q,
		       unsigned *nvtx);
unsigned xpsb_gen_quad_n(float *vtx, uint16_t *idx, const struct xpsb_quad *q,
			 unsigned ntex, unsigned *nvtx);

/* Relocation emitters. Return the record count, or 0 for a configuration that
 * cannot be built. out must have room for XPSB_MAX_TA_RELOCS records. */
unsigned xpsb_gen_ta_relocs(struct xpsb_reloc *out,
			    const struct xpsb_reloc_cfg *c);
unsigned xpsb_gen_raster_relocs(struct xpsb_reloc *out,
				const struct xpsb_reloc_cfg *c);

/* Surface helpers. bpp returns 0 for a format the hardware has no code for;
 * check returns -1 unless stride == bpp * ALIGN(w,32). */
unsigned xpsb_format_bpp(uint32_t format);
/* The pixel back end pack mode a target format is stored with */
uint32_t xpsb_pbe_packmode(uint32_t fmt);
/* The row pitch a linear surface is read at, in bytes; see the definition. */
unsigned xpsb_linear_stride(uint32_t format, uint32_t width);
int xpsb_surface_check(const struct xpsb_surface_desc *s);
/* Twiddled-surface address arithmetic. The hardware reads a twiddled level as
 * Morton order over the low min(log2w,log2h) bits - Y in the even bit of each
 * pair, X in the odd - with the longer axis' remaining bits above. Levels are
 * packed contiguously, offset(n) = cpp * sum of w*h below n, with no alignment
 * between them. Both are gl-re/textures.md section 3.2 and 5.1. */
uint32_t xpsb_twiddle_index(uint32_t x, uint32_t y,
			    uint32_t log2w, uint32_t log2h);
uint32_t xpsb_twiddle_level_offset(uint32_t w, uint32_t h, uint32_t level);
/* Twiddle one level from a linear source. Returns -1 on a bad size. */
int xpsb_twiddle_level(void *dst, const void *src, uint32_t w, uint32_t h,
		       uint32_t src_stride, unsigned bpp);
int xpsb_untwiddle_level(void *dst, const void *src, uint32_t w, uint32_t h,
			 uint32_t dst_stride, unsigned bpp);

int xpsb_tex_state(uint32_t *w0, uint32_t *w1,
		   const struct xpsb_surface_desc *s);
int xpsb_tex_state_mode(uint32_t *w0, uint32_t *w1,
			const struct xpsb_surface_desc *s, int mode);
int xpsb_heap_set_dest(uint32_t *h, const struct xpsb_surface_desc *d);

extern const struct xpsb_draw_desc xpsb_draw_descs[4];

extern const struct xpsb_fb_desc xpsb_frame_bufs[XPSB_FRAME_NBUF];
extern const int xpsb_ta_list[XPSB_FRAME_NBUF];
extern const int xpsb_raster_list[XPSB_RAS_LIST_LEN];
extern const uint64_t xpsb_raster_vflags[XPSB_RAS_LIST_LEN];
extern const uint64_t xpsb_raster_vmask[XPSB_RAS_LIST_LEN];
extern const struct xpsb_reloc xpsb_ta_relocs[XPSB_NUM_TA_RELOCS];
extern const struct xpsb_reloc xpsb_raster_relocs[XPSB_NUM_RAS_RELOCS];

#endif /* _XPSB_FRAME_H_ */
