/* The driver-side context: what a Gallium pipe_context holds and does, in
 * plain structs.
 *
 * This is the layer that has been missing between the reverse engineering and
 * a Mesa driver. sgx_state.c translates one piece of state at a time; this
 * decides what a draw and a flush actually do with the results - which objects
 * a frame needs, in which address window, and what reaches the kernel.
 *
 * No Mesa tree is required. The fields mirror Gallium's names so wiring a real
 * pipe_context to it is assignment rather than translation, and the whole thing
 * is testable on the host today, which a real pipe_context would not be.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SGX_CONTEXT_H_
#define _SGX_CONTEXT_H_

#include <stdint.h>
#include <stdio.h>

#include "sgx_state.h"
#include "sgx_shader.h"
#include "sgx_sampler.h"
#include "sgx_winsys.h"
#include "sgx_hwtcl.h"
#include "xpsb_frame.h"

/* The objects a frame needs, one per address window. The SGX reaches these
 * through different requestors with different base registers, so which window
 * an object lives in is a property of what it is, not an allocator choice. */
enum sgx_ctx_bo {
	SGX_CTX_BO_PARAM,	/* the parameter heap the DPM fills */
	SGX_CTX_BO_HEAP,	/* state, PDS programs and USSE code */
	SGX_CTX_BO_TARGET,	/* the render target */
	SGX_CTX_BO_RASTGEOM,	/* raster geometry */
	SGX_CTX_BO_USSE,	/* shader code, its own requestor window */
	SGX_CTX_BO_VTX,		/* draw records, vertices and indices */
	SGX_CTX_BO_DEPTH,	/* depth and stencil */
	SGX_CTX_BO_TEX,		/* texture data */
	SGX_CTX_BO_TEX2,	/* the second unit, which hardware TCL's record needs */
	SGX_CTX_BO_COUNT
};

/* No colour buffer bound. Not zero: zero is SGX_FMT_A8, and testing the
 * format for truth made an eight-bit target - the X server's glyph mask -
 * indistinguishable from an unset one, so the frame programmed 8888 over it
 * and wrote four bytes a pixel into a one-byte surface. */
#define SGX_CBUF_FMT_NONE	(~0u)

struct sgx_framebuffer {
	uint32_t width, height;
	uint32_t cbuf_format;
	/* The target stores no alpha (XRGB, R, RG): GL reads its destination
	 * alpha as one, whatever the blend left in the padding. */
	int cbuf_no_alpha;
	/* A one-byte target: the channel it stores, 0 alpha, 1 red (the
	 * end-of-tile emit's source select) */
	unsigned byte_sel;
	/* A half-float target stored as two F16 planes plane_size bytes
	 * apart, rendered a plane per pass; 0 for an ordinary target. */
	unsigned planes;
	uint32_t plane_size;
	/* Where the colour level (and face) starts in its object, so a mip
	 * level other than the first is rendered into in place. */
	uint32_t target_off;
	int has_zsbuf;
	/* Samples a pixel: 1, or 4 for the part's 2x2 mode. Zero is read as
	 * one, so a caller that does not know about multisampling gets what
	 * it always got. */
	uint32_t samples;
};

/* The DPM parameter heap, not the scene. sgx_ta_mem_info() holds back
 * 0x600 pages whatever is asked for and refuses anything at or below 0x61f, so
 * a heap only becomes useful at 0x640 pages. The three byte figures are the
 * same generous starting points sgxtri uses; they are not derived from a
 * display-list encoding this project has. */
#define SGX_DPM_RESERVE_PAGES		0x600u
#define SGX_DPM_TAIL_PAGES		0x40u
#define SGX_DPM_MIN_WORK_PAGES		(SGX_DPM_TAIL_PAGES + 1u)
#define SGX_DPM_BYTES_PER_MTILE		4096u
#define SGX_DPM_BYTES_PER_PRIM		256u
#define SGX_DPM_PRIM_MTILE_SPREAD	4u
/* The floor a context starts at, before the render target's own budget is
 * worked out. */
#define SGX_DPM_DEFAULT_MAX_PRIMS	4096u
/* The parameter heap the kernel maps, mirrored from SGX_PARAM_BYTES in
 * psb_sgx_render.c. Userspace does not choose it - it is fixed so that the
 * hardware's one heap load per boot serves every client - but the driver has
 * to know how big it is to know how many primitives a frame may bin. Keep the
 * two in step. */
#define SGX_PARAM_HEAP_PAGES		0x4000u	/* 64 MiB */
/* The task's temporary count is five bits, so this is the largest it can
 * describe - see sgx_temp_field(). */
#define SGX_TEMP_FIELD_MAX		96u
/* Temporaries kept back from a program so a blend appended to it has somewhere
 * to stage: sgx_blend_build() takes at most three, and the closing move is
 * redirected into a fourth. */
#define SGX_BLEND_TEMP_HEADROOM		8u
/* Registers in the secondary attribute bank. Measured: a shader whose only
 * variable is how many constants it reads is steady at 32 and unreliable at
 * 36 - see scratchpad note and the `manyconst` feature test. */
/* Registers the USE divides between the tasks it runs at once. Derived, not
 * measured: the captured split of 24 serves a task of seventeen registers and
 * not one of thirty-nine, which puts the pool between 408 and 936; 512 is the
 * power of two in that range. */
#define SGX_USE_REG_POOL	512u

