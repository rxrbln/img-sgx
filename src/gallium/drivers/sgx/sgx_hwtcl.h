/* Hardware vertex transform: the USSE runs the vertex program instead of
 * Mesa's draw module.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */
#ifndef SGX_HWTCL_H
#define SGX_HWTCL_H

#include <stdint.h>

#include "usse_ir.h"

/* Where the vertex program and its uniforms live. Both are holes in the
 * captured heap and USSE templates that no relocation touches, which is why
 * they can be written after generation. Same values as
 * tools/baremetal/sgxtri.c, so a frame from either is the same frame. */
/* Above the captured USSE template (which ends near 0x2060) and above the
 * region a long fragment program uses, which ends at 0x8000. This sat at
 * 0x280, inside the template, where a program longer than sixteen
 * instructions overwrote the captured objects behind it. */
#define SGX_HWTCL_USSE_OFF	0x8000u
#define SGX_HWTCL_MAT_OFF	0x0480u
#define SGX_HWTCL_MAT_N		16u
#define SGX_HWTCL_MAT_AO	14u	/* just past the 14-dword record */
/* The viewport the epilogue reads, in the dwords the attributes leave free:
 * scale x, translate x, scale y, translate y, scale z, translate z. */
#define SGX_HWTCL_VP_AO		8u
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

/* The same at a chosen offset, for the per-record copies. */
int sgx_hwtcl_set_program_at(uint32_t *use, uint64_t use_size, unsigned off,
			     const uint64_t *code, unsigned ninsns);

/* How many temporaries the vertex task may use. */
int sgx_hwtcl_set_temps(uint32_t *heap, unsigned n);

/* Uniforms in the secondary attribute bank instead of the primary one, which
 * is what lifts the eighteen-dword ceiling the primary bank imposes.
 * SGX_VTX_SA turns it on. */
int sgx_hwtcl_sa_uniforms(void);

/* Uniforms materialised as LIMM immediates in the vertex program instead of
 * read from an attribute bank. The primary bank is 32 registers with the
 * vertex record in front of it, which caps a program at eighteen uniform
 * dwords, and the secondary bank is not reachable on this stage - an
 * immediate needs no register at all. The driver rewrites the program every
 * flush anyway, so the values are patched in rather than recompiled.
 * SGX_VTX_LIMM. */
int sgx_hwtcl_limm_uniforms(void);

/* Whether the part is to run the vertex program. Constant for a context. */
int sgx_hwtcl_wanted(void);

/* The largest vertex program the part is known to run: temporaries and
 * instructions. A program past either is refused at compile time and runs on
 * the draw module instead, because a vertex task that cannot run does not
 * fail - it stops the core, and the machine has to be power-cycled.
 * SGX_HWTCL_MAX_TEMPS and SGX_HWTCL_MAX_INSNS override them. */
unsigned sgx_hwtcl_max_temps(void);
unsigned sgx_hwtcl_max_insns(void);

/* Uniforms carried in the vertex record, one copy per vertex, at the dwords
 * just past the record's own fourteen - which is where the uniform DMA used to
 * put them, so the compiled program and the epilogue are unchanged.
 *
 * This is what gives a frame a matrix per object. A record's uniforms are
 * fixed for the whole record, so per-object values otherwise need a draw
 * record each, and a frame with two of those stalls on its third frame - see
 * driver/mesa/README.md. Per vertex, one record carries them all.
 *
 * The primary attribute bank is 32 registers and the record takes the first
 * fourteen, so this holds the same eighteen dwords the DMA did. SGX_VTX_INREC.
 */
int sgx_hwtcl_inrec_uniforms(void);
/* Coordinate sets the hardware path's record carries, and so its width.
 * SGX_VTX_NTEX overrides it: the built-in transform reads its viewport from
 * the uniforms rather than the record, so it runs on the narrow shape too. */
int sgx_hwtcl_ntex(void);

/* The record's width in dwords when it carries n uniform dwords. */
unsigned sgx_hwtcl_record_dwords(unsigned n);

/* Point the vertex fetch at a record of that width. */
int sgx_hwtcl_set_record(uint32_t *heap, unsigned dwords);
/* How many dwords the MTE emits per vertex, into group 10. */
int sgx_hwtcl_set_out_dwords(uint32_t *heap, unsigned dwords);

/* How many uniform dwords a program can carry in its code. */
#define SGX_HWTCL_MAX_UNI_LIMM	UIR_MAX_LIMM

/* Distinct uniform sets one frame may hold. A draw whose uniforms differ from
 * the open record's starts a new record, and each record's vertex program is
 * its own copy with its own values compiled in - which is what lets a frame
 * carry several, as a scene with a matrix per object does.
 *
 * Thirty-one is what the USSE object's layout allows, not a chosen number:
 * the copies start at SGX_HWTCL_USSE_OFF and are SGX_HWTCL_PROG_STRIDE apart,
 * and the per-record fragment programs start at 0x10000, so the last copy
 * that fits below them is the thirty-first. Going past it is a refused draw, and a
 * refused draw drops the whole frame. */
#define SGX_HWTCL_MAX_UNI_SETS	31u

/* Bytes between the per-record vertex program copies in the USSE object, and
 * where they start. The first copy is the program itself. */
/* Doubled from 0x400. That held 128 instructions and was what refused
 * glmark2's refract vertex program, which is 129 - so the scene ran its
 * transform in the draw module's interpreter and spent 5.6 seconds a frame at
 * 87% of a core, the same at 320x240 as at 1280x720. The copies run from
 * SGX_HWTCL_USSE_OFF and must stay below the per-record fragment programs at
 * SGX_USSE_GROUP_OFF, which moved up to make the room: 0x8000 + 31 * 0x800 is
 * 0x17800, under 0x20000. */
