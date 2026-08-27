/* Hardware vertex transform - see sgx_hwtcl.h.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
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
int sgx_hwtcl_inrec_uniforms(void)
{
	const char *e = getenv("SGX_VTX_INREC");

	return e && *e && *e != '0';
}

int sgx_hwtcl_ntex(void)
{
	const char *e = getenv("SGX_VTX_NTEX");
	unsigned v = e && *e ? (unsigned)strtoul(e, NULL, 0) : 2u;

	return (v >= 1u && v <= XPSB_NTEX_MAX) ? (int)v : 2;
}

unsigned sgx_hwtcl_record_dwords(unsigned n)
{
	unsigned base = xpsb_vtx_stride((unsigned)sgx_hwtcl_ntex());

	if (!sgx_hwtcl_inrec_uniforms())
		return base;
	if (n > SGX_HWTCL_MAX_UNI)
		n = SGX_HWTCL_MAX_UNI;
	return base + n;
}

/* The vertex fetch's DMA control counts dwords and the fetch program
 * multiplies the index by the stride in bytes; both come from the record's
 * width, which is why they are written together. Past sixteen dwords the DMA
 * takes more than one line, the same split sgx_hwtcl_dma_ctl() does. */
int sgx_hwtcl_set_record(uint32_t *heap, unsigned dwords)
{
	uint32_t ctl;

	if (!heap || dwords < SGX_HWTCL_STRIDE ||
	    dwords > SGX_HWTCL_PA_DEPTH)
		return -EINVAL;
	ctl = sgx_hwtcl_dma_ctl(dwords, 0);
	if (!ctl)
		return -EINVAL;
	heap[XPSB_VTXDMA_DW] = ctl;
	heap[XPSB_VTXSTRIDE_DW] = dwords * 4u;
	return 0;
}

/* On by default. sgx_pipe_settle_hwtcl() decides per program pair whether the
 * part can actually run the transform, so this only says the driver may try.
 * SGX_HWTCL=0 turns it off outright. */
int sgx_hwtcl_wanted(void)
{
	const char *e = getenv("SGX_HWTCL");

	return !(e && *e == '0');
}

/* On by default, and hardware TCL needs it: without a copy of the program per
 * uniform set, a caller that changes its uniforms inside a frame drops the
 * whole context back to the draw module mid-frame, which is what left every X
 * client window black. */
int sgx_hwtcl_limm_uniforms(void)
{
	const char *e = getenv("SGX_VTX_LIMM");

	return !(e && *e == '0');
}

/* LIMM splits its 32 bits across word0[20:0], word1[8:4] and word1[17:12] -
 * usse_isa.c's encoder - so patching one is three fields, not a store. */
unsigned sgx_hwtcl_prog_off(unsigned slot)
{
	return SGX_HWTCL_USSE_OFF + slot * SGX_HWTCL_PROG_STRIDE;
}

/* The DOUTU's first word is dep | (2 << 4) | ((exe >> 4) << 8) | low, and the
 * kernel writes the execution address into bits [18:8] through the relocation
 * whose mask is 0x0007ff00. Recomputing that one field is all a copy needs. */
uint32_t sgx_hwtcl_vpds_copy(uint32_t *heap, uint64_t heap_va, uint64_t use_va,
			     unsigned slot)
{
	uint32_t off = SGX_HWTCL_VPDS_COPY_OFF +
		       slot * SGX_HWTCL_VPDS_COPY_STRIDE;
	uint32_t *dst = heap + off / 4;
	uint64_t exe = use_va + sgx_hwtcl_prog_off(slot);

	memcpy(dst, heap + SGX_HWTCL_VPDS_DATA_OFF / 4,
	       SGX_HWTCL_VPDS_COPY_DW * 4);
	/* ds0[4] is the DOUTU's first word: data dword 4 of the copy. */
	dst[4] = (dst[4] & ~0x0007ff00u) |
		 (uint32_t)(((exe >> 4) << 8) & 0x0007ff00u);
	return (uint32_t)(((heap_va + off) >> 4) & 0x0fffffffu);
}