#define SGX_SA_MAX			128u
/* Registers a sampler's state block takes in the sa bank. Must match
 * SMP_SLOT in the backend (tools/usse-cc/backend/usse_cg.c). */
#define SGX_SMP_SLOT			SGX_SMP_SLOT_REGS
/* The heap is mapped four times the estimate the kernel hands the DPM, as
 * sgxtri's dpm_param_cap() does: the tiler overruns the estimate, and without
 * mapped memory behind it that overrun is an MMU fault with no out-of-memory
 * event to explain it. The DPM packs page indices in 16 bits, which is what
 * bounds the cap. */
#define SGX_DPM_CAP_MULTIPLIER		4u
/* Every context maps at least this much parameter heap, whatever its render
 * target needs. The DPM's heap load is a handshake the hardware takes once per
 * boot, so the first client to submit fixes the budget for every client after
 * it - and a heap sized from a 128x128 target then starved a 640x480 one.
 * Sizing them all alike is what makes that single load serve everybody. */
#define SGX_DPM_MIN_CAP_PAGES		0x4000u	/* 64 MiB */
#define SGX_DPM_MAX_PAGE_INDEX		0x10000u

/* Room for all four streams at the offsets the captured frame used. */
#define SGX_CMD_BYTES			(XPSB_RAS_CMD_OFF + 4096u)

/* What a draw needs from the caller's vertex state. The hardware's vertex
 * record is a fixed 11 floats - position, colour, one coordinate set - so an
 * element is described by where its floats are and how many there are. */
/* Position, a colour as four single-component elements and eight sets */
#define SGX_MAX_VERTEX_ELEMENTS	16
/* Draw records per frame. Each is a primitive block and the tiler allocates
 * parameter memory per block, so these are groups of draws that share their
 * state rather than one per draw. */
/* Where the record array starts and how far it may grow. The ceiling is not
 * the hardware's - that is the room the records take in the vertex buffer,
 * checked when they are emitted - it is a bound on runaway growth. */
#define SGX_DRAWS_INITIAL	64
#define SGX_MAX_DRAWS		6144
#define SGX_VTX_FLOATS		11
/* With the vertex program on the USSE the record grows to fourteen: the
 * program names pa14 upwards for its uniforms, so everything below has to be
 * the record, and two sampled units are what produce that stride. */
#define SGX_VTX_FLOATS_HWTCL	14

struct sgx_vertex_element {
	unsigned src_offset;	/* bytes into the vertex */
	unsigned vb_index;
	unsigned ncomp;		/* float components, 1 to 4 */
	unsigned stride;	/* bytes between vertices */
	unsigned slot;		/* first hardware float: 0 pos, 4 colour, 8 uv */
	/* The source's fourth float is 1/w, the draw module's post-viewport
	 * leftover. It goes into the record's fourth position float verbatim:
	 * that float is the RHW plane every iteration is corrected by, which
	 * is the vendor's own convention (Mesa vf_generic's viewport emit
	 * writes it the same way). 1.0 there iterates everything affine. */
	unsigned char rhw;
	/* The source's components are half floats, two bytes each, and are
	 * widened on the way into the record. The record itself stays f32:
	 * the MTE reads a vertex as floats and its coordinate-set group names
	 * a component count and no format (EURASIA_MTE_TEXDIM_*,
	 * sgxdefs.h:2061-2065), so a narrow record is only reachable on the
	 * transform path, where the fetch lands in the vertex program's
	 * primary attributes instead. */
	unsigned char half;
};

/* IEEE binary16 to binary32, denormals and infinities included. The suite
 * feeds values a wrong width or a wrong byte offset cannot round to, so this
 * has to be exact rather than a fast approximation. */
static inline float sgx_half_to_float(uint16_t h)
{
	union { uint32_t u; float f; } o;
	uint32_t s = (uint32_t)(h & 0x8000u) << 16;
	uint32_t e = ((uint32_t)h >> 10) & 0x1fu, m = (uint32_t)h & 0x3ffu;

	if (!e) {
		int ex = -1;

		if (!m) {
			o.u = s;
			return o.f;
		}
		do {
			ex++;
			m <<= 1;
		} while (!(m & 0x400u));
		o.u = s | ((uint32_t)(112 - ex) << 23) | ((m & 0x3ffu) << 13);
		return o.f;
	}
	if (e == 31u) {
		o.u = s | 0x7f800000u | (m << 13);
		return o.f;
	}
	o.u = s | ((e + 112u) << 23) | (m << 13);
	return o.f;
}

/* Bytes one component of an element occupies. */
static inline unsigned sgx_vertex_comp_size(const struct sgx_vertex_element *v)
{
	return v->half ? 2u : 4u;
}

struct sgx_vertex_buffer {
	const void *data;	/* the mapped resource */
	unsigned offset, stride;
	uint64_t size;
};

/* Where a fragment program's constants sit in the heap before the secondary
 * PDS program moves them into the secondary attribute bank. Nothing else in
 * the heap or the relocations names this block. */
#define SGX_FS_CONST_OFF	0x600u

/* How much of that block the driver will fill: the uniforms, the sampler
 * state blocks between them and the literal pool, and the pool itself. */
#define SGX_MAX_FS_CONST_DW	256u
/* Vertex texture state: four units, two planes each, three words a block */
#define SGX_MAX_VS_SMP_DW	(4u * 2u * SGX_SMP_SLOT)
/* The longest transfer one DOUTD control word describes: fifteen lines
 * of sixteen dwords. */
