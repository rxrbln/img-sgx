/* Open replacement for Xpsb.so - the GPU YUV to RGB video shaders.
 *
 * The closed module does not generate USSE code for the video path: XpsbInit
 * uploads one fixed 440-byte image from .rodata into a buffer object and
 * psbBlitYUV selects one of three programs inside it by FOURCC. The image is
 * reproduced here verbatim, together with the two unrelated routes by which
 * the conversion coefficients reach the hardware.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "xpsb_vidshader.h"
#include "xpsb_yuv.h"

/* Extracted from upstream/blobs/Xpsb.so, ELF32 i386: .rodata has VMA 0xcd80 at
 * file offset 0xcd80 (objdump -h), so the image XpsbInit passes to XpsbBOData
 * as (.rodata + 0xd0e0, 0x1b8) is file bytes 0xd0e0 .. 0xd297.
 *
 * The two words of each instruction are stored low word first; the tool in
 * tools/isa-usse takes them as hi<<32 | lo.
 *
 * 0x000 .. 0x10f  17 x 16-byte composite programs, indexed by
 *                 XpsbCompositeShader through the .rodata table at 0xd740.
 *                 Not part of the video path; carried because the whole image
 *                 is uploaded as one buffer.
 *
 * 0x110  packed YUV (UYVY / YUY2), 14 instructions, disassembled clean by
 *        tools/isa-usse/usse-dis -x:
 *
 *   0: 0x400015BCA0400002  unpckf32o8 r2, pa0.0, pa2.0, nearest
 *   1: 0x400015BCA0214002  unpckf32o8 r1, pa0.1, pa2.1, nearest
 *   2: 0x400011BCA0028002  unpckf32u8 r0, pa0.2, pa2.2, nearest
 *   3: 0x0002100070001A09  fmad r0, r0, c52, sa9
 *   4: 0x380B0E00F0600003  efo.nosched r3= i0, i0 = m0, i1 = m1,
 *                            a0=src0+src1 a1=src2+src0,
 *                            m0=src0*src1, m1=src0*src2, r0, sa0, sa3
 *   5: 0x38220E00F0604084  efo.nosched r3= a0, i0 = a0, i1 = a1,
 *                            a0=i0+m0, a1=i1+m1,
 *                            m0=src0*src1, m1=src0*src2, r1, sa1, sa4
 *   6: 0x38220E00F0608105  efo.nosched r3= a0, i0 = a0, i1 = a1,
 *                            a0=i0+m0, a1=i1+m1,
 *                            m0=src0*src1, m1=src0*src2, r2, sa2, sa5
 *   7: 0x381B0E00F0800306  efo.nosched r4= i1, i0 = m0, i1 = m1,
 *                            a0=src0+src1 a1=src2+src0,
 *                            m0=src0*src1, m1=src0*src2, r0, sa6, sa6
 *   8: 0x00011000F0A04380  fmad r5, r1, sa7, i0
 *   9: 0x00001000C0A08405  fmad r5, r2, sa8, r5
 *  10: 0x40801C1100040183  pcku8f32.skipinv.scale o0.bytemask0100, r3.0, r3.0
 *  11: 0x40801C0900040204  pcku8f32.skipinv.scale o0.bytemask0010, r4.0, r4.0
 *  12: 0x40841C0500040285  pcku8f32.skipinv.end.scale o0.bytemask0001, r5.0, r5.0
 *  13: 0xF800014000000000  nop
 *
 *        The texture unit delivers one packed texel in pa0/pa2 with byte 2 =
 *        Y, byte 1 = Cb, byte 0 = Cr. 0..2 unpack them, signed (b - 128) for
 *        chroma and unsigned for luma; 3 biases luma by sa9; 4..9 are a row
 *        major 3x3 matrix-vector product with the matrix in sa0..sa8; 10..12
 *        pack R,G,B into bytes 2,1,0 of o0 and leave alpha alone. That is
 *        conversionData[0..9] exactly. sa10 (videoGamma) is loaded and unused.
 *        c52 is a hardware constant register whose value is NOT DETERMINED
 *        from the binary; the DDX arithmetic only works out if it is 1.0f.
 *
 * 0x180  NV12 and 0x1a0 YV12 / I420, three instructions each. usse-dis
 *        classifies all six words as opcode 0x17 = FIRH and has no printer for
 *        that opcode, so it prints them as raw words; its trailing FIRH
 *        annotation is a C comment, rewritten as (FIRH) to nest here:
 *
 *   0: 0xB8A04841A0000081  .word 0xB8A04841, 0xA0000081 (FIRH)   NV12
 *   1: 0xB8904849A0000081  .word 0xB8904849, 0xA0000081 (FIRH)
 *   2: 0xB8844851A0000081  .word 0xB8844851, 0xA0000081 (FIRH)
 *   3: 0xF800014000000000  nop
 *
 *   0: 0xB8A04841A0000101  .word 0xB8A04841, 0xA0000101 (FIRH)   YV12/I420
 *   1: 0xB8904849A0000101  .word 0xB8904849, 0xA0000101 (FIRH)
 *   2: 0xB8844851A0000101  .word 0xB8844851, 0xA0000101 (FIRH)
 *
 *        No decode is invented here. What the standard field layout gives is
 *        that all three write o0, the third carries .end (which is why the
 *        YV12 program needs no trailing nop), and w1[6:3] takes the values
 *        8, 9, 10 - one per output channel, matching the three coefficient
 *        groups psb_pack_coeffs builds. The FIRH tap layout and the binding to
 *        the coefficient registers of the planar route below are NOT
 *        DETERMINED; USSE_ISA.txt documents only the opcode and repeat fields.
 */