int sgx_hwtcl_patch_uniforms(uint32_t *use, unsigned off,
			     const struct uir_limm_ref *limm,
			     unsigned nlimm, const float *v, unsigned n)
{
	unsigned k;

	if (!use || (nlimm && !limm))
		return -EINVAL;
	if (getenv("SGX_DEBUG")) {
		unsigned q, miss = 0, hi = 0;

		for (q = 0; q < nlimm; q++) {
			if (limm[q].dword >= n)
				miss++;
			if (limm[q].dword > hi)
				hi = limm[q].dword;
		}
		fprintf(stderr, "sgx: limm: %u refs, %u supplied dwords, "
			"highest ref %u, %u patched as zero\n", nlimm, n, hi,
			miss);
	}
	for (k = 0; k < nlimm; k++) {
		uint32_t *w = use + off / 4 + limm[k].insn * 2;
		uint32_t bits = 0;

		if (limm[k].dword < n)
			memcpy(&bits, &v[limm[k].dword], 4);
		w[0] = (w[0] & ~0x001fffffu) | (bits & 0x001fffffu);
		w[1] = (w[1] & ~0x0003f1f0u) |
		       (((bits >> 21) & 0x1fu) << 4) |
		       (((bits >> 26) & 0x3fu) << 12);
	}
	return 0;
}

int sgx_hwtcl_sa_uniforms(void)
{
	const char *e = getenv("SGX_VTX_SA");

	return e && *e && *e != '0';
}

/* Whether the parameter stream carries the input-state record at all. */
int sgx_hwtcl_ta_record(void)
{
	return sgx_hwtcl_sa_uniforms() || getenv("SGX_TA_HALT") != NULL;
}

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
	if (nuni > SGX_HWTCL_MAX_UNI)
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
	/* No uniform DMA when the values do not come from memory: with them
	 * compiled into the program there is nothing to fetch, and issuing a
	 * transfer whose source was never written hangs the task. The code
	 * then stays four dwords, which is what the per-record copies expect.
	 */
	if (sgx_hwtcl_sa_uniforms() || sgx_hwtcl_limm_uniforms() ||
	    sgx_hwtcl_inrec_uniforms())
		return 0;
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
	return sgx_hwtcl_set_program_at(use, use_size, SGX_HWTCL_USSE_OFF,
					code, ninsns);
}

int sgx_hwtcl_set_program_at(uint32_t *use, uint64_t use_size, unsigned off,
			     const uint64_t *code, unsigned ninsns)
{
	unsigned i;

	if (!use || !code || !ninsns)
		return -EINVAL;
	/* The hole runs to the end of the object; a program past it would
	 * overwrite whatever the frame keeps there. */
	if ((uint64_t)off + (uint64_t)ninsns * 8 > use_size)
		return -ENOSPC;
	if (ninsns * 8 > SGX_HWTCL_PROG_STRIDE)
		return -ENOSPC;		/* it would run into the next copy */
	for (i = 0; i < ninsns; i++) {
		use[off / 4 + i * 2] = (uint32_t)(code[i] & 0xffffffffu);
		use[off / 4 + i * 2 + 1] = (uint32_t)(code[i] >> 32);
	}
	return 0;
}