#define SGX_SEC_PDS_MAX_DW	240u
/* The square the context's own texture buffer is described as when a unit has
 * no caller texture. It has to fit sgx_ctx_size[SGX_CTX_BO_TEX]. */
#define SGX_CTX_TEX_DIM		64u
/* Distinct fragment-uniform sets one frame may carry. The uniforms live in a
 * block the secondary PDS reads, and a record that renders with different ones
 * needs its own block. The store grows as a frame asks for more: a fixed
 * thirty-two refused the draw that went past it, and a refused draw drops the
 * whole frame. A set cannot outnumber the records that name them, so that is
 * the ceiling. */
#define SGX_FS_MAX_UNI_SETS	((unsigned)SGX_MAX_DRAWS)
/* What the two uniform-set stores start at before a frame asks for more. */
#define SGX_UNI_SETS_INITIAL	16u

struct sgx_context {
	struct sgx_winsys *ws;
	struct sgx_bo bo[SGX_CTX_BO_COUNT];
	int bound[SGX_CTX_BO_COUNT];
	/* The other set of the four buffers a frame is built into, swapped in
	 * after each submit: the render just fired reads one set while the
	 * next frame is built into the other. */
	struct sgx_bo bo_alt[SGX_CTX_BO_COUNT];
	int bound_alt[SGX_CTX_BO_COUNT];
	int pipelined;

	struct sgx_framebuffer fb;
	struct sgx_dsa_state dsa;
	struct sgx_rasterizer_state rast;

	/* what the state translation produced, recomputed on bind rather than
	 * on draw - Gallium binds state objects far less often than it draws */
	struct sgx_isp_set isp_ff, isp_bf;
	uint32_t raster_word;
	unsigned colormask;	/* the bound blend's PIPE_MASK_* set */
	/* The largest extent any descriptor has named at each unit's fixed
	 * address, which is what the fallback object there has to cover. */
	uint64_t tex_need[SGX_MAX_TEX_UNITS];
	float vp_scale[3], vp_translate[3];
	int vp_set;
	int isp_dirty;
	/* Which of the ISP's eight visibility counters the draws that follow
	 * increment, or -1 for none. One field per object, so one live query:
	 * a record cannot count into two registers at once. It goes into every
	 * record built while it is set, which is what makes a query that spans
	 * a frame split still count - each split's records carry it, and the
	 * kernel sums each render's contribution. */
	int vis_reg;

	/* the scene cookie, from the framebuffer size */
	uint32_t cookie[16];
	uint32_t scene_size, clear_start, clear_pages;
	uint32_t max_prims;	/* the largest scene a frame may bin */
	uint32_t stride;	/* render target stride in pixels */
	unsigned ndraw, draw_cmd_off, nidx;
	unsigned range_dropped;
	/* Latched when a submit fails. This part does not recover from a
	 * malformed frame - the core stops and the machine goes with it - so
	 * once one frame has been refused the context stops offering more
	 * rather than resubmitting into it every frame. */

	/* The scissor rectangle, already in the screen space the vertex
	 * records use - y downward, pixels. Applied by clipping geometry,
	 * because this part has no scissor register anyone has found. */
	/* The frame is built for this rectangle rather than the whole surface:
	 * the scene, the extent and the target base all follow it, and the
	 * geometry is moved into it as the record is written. */
	unsigned dmg_x0, dmg_y0, dmg_w, dmg_h;
	float last_box[4];	/* the last draw's bounding box, for dumps */
	int dmg_on;
	/* What this damaged frame uploaded, as (float offset, vertices,
	 * stride) triples, so the region's corner can move: the positions
	 * are written relative to it. dmg_span_bad: some cannot be moved. */
	uint32_t *dmg_span;
	unsigned ndmg_span, admg_span;
	int dmg_span_bad;

	int scissor_on;		/* a rectangle has been set */
	int scissor_enable;	/* and the rasterizer asks for it */
	float scissor_x0, scissor_y0, scissor_x1, scissor_y1;
	/* Set when a draw this frame was refused. The frame no longer matches
	 * what the caller asked for, so it is not submitted. */
	int frame_invalid;

