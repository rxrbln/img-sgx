/* SPDX-License-Identifier: MIT */
/*
 * Gallium state to SGX535 ISP words.
 *
 * This is the part of a Gallium driver that the reverse engineering actually
 * pays for: turning pipe_depth_stencil_alpha_state and pipe_rasterizer_state
 * into the per-draw words the hardware reads. The field layout is
 * GL-IMPLEMENTATION.md section 3, "Per-draw state", verified there against
 * enum sweeps on hardware.
 *
 * It takes plain structs rather than Gallium's, so it builds and is tested
 * without a Mesa tree; the field names match Gallium's so wiring it up later is
 * assignment rather than translation.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#ifndef _SGX_STATE_H_
#define _SGX_STATE_H_

#include <stdint.h>

/* Gallium's PIPE_FUNC_* order, which is GL's minus GL_NEVER, and the same
 * order the hardware's compare field uses - so this one needs no mapping. */
enum sgx_func {
	SGX_FUNC_NEVER = 0, SGX_FUNC_LESS, SGX_FUNC_EQUAL, SGX_FUNC_LEQUAL,
	SGX_FUNC_GREATER, SGX_FUNC_NOTEQUAL, SGX_FUNC_GEQUAL, SGX_FUNC_ALWAYS,
};

/* Gallium's PIPE_STENCIL_OP_* order. The hardware's is different - INVERT is 5
 * there and 7 here, and the two WRAP ops move with it - so this one does need
 * a mapping, and getting it wrong is silent: the wrong op still renders. */
enum sgx_stencil_op {
	SGX_STENCIL_KEEP = 0, SGX_STENCIL_ZERO, SGX_STENCIL_REPLACE,
	SGX_STENCIL_INCR, SGX_STENCIL_DECR, SGX_STENCIL_INCR_WRAP,
	SGX_STENCIL_DECR_WRAP, SGX_STENCIL_INVERT,
};

struct sgx_stencil_face {
	unsigned enabled;
	unsigned func;			/* enum sgx_func */
	unsigned fail_op, zfail_op, zpass_op;
	unsigned valuemask, writemask;
};

struct sgx_dsa_state {
	unsigned depth_enabled;
	unsigned depth_writemask;
	unsigned depth_func;		/* enum sgx_func */
	unsigned stencil_ref;
	unsigned stencil_ref_back;	/* pipe_stencil_ref::ref_value[1] */
	struct sgx_stencil_face stencil[2];
};

struct sgx_rasterizer_state {
	unsigned cull_face;		/* 0 none, 1 front, 2 back */
	unsigned front_ccw;
	unsigned flatshade;
	unsigned flatshade_first;	/* provoking vertex first, else last */
	unsigned target_y_flipped;
	/* Whether the part ran the vertex transform. Clear on the ordinary
	 * path, where the draw module transformed on the CPU - which is what
	 * bit 16 of the cull word reports. */
	unsigned hw_transform;
	/* glPolygonOffset, pipe_rasterizer_state's offset_tri, offset_units
	 * and offset_scale. Only the part's transform applies it - the draw
	 * module adds the bias itself on the CPU path. */
	unsigned offset_tri;
	float offset_units, offset_scale;
};

/* One ISP state: word A, and B and C when A says they follow (the DDK's
 * EURASIA_ISPA_BPRES and CPRES, sgxdefs.h:1377-1378). Two of them under
 * EURASIA_ISPA_2SIDED (:1375): the front-face set and the back-face set. */
struct sgx_isp_set {
	uint32_t a, b, c;
};

#define SGX_ISP_2SIDED		(1u << 11)
#define SGX_ISP_BPRES		(1u << 9)
#define SGX_ISP_CPRES		(1u << 8)
/* Word B on this core (sgxdefs.h:1420-1438, the non-545 branch): the depth
 * bias factor at [24:20] and units at [19:15], each a signed five-bit field,
 * the user pass-spawn control at [7:4] and the visibility test at [3:0]. */
