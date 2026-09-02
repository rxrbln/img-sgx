/* The MSVDX/VXD video decoder's register map.
 *
 * MSVDX is a second processor on the same die and the same PCI function as the
 * SGX: an MTX RISC core running downloadable firmware, a VEC entropy decoder
 * with its own local RAM, a VDMC/VDEB back end, a RENDEC command-expansion
 * block with two external buffers, and its own MMU using the same two-level
 * page tables the SGX does. The host does not drive the decode directly - it
 * posts messages to the firmware through a ring in the VEC's local RAM.
 *
 * Every offset and mask here is transcribed from the Poulsbo-era GPL kernel
 * driver, upstream/src/psb-kernel-source_4.42.0-0ubuntu2~1010um5/
 * psb-kernel-source/psb_msvdx.h - the driver that shipped against the very
 * msvdx_fw.bin this machine loads, so its numbers are for this revision and
 * not a later one. Where a name only exists in the Medfield-era drop
 * (upstream/openpvrsgx/drivers/gpu/drm/pvrsgx/1.7.862890/imgv/psb_msvdx.h) it
 * is marked as such, because that part is not this part.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _MSVDX_REG_H_
#define _MSVDX_REG_H_

/* The MMIO window, from psb_drv.h:108-109 of the same driver: BAR0 + 0x50000,
 * 32 KiB. gma500 maps BAR0 at PSB_VDC_OFFSET and the SGX at 0x40000; this is
 * the third window on the same bar. */
#define MSVDX_MMIO_OFFSET		0x50000
#define MSVDX_MMIO_SIZE			0x8000

/* MTX core (psb_msvdx.h:158-166). */
#define MSVDX_MTX_ENABLE			0x0000
#define MSVDX_MTX_KICKI				0x0088
#define MSVDX_MTX_REGISTER_READ_WRITE_DATA	0x00f8
#define MSVDX_MTX_REGISTER_READ_WRITE_REQUEST	0x00fc
#define MSVDX_MTX_RAM_ACCESS_DATA_TRANSFER	0x0104
#define MSVDX_MTX_RAM_ACCESS_CONTROL		0x0108
#define MSVDX_MTX_RAM_ACCESS_STATUS		0x010c
#define MSVDX_MTX_SOFT_RESET			0x0200

/* Core (psb_msvdx.h:168-175). */
#define MSVDX_CONTROL			0x0600
#define MSVDX_INTERRUPT_STATUS		0x0608
#define MSVDX_INTERRUPT_CLEAR		0x060c
#define MSVDX_HOST_INTERRUPT_ENABLE	0x0610
#define MSVDX_MAN_CLK_ENABLE		0x0620
#define MSVDX_MMU_CONTROL0		0x0680
#define MSVDX_MTX_RAM_BANK		0x06f0

/* RENDEC (psb_msvdx.h:177-189). */
#define MSVDX_RENDEC_CONTROL0		0x0868
#define MSVDX_RENDEC_CONTROL1		0x086c
#define MSVDX_RENDEC_BUFFER_SIZE	0x0870
#define MSVDX_RENDEC_BASE_ADDR0		0x0874
#define MSVDX_RENDEC_BASE_ADDR1		0x0878
#define MSVDX_RENDEC_READ_DATA		0x0898
#define MSVDX_RENDEC_CONTEXT0		0x0950
#define MSVDX_RENDEC_CONTEXT1		0x0954
#define MSVDX_RENDEC_CONTEXT2		0x0958
#define MSVDX_RENDEC_CONTEXT3		0x095c
#define MSVDX_RENDEC_CONTEXT4		0x0960
#define MSVDX_RENDEC_CONTEXT5		0x0964

/* The one MSVDX_CMDS offset established anywhere in this tree: the Medfield
 * driver pokes it to unblock the RENDEC after a stalled slice (imgv
 * psb_msvdx.h:323, used at imgv psb_msvdx.c:862-871). It places the CMDS
 * register block in the MMIO window at 0x1000; nothing else about that block
 * is established here - see the README. */
#define MSVDX_CMDS_END_SLICE_PICTURE	0x1404

/* Field masks (psb_msvdx.h:141-156, 220-278). */
#define MSVDX_MAN_CLK_CORE		0x00000001u
#define MSVDX_MAN_CLK_VDEB_PROCESS	0x00000002u
#define MSVDX_MAN_CLK_VDEB_ACCESS	0x00000004u
#define MSVDX_MAN_CLK_VDMC		0x00000008u
#define MSVDX_MAN_CLK_VEC_ENTDEC	0x00000010u
#define MSVDX_MAN_CLK_VEC_ITRANS	0x00000020u
#define MSVDX_MAN_CLK_MTX		0x00000040u

#define MSVDX_CLK_ENABLE_ALL		(MSVDX_MAN_CLK_CORE |		\
					 MSVDX_MAN_CLK_VDEB_PROCESS |	\
					 MSVDX_MAN_CLK_VDEB_ACCESS |	\
					 MSVDX_MAN_CLK_VDMC |		\
					 MSVDX_MAN_CLK_VEC_ENTDEC |	\
					 MSVDX_MAN_CLK_VEC_ITRANS |	\
					 MSVDX_MAN_CLK_MTX)
#define MSVDX_CLK_ENABLE_MINIMAL	(MSVDX_MAN_CLK_CORE | MSVDX_MAN_CLK_MTX)