	/* One uniform set per distinct value the frame's draws asked for.
	 * A record names the set it was opened with, and each set gets its own
	 * copy of the vertex program with those values compiled into it. */
	float (*uni_set)[SGX_HWTCL_MAX_UNI_LIMM];
	unsigned *uni_set_dwords;
	unsigned nuni_set, uni_set_cap;
	/* One entry per group of draws that share their state: where its
	 * indices start and how many there are. */
	struct sgx_ctx_range {
		unsigned first, count;
		unsigned uni;		/* which uniform set it was opened with */
		/* The record's own vertex stride. The vertex fetch's DMA
		 * control and byte stride live in the vertex PDS program, so
		 * a record that carries its own copy carries its own width
		 * and the frame no longer has to end when one differs. */
		unsigned vtx_floats;
		/* Whether the part transformed this record, and whether the
		 * program it ran carries literal immediates - the frame's own
		 * answer is the last draw's, which is not this record's once a
		 * frame may hold both kinds. */
		unsigned char vpds_prog;
		/* And whether the part transformed it at all, which decides
		 * the record's own MTE viewport: the draw module hands over
		 * window coordinates, so its records take the identity. */
		unsigned char hwtcl;
		/* The ISP state the record was opened with: the front set and,
		 * under 2SIDED, the back one. */
		struct sgx_isp_set isp, isp_bf;
		/* And its MTE control word - the cull face and shade model -
		 * with whether the group is emitted at all. */
		uint32_t cull;
		int cull_on;
		/* The shape the ISP rasterises from this record's vertices.
		 * The record's own, so one frame can hold a point block and
		 * a triangle block instead of ending between them. */
		unsigned objtype;
		/* The texture this group samples, as the PDS data needs it:
		 * the two descriptor words and the address. A record after the
		 * first carries its own copy of that data, so these are what
		 * go into it. */
		/* One triple per texture unit: the frame's PDS data holds a
		 * pair of descriptor words and an address for each, and a
		 * record that samples several textures has to carry all of
		 * them. Once an array rather than a unit-0 triple and a
		 * unit-1 triple written out by hand - two units was never a
		 * hardware limit, and every place that spelled the second one
		 * out separately was a place the third had to be added to.
		 *
		 * The object that address belongs to goes with it, so the
		 * submit can name it: the kernel only keeps the buffers a
		 * submit lists mapped, and a texture the frame samples but
		 * does not list faults the render at its own address. */
		struct {
			uint32_t w0, w1, va;
			struct sgx_bo *obj;
			int bound;
			/* The planes behind va, for a program that samples
			 * them one state block at a time. */
			uint32_t nchunks, chunk_size;
		} tex[SGX_MAX_TEX_UNITS];
		/* The program this group runs, and whether it is the blend
		 * operator's rather than the caller's. */
		const struct sgx_shader *fs;
		enum sgx_blend_op blend;
		struct sgx_blend_desc blend_desc;
		uint32_t blend_const;
		int blend_insn;
		/* Whether this record blends at all. The named operator below
		 * is only the fallback for what the encoder cannot build, so
		 * gating on it alone left every factor pair outside that short
		 * list drawing unblended. */
		int blended;
		/* A GL logic op rather than a blend equation. */
		unsigned logicop, logicop_func;
		unsigned fs_uni;	/* which fragment-uniform set */
	} *range;
	unsigned nrange;
	/* Records that have taken a per-record constant copy this frame. The
	 * copies used to be indexed by record number, so the heap reserved a
	 * kilobyte for every record whether it had constants or not - four
	 * megabytes of the five and a half the per-record regions have, for
	 * something most records never use. Handed out in order instead. */
	unsigned nconst_copy;
	/* The record width this frame's vertices were written at. One frame
	 * names one width - the fields that carry it sit outside the state
	 * block each record copies - so a draw that needs another ends the
	 * frame rather than joining it at the wrong stride. */
	unsigned frame_vtx_floats;
	/* Where the next record's vertices go, in floats from XPSB_VTX_OFF.
	 * Records carry their own stride now, so a vertex cannot be placed at
	 * its number times a frame-wide width: a narrower record would start
	 * inside the one before it. */
	size_t vtx_float_cursor;
	/* The distinct texture objects this frame samples. The submit names
	 * them so the kernel keeps them mapped through the render, which
	 * happens long after the draws that asked for them. The kernel takes
	 * SGX_SUBMIT_MAX_HANDLES in one submit, so the frame ends when the
	 * budget is spent rather than when a texture changes.
	 *
	 * It was 48 against a kernel bound of 64, and ioquake3 spent one whole
	 * frame a swap on it - 64 splits in 64 swaps, measured. The bound is a
	 * sanity limit on a memdup_user(), so it went to 256 and this to 192,
	 * which leaves the frame's own objects room several times over. */
#define SGX_FRAME_MAX_TEX	192u
	struct sgx_bo *frame_tex[SGX_FRAME_MAX_TEX];
	unsigned nframe_tex;
	/* Grown on demand rather than fixed. Sixty-four records was below what
	 * real content asks for - glxgears alone issues eighty-six draws a
	 * frame - and the ones past the limit were dropped, so geometry went
	 * missing with nothing said. What still bounds this is the room the
	 * records occupy in the vertex buffer, which ctx_emit_draw_records()
	 * checks against XPSB_VTX_OFF. */
	unsigned range_cap;
	int range_open;		/* the current record is still taking draws */
	unsigned fs_uploaded;	/* instructions written to the USSE slot */
	unsigned fs_ntemps;	/* temporaries that slot's code really uses */
	/* Where the fragment program was put when it did not fit the inline
	 * slot, and how long it is - what the relocation names it by. Zero
	 * means it is at the captured offset and the frame's own relocation
	 * is right as it stands. */
	uint32_t fs_use_off, fs_use_size;
	/* The data-segment size ctx_sec_pds() laid out for the secondary
	 * program, which a per-record copy of that program has to carry. */
	unsigned sec_pds_dwords;
	/* And the sa registers that program's one transfer loads. It is built
	 * from record 0's program and every record copies it, so a record
	 * whose own program reaches further reads the bank's leftovers. */
	unsigned sec_sa_dwords;
	struct sgx_vertex_buffer vb[SGX_MAX_VERTEX_ELEMENTS];
	unsigned nvb;
	struct sgx_vertex_element ve[SGX_MAX_VERTEX_ELEMENTS];
	unsigned nve;
	int hwtcl;		/* the transform runs on the USSE */
	unsigned vtx_floats;	/* the record's stride, 11 or 14 */
	/* one record staged in ordinary memory before it is written */
	float *vtx_row;
	unsigned vtx_row_cap;
	/* An indexed draw's own indices, for a caller that has already
	 * de-duplicated its vertices. NULL means the upload writes the
	 * sequential ones it always did. Consumed by the next sgx_draw() and
	 * cleared by it, so it cannot leak into the draw after. */
	const uint16_t *draw_idx;
	unsigned draw_nidx;
	unsigned pri_pds_dwords;
	/* Where the frame's primary PDS program was built, when that is not
	 * the captured slot. The per-record copies are taken from it. */
	unsigned pri_pds_off;/* size of the primary program the issues built */
	unsigned prim_dropped;	/* primitives with no path on this part */
	float line_width;	/* what a widened line segment is drawn at */
	float point_size;	/* and what a widened point is drawn at    */
	/* The object the frame's primitives are, as SGX_ISP_OBJ_*. Triangles
	 * unless the ISP is rasterising points or lines itself, in which case
	 * the draw's indices are handed over one or two at a time instead of
	 * being widened into triangles on the CPU. One frame is one type: a
	 * change of primitive re-emits the ISP state, so the frame splits. */
	unsigned prim_objtype;
	/* Set when the record carries a point size for the MTE to read. A
	 * sprite takes its size from the vertex, not from any ISP field -
	 * measured: the width at [31:28] leaves a native point rasterising
	 * nothing at 1, 8 and 16 alike - so the size rides at the end of the
	 * record and bit 8 of the output selects says it is there. */
	int point_size_in_record;
	float vs_const[SGX_HWTCL_MAX_UNI_LIMM];	/* its uniforms, as the program reads them */
	unsigned vs_const_dwords;
	/* inputs the hardware transform's record carries, four dwords each */
	unsigned vs_inputs;
	/* A vertex program's texture state words, patched into its LIMMs */
	uint32_t vs_smp[SGX_MAX_VS_SMP_DW];
	unsigned vs_smp_dwords;
	int vs_fixed;		/* run the built-in transform, not the caller's */
	unsigned vtx_uploaded;	/* vertices written for the last draw */
	int target_is_scanout;	/* the display owns it; do not allocate */
	unsigned dumped_cmd;	/* SGX_DUMP_CMD frame counter */
	struct sgx_bo *target_bo;	/* the caller's, if it owns the target */
	/* The caller's depth attachment, when a framebuffer has one that is
	 * a resource rather than the context's own buffer: rendering into a
	 * depth texture is what a shadow map is, and without this the render
	 * wrote the context's own buffer while the sample read the caller's,
	 * which had never been written at all. */
	struct sgx_bo *depth_bo;
	uint64_t depth_prev_va;
	uint64_t target_prev_va;	/* where it was before it became one   */
	/* The caller's textures, one per unit the frame relocates: each is
	 * rebound at the address that unit's relocation names. */
	struct sgx_bo *tex_bo[SGX_MAX_TEX_UNITS];
	uint64_t tex_prev_va[SGX_MAX_TEX_UNITS];
	uint32_t clear_color;
	/* A half-float target's clear, each plane's f16 pair */
	uint32_t clear_plane[2];
	/* The plane a two-plane target's submit renders, and whether a pass
	 * of the same frame follows it. */
	unsigned pass;
	int pass_keep;
	/* The build of a program for one pass of a two-plane target, from
	 * the pipe layer, which holds the program's source. */
	const struct sgx_shader *(*fs_pass)(struct sgx_context *ctx,
					    const struct sgx_shader *fs,
					    unsigned pass);
	unsigned logicop, logicop_func;	/* GL_COLOR_LOGIC_OP, when enabled */
	enum sgx_blend_op blend_op;	/* SGX_BLEND_NONE for no blending */
	struct sgx_blend_desc blend_desc;	/* what the factors asked for */
	int blend_insn;			/* and whether it can be built */
	uint32_t blend_const;		/* glBlendColor, packed ARGB8888 */
	int blend_on;
	int blend_translucent;
	int clear_on;		/* the frame begins by clearing colour and depth */
	int zclear_on;		/* ... or depth alone, for a depth-only clear */
	int clear_object;	/* a clearing object covered the surface */
	uint32_t clear_depth;	/* glClearDepth, as float bits */
	unsigned clear_stencil;	/* glClearStencil, eight bits */
	/* Whether the depth buffer holds every tile of the picture, which is
	 * what lets a continuation pass load it back (ZLS). Only a clearing pass
	 * establishes it: its background object covers every region, so every
	 * region is stored. A pass that merely continues keeps it - the tiles
	 * it touches are re-stored and the ones it leaves empty are skipped,
	 * so what memory holds stays whole either way. Without the load-back a
	 * frame split restarts depth at the far plane, which is ioquake3's
	 * dynamic lights shining through walls. */
	int depth_stored;
	/* The depth buffer was invalidated with nothing drawn since: the frame
	 * skips its store. */
	int depth_discard;
	/* A clear with no draw behind it is still a frame that has to reach
	 * the hardware. Without this a glClear that nothing follows is simply
	 * lost, which is most of what a display server asks for. */
	int clear_pending;
	/* The fragment stage's uniforms. They live at sa[0] upward, below the
	 * sampler blocks and the literal pool, and nothing uploaded them - so
	 * a shader whose colour is a uniform painted with whatever the bank
	 * happened to hold. */
	uint32_t fs_const[SGX_MAX_FS_CONST_DW];
	/* One snapshot per distinct set the frame uses, so a record renders
	 * with the uniforms that were bound when it opened rather than with
	 * whatever the last draw of the frame left behind. */
	uint32_t (*fs_uni_set)[SGX_MAX_FS_CONST_DW];
	unsigned *fs_uni_set_dwords;
	unsigned nfs_uni_set, fs_uni_set_cap;
	unsigned fs_uni_set_last;	/* the set the draw before matched */
	unsigned fs_const_dwords;
	unsigned scanout_pitch, scanout_w, scanout_h;
	uint32_t *cmd;		/* the four streams, host side */
	int cookie_valid;