const uint32_t xpsb_usse_blob[XPSB_USSE_BLOB_DWORDS] = {
	/* 0x000: composite programs */
	0xa0000000, 0x28851001, 0x00000000, 0xf8000140,
	0xa01f8000, 0x50851439, 0x00000000, 0xf8000140,
	0xa01f8000, 0x50851431, 0x00000000, 0xf8000140,
	0x00000000, 0xfca40001, 0x00000000, 0xf8000140,
	0xd0000000, 0x81860801, 0x00000000, 0xf8000140,
	0xd0000000, 0x80868005, 0x00000000, 0xf8000140,
	0xd0000000, 0x81868a1d, 0x00000000, 0xf8000140,
	0xd0000000, 0x81a68905, 0x00000000, 0xf8000140,
	0xd0000000, 0x80a60101, 0x00000000, 0xf8000140,
	0xd0000000, 0x80860219, 0x00000000, 0xf8000140,
	0xd0000000, 0x81a60901, 0x00000000, 0xf8000140,
	0xd0000000, 0x8086821d, 0x00000000, 0xf8000140,
	0xd0000000, 0x80a6831d, 0x00000000, 0xf8000140,
	0xd0000000, 0x81a60b19, 0x00000000, 0xf8000140,
	0xd0000000, 0x81a68b1d, 0x00000000, 0xf8000140,
	0xd0000000, 0x81868805, 0x00000000, 0xf8000140,
	0xd0000000, 0x80868945, 0x00000000, 0xf8000140,
	/* 0x110: packed YUV, UYVY / YUY2 */
	0xa0400002, 0x400015bc, 0xa0214002, 0x400015bc,
	0xa0028002, 0x400011bc, 0x70001a09, 0x00021000,
	0xf0600003, 0x380b0e00, 0xf0604084, 0x38220e00,
	0xf0608105, 0x38220e00, 0xf0800306, 0x381b0e00,
	0xf0a04380, 0x00011000, 0xc0a08405, 0x00001000,
	0x00040183, 0x40801c11, 0x00040204, 0x40801c09,
	0x00040285, 0x40841c05, 0x00000000, 0xf8000140,
	/* 0x180: NV12 */
	0xa0000081, 0xb8a04841, 0xa0000081, 0xb8904849,
	0xa0000081, 0xb8844851, 0x00000000, 0xf8000140,
	/* 0x1a0: YV12 / I420 */
	0xa0000101, 0xb8a04841, 0xa0000101, 0xb8904849,
	0xa0000101, 0xb8844851,
};

uint32_t xpsb_vidshader_offset(uint32_t fourcc)
{
	switch (fourcc) {
	case XPSB_FOURCC_UYVY:
	case XPSB_FOURCC_YUY2:
		return XPSB_USSE_OFF_PACKED;
	case XPSB_FOURCC_NV12:
		return XPSB_USSE_OFF_NV12;
	case XPSB_FOURCC_YV12:
	case XPSB_FOURCC_I420:
		return XPSB_USSE_OFF_PLANAR;
	default:
		return ~0u;
	}
}