#define SGX_ISPB_DBIASFACTOR_SHIFT	20
#define SGX_ISPB_DBIASUNITS_SHIFT	15
#define SGX_ISPB_UPASSCTL_SHIFT		4
#define SGX_ISPB_UPASSCTL_MASK		(0xfu << SGX_ISPB_UPASSCTL_SHIFT)
/* The visibility test: enable at bit 3, EURASIA_ISPB_VISTEST (sgxdefs.h:1435),
 * and which counter it increments at [2:0], EURASIA_ISPB_VISREG (:1437-1438).
 * Three bits, so eight counters and no ninth - EUR_CR_ISP_VISTEST_VISIBLE0..7
 * (sgx535defs.h:1378-1415). The in-memory form that splits the index across
 * both words is another core's (:1360-1400); this one has neither that nor
 * EURASIA_ISPA_VISBOOL (:1345). */
#define SGX_ISPB_VISTEST		(1u << 3)
#define SGX_ISPB_VISREG_MASK		7u
#define SGX_ISP_VISTEST_REGS		8u
/* What the vendor sends for every draw with nothing set: all four channels
 * (opengles2/validate.c:3609). A record whose word is this needs no B. */
#define SGX_ISPB_DEFAULT		(0xfu << SGX_ISPB_UPASSCTL_SHIFT)
/* Word C with the test off: ALWAYS and KEEP everywhere (sgxdefs.h:1451,
 * 1470-1500). The vendor sends no C for it (validate.c:3887-3890). */
#define SGX_ISPC_DEFAULT		(7u << 25)

/* The two ISP words. Word 0 is always present; word 2 only when the stencil
 * test is on, which is what bit 8 of word 0 announces. */
/* Blending, as the hardware does it: not a fixed-function unit but a pair of
 * SOP2 instructions at the end of the fragment program, with bit 25 of the ISP
 * word telling the pixel back end to read the destination. What can be
 * expressed is the set of Render operators the shader generator emits, so a
 * Gallium blend state maps onto one of those or onto none. */
enum sgx_blend_op {
	SGX_BLEND_NONE = -1,	/* the caller's program writes the pixel */
	SGX_BLEND_CLEAR = 0,
	SGX_BLEND_SRC = 1,
	SGX_BLEND_DST = 2,
	SGX_BLEND_OVER = 3,	/* src + dst * (1 - src alpha), premultiplied */
	SGX_BLEND_ADD = 12,
	SGX_BLEND_SATURATE = 13
};

/* What a blend asks for, in Gallium's numbering. The instructions are built
 * from it by sgx_blend_build() once the registers are known, so it is what a
 * bound state and a frame's record both carry. */
struct sgx_blend_desc {
	unsigned char rgb_src, rgb_dst, alpha_src, alpha_dst;	/* PIPE_BLENDFACTOR_* */
	unsigned char rgb_func, alpha_func;			/* PIPE_BLEND_* */
	unsigned char mask;		/* PIPE_MASK_*, 0xf when nothing is masked */
	unsigned char enable;		/* blending; else a masked copy alone */
};

struct sgx_blend_state {
	enum sgx_blend_op op;
	/* The blend this state compiles to, when it can be built from the
	 * factors rather than matched against a named operator. */
	struct sgx_blend_desc desc;
	int have_insn;
	unsigned colormask;	/* PIPE_MASK_*, 0xf when nothing is masked */
	/* GL_COLOR_LOGIC_OP: the op replaces the blend equation, and only the
	 * three the blend unit can express are carried out. */
	unsigned logicop;
	unsigned logicop_func;
	int logicop_ok;
	/* Whether the ISP has to treat the object as translucent, which is not
	 * the same question as whether it blends: see sgx_blend_translucent().
	 * A write mask or a logic op still reads the destination back and is
	 * still sorted as an opaque object. */
	int translucent;
};

/* Gallium's blend factor codes, for the places that classify a blend rather
 * than encode it. Named here because sgx_state.c is built without the pipe
 * headers so it can be tested on the host. */
#define SGX_BF_ONE		0x01u
#define SGX_BF_ZERO		0x11u
#define SGX_BF_DST_ALPHA	0x04u
#define SGX_BF_DST_COLOR	0x05u
#define SGX_BF_SRC_ALPHA_SAT	0x06u
#define SGX_BF_INV_DST_ALPHA	0x14u
#define SGX_BF_INV_DST_COLOR	0x15u