	/* The bound programs. A draw without both is refused: the hardware has
	 * no fixed-function fallback, so there is nothing to fall back to. */
	const struct sgx_shader *vs, *fs;

	/* Sampler units. A view and a state are separate objects in Gallium and
	 * separate here, but the hardware has one pair of words per unit, so
	 * they are combined when the frame is built rather than at bind. */
	struct sgx_sampler_view views[SGX_MAX_SAMPLERS];
	struct sgx_sampler_state samplers[SGX_MAX_SAMPLERS];
	unsigned view_bound;		/* bitmask of units with a view    */
	unsigned nviews;		/* highest bound unit, plus one    */

	/* The secondary attribute bank the bound programs need filled before
	 * they run, recomputed on bind. A flush uploads it. */
	unsigned sa_dwords;
	unsigned uploads;	/* pools uploaded, for the test to count */
	unsigned tex_emitted;	/* sampler word pairs written            */

	unsigned draws;		/* draws accumulated since the last flush */
	unsigned flushes;
	int last_fence;		/* out fence of the most recent flush, or -1 */
};

int sgx_context_init(struct sgx_context *ctx, struct sgx_winsys *ws);
void sgx_context_fini(struct sgx_context *ctx);

/* pipe_context::set_framebuffer_state. Sizes the scene and allocates whatever
 * the new size needs; a resize is what makes the parameter heap grow. */
