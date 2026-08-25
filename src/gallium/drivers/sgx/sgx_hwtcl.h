/* Hardware vertex transform: the USSE runs the vertex program instead of
 * Mesa's draw module.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */
#ifndef SGX_HWTCL_H
#define SGX_HWTCL_H

#include <stdint.h>

/* Where the vertex program and its uniforms live. Both are holes in the
 * captured heap and USSE templates that no relocation touches, which is why
 * they can be written after generation. Same values as
 * tools/baremetal/sgxtri.c, so a frame from either is the same frame. */
#define SGX_HWTCL_USSE_OFF	0x0280u
#define SGX_HWTCL_MAT_OFF	0x0480u
#define SGX_HWTCL_MAT_N		16u
#define SGX_HWTCL_MAT_AO	14u	/* just past the 14-dword record */
/* The primary attribute bank is 32 registers deep and the record occupies the
 * first fourteen, so this is every uniform dword a vertex program can have.
 * The stock driver's hardware path instead has a second PDS program put its
 * constants in the secondary bank, which would lift this - see
 * work/vertex-pds/README.md section 7. Not established on hardware here. */
/* How deep the primary attribute bank is, measured rather than assumed: a
 * vertex program whose uniforms end at pa29 renders correctly and one whose
 * uniforms end at pa33 does not, whatever heap dword 0xf1 - the field a
 * capture shows changing on the closed driver's hardware path - is set to.
 * The register field in the instruction encoding is seven bits, so the limit
 * is what the task is given, and nothing found so far raises it. */
#define SGX_HWTCL_PA_DEPTH	32u
#define SGX_HWTCL_MAX_UNI	(SGX_HWTCL_PA_DEPTH - SGX_HWTCL_MAT_AO)

/* The vertex record hardware TCL needs: position 4, colour 4, texcoord 3 and
 * the second unit's 3, which is where a normal would ride. */
#define SGX_HWTCL_STRIDE	14u

/* One DOUTD control word for d dwords landing at attribute offset ao. */
uint32_t sgx_hwtcl_dma_ctl(unsigned d, unsigned ao);

/* Install the vertex program and grow the vertex PDS program by the DOUTD
 * that loads the uniforms. heap_va is where the heap object is mapped on the
 * GPU. Returns 0, or -EINVAL if the PDS program is not the shape this patch
 * expects - which means the template changed and the offsets below are stale.
 */
int sgx_hwtcl_install(uint32_t *heap, uint32_t *use, uint64_t heap_va,
		      unsigned nuni);

/* This frame's transform, row major: row i dotted with (x, y, z, 1) is clip
 * component i, and row 3 the divisor. */
void sgx_hwtcl_set_matrix(uint32_t *heap, const float *m, unsigned n);

/* The vertex task's temporary-register count, bits [31:27] of the vertex PDS
 * program's DOUTU payload at heap dword 0xed - the vertex-side twin of the
 * fragment task's XPSB_HEAP_USE_TEMPS. It is zero in the captured frame
 * because the pass-through program uses no temporaries, and a compiled
 * program that writes r0 upwards then writes out of range.
 * work/tcl-capture/ sees the closed driver set the same field to 0xe0000000,
 * i.e. 28, on its hardware-transform path. */
#define SGX_HWTCL_VTX_TEMPS_DW	0xedu

/* Put a compiled vertex program where the retargeted USE records point. Two
 * dwords an instruction. Returns -ENOSPC if it would not fit the hole. */
int sgx_hwtcl_set_program(uint32_t *use, uint64_t use_size,
			  const uint64_t *code, unsigned ninsns);

/* How many temporaries the vertex task may use. */
int sgx_hwtcl_set_temps(uint32_t *heap, unsigned n);

/* How many uniform dwords the DOUTD carries, and where they come from. */
int sgx_hwtcl_set_uniforms(uint32_t *heap, uint64_t heap_va,
			   const float *v, unsigned ndwords);

/* The built-in transform-only program, for a caller that has none. */
void sgx_hwtcl_default_program(uint32_t *use);

#endif