/* The vendor's IsBlendTranslucent(): the destination survives the blend, so
 * the part may not remove the object before shading it. True when either
 * destination factor is not ZERO, or a source factor reads the destination.
 * Everything else - a write mask, a logic op, a blend that discards what was
 * there - stays opaque and keeps hidden surface removal. */
int sgx_blend_translucent(unsigned rgb_src, unsigned rgb_dst,
			  unsigned alpha_src, unsigned alpha_dst);

/* Build the instructions that carry out a blend, into out[] (room for
 * SGX_BLEND_MAX_INSNS). The equation lives in the fragment program on this
 * part, so blending is a final instruction rather than a register - see
 * GL-IMPLEMENTATION.md, "Blending - decoded; the equation lives in the
 * shader". `src` is the temporary holding the packed source colour, the
 * destination is o0; temporaries from `tmp` up (`ntmp` of them) are for the
 * constant, a pre-scaled destination and the masked result, and *used says
 * how many were taken. The last instruction carries .end. Returns 0, or
 * -ENOTSUP for what no form expresses and -ENOSPC when out of room. */
#define SGX_BLEND_MAX_INSNS	32u
/* Carry a mixed equation as two write-masked instructions (RGB, then A)
 * rather than one SOP2 with per-side selects - the alternative form, for
 * the hardware to decide between. */
#define SGX_BLEND_F_SPLIT	1u
/* `src1` is the register holding the fragment program's second colour, for a
 * state whose factors name it; ignored otherwise. It reaches the blend as
 * SOP3's src0, so a dual-source state cannot also carry a blend constant and
 * is refused with -ENOTSUP rather than encoded wrongly. */
int sgx_blend_build(const struct sgx_blend_desc *d, uint32_t constant,
		    unsigned src, unsigned src1, unsigned tmp, unsigned ntmp,
		    unsigned flags, uint64_t *out, unsigned cap, unsigned *n,
		    unsigned *used);
/* Whether any of a state's factors is a dual-source one, so the caller knows
 * it has to have a second colour to give. */
int sgx_blend_uses_src1(const struct sgx_blend_desc *d);
void sgx_blend_dst_alpha_one(struct sgx_blend_desc *d);

/* The single SOP2 for a full-mask blend without a constant, its source
 * register left as zero: what the host checks and the logic-op path use. */
int sgx_blend_insn(unsigned rgb_src, unsigned rgb_dst, unsigned alpha_src,
		   unsigned alpha_dst, unsigned rgb_func, unsigned alpha_func,
		   uint32_t *hi, uint32_t *lo);

/* The low word with S1BANK [31:30] output and S2BANK [29:28] temporary - the
 * REVERSE_SUBTRACT swap; the colour register is then SRC2 [6:0], o0 operand 1. */
#define SGX_BLEND_LO_SWAPPED(lo)	(((lo) & 0xc0000000u) == 0x40000000u)

/* The blend constant as the part reads it: packed A[31:24] R[23:16] G[15:8]
 * B[7:0], each round(c * 255) - opengles2/misc.c ColorConvertToHWFormat(). */
uint32_t sgx_blend_const_pack(const float *rgba);

/* PIPE_LOGICOP_COPY, in Mesa's numbering: the identity, and the one logic op
 * that needs neither the destination nor an instruction of its own. */
#define SGX_LOGICOP_COPY	12u

/* Build the instructions for one GL logic op into out[], which must have room
 * for two. `reg` is the register holding the fragment's packed colour; the
 * destination is o0, which under the read-modify-write object type arrives
 * holding the pixel already there. Returns 0 and sets *n, or non-zero when
 * the op is not one of the sixteen. */
int sgx_logicop_insn(unsigned func, unsigned reg, uint64_t *out, unsigned *n);

uint32_t sgx_isp_word0(const struct sgx_dsa_state *dsa);
/* The same for one face of a two-sided state: that face's reference, and
 * CPRES when its word C is not the default. */
uint32_t sgx_isp_word0_face(const struct sgx_dsa_state *dsa, unsigned face);
/* Which face a single set describes, by the vendor's rule
 * (opengles2/validate.c:3722-3737): the one a cull leaves. Without a cull the
 * two faces get a set each - see sgx_isp_sets(). */