int sgx_set_framebuffer(struct sgx_context *ctx,
			const struct sgx_framebuffer *fb);

/* Count the records that follow into one of the ISP's eight visibility
 * counters, or stop counting with -1. Opens a record of its own, so the draw
 * before the query is not in it. Returns 0, or -EINVAL for an index outside
 * the three bits ISP word B has for it. */
int sgx_set_vistest(struct sgx_context *ctx, int reg);
/* Whether any record in the frame about to be submitted is armed, which is
 * what tells the kernel to harvest the counters when the render ends. */
int sgx_frame_has_vistest(const struct sgx_context *ctx);

/* pipe_context::bind_depth_stencil_alpha_state and ::bind_rasterizer_state */
void sgx_bind_dsa(struct sgx_context *ctx, const struct sgx_dsa_state *dsa);
void sgx_bind_rasterizer(struct sgx_context *ctx,
			 const struct sgx_rasterizer_state *r);

/* pipe_context::bind_blend_state. The operator replaces the fragment program
 * with the two SOP2 instructions that carry it out, so a blended draw runs the
 * hardware's compositing shader rather than the caller's - which is right for
 * a compositor drawing a texture over what is there, and is why anything else
 * is refused at translation rather than blended wrongly. */
void sgx_bind_blend(struct sgx_context *ctx, const struct sgx_blend_state *b);
/* pipe_context::set_blend_color, packed by sgx_blend_const_pack(). The
 * constant-colour factors load it into the program with the blend. */
void sgx_set_blend_color(struct sgx_context *ctx, uint32_t packed);

/* pipe_context::bind_vs_state and ::bind_fs_state. A shader that did not
 * compile is refused here rather than at draw time, because by draw time the
 * caller has no way to know which of the two was bad. */
/* The scene the parameter heap is sized for. Set before the framebuffer, which
 * is where the heap is allocated. */
/* Render into the console framebuffer itself. The target is then the display's
 * memory, mapped by the kernel at the same window an allocated one would use,
 * so the frame becomes visible without a copy. Call before the framebuffer is
 * set: it decides the size. */
int sgx_use_scanout(struct sgx_context *ctx);

/* Render into an object the caller owns rather than one the context allocates
 * - the colour buffer a pipe_resource stands for. The frame's relocations put
 * the target at one address, so binding one there unbinds whatever was there
 * before; only the bound framebuffer's colour buffer is at it. Call before the
 * framebuffer is set, which is what allocates around it. */
int sgx_use_target(struct sgx_context *ctx, struct sgx_bo *bo);
/* Drop the caller's colour target, so the next framebuffer gets one of the
 * context's own at the size it asks for. */
int sgx_release_target(struct sgx_context *ctx);

/* Render depth into the caller's object rather than the context's own. need
 * is what the frame will write - the padded target size - and an object
 * smaller than that is refused, because the raster pass writes past the
 * framebuffer's last row. */
int sgx_use_depth(struct sgx_context *ctx, struct sgx_bo *bo, uint64_t need);
int sgx_release_depth(struct sgx_context *ctx);

/* Sample from an object the caller owns. The frame relocates the texture
 * address out of its own object, so a caller's texture has to be at that
 * address to be the one sampled - writing the address into the descriptor is
 * not enough, the relocation puts the frame's back. Only unit 0 has an address
 * of its own so far; a second unit needs the two-unit frame's. */
int sgx_use_texture(struct sgx_context *ctx, unsigned unit, struct sgx_bo *bo);

/* Put the context's own texture back behind a unit's fixed address when a
 * caller's object leaves it, so the frame never samples an unmapped address. */