int sgx_hwtcl_set_uniforms(uint32_t *heap, uint64_t heap_va, const float *v,
			   unsigned ndwords)
{
	uint32_t ctl;

	if (!heap || !v || !ndwords)
		return -EINVAL;
	if (ndwords > SGX_HWTCL_MAX_UNI)
		return -EINVAL;
	/* SGX_VTX_UNI_PAD widens the transfer without changing the shader,
	 * which is what tells a two-line DMA apart from the bank's depth: a
	 * mat4 reads pa14..29 either way, and eighteen dwords is two lines and
	 * still ends inside the bank at pa31. */
	{
		const char *e = getenv("SGX_VTX_UNI_PAD");
		unsigned pad = e && *e ? (unsigned)strtoul(e, NULL, 0) : 0;

		if (pad && ndwords + pad <= SGX_HWTCL_MAX_UNI) {
			memset(heap + SGX_HWTCL_MAT_OFF / 4 + ndwords, 0,
			       pad * 4);
			ndwords += pad;
		}
	}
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

/* The vertex PDS program's DOUTU words, which its code names as ds0[4],
 * ds0[5] and ds1[1] against a data segment starting at heap +0x3a0. */
#define VPDS_DOUTU0_DW	0xecu
#define VPDS_DOUTU1_DW	0xedu
#define VPDS_DOUTU2_DW	0xf1u

#define PDS_DOUTD_0	0x07030223u	/* movs doutd, ds0[0], ds0[1], .. */
#define PDS_DOUTU_2	0x07042345u	/* movs doutu, ds0[2], ds0[3], ds1[2] */

int sgx_hwtcl_input_const_state(uint32_t *heap, uint64_t heap_va,
				uint32_t *rec, const float *v, unsigned n)
{
	uint32_t *prog = heap + SGX_HWTCL_SEC_PDS_OFF / 4;
	uint32_t ctl;

	if (!heap || !rec || !v || !n)
		return -EINVAL;
	if (n > 16)
		return -ENOSPC;		/* one burst; the split is not built */
	/* SGX_TA_PA_UNI aims this program's DMA at the primary bank, where the
	 * frame's own uniform DOUTD puts them and where the shader is still
	 * compiled to read them. If the picture comes out right, the program
	 * runs and its DMA lands in pa - which would mean this route cannot
	 * reach the secondary bank at all. */
	ctl = sgx_hwtcl_dma_ctl(n, getenv("SGX_TA_PA_UNI") ?
				   SGX_HWTCL_MAT_AO : 0u);
	if (!ctl)
		return -EINVAL;

	/* The control: emit the record but bind a program that does nothing,
	 * with the uniforms left where they work. If the frame still renders,
	 * the record, the stream prefix and the relocation shift are all
	 * sound and only the program is at fault. */
	if (getenv("SGX_TA_HALT")) {
		memset(prog, 0, (SGX_HWTCL_SEC_PDS_DATA + 4) * 4);
		prog[SGX_HWTCL_SEC_PDS_DATA] = XPSB_PDS_HALT;
		rec[0] = 0x40000000u |
			 (uint32_t)(((heap_va + SGX_HWTCL_SEC_PDS_OFF) >> 4) &
				    0x0fffffffu);
		rec[1] = ((SGX_HWTCL_SEC_PDS_DATA << 24) & 0xfc000000u) |
			 SGX_HWTCL_INPUT_STATE | 1u;
		return 0;
	}

	memcpy(heap + SGX_HWTCL_MAT_OFF / 4, v, n * sizeof *v);
	memset(prog, 0, (SGX_HWTCL_SEC_PDS_DATA + 4) * 4);
	prog[0] = (uint32_t)(heap_va + SGX_HWTCL_MAT_OFF);
	prog[1] = ctl;
	prog[2] = heap[VPDS_DOUTU0_DW];
	/* The capture's word here is 0x04000000 - bit 26 set, above the
	 * temporary count at [31:27] - on the path whose shader reads the
	 * secondary bank, and zero on the path whose shader does not. */
	prog[3] = heap[VPDS_DOUTU1_DW] | 0x04000000u;
	prog[10] = heap[VPDS_DOUTU2_DW];
	prog[SGX_HWTCL_SEC_PDS_DATA + 0] = PDS_DOUTD_0;
	prog[SGX_HWTCL_SEC_PDS_DATA + 1] = PDS_DOUTU_2;
	prog[SGX_HWTCL_SEC_PDS_DATA + 2] = XPSB_PDS_HALT;

	/* Only one program may launch the shader. This one does, through its
	 * DOUTU, so the draw record's program must stop after fetching the
	 * record rather than launching it a second time. */
	if (getenv("SGX_VTX_ONE_LAUNCH"))
		heap[0xf4u + 2u] = XPSB_PDS_HALT;

	rec[0] = 0x40000000u |
		 (uint32_t)(((heap_va + SGX_HWTCL_SEC_PDS_OFF) >> 4) &
			    0x0fffffffu);
	rec[1] = ((SGX_HWTCL_SEC_PDS_DATA << 24) & 0xfc000000u) |
		 SGX_HWTCL_INPUT_STATE | (((3u * 4u + 15u) >> 4) & 0xffu);
	return 0;
}
