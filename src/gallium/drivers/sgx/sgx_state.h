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
};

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

struct sgx_blend_state {
	enum sgx_blend_op op;
	/* The blend instruction this state compiles to, when it can be built
	 * from the factors rather than matched against a named operator. The
	 * source register is patched in when the program is assembled. */
	uint32_t hi, lo;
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

/* Build the SOP2 blend instruction for one render target's blend state.
 *
 * The equation lives in the fragment program on this part, so blending is a
 * final instruction rather than a register - see GL-IMPLEMENTATION.md,
 * "Blending - decoded; the equation lives in the shader". Returns 0 and fills
 * hi/lo when the state is expressible, non-zero when it is not. */
int sgx_blend_insn(unsigned rgb_src, unsigned rgb_dst, unsigned alpha_src,
		   unsigned alpha_dst, unsigned rgb_func, unsigned alpha_func,
		   uint32_t *hi, uint32_t *lo);

/* The low word with S1BANK [31:30] output and S2BANK [29:28] temporary - the
 * REVERSE_SUBTRACT swap; the colour register is then SRC2 [6:0], o0 operand 1. */
#define SGX_BLEND_LO_SWAPPED(lo)	(((lo) & 0xc0000000u) == 0x40000000u)

/* The same, as a SOPWM carrying a per-channel write mask. SOP2 has no mask, so
 * anything short of all four channels has to be this form instead. `mask` is
 * Mesa's PIPE_MASK_* set. */
int sgx_blend_wm_insn(unsigned rgb_src, unsigned rgb_dst, unsigned rgb_func,
		      unsigned alpha_func, unsigned mask,
		      uint32_t *hi, uint32_t *lo);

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
/* The same for one face of a two-sided state. The block carries a single ISP
 * set, so the face that will be visible is the one described. */
uint32_t sgx_isp_word0_face(const struct sgx_dsa_state *dsa, unsigned face);
/* Which face that is, by the vendor's rule (opengles2/validate.c:3722): the
 * one a cull leaves. Without a cull the front set has to stand for both. */
unsigned sgx_isp_stencil_face(const struct sgx_dsa_state *dsa,
			      const struct sgx_rasterizer_state *r);
uint32_t sgx_isp_word2(const struct sgx_stencil_face *f);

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

/* Does this state need the second ISP word emitted? */
int sgx_isp_has_stencil(const struct sgx_dsa_state *dsa);

#endif