#define MSVDX_CONTROL_SOFT_RESET		0x00000100u
#define MSVDX_CONTROL_FE_SOFT_RESET		0x00010000u
#define MSVDX_CONTROL_BE_SOFT_RESET		0x00100000u
#define MSVDX_CONTROL_VEC_MEMIF_SOFT_RESET	0x01000000u
#define MSVDX_CONTROL_VEC_RENDEC_DEC_SOFT_RESET	0x10000000u
#define MSVDX_SW_RESET_ALL		(MSVDX_CONTROL_SOFT_RESET |	      \
					 MSVDX_CONTROL_FE_SOFT_RESET |	      \
					 MSVDX_CONTROL_BE_SOFT_RESET |	      \
					 MSVDX_CONTROL_VEC_MEMIF_SOFT_RESET | \
					 MSVDX_CONTROL_VEC_RENDEC_DEC_SOFT_RESET)

#define MSVDX_INT_MMU_FAULT_MASK	0x00000f00u
#define MSVDX_INT_MTX_MASK		0x00004000u

#define MSVDX_MTX_RW_REQ_DREADY		0x80000000u
#define MSVDX_MTX_RW_REQ_RNW		0x00010000u

#define MSVDX_MTX_RAM_ACC_MCMID_SHIFT	20
#define MSVDX_MTX_RAM_ACC_MCMID_MASK	0x0ff00000u
#define MSVDX_MTX_RAM_ACC_ADDR_SHIFT	2
#define MSVDX_MTX_RAM_ACC_ADDR_MASK	0x000ffffcu
#define MSVDX_MTX_RAM_ACC_MCMAI		0x00000002u
#define MSVDX_MTX_RAM_ACC_MCMR		0x00000001u

#define MSVDX_MTX_ENABLE_BIT		0x00000001u
#define MSVDX_MTX_SOFT_RESET_BIT	0x00000001u

#define MSVDX_MTX_RAM_BANK_SIZE_SHIFT	16
#define MSVDX_MTX_RAM_BANK_SIZE_MASK	0x000f0000u

#define MSVDX_RENDEC_BUF_SIZE0_SHIFT	0
#define MSVDX_RENDEC_BUF_SIZE1_SHIFT	16
#define MSVDX_RENDEC_CTRL1_DECODE_START_SHIFT	0
#define MSVDX_RENDEC_CTRL1_BURST_SIZE_R_SHIFT	16
#define MSVDX_RENDEC_CTRL1_BURST_SIZE_W_SHIFT	18
#define MSVDX_RENDEC_CTRL1_EXTERNAL_MEMORY	0x01000000u
#define MSVDX_RENDEC_CTRL0_INITIALISE		0x00000001u

/* The RENDEC context seed the vendor driver writes to all six contexts
 * (psb_msvdxinit.c:560-565). Its field meanings are not established. */
#define MSVDX_RENDEC_CONTEXT_INIT	0x00101010u

/* MTX memory areas and the firmware's link addresses (psb_msvdx.h:103-108). */
#define MSVDX_MTX_CORE_CODE_MEM		0x10
#define MSVDX_MTX_CORE_DATA_MEM		0x18
#define MSVDX_MTX_CODE_BASE		0x80900000u
#define MSVDX_MTX_DATA_BASE		0x82880000u
#define MSVDX_MTX_PC_START		0x80900000u

/* MTX internal register selector; PC is (r0, u5) (psb_msvdx.h:110-111). */
#define MSVDX_MTX_INTERNAL_REG(r, u)	(((r) << 4) | (u))
#define MSVDX_MTX_PC			MSVDX_MTX_INTERNAL_REG(0, 5)

/* RENDEC buffer sizes as the Poulsbo driver sized them (psb_msvdx.h:113-114).
 * The BUFFER_SIZE register counts 4 KiB pages, so both must be page
 * multiples. */
#define MSVDX_RENDEC_A_SIZE		(2 * 1024 * 1024)
#define MSVDX_RENDEC_B_SIZE		(MSVDX_RENDEC_A_SIZE / 4)

/* Device-node flags the host seeds into the COMMS area before starting the
 * MTX; they differ by stepping (psb_msvdx.h:58-67, psb_msvdxinit.c:299-310). */
#define MSVDX_NODE_FLAG_MMU_NONOPT_INV		0x00000002u
#define MSVDX_NODE_FLAG_MMU_HW_INVALIDATION	0x00000020u
#define MSVDX_NODE_FLAG_BRN23154_BLOCK_ON_FE	0x00000200u
#define MSVDX_NODE_FLAGS_D0		(MSVDX_NODE_FLAG_MMU_NONOPT_INV |     \
					 MSVDX_NODE_FLAG_MMU_HW_INVALIDATION |\
					 MSVDX_NODE_FLAG_BRN23154_BLOCK_ON_FE)
#define MSVDX_NODE_FLAGS_D1		(MSVDX_NODE_FLAG_MMU_HW_INVALIDATION |\
					 MSVDX_NODE_FLAG_BRN23154_BLOCK_ON_FE)

/* PCI revision ids (psb_msvdx.h:70-71). */
#define MSVDX_POULSBO_D0		0x5
#define MSVDX_POULSBO_D1		0x6

#endif /* _MSVDX_REG_H_ */
