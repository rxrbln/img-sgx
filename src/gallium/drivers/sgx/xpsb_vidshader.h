/* Open replacement for Xpsb.so - the GPU YUV to RGB video shaders.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _XPSB_VIDSHADER_H_
#define _XPSB_VIDSHADER_H_

#include <stdint.h>

/* The "USSE static buffer" the closed module uploads once from .rodata 0xd0e0,
 * 440 bytes, of which the video path uses the three programs below. */
#define XPSB_USSE_BLOB_BYTES	0x1b8u
#define XPSB_USSE_BLOB_DWORDS	(XPSB_USSE_BLOB_BYTES / 4)

#define XPSB_USSE_OFF_COMPOSITE	0x000u	/* 17 x 16-byte composite programs */
#define XPSB_USSE_OFF_PACKED	0x110u	/* UYVY / YUY2, 14 instructions */
#define XPSB_USSE_OFF_NV12	0x180u	/* NV12, 3 instructions + nop pad */
#define XPSB_USSE_OFF_PLANAR	0x1a0u	/* YV12 / I420, 3 instructions */

#define XPSB_USSE_LEN_PACKED	0x70u
#define XPSB_USSE_LEN_NV12	0x20u
#define XPSB_USSE_LEN_PLANAR	0x18u

extern const uint32_t xpsb_usse_blob[XPSB_USSE_BLOB_DWORDS];

/* Returns the program for one of the five video FOURCCs, NULL otherwise; the
 * blob has no default case, so an unknown FOURCC has to be rejected here. */
const uint32_t *xpsb_vidshader(uint32_t fourcc, unsigned *n_dwords);

/* Byte offset of that program within the uploaded blob, or ~0u. */
uint32_t xpsb_vidshader_offset(uint32_t fourcc);

/* Packed route: conversionData[11] verbatim into the command buffer, then a
 * PDS DMA into secondary attributes sa0..sa10. */
#define XPSB_VIDSHADER_SA_PACKED	11u
#define XPSB_VIDSHADER_SA_PDS_MAX	14u
#define XPSB_PDS_DOUTD			0x07030223u
#define XPSB_PDS_DOUTA			0x07030226u
#define XPSB_PDS_HALT			0xaf000000u

struct xpsb_vidshader_sa_pds {
	uint32_t	prog[XPSB_VIDSHADER_SA_PDS_MAX];
	unsigned	n_prog;		/* dwords of prog[] to emit */
	unsigned	data_dwords;	/* pixel shader descriptor slot [5] */
	unsigned	n_attrs;	/* pixel shader descriptor slot [6] */
};

uint32_t xpsb_vidshader_sa_dma_ctrl(unsigned n);

unsigned xpsb_vidshader_emit_sa_consts(uint32_t *out,
				       const float *conversion_data,
				       unsigned n);

int xpsb_vidshader_emit_sa_pds(struct xpsb_vidshader_sa_pds *pds,
			       const float *conversion_data, unsigned n,
			       uint32_t const_addr);

/* Planar route: sgx_coeffs[9] as ten (register, value) pairs appended to the
 * 3D raster register list. */
#define XPSB_VIDSHADER_COEFF_PAIRS	10u
#define XPSB_VIDSHADER_COEFF_DWORDS	(2u * XPSB_VIDSHADER_COEFF_PAIRS)

extern const uint32_t xpsb_vidshader_coeff_regs[XPSB_VIDSHADER_COEFF_PAIRS];

unsigned xpsb_vidshader_emit_coeff_regs(uint32_t *out,
					const uint32_t *sgx_coeffs);

#endif /* _XPSB_VIDSHADER_H_ */
