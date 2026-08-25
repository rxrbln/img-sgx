/* Hardware vertex transform - see sgx_hwtcl.h.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <string.h>

#include "sgx_hwtcl.h"
#include "xpsb_frame.h"

/* Heap dwords the vertex PDS program occupies. The captured program is
 * mul/movsa/doutu/halt; the DOUTD goes in front of the DOUTU, which pushes
 * both it and the HALT down one slot. */
#define VPDS_SRC_DW	0xeau
#define VPDS_CTL_DW	0xebu
#define VPDS_CODE_DW	0xf4u
#define VPDS_MUL	0x2f030343u
#define VPDS_MOVSA	0x030803e5u
#define PDS_DOUTD_2	0x07040223u	/* movs doutd, ds0[2], ds0[3], .. */

/* tools/baremetal/hwtcl-vp.s, assembled by tools/isa-usse/usse-as:
 *
 *   0: mov.skipinv.repeat7 o4, pa4        colour and texcoord through
 *   1..4:  X, Y, Z, W = m0i*x + m3i
 *   5..12: += m*y then m*z
 *  13: frcp.skipinv pa7, pa7
 *  14..16: o0..o2 = pa4..pa6 * pa7        the perspective divide
 *  17: mov.skipinv o3, c52                c52 is the hardwired 1.0
 *  18: emitvtx.end.freep #0, #0
 */
static const uint32_t hwtcl_vp[] = {
	0xA0800200u, 0x28A16001u,
	0xA0838011u, 0x00801006u,
	0xA0A48015u, 0x00801006u,
	0xA0C58019u, 0x00801006u,
	0xA0E6801Du, 0x00801006u,
	0xA083C084u, 0x00801006u,
	0xA0A4C085u, 0x00801006u,
	0xA0C5C086u, 0x00801006u,
	0xA0E6C087u, 0x00801006u,
	0xA0840104u, 0x00801006u,
	0xA0A50105u, 0x00801006u,
	0xA0C60106u, 0x00801006u,
	0xA0E70107u, 0x00801006u,
	0x80E00380u, 0x08801002u,
	0x900103B0u, 0x00811005u,
	0x902143B0u, 0x00811005u,
	0x904183B0u, 0x00811005u,
	0x60601A00u, 0x28831001u,
	0xA0200000u, 0xFB275000u,
};

/* BSIZE is four bits, so a transfer of more than sixteen dwords has to be
 * described as several lines. This is the divisor search the stock driver
 * runs at psb_dri.so:0x381c5: the largest burst below sixteen that divides
 * the transfer. */
uint32_t sgx_hwtcl_dma_ctl(unsigned d, unsigned ao)
{
	unsigned bs = d, i;

	if (d > 16) {
		for (i = 15; i > 1; i--)
			if (d % i == 0 && d / i <= 16)
				break;
		if (i <= 1)
			return 0;
		bs = i;
	}
	return 0x80000000u | ((bs - 1u) << 21) | (((d / bs) - 1u) << 4) |
	       (bs - 1u) | (ao << 8);
}

int sgx_hwtcl_install(uint32_t *heap, uint32_t *use, uint64_t heap_va,
		      unsigned nuni)
{
	uint32_t *code = heap + VPDS_CODE_DW;
	uint32_t ctl;

	if (!heap || !use || !nuni)
		return -EINVAL;
	if (SGX_HWTCL_MAT_AO + nuni > 32)
		return -EINVAL;
	ctl = sgx_hwtcl_dma_ctl(nuni, SGX_HWTCL_MAT_AO);
	if (!ctl)
		return -EINVAL;

	/* Refuse rather than patch blind: these offsets are into a captured
	 * template, and a template that changed shape would otherwise have
	 * three of its dwords quietly overwritten. */
	if (code[1] != VPDS_MUL || code[2] != VPDS_MOVSA ||
	    code[3] != XPSB_PDS_HALT)
		return -EINVAL;

	memcpy(use + SGX_HWTCL_USSE_OFF / 4, hwtcl_vp, sizeof hwtcl_vp);
	heap[VPDS_SRC_DW] = (uint32_t)(heap_va + SGX_HWTCL_MAT_OFF);
	heap[VPDS_CTL_DW] = ctl;
	code[4] = code[3];
	code[3] = code[2];
	code[2] = PDS_DOUTD_2;
	return 0;
}

void sgx_hwtcl_set_matrix(uint32_t *heap, const float *m, unsigned n)
{
	memcpy(heap + SGX_HWTCL_MAT_OFF / 4, m, n * sizeof *m);
}

void sgx_hwtcl_default_program(uint32_t *use)
{
	memcpy(use + SGX_HWTCL_USSE_OFF / 4, hwtcl_vp, sizeof hwtcl_vp);
}

int sgx_hwtcl_set_program(uint32_t *use, uint64_t use_size,
			  const uint64_t *code, unsigned ninsns)
{
	unsigned i;

	if (!use || !code || !ninsns)
		return -EINVAL;
	/* The hole runs to the end of the object; a program past it would
	 * overwrite whatever the frame keeps there. */
	if ((uint64_t)SGX_HWTCL_USSE_OFF + (uint64_t)ninsns * 8 > use_size)
		return -ENOSPC;
	for (i = 0; i < ninsns; i++) {
		use[SGX_HWTCL_USSE_OFF / 4 + i * 2] =
			(uint32_t)(code[i] & 0xffffffffu);
		use[SGX_HWTCL_USSE_OFF / 4 + i * 2 + 1] =
			(uint32_t)(code[i] >> 32);
	}
	return 0;
}

int sgx_hwtcl_set_uniforms(uint32_t *heap, uint64_t heap_va, const float *v,
			   unsigned ndwords)
{
	uint32_t ctl;

	if (!heap || !v || !ndwords)
		return -EINVAL;
	if (SGX_HWTCL_MAT_AO + ndwords > 32)
		return -EINVAL;
	ctl = sgx_hwtcl_dma_ctl(ndwords, SGX_HWTCL_MAT_AO);
	if (!ctl)
		return -EINVAL;
	memcpy(heap + SGX_HWTCL_MAT_OFF / 4, v, ndwords * sizeof *v);
	heap[VPDS_SRC_DW] = (uint32_t)(heap_va + SGX_HWTCL_MAT_OFF);
	heap[VPDS_CTL_DW] = ctl;
	return 0;
}

int sgx_hwtcl_set_temps(uint32_t *heap, unsigned n)
{
	if (!heap)
		return -EINVAL;
	if (n > 31)
		return -ENOSPC;
	heap[SGX_HWTCL_VTX_TEMPS_DW] =
		(heap[SGX_HWTCL_VTX_TEMPS_DW] & ~0xf8000000u) | (n << 27);
	return 0;
}