#define SGX_HWTCL_PROG_STRIDE	0x800u

/* Where the per-record vertex PDS program copies go. Each is the frame's own
 * program - twelve data dwords at heap +0x3a0 and its code - copied verbatim
 * so its vertex fetch stays intact, with only the DOUTU's execution address
 * moved to that record's program copy. */
/* The frame's own vertex PDS program: data segment and its dword count. */
#define SGX_HWTCL_VPDS_DATA_OFF	0x03a0u
/* Well above the captured heap, alongside the other per-record copy regions.
 * This sat at 0x600, which is where a fragment program's constant block sits
 * (SGX_FS_CONST_OFF) - a frame with hardware transform and a fragment shader
 * that has constants wrote both into the same bytes. Above every per-record
 * region; sgx_context.c checks that it still is. */
#define SGX_HWTCL_VPDS_COPY_OFF	0x6a0000u
/* Twenty, not sixteen: every PDS program in the heap template is followed by
 * a bare HALT four dwords past its code - heap 0xf4 is the vertex program and
 * 0xf8 the HALT behind it - and a copy that stops before it does not run. So
 * a copy is the twelve data dwords, the four code dwords and that HALT. */
#define SGX_HWTCL_VPDS_COPY_DW	20u
#define SGX_HWTCL_VPDS_COPY_STRIDE	(32u * 4u)

/* A copy per draw record rather than per uniform set. The vertex fetch's DMA
 * control and byte stride are data dwords 1 and 8 of this program, so a record
 * with its own copy names its own record width - which is what let the frame
 * stop ending every time a draw asked for a different one. Keyed by record
 * because a record needs both its width and, under hardware transform, its
 * uniform set's execution address, and those do not share a key. */
#define SGX_VPDS_REC_COPY_OFF	0x6b0000u
#define SGX_VPDS_REC_DMACTL_DW	1u
#define SGX_VPDS_REC_STRIDE_DW	8u

/* Copy the vertex PDS program for record `rec`, giving it `nfloat` floats of
 * record and, when `prog_slot` is not SGX_VPDS_NO_PROG, aiming its DOUTU at
 * that uniform set's program copy. Returns the record's word 5. */
#define SGX_VPDS_NO_PROG	((unsigned)-1)
uint32_t sgx_vpds_rec_copy(uint32_t *heap, uint64_t heap_va, uint64_t use_va,
			   unsigned rec, unsigned prog_slot, unsigned nfloat);

/* Copy the vertex PDS program for record `slot`, aiming its DOUTU at that
 * record's program copy, and return the draw-record word 5 that binds it. */
uint32_t sgx_hwtcl_vpds_copy(uint32_t *heap, uint64_t heap_va,
			     uint64_t use_va, unsigned slot);

/* Where record `slot`'s vertex program copy sits in the USSE object. */
unsigned sgx_hwtcl_prog_off(unsigned slot);

/* Patch the materialised uniforms of a program already written to the USSE. */
int sgx_hwtcl_patch_uniforms(uint32_t *use, unsigned off,
			     const struct uir_limm_ref *limm,
			     unsigned nlimm, const float *v, unsigned n);
int sgx_hwtcl_ta_record(void);

/* The parameter stream is a sequence of self-describing records and word 1's
 * constant says which kind: 0x0002a200 opens a draw block, 0x0001e100 is the
 * input-state record psb_ta_input_state (psb_dri.so 0x3b606) emits. Its only
 * caller is the tail of emit_input_const_state, the function that builds the
 * program which loads a vertex shader's constants - and that program ends in
 * a DOUTU, so it launches the shader itself rather than only feeding it. Two
 * dwords, ahead of every draw record. */
#define SGX_HWTCL_TA_PREFIX_DW	2u
#define SGX_HWTCL_INPUT_STATE	0x0001e100u

/* Where that program is built. The heap template writes nothing above dword
 * 0xfb, the fragment task's moved null program takes 0x400 and the uniforms
 * 0x480, so this block is free. Its data segment is twelve dwords - the size
 * has to be a multiple of four, psb_ta.c:287 - and ds0[k] is data dword k
 * while ds1[k] is data dword 8 + k, the split the capture's own block
 * resolves. */
#define SGX_HWTCL_SEC_PDS_OFF	0x0500u
#define SGX_HWTCL_SEC_PDS_DATA	12u

/* Build it: a DOUTD that loads n uniform dwords into the secondary bank at
 * attribute offset 0, then the DOUTU that launches the vertex program, taken
 * from the three words this frame's own vertex PDS program uses - heap dwords
 * 0xec, 0xed and 0xf1 - so it launches exactly what the draw record's program
 * would have. Writes the two-dword input-state record into rec[0..1]. */
int sgx_hwtcl_input_const_state(uint32_t *heap, uint64_t heap_va,
				uint32_t *use, uint64_t use_va,
				uint32_t *rec, const float *v, unsigned n);

/* A one-instruction `nop.end` for the input-state program's DOUTU to launch.
 * That program feeds the secondary bank; the vertex shader is launched by the
 * per-vertex program, so launching it here too runs the whole transform once
 * with no vertex fetched. Above the captured template, below the region a long
 * fragment program uses. */
#define SGX_HWTCL_NOP_OFF	0x3000u

/* How many uniform dwords the DOUTD carries, and where they come from. */
int sgx_hwtcl_set_uniforms(uint32_t *heap, uint64_t heap_va,
			   const float *v, unsigned ndwords);

/* The built-in transform-only program, for a caller that has none. */
void sgx_hwtcl_default_program(uint32_t *use);

#endif
