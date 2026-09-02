/* The SGX MMU: turning a binding into page table entries.
 *
 * VM_BIND used to record a binding in an rb-tree and stop there, which is
 * bookkeeping - the hardware knew nothing about it, so a submit would fire the
 * tiler at addresses that translate to nothing. This is the part that makes a
 * binding real.
 *
 * Two levels, 1024 entries each, 4 KiB pages, exactly as psb_mmu.c does it and
 * as tools/baremetal/sgxtri.c reimplements it - that implementation renders
 * frames on this hardware, so the encodings here are transcribed from it
 * rather than derived again.
 *
 * Invalid entries are zero. psb_mmu_alloc_pd() calls that trapping page
 * faults: a stray access lands in BIF_FAULT with an address, instead of
 * silently reading whatever page a non-zero invalid entry happened to name.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _SGX_MMU_H_
#define _SGX_MMU_H_

#include <linux/types.h>

#define SGX_MMU_PDES		1024
#define SGX_MMU_PTES		1024
#define SGX_PTE_SHIFT		12
#define SGX_PDE_SHIFT		22

#define SGX_PTE_VALID		0x0001u
#define SGX_PTE_WO		0x0002u
#define SGX_PTE_RO		0x0004u
#define SGX_PTE_CACHED		0x0008u

/* The BIF registers that point the hardware at a directory and flush it. */
#define SGX_CR_BIF_CTRL			0x0c00
/* sgx535defs.h:2714-2723. Both INVALDC and FLUSH are translation-cache
 * operations, not data ones: INVALDC drops the page-*directory* cache, FLUSH
 * the page-table-entry cache. PAUSE stops the BIF taking new requests, which
 * is what makes a drain of the outstanding ones terminate. */
#define SGX_CB_CTRL_PAUSE		(1u << 1)
#define SGX_CB_CTRL_INVALDC		(1u << 3)
#define SGX_CB_CTRL_FLUSH		(1u << 2)
#define SGX_CB_CTRL_CLEAR_FAULT		(1u << 4)
/* sgx535defs.h:3060 - reads the BIF has issued and not yet retired. */
#define SGX_CB_MEM_REQ_READS		0x000000ffu
#define SGX_CR_BIF_INT_STAT		0x0c04
#define SGX_CR_BIF_FAULT		0x0c08
#define SGX_CR_BIF_DIR_LIST_BASE0	0x0c84
#define SGX_CR_BIF_DIR_LIST_BASE1	0x0c38
#define SGX_CR_BIF_BANK0		0x0c78
#define SGX_CR_BIF_BANK1		0x0c7c

/* psb_mmu.c:909-923 - the requestor field is inverted: a *set* bit disables
 * that requestor's translation. Leaving it as the hardware comes up means the
 * SGX does not go through the MMU at all, which is a tiler that kicks and
 * never finishes. */

/* The three base registers the 3D and 2D data masters offset their requests
 * by, and the block reset. sgxtri's sgx_cold_init() programs all of them;
 * leaving BIF_3D_REQ_BASE at 0 makes the ISP fetch 0x30101000 as 0x00101000. */
#define SGX_CR_CLKGATECTL		0x0000
#define SGX_CLKGATE_ALL_ON		0x01111111u
#define SGX_CR_SOFT_RESET		0x0080
#define SGX_CS_RESET_BIF		(1u << 0)
#define SGX_CS_RESET_TWOD		(1u << 1)
#define SGX_CS_RESET_DPM		(1u << 2)
#define SGX_CS_RESET_TA			(1u << 3)
#define SGX_CS_RESET_USE		(1u << 4)
#define SGX_CS_RESET_ISP		(1u << 5)
#define SGX_CS_RESET_TSP		(1u << 6)
#define SGX_CR_PDS_EXEC_BASE		0x0ab8
#define SGX_CR_BIF_TWOD_REQ_BASE	0x0c88
#define SGX_CR_BIF_3D_REQ_BASE		0x0cac

/* psb_irq.c:238-239 - masking the line leaves the status registers working,
 * which is what lets the module poll them. */
#define SGX_CR_EVENT_HOST_ENABLE2	0x0110
#define SGX_CR_EVENT_HOST_CLEAR2	0x0114
#define SGX_CR_EVENT_STATUS2		0x0118
/* Named from the vendor header, sgx535defs.h. Read when a render times out:
 * CLKGATESTATUS says which block still has work, the rest what it waits on. */
#define SGX_CR_CLKGATESTATUS		0x0004
#define SGX_CR_CLKGATE_ISP		0x00000010u
#define SGX_CR_CLKGATE_TSP		0x00000100u
#define SGX_CR_CLKGATE_TA		0x00001000u
#define SGX_CR_CLKGATE_DPM		0x00010000u
#define SGX_CR_CLKGATE_USE		0x00100000u
#define SGX_CR_PDS_PC_BASE		0x0b2c
#define SGX_CR_BIF_MEM_REQ_STAT		0x0ca8
#define SGX_CR_BIF_BANK_STATUS		0x0cb4
#define SGX_CR_2D_BLIT_STATUS		0x0e04
#define SGX_CR_EVENT_STATUS		0x012c
#define SGX_CR_EVENT_HOST_ENABLE	0x0130
#define SGX_CR_EVENT_HOST_CLEAR		0x0134

#define SGX_MMU_ER_MASK			0x0001ff00u

/* One address space. Per file, because the address space is. */
struct sgx_mmu {
	u32 *pd;			/* the page directory page */
	unsigned long pd_phys;
	u32 *pt[SGX_MMU_PDES];		/* page tables, allocated on demand */
	bool verified;			/* the directory readback was logged */
};

/* psb_mmu.c:210-222. The type argument uses the PSB_MMU_*_MEMORY encoding,
 * which is deliberately not the same as the entry bits. */
static inline u32 sgx_mmu_pte(u32 pfn, int type)
{
	u32 mask = SGX_PTE_VALID;

	if (type & 0x1)
		mask |= SGX_PTE_CACHED;
	if (type & 0x2)
		mask |= SGX_PTE_RO;
	if (type & 0x4)
		mask |= SGX_PTE_WO;
	return (pfn << SGX_PTE_SHIFT) | mask;
}

static inline unsigned sgx_mmu_pde_of(u64 va)
{
	return (unsigned)(va >> SGX_PDE_SHIFT) & (SGX_MMU_PDES - 1);
}

static inline unsigned sgx_mmu_pte_of(u64 va)
{
	return (unsigned)(va >> SGX_PTE_SHIFT) & (SGX_MMU_PTES - 1);
}

#endif