unsigned sgx_isp_stencil_face(const struct sgx_dsa_state *dsa,
			      const struct sgx_rasterizer_state *r);
uint32_t sgx_isp_word2(const struct sgx_stencil_face *f);
/* Word B: the depth bias, only when the part transforms, and the write mask
 * as the pass-spawn key. colormask is Mesa's PIPE_MASK_* set. */
uint32_t sgx_isp_word1(const struct sgx_rasterizer_state *r, int hw_transform,
		       unsigned colormask);
/* Whether the face the ISP calls front under 2SIDED - clockwise in device
 * space - is GL's front face. */
int sgx_isp_front_is_gl_front(const struct sgx_rasterizer_state *r);
/* Arm an object for one of the eight visibility counters. Both fields sit in
 * word B, so the set has to announce a B rather than append one - the vendor's
 * rule that a full word B goes with every object that needs any of it
 * (validate.c:3884-3885). A two-sided set counts both faces into the same
 * register. reg < 0 leaves the set alone; -EINVAL for an index the three bits
 * cannot name. */
int sgx_isp_set_vistest(struct sgx_isp_set *ff, struct sgx_isp_set *bf,
			int reg);
/* The whole per-draw ISP state: the front set, and under 2SIDED the back
 * set, from the depth/stencil state, the rasterizer state and the colour
 * write mask. The object type, the pass type and the blend bit are the
 * context's to add. */
void sgx_isp_sets(const struct sgx_dsa_state *dsa,
		  const struct sgx_rasterizer_state *r, int hw_transform,
		  unsigned colormask, struct sgx_isp_set *ff,
		  struct sgx_isp_set *bf);

/* The object the ISP rasterises, ISP word A bits [18:15] - the DDK's
 * EURASIA_ISPA_OBJTYPE. A triangle is zero, which is what every frame this
 * driver has ever built carries. The vendor maps GL points to SPRITEUV and
 * lines to LINE; SPRITE01UV is the form that also generates the sprite
 * coordinate, for gl_PointCoord. */
#define SGX_ISP_OBJTYPE_SHIFT	15
#define SGX_ISP_OBJTYPE_MASK	(0xfu << SGX_ISP_OBJTYPE_SHIFT)
#define SGX_ISP_OBJ_TRI		0u
#define SGX_ISP_OBJ_LINE	1u
#define SGX_ISP_OBJ_SPRITE10UV	2u
#define SGX_ISP_OBJ_SPRITEUV	3u
#define SGX_ISP_OBJ_SPRITE01UV	4u
#define SGX_ISP_OBJ_LINETRI	5u
#define SGX_ISP_OBJ_POINTTRI	6u

/* Point and line width, ISP word A bits [31:28], as width - 1. Four bits, so
 * the widest the hardware rasterises is sixteen. */
#define SGX_ISP_PLWIDTH_SHIFT	28
#define SGX_ISP_PLWIDTH_MASK	(0xfu << SGX_ISP_PLWIDTH_SHIFT)
#define SGX_ISP_PLWIDTH_MAX	16u

/* Put an object type and a width into an ISP word A. width is in pixels and
 * is only read for a point or a line; it is clamped to what the field can
 * describe rather than refused. */
uint32_t sgx_isp_objtype(uint32_t word0, unsigned objtype, unsigned width);
uint32_t sgx_raster_word(const struct sgx_rasterizer_state *r);

/* The MTE control word's shade model, [18:17], as the DDK's
 * EURASIA_MTE_SHADE_* on this core (sgxdefs.h:2361-2366): 0 gouraud, then
 * 1 + the corner a flat value comes from. Three units read the same corner -
 * the MTE here, the iterator's own DOUTI FLATSHADE field and the vertex data
 * master's index list - and the vendor writes all three together, so this is
 * what the other two are derived from. */
#define SGX_MTE_SHADE_SHIFT	17
#define SGX_MTE_SHADE_MASK	(3u << SGX_MTE_SHADE_SHIFT)
unsigned sgx_raster_flat_corner(uint32_t raster_word);

/* Does this state need the second ISP word emitted? */
int sgx_isp_has_stencil(const struct sgx_dsa_state *dsa);

#endif