int sgx_release_texture(struct sgx_context *ctx, unsigned unit);
/* The kernel takes this many buffers in one submit. */
#define SGX_SUBMIT_MAX_BO	256u
int sgx_frame_add_tex(struct sgx_context *ctx, struct sgx_bo *bo);
void sgx_frame_drop_tex(struct sgx_context *ctx, const struct sgx_bo *bo);
int sgx_refresh_texture(struct sgx_context *ctx, struct sgx_bo *bo);
/* Give a texture an address in the texture window, if it has none */
int sgx_bind_texture_bo(struct sgx_context *ctx, struct sgx_bo *bo);
int sgx_note_texture(struct sgx_context *ctx, unsigned unit,
		     struct sgx_bo *bo);
int sgx_context_frame_uses(const struct sgx_context *ctx,
			   const struct sgx_bo *bo);

/* The colour the frame's clearing draws write. Only the low 21 bits of the
 * packed pixel reach the hardware: the clear is a USSE program whose immediate
 * is that wide, so the red channel keeps five of its eight bits. Black, and
 * anything dark, is exact. */
int sgx_set_clear_color(struct sgx_context *ctx, uint32_t packed);
/* The depth the clearing records write and the background object's depth
 * (EUR_CR_ISP_BGOBJDEPTH), and the stencil the background object carries
 * (EUR_CR_ISP_BGOBJ [7:0]) - the values a frame without a depth load
 * begins from. */
int sgx_set_clear_depth(struct sgx_context *ctx, float depth);
int sgx_set_clear_stencil(struct sgx_context *ctx, unsigned stencil);
/* The five-bit temporary-register field's value for a program of this size,
 * or zero if it does not fit. */
unsigned sgx_temp_field(unsigned ntemps);
unsigned sgx_temp_field_hi(unsigned ntemps);
int sgx_temp_ok(unsigned ntemps);
unsigned sgx_temp_max(void);
unsigned sgx_sa_max(void);

/* Where a fragment program's constants sit in the heap before the secondary
 * PDS program moves them into the secondary attribute bank. Nothing else in
 * the heap or the relocations names this block. */

/* Ask for the frame's clear to be submitted even if no draw joins it. */
void sgx_request_clear(struct sgx_context *ctx);
/* The fragment stage's uniform block, as the caller set it. */
int sgx_set_fs_constants(struct sgx_context *ctx, const uint32_t *v,
			 unsigned n);
/* Whether a clear is waiting for a frame to carry it. */
int sgx_clear_pending(const struct sgx_context *ctx);

/* Whether the frame clears before it draws.
 *
 * Dropping the two clearing draws does not preserve the destination: measured
 * on hardware, a second frame drawn with them dropped leaves the target black
 * everywhere, including where the first frame had drawn. That is what a
 * deferred renderer does - it resolves every tile it processes, whether any
 * geometry reached it or not - so preserving the destination is a matter of
 * loading it into the tile buffer rather than of not clearing it, and how to
 * ask for that is not decoded. Off is therefore not usable yet, and the frame
 * always clears. */
int sgx_set_clear_enable(struct sgx_context *ctx, int on);
/* Clear depth while the colour survives. Turning the colour clear off turns
 * this off with it: both end when the frame's clear does. */
int sgx_set_zclear_enable(struct sgx_context *ctx, int on);
/* The bound depth buffer's contents are no longer needed. */
void sgx_invalidate_depth(struct sgx_context *ctx);
void sgx_set_clear_planes(struct sgx_context *ctx, const uint32_t p[2]);

int sgx_set_max_prims(struct sgx_context *ctx, unsigned prims);

/* Move the vertex transform onto the USSE. Has to be set before the
 * framebuffer, because it changes what the frame is built from. */
int sgx_set_hwtcl(struct sgx_context *ctx, int on);

/* The vertex program's uniforms. Under hardware TCL these are DMAed into the
 * primary attribute bank just past the vertex record, so there are at most
 * eighteen dwords of them. */
int sgx_set_vs_constants(struct sgx_context *ctx, const float *v, unsigned n);
void sgx_set_vs_inputs(struct sgx_context *ctx, unsigned n);

/* Run the built-in transform-only program rather than the bound one. It reads
 * a row-major matrix from the uniforms and emits window coordinates, which is
 * the arrangement tools/baremetal/sgxtri.c proves on this part - so this is
 * what says whether a frame that draws nothing is the frame's fault or the
 * compiled program's. */
int sgx_set_vs_fixed(struct sgx_context *ctx, int on);

/* The transform hardware TCL applies when the caller's own vertex program is
 * not available: sixteen dwords, row major. */
int sgx_set_vs_matrix(struct sgx_context *ctx, const float *m);

int sgx_set_vertex_buffers(struct sgx_context *ctx,
			   const struct sgx_vertex_buffer *vb, unsigned n);
int sgx_set_vertex_elements(struct sgx_context *ctx,
			    const struct sgx_vertex_element *ve, unsigned n);

int sgx_bind_vs(struct sgx_context *ctx, const struct sgx_shader *vs);

/* The frame's own vertex program, which is what the hardware runs whatever the
 * caller bound: a caller's vertex shader is executed on the CPU, so what the
 * part sees is already in screen space and needs nothing but a pass-through.
 * A draw is refused without a vertex program bound, and this is the one. */
const struct sgx_shader *sgx_passthrough_vs(void);

