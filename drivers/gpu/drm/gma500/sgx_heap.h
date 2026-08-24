/* Binding the parameter heap to the DPM's clients.
 *
 * A scene fire assumes the DPM already knows where the parameter heap is and
 * how much of it it may use. Nothing in this driver told it - so the first
 * real submit would have fired a tiler with no parameter memory. This is that
 * step, transcribed from xpsb_ta_mem_load() in tools/xpsb-open/xpsb_hw.c,
 * which comes from Xpsb_ta_mem_load at 0x3df0.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _SGX_HEAP_H_
#define _SGX_HEAP_H_

#include "sgx_kick.h"
#include "sgx_cookie.h"

#define SGX_H_DPM_HOSTD_BASE	0x0608
#define SGX_H_DPM_HOSTA_BASE	0x0610
#define SGX_H_DPM_TA_BASE	0x0618
#define SGX_H_DPM_TA_LOCAL_A	0x0620
#define SGX_H_DPM_TA_LOCAL_B	0x0624
#define SGX_H_DPM_TA_LOCAL_C	0x0628
#define SGX_H_DPM_TA_GLOBAL	0x0638
#define SGX_H_DPM_TA_TAIL_2	0x0648
#define SGX_H_DPM_RASTER_TAIL	0x064c
#define SGX_H_DPM_HOSTD_TAIL	0x0650
#define SGX_H_DPM_HOSTA_TAIL	0x0654
#define SGX_H_DPM_RASTER_GLOBAL	0x0660
#define SGX_H_DPM_TA_TAIL	0x0668
#define SGX_H_DPM_RASTER_BASE	0x0600
#define SGX_H_DPM_LOAD_RASTER	0x0680
#define SGX_H_DPM_LOAD_TA	0x0684
#define SGX_H_DPM_LOAD_HOSTA	0x0688
#define SGX_H_DPM_LOAD_HOSTD	0x0690
#define SGX_H_DPM_LOAD_KICK	0x06a8

#define SGX_H_EVENT_STATUS2	0x0118
#define SGX_H_EVENT_HOST_CLEAR2	0x0114
#define SGX_H_EV_TA_LOAD	0x00400000u

#define SGX_H_MEM_FLAG_TA		(1u << 0)
#define SGX_H_MEM_FLAG_RASTER		(1u << 1)
#define SGX_H_MEM_FLAG_HOSTA		(1u << 2)
#define SGX_H_MEM_FLAG_HOSTD		(1u << 3)
#define SGX_H_MEM_FLAG_INIT		(1u << 4)
#define SGX_H_MEM_FLAG_NEW_PT_OFFSET	(1u << 5)

/* sgx_ta_mem_info() lives in sgx_cookie.h - it is pure arithmetic and is
 * swept there against every page count. */

/* Xpsb_ta_mem_load at 0x3df0. pt_offset is the GPU address of the DPM's page
 * table, param_offset that of the parameter heap; the low 28 bits are what the
 * DPM works in, which is why the mask is here and not in the caller. */
static inline int sgx_ta_mem_load(const struct sgx_kick_env *e,
				  unsigned int pt_offset,
				  unsigned int param_offset,
				  unsigned int flags, unsigned int *cookie)
{
	unsigned int kick = 0, span, tail;
	int ret;

	if (flags & (SGX_H_MEM_FLAG_INIT | SGX_H_MEM_FLAG_NEW_PT_OFFSET))
		cookie[0] = pt_offset;

	if (flags & SGX_H_MEM_FLAG_INIT) {
		unsigned int a = param_offset & 0x0fffffffu;

		cookie[1] = a;
		cookie[10] = a >> 12;
		cookie[11] = cookie[2] + (a >> 12) - 1u;
		cookie[12] = cookie[11] - 1u;
	}

	span = (cookie[11] << 16) | cookie[10];
	tail = cookie[12] << 16;

	if (flags & SGX_H_MEM_FLAG_TA) {
		kick |= 1;
		e->wr(e->priv, SGX_H_DPM_TA_BASE, cookie[0]);
		e->wr(e->priv, SGX_H_DPM_TA_BASE + 4, span);
		e->wr(e->priv, SGX_H_DPM_TA_TAIL_2, tail);
		e->wr(e->priv, SGX_H_DPM_TA_GLOBAL,
		      (cookie[8] | cookie[7]) & 0xffff);
		e->wr(e->priv, SGX_H_DPM_TA_LOCAL_A, cookie[4] & 0xffff);
		e->wr(e->priv, SGX_H_DPM_TA_LOCAL_B, cookie[5] & 0xffff);
		e->wr(e->priv, SGX_H_DPM_TA_LOCAL_C, cookie[3] & 0xffff);
		e->wr(e->priv, SGX_H_DPM_TA_TAIL, cookie[6] & 0xffff);
		e->wr(e->priv, SGX_H_DPM_LOAD_TA, 1);
	}
	if (flags & SGX_H_MEM_FLAG_RASTER) {
		kick |= 2;
		e->wr(e->priv, SGX_H_DPM_RASTER_BASE, cookie[0]);
		e->wr(e->priv, SGX_H_DPM_RASTER_BASE + 4, span);
		e->wr(e->priv, SGX_H_DPM_RASTER_TAIL, tail);
		e->wr(e->priv, SGX_H_DPM_RASTER_GLOBAL,
		      (cookie[8] | cookie[7]) & 0xffff);
		e->wr(e->priv, SGX_H_DPM_LOAD_RASTER, 1);
	}
	if (flags & SGX_H_MEM_FLAG_HOSTA) {
		kick |= 4;
		e->wr(e->priv, SGX_H_DPM_HOSTA_BASE, cookie[0]);
		e->wr(e->priv, SGX_H_DPM_HOSTA_BASE + 4, span);
		e->wr(e->priv, SGX_H_DPM_HOSTA_TAIL, tail);
		e->wr(e->priv, SGX_H_DPM_LOAD_HOSTA, 1);
	}
	if (flags & SGX_H_MEM_FLAG_HOSTD) {
		kick |= 4;	/* the binary reuses bit 2 here */
		e->wr(e->priv, SGX_H_DPM_HOSTD_BASE, cookie[0]);
		e->wr(e->priv, SGX_H_DPM_HOSTD_BASE + 4, span);
		e->wr(e->priv, SGX_H_DPM_HOSTD_TAIL, tail);
		e->wr(e->priv, SGX_H_DPM_LOAD_HOSTD, 1);
	}

	ret = sgx_kick_wait_clear(e, 0, 0, 0, SGX_H_EVENT_STATUS2, kick, kick,
				  SGX_H_EVENT_HOST_CLEAR2, kick);
	if (ret || !(flags & SGX_H_MEM_FLAG_INIT))
		return ret;

	return sgx_kick_wait_clear(e, 1, SGX_H_DPM_LOAD_KICK, 1,
				   SGX_K_EVENT_STATUS, SGX_H_EV_TA_LOAD,
				   SGX_H_EV_TA_LOAD, SGX_K_EVENT_HOST_CLEAR,
				   SGX_H_EV_TA_LOAD);
}

#endif
