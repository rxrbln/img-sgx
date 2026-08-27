/* USE base register allocation.
 *
 * Thirteen registers, 3..15, each naming a 512 KiB window that shader code is
 * fetched through. A PDS program says "register 5, offset 0x120", not an
 * address - so nothing can run until a register covers the code.
 *
 * They are a global hardware resource and they are not in the submit
 * whitelist, deliberately: a client able to write them could point another
 * client's code fetch at its own memory. So the kernel owns them, which is
 * what psb_regman.c did, and userspace asks.
 *
 * Transcribed from use_grab() in tools/baremetal/sgxtri.c, which is
 * psb_regman.c:75-77 - the base is shifted right by seven and the data master
 * sits in bits 26:25.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _SGX_USE_H_
#define _SGX_USE_H_

#include "sgx_kick.h"

#define SGX_USE_REG_FIRST	3
#define SGX_USE_REG_NUM		13
#define SGX_USE_OFFSET_MASK	0x0007ffffu
#define SGX_USE_OFFSET_SIZE	(SGX_USE_OFFSET_MASK + 1u)

#define SGX_CR_USE_CODE_BASE(i)	(0x0a0cu + ((unsigned)(i) << 2))
#define SGX_CUC_BASE_DM_SHIFT		25
#define SGX_CUC_DM_PIXEL		1
#define SGX_CUC_BASE_ADDR_ALIGNSHIFT	7

struct sgx_use_regs {
	u32 base[SGX_USE_REG_NUM];
	u8 dm[SGX_USE_REG_NUM];
	u8 used[SGX_USE_REG_NUM];
};

/* Find a register that already covers this range with the same data master,
 * or claim a free one. Returns 0 and fills reg and offset, or -ENOSPC when
 * all thirteen are taken by ranges that do not fit. */
static inline int sgx_use_grab(struct sgx_use_regs *u, u32 base, u32 size,
			       unsigned int dm, u32 *reg, u32 *offset)
{
	int i, free_slot = -1;

	for (i = 0; i < SGX_USE_REG_NUM; i++) {
		if (!u->used[i]) {
			if (free_slot < 0)
				free_slot = i;
			continue;
		}
		if (u->dm[i] == dm && u->base[i] <= base &&
		    base - u->base[i] < SGX_USE_OFFSET_SIZE &&
		    size < SGX_USE_OFFSET_SIZE - (base - u->base[i])) {
			*reg = SGX_USE_REG_FIRST + i;
			*offset = base - u->base[i];
			return 0;
		}
	}
	if (free_slot < 0)
		return -28;			/* -ENOSPC */

	i = free_slot;
	u->base[i] = base & ~SGX_USE_OFFSET_MASK;
	/* A range that straddles the 512 KiB window cannot be covered by one
	 * register, and silently returning the wrong one would fetch the
	 * wrong code. Written as a subtraction because base + size is u32
	 * arithmetic: a size near 2^32 wrapped and passed both tests. */
	if (!(u->base[i] <= base &&
	      base - u->base[i] < SGX_USE_OFFSET_SIZE &&
	      size < SGX_USE_OFFSET_SIZE - (base - u->base[i])))
		return -22;			/* -EINVAL */
	u->used[i] = 1;
	u->dm[i] = (u8)dm;
	*reg = SGX_USE_REG_FIRST + i;
	*offset = base - u->base[i];
	return 0;
}

/* Write the claimed registers to the hardware. Done at submit, with the rest
 * of the per-file state, because another file's assignment may be in them. */
static inline void sgx_use_arm(const struct sgx_kick_env *e,
			       const struct sgx_use_regs *u)
{
	int i;

	for (i = 0; i < SGX_USE_REG_NUM; i++) {
		if (!u->used[i])
			continue;
		e->wr(e->priv, SGX_CR_USE_CODE_BASE(SGX_USE_REG_FIRST + i),
		      (u->base[i] >> SGX_CUC_BASE_ADDR_ALIGNSHIFT) |
		      ((u32)u->dm[i] << SGX_CUC_BASE_DM_SHIFT));
	}
}

#endif