/* Which of the bound fragment program's inputs are texture coordinates. The
 * record has one coordinate slot and one colour slot, so whoever fills the
 * record has to know which varying belongs in which. */
unsigned sgx_fs_tex_inputs(const struct sgx_context *ctx);
unsigned sgx_fs_inputs(const struct sgx_context *ctx,
		       const unsigned char **sem, const unsigned char **idx);
int sgx_fs_sets_swapped(const struct sgx_context *ctx);
int sgx_fs_set_varying(const struct sgx_context *ctx, unsigned set);
int sgx_fs_packed_in(const struct sgx_context *ctx);
int sgx_fs_colour_u8(const struct sgx_context *ctx);
/* The vertex program's texture state words; returns 1 when they changed */
int sgx_set_vs_sampler_words(struct sgx_context *ctx, const uint32_t *w,
			     unsigned n);
int sgx_fs_set_coord(const struct sgx_context *ctx, unsigned set,
		     unsigned char *c0, unsigned char *c1);
int sgx_fs_coord_split(const struct sgx_context *ctx, int *set,
		       unsigned char *c);
void sgx_dump_target(struct sgx_context *ctx, const char *path);
/* Diagnostic sink: SGX_LOG names a file, else stderr. The X server closes
 * the driver's stderr, so under X a file is the only channel. */
FILE *sgx_log(void);
int sgx_fs_fragcoord_set(const struct sgx_context *ctx);
/* The depth of the volume bound to the unit that samples a coordinate set,
 * 0 when that unit's view is not a volume. */
unsigned sgx_fs_set_depth(const struct sgx_context *ctx, unsigned set);
const struct xpsb_attribs *sgx_fs_attribs(const struct sgx_context *ctx);
const struct sgx_shader *sgx_ctx_fs(const struct sgx_context *ctx);
unsigned sgx_fs_vary_floats(const struct sgx_context *ctx);
void sgx_update_vtx_floats(struct sgx_context *ctx);
int sgx_scissor_clips(const struct sgx_context *ctx);
int sgx_mix_prim(void);
unsigned sgx_record_extra_dwords(const struct sgx_context *ctx);
/* Whether the frame prepends the ISP's own coordinate set - the UV a point
 * object produces - ahead of the program's sets. */
int sgx_sprite_uv_set(const struct sgx_context *ctx);
int sgx_bind_fs(struct sgx_context *ctx, const struct sgx_shader *fs);

/* pipe_context::set_sampler_views and ::bind_sampler_states. A NULL view
 * unbinds the unit. The view is validated here rather than at draw, so a
 * texture the descriptor cannot express is reported while the caller still
 * knows which one it was. */
int sgx_set_sampler_view(struct sgx_context *ctx, unsigned unit,
			 const struct sgx_sampler_view *v);
int sgx_bind_sampler_state(struct sgx_context *ctx, unsigned unit,
			   const struct sgx_sampler_state *st);

/* pipe_context::draw_vbo, reduced to what the hardware needs to know */
int sgx_draw(struct sgx_context *ctx, unsigned vertex_count);
/* Triangle corners the frame can still take, a whole triangle at a time.
 * Zero means it has to be sent first. */
unsigned sgx_draw_room(const struct sgx_context *ctx);

/* How many draw records the pending frame holds. */
unsigned sgx_context_ranges(const struct sgx_context *ctx);

/* Draws that found no free record. A draw whose state matches the open record
 * joins it, so this counts only genuinely distinct ones past the limit. */
unsigned sgx_context_dropped(const struct sgx_context *ctx);
/* Call once per swap. Under SGX_PERF it reports submits per swap, which is
 * what frame splitting costs. */
void sgx_perf_swap(void);
/* Name the split that is about to end the frame, for that report. */
void sgx_perf_note(const char *why);
/* Wall-clock accounting for the same report, because splits and frame rate are
 * not proportional here and a count cannot say where the time went. mark()
 * returns 0 when SGX_PERF is off and add() with 0 does nothing, so an
 * unmeasured section costs a branch. which: 0 the frame build, 1 the idle
 * wait, 2 the flush. */
uint64_t sgx_perf_mark(void);
void sgx_perf_add(int which, uint64_t t0);
void sgx_context_dump_ranges(const struct sgx_context *ctx);
void sgx_context_drop_frame(struct sgx_context *ctx);
void sgx_forget_fs(struct sgx_context *ctx, const void *fs);
void sgx_forget_vs(struct sgx_context *ctx, const void *vs);

/* Whether the uniforms bound now differ from what the open draw record was
 * opened with, so that the caller can start a new one. */
int sgx_vs_constants_changed(const struct sgx_context *ctx);

/* End the draw record the next draw would have joined. Consecutive draws share
 * one record - a record is a primitive block and the tiler allocates parameter
 * memory per block, so one per draw is both slower and far hungrier: ninety-two
 * of them, one per strip of the three gears, exhausted the heap outright - and
 * this is how the layer above says the next draw needs its own. */
void sgx_next_draw_record(struct sgx_context *ctx);

/* pipe_context::flush. Builds the streams and submits them. */
int sgx_flush(struct sgx_context *ctx);

/* Whether the MTE applies the viewport rather than a shader epilogue. */
int sgx_mte_viewport(void);

/* The caller's viewport, for the MTE's group 8: window = scale * ndc +
 * translate, which is the order the group carries them in. */
int sgx_set_viewport(struct sgx_context *ctx, const float *scale,
		     const float *translate);

#endif
