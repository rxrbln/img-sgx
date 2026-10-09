/* Bringing the SGX up.
 *
 * Nothing in this driver did this. A submit programmed the DPM and kicked the
 * tiler on a core whose clock gating, USE control, parameter-memory limits and
 * allocation mode had never been written - so the tiler was kicked and did not
 * finish, which is exactly what that looks like.
 *
 * Transcribed from xpsb_set_vopt() and xpsb_sgx_initialize() in
 * tools/xpsb-open/xpsb_hw.c, from Xpsb_set_vopt at 0x4af0 and
 * Xpsb_sgx_initialize at 0x3820.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _SGX_INIT_H_
#define _SGX_INIT_H_

#include "sgx_kick.h"

/* Named as sgx535defs.h has them */
#define SGX_I_CORE_REVISION	0x0014
#define SGX_I_CACHE_CTRL	0x0804
#define SGX_I_USE_CTRL		0x0a00
#define SGX_I_EVENT_PDS_ENABLE	0x0a58
#define SGX_I_DMS_CTRL		0x0a74
#define SGX_I_DMS_AGE		0x0a78
#define SGX_I_USE_G0		0x0a7c
#define SGX_I_USE_G1		0x0a80
#define SGX_I_USE_TMPREG	0x0aac
#define SGX_I_PDS		0x0abc
#define SGX_I_PDS_DOUT_TIMEOUT_DISABLE	0x40
#define SGX_I_DPM_STATE_CONTEXT_ID	0x0630
#define SGX_I_BIF_MEM_ARB_CONFIG	0x0ca0
#define SGX_I_PDS_CACHE_HOST_ENABLE	0x013c

#define SGX_VOPT_N		42
#define SGX_VOPT_DMS_CTRL	8
#define SGX_VOPT_CLKGATE	38

/* The core revision selects a set of errata workarounds. The key is
 * 100 + minor*10 + maintenance and the enables cascade, so a lower revision
 * turns on everything a higher one does. SGX535 rev 1.2.1 gives 121, which
 * enables nothing - but the table is here because the driver should not
 * silently assume the part it is on. */
static inline void sgx_set_vopt(const struct sgx_kick_env *e, u8 *vopt)
{
	u32 rev = e->rd(e->priv, SGX_I_CORE_REVISION);
	u32 key = 100u + ((rev >> 8) & 0xff) * 10u + (rev & 0xff);
	int from, i;

	memset(vopt, 0, SGX_VOPT_N);
	switch (key) {
	case 107: from = 2;  break;
	case 108: from = 1;  break;
	case 109: from = 0;  break;
	case 111:
	case 113: from = 13; break;
	default:  from = -1; break;
	}
	if (from >= 0)
		for (i = from; i < SGX_VOPT_N; i++)
			vopt[i] = 1;
	if (key == 111 || key == 113)
		vopt[31] = 1;
}

/* Xpsb_sgx_initialize at 0x3820. Returns the USE control word the kick
 * sequences need, which is why it is a return value rather than a side
 * effect - sgx_kick.h takes it as an argument. */
/* The USE temporary store: 384 registers as sgxinit.c's default, or the
 * 512 its USETmpRegCount apphint allows; attributes start above it */
static unsigned int sgx_hw_temp_regs = 384;
/* An override of the DMS control word, 0 for sgxinit.c's own */
static unsigned int sgx_hw_dms_ctrl;

static inline u32 sgx_hw_init(const struct sgx_kick_env *e, const u8 *vopt)
{
	u32 use_ctrl = 0xffff;

	sgx_wrb(e, SGX_I_BIF_MEM_ARB_CONFIG, 0xc07c);
	e->wr(e->priv, SGX_I_PDS_CACHE_HOST_ENABLE, 0);
	e->wr(e->priv, SGX_I_USE_G0, 0);
	sgx_wrb(e, SGX_I_USE_G1, 0);
	e->wr(e->priv, SGX_I_DMS_CTRL, sgx_hw_dms_ctrl ? sgx_hw_dms_ctrl :
	      vopt[SGX_VOPT_DMS_CTRL] ? 0x5021900u : 0x5188200u);
	sgx_wrb(e, SGX_I_DMS_AGE, 0);
	/* 384 temporaries, attributes from chunk 12 as sgxinit.c places
	 * them; a DOUT that times out leaves its registers unwritten and the
	 * task runs on stale data, so the timeout is off as sgxinit.c has it */
	/* granularity 16: 24 blocks at init 8, all 32 at init 0 */
	e->wr(e->priv, SGX_I_USE_TMPREG,
	      sgx_hw_temp_regs >= 512 ? 0x04 : 0x44);
	e->wr(e->priv, SGX_I_PDS, (sgx_hw_temp_regs >= 512 ? 0x10 : 0x0c) |
	      SGX_I_PDS_DOUT_TIMEOUT_DISABLE);
	if (vopt[SGX_VOPT_CLKGATE])
		use_ctrl = 0x100ffff;
	sgx_wrb(e, SGX_I_CACHE_CTRL, use_ctrl);
	sgx_wrb(e, SGX_I_USE_CTRL, 0x7c000);
	e->wr(e->priv, SGX_I_DPM_STATE_CONTEXT_ID, 0);
	e->wr(e->priv, SGX_I_EVENT_PDS_ENABLE, 0);
	return use_ctrl;
}

#endif