const uint32_t *xpsb_vidshader(uint32_t fourcc, unsigned *n_dwords)
{
	uint32_t off = xpsb_vidshader_offset(fourcc);
	unsigned len;

	if (off == ~0u)
		return NULL;

	if (off == XPSB_USSE_OFF_PACKED)
		len = XPSB_USSE_LEN_PACKED;
	else if (off == XPSB_USSE_OFF_NV12)
		len = XPSB_USSE_LEN_NV12;
	else
		len = XPSB_USSE_LEN_PLANAR;

	if (n_dwords)
		*n_dwords = len / 4;
	return &xpsb_usse_blob[off / 4];
}

/* Attribute DMA descriptor: bits 7:0 dwords - 1, bits 24:21 burst - 1, bit 31
 * last chunk. The n > 16 chunking path of the closed module is never reached
 * by the video path (n is 11 or 0) and is not reproduced. */
uint32_t xpsb_vidshader_sa_dma_ctrl(unsigned n)
{
	if (n < 2 || n > 16)
		return 0;
	return 0x80000000u | ((n - 1) << 21) | (n - 1);
}

unsigned xpsb_vidshader_emit_sa_consts(uint32_t *out,
				       const float *conversion_data,
				       unsigned n)
{
	if (!out || !conversion_data)
		return 0;
	memcpy(out, conversion_data, n * sizeof(float));
	return n;
}

/* const_addr is the GPU address of the constant block emitted above; in a live
 * command buffer that dword is a relocation the kernel patches. */
int xpsb_vidshader_emit_sa_pds(struct xpsb_vidshader_sa_pds *pds,
			       const float *conversion_data, unsigned n,
			       uint32_t const_addr)
{
	if (!pds || n > 16)
		return -1;

	memset(pds, 0, sizeof(*pds));

	if (n == 0) {
		pds->prog[8] = XPSB_PDS_HALT;
		pds->n_prog = 9;
		pds->data_dwords = 8;
		pds->n_attrs = 1;
		return 0;
	}

	if (n == 1) {
		if (!conversion_data)
			return -1;
		memcpy(&pds->prog[0], conversion_data, sizeof(float));
		pds->prog[8] = XPSB_PDS_DOUTA;
		pds->prog[9] = XPSB_PDS_HALT;
		pds->n_prog = 10;
		pds->data_dwords = 8;
		pds->n_attrs = 1;
		return 0;
	}

	pds->prog[0] = const_addr;
	pds->prog[1] = xpsb_vidshader_sa_dma_ctrl(n);
	pds->prog[12] = XPSB_PDS_DOUTD;
	pds->prog[13] = XPSB_PDS_HALT;
	pds->n_prog = 14;
	pds->data_dwords = 12;
	pds->n_attrs = n;
	return 0;
}

/* The nine sgx_coeffs words go to hardware filter coefficient registers, one
 * group of three per output channel; the B group is not contiguous with R and
 * G. Symbolic names for these registers are NOT DETERMINED - they are absent
 * from the GPL psb_reg.h and would need Imagination's SGX535 sgxdefs.h. The
 * leading 0x0a9c = 3 is written unconditionally; group count, tap count and
 * filter enable are all consistent with it and nothing distinguishes them. */
const uint32_t xpsb_vidshader_coeff_regs[XPSB_VIDSHADER_COEFF_PAIRS] = {
	0x0a9c,
	0x0a84, 0x0a88, 0x0a8c,		/* R */
	0x0a90, 0x0a94, 0x0a98,		/* G */
	0x0b20, 0x0b24, 0x0b28,		/* B */
};

unsigned xpsb_vidshader_emit_coeff_regs(uint32_t *out,
					const uint32_t *sgx_coeffs)
{
	unsigned i;

	if (!out || !sgx_coeffs)
		return 0;

	out[0] = xpsb_vidshader_coeff_regs[0];
	out[1] = 3;
	for (i = 0; i < 9; i++) {
		out[2 + 2 * i] = xpsb_vidshader_coeff_regs[1 + i];
		out[3 + 2 * i] = sgx_coeffs[i];
	}
	return XPSB_VIDSHADER_COEFF_DWORDS;
}
