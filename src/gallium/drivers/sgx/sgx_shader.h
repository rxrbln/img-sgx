/* Shader objects: what a pipe_context binds, and what the driver has to do
 * with the result.
 *
 * Compiling is only half of it. A compiled USSE program does not carry its
 * constants inline - it reads them out of the secondary attribute bank, and
 * the driver has to have put them there before the program runs. So a shader
 * object is the code *and* the upload the driver owes it, and this is where
 * the compiler's output stops being a blob and becomes something a frame can
 * be built around.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SGX_SHADER_H_
#define _SGX_SHADER_H_

/* The literal pool, in vec4 - what a fragment program's constants have to
 * fit in, and what the screen advertises as its constant buffer size. */
#define SGX_SHADER_MAX_POOL_VEC4	UIR_MAX_POOL

/* How many registers the allocator may use: the vendor's own budget, which is
 * also the most a task's count can be told about (SGX_TEMP_FIELD_MAX). Above
 * it a program allocated registers the count could not name and the encoding
 * could not hold. */
#define SGX_SHADER_MAX_TEMPS		96

#include <stdint.h>
#include <stdlib.h>

#include "tgsi_to_uir.h"
#include "xpsb_frame.h"
#include "tgsi_parse.h"

/* Where the code buffer starts and how far it may grow. It grows because a
 * program that did not fit was refused outright, and real shaders - lighting,
 * bump mapping - go past a few hundred instructions. The ceiling bounds a
 * runaway compile rather than describing the hardware. */
#define SGX_SHADER_CODE_INITIAL	512
#define SGX_SHADER_MAX_CODE	8192

/* The record's two fixed quads, ahead of the coordinate sets: the vertex
 * program writes position at 0 and colour at 4, and set k begins at 8 plus the
 * widths of the sets before it. */
#define SGX_VTX_POS_DW		0u
#define SGX_VTX_COLOUR_DW	4u
#define SGX_VTX_SET_DW		8u

/* Experiment: where the coordinate sets begin in the record. The prefix is a
 * position quad and a colour quad; SGX_SET_BASE moves that boundary so the
 * offset a set starts at can be varied apart from its width. */
static inline unsigned sgx_vtx_set_dw(void)
{
	const char *e = getenv("SGX_SET_BASE");

	return e && *e ? (unsigned)atoi(e) : SGX_VTX_SET_DW;
}

/* Gallium's semantic for a colour input, which is the one the layout has to
 * tell apart from a coordinate set. */
#define SGX_SEM_COLOR		1

struct sgx_shader {
	int stage;			/* UIR_STAGE_VERTEX or _FRAGMENT */
	/* The program as it was handed over, kept so it can be built again
	 * when state the compiler bakes in changes - an sRGB view on a unit
	 * makes the sample carry a conversion. Owned here, and outlives the
	 * compiled form; sgx_shader_from_tgsi_io() carries it across. */
	struct tgsi_insn *src_insns;
	unsigned src_n;
	struct tgsi_io *src_io;
	unsigned srgb_key;		/* the mask this form was built for */
	/* And which units carry a depth view, whose texel is three bytes of
	 * a 24-bit integer the program puts back together. */
	unsigned depth_key;
	unsigned npot_key;		/* and the wraps it does itself     */
	/* The per-unit texture swizzles this form was built for, one entry
	 * per unit, grown to whatever the context binds. Kept beside the
	 * source for the same reason: a change of swizzle rebuilds. */
	uint16_t *swz_key;
	unsigned nswz_key;
	/* And what each unit's fetch delivers - the texel class and the
	 * plane count, SGX_TEXKEY() - which decides how the sample is
	 * unpacked and how many state blocks the unit takes. */
	unsigned char *cls_key;
	unsigned ncls_key;
	/* And which units wrap to a border colour, done in the program: the
	 * unit has no working border mode for an arbitrary texture. */
	struct sgx_border_unit *border_key;
	unsigned nborder_key;
	/* The view sizes a texture size query was folded to, SGX_TXQ_DW
	 * floats a unit, and the units the program queries */
	float *txq_key;
	unsigned ntxq_key;
	uint32_t txq_mask;
	/* Per shadow sampler, the comparison the program was lowered with:
	 * 0 for none, else the pipe function plus one, the view swizzle
	 * above it (SGX_CMPKEY). The lowering is in NIR, ahead of the TGSI
	 * kept here, so a change rebuilds from the NIR the pipe keeps. */
	uint32_t *cmp_key;
	unsigned ncmp_key;
	/* The fragment program's NIR when it has a shadow sampler, owned
	 * here so the comparison can be lowered again for another sampler
	 * state; NULL otherwise. */
	void *src_nir;
	/* The sampler units that NIR read through a shadow sampler. Kept
	 * apart from sampler_mask because the lowering can leave no sample
	 * at all - a comparison of ALWAYS is a constant, and the program
	 * that came out had no sampler for the rebuild to key on. */
	unsigned shadow_mask;
	/* Which sampler units the program actually reads. A swizzle on a unit
	 * it never samples changes nothing about it, and comparing those too
	 * rebuilt every program on every draw. */
	unsigned sampler_mask;
	uint64_t *code;			/* code_cap entries, grown on demand */
	unsigned code_cap;
	unsigned ninsns;
	/* How many outputs a vertex program writes. The MTE emits four dwords
	 * per output, and group 10 has to name that count or the fragment
	 * task waits for dwords the vertex stage never sends. */
	unsigned nvtxout;

	/* What the driver must provide before the program runs. */
	unsigned ntemps;		/* r registers it uses            */
	unsigned nprimattr;		/* pa registers it reads          */
	/* A dual source blend's second colour: the register the program left
	 * it in, and whether it declared one at all. It is never written to
	 * the pixel - the blend reads it as SOP3's src0 - so it costs a quad
	 * of temporaries and nothing else. */
	unsigned src1_reg;
	int has_src1;
	unsigned nsecattr;		/* sa registers it expects filled */
	unsigned nuniform;		/* uniforms the program reads */
	/* Where each uniform sits in the bank and how wide it is. Mesa lays
	 * constants out a vec4 apiece; the bank packs them to the components
	 * actually read, so uploading means gathering into this. Both hold
	 * nuniform entries and are released by sgx_shader_fini(). */
	unsigned char *uni_base;
	unsigned char *uni_width;
	/* Ends by selecting against o0's incoming value (it discards), so the
	 * draw needs the read-modify-write object type. */
	unsigned uses_kill;
	/* A build without the kills, run while the constants leave none of
	 * them reachable (sgx_killspec.c); gen names each compile, so one
	 * built for an older compile of this program is rebuilt. */
	struct sgx_shader *nokill;
	unsigned gen, nokill_gen;
	unsigned char nokill_bad;
	/* Builds with the IFs the bound constants decide resolved
	 * (sgx_branch_spec), each valid while its key constants hold */
	struct sgx_cspec *cspec;
	unsigned cspec_gen, ncspec;
	/* The build with its colour input read as 1.0, for a draw whose every
	 * vertex colour is white: nothing is iterated for it. */
	struct sgx_shader *white;
	unsigned white_gen;
	unsigned char white_bad;
	/* Punch-through with visibility feedback (SGX_PT): where phase 1
	 * starts, in instructions, and the pool dword the two feedback words
	 * go in. Zero phase 1 is the old single-phase form. */
	unsigned pt_phase1, pt_pool_dw;
	/* the last instruction carries the closing move (uir_codegen_result) */
	unsigned end_fold, end_fold_reg;
	uint64_t end_fold_word;
	/* A sample in this program packs its coordinate to f16 in a
	 * temporary, which the unit ignores - every pixel reads texel
	 * (0,0). Reported so a flat fill is a line in the log rather than
	 * a picture to be puzzled over. */
	unsigned coord_f16;
	/* What the frame must iterate for this program: which coordinate sets
	 * the record carries, how wide they are, and which are sampled. */
	struct xpsb_attribs attribs;
	int fragcoord_set;	/* which set carries gl_FragCoord, or -1 */
	/* The input carrying gl_FrontFacing, or -1. It takes no set: the
	 * program reads the ISP's backface bit itself, and which winding is
	 * front is baked in as face_key (sgx_shader_face_swap()), so a
	 * change of glFrontFace rebuilds it the way an sRGB view does. */
	int face_in;
	unsigned face_key;
	/* The program combines texels, colours and constants by products,
	 * which run in 8 bits while every operand is in [0,1]: clamp_key says
	 * whether they were when this form was built. */
	int modulate;
	unsigned clamp_key;
	/* The half-float pass this build packs for, sgx_shader_f16_out(),
	 * and the builds for each pass of a program kept for an ordinary
	 * target: sgx_fs_f16(). */
	unsigned f16_key;
	struct sgx_shader *f16v[2];
	unsigned f16v_gen[2];
	/* A variant built from another program's keys, whose builds use them */
	const struct sgx_shader *key_src;
	/* Built in the 8-bit form with its colour packed: that dword is a
	 * factor as it stands, so the record carries it in a texel's order. */
	int colour_u8;
	/* The constants it reads, one bit each, and whether a COLOR input. */
	uint32_t modulate_consts;
	int modulate_colour;
	/* How many texture units sample each input, indexed by TGSI input. */
	unsigned char tex_units[16];
	/* Each input's own semantic and semantic index, as TGSI names them.
	 * The record is filled from the vertex program's outputs, and which
	 * output feeds which input is a question about semantics: matching
	 * them by position instead assumes the two stages declare things in
	 * the same order, which nothing requires. */
	unsigned char in_sem[16];
	unsigned char in_sem_idx[16];
	/* TGSI_PARSE_INTERP_* per input, 0 where undeclared */
	unsigned char in_interp[16];
	unsigned nin;
	/* The texture unit iterates the coordinate and hands over a texel;
	 * clear when the program samples for itself, which needs the unit's
	 * state in the secondary attribute bank instead. */
	unsigned tex_preiterated;
	/* Mesa packs a scalar varying in with a texture coordinate, so one
	 * varying has to serve as both the unit's coordinate and a value the
	 * program reads. A sampled set is three floats projected - its third
	 * component is the divisor - so the two cannot share one set. The
	 * varying is given one four-float set that is both sampled and
	 * iterated: the record carries the coordinate, then the one component
	 * the program reads, then a divisor of one. coord_c names the three
	 * original components in that order, coord_split_set the set. -1 when
	 * the varying is a coordinate and nothing else. */
	/* The sets were built with the sampled one first, so the texture issue
	 * leads the primary program the way every captured frame has it. */
	int sets_swapped;
	/* Which fragment input feeds each coordinate set. Sampled sets are
	 * numbered first, because the set index is the texissue the frame
	 * hands the texture unit and the captured two-unit frame samples sets
	 * 0 and 1 - a coordinate pushed to set 2 by an iterated colour ahead
	 * of it was never observed to deliver. */
	uint8_t set_varying[XPSB_NSET_MAX];
	/* The input handed over as the packed colour, -1 for none. */
	int packed_in;
	/* The program is a pass-through of an interpolated colour and nothing
	 * else - frag_in_is_packed_colour(). Every fixed-function fragment
	 * shader is this, and paired with a transform that writes a colour it
	 * is the shape that stops the part; sgx_pipe_settle_hwtcl() keeps it
	 * off the hardware path. */
	int colour_passthrough;
	/* Which two components of that varying carry the set's coordinate.
	 * Normally 0 and 1; a coordinate Mesa packed behind another sits at
	 * 2 and 3, and the record moves them to the front. */
	uint8_t set_c0[XPSB_NSET_MAX], set_c1[XPSB_NSET_MAX];
	int coord_split_in;
	int coord_split_set;
	unsigned char coord_c[3];

	/* The literal pool, in the dword order the driver uploads. */
	uint32_t pool[UIR_MAX_POOL * 4];
	unsigned pool_dwords;
	unsigned pool_base;		/* first sa register of the pool  */
	/* Where the compiled code reads its sampler state from. Reported by
	 * the backend rather than worked out here: nuniform under-reports, so
	 * a descriptor placed from it landed on a uniform the shader samples
	 * with while the sample read zeros from the block the code names. */
	unsigned smp_base;
	/* Each sampler's first state block and the total the code reads,
	 * from the backend: a unit stored in planes takes one a plane. */
	unsigned char *smp_slot;
	unsigned nsamp, nsmp_slots;

	/* Which of the program's inputs are texture coordinates - a bitmask of
	 * TGSI input indices used as the coordinate of a sample. The frame's
	 * texture unit iterates the coordinate itself, out of the vertex
	 * record's coordinate slot, so the driver has to put the right varying
	 * there and this is how it knows which one. */
	unsigned tex_inputs;

	/* Uniforms materialised as immediates in the code. limm[k] says
	 * instruction limm[k].insn carries uniform dword limm[k].dword, and
	 * the driver patches each one as the values change - which is what
	 * lets a vertex program have more uniforms than an attribute bank
	 * holds. */
	struct uir_limm_ref limm[UIR_MAX_LIMM];
	unsigned nlimm;

	int compiled;
};

/* Releases what the shader allocated. Safe on a zeroed or failed shader, and
 * required before the struct itself is freed. */
void sgx_shader_fini(struct sgx_shader *sh);

enum sgx_shader_status {
	SGX_SHADER_OK = 0,
	SGX_SHADER_TRANSLATE_FAILED,
	SGX_SHADER_CODEGEN_FAILED,
	SGX_SHADER_TOO_BIG,
	SGX_SHADER_NO_END		/* would run on past its last instruction */
};

/* Compile a decoded TGSI program. err, when given, receives a message. */
enum sgx_shader_status
sgx_shader_from_tgsi(struct sgx_shader *sh, int stage,
		     const struct tgsi_insn *insns, unsigned n,
		     const struct uir_binding *bindings, unsigned nbindings,
		     char *err, unsigned errn);

/* The same, told what the shader's declarations said. A vertex program needs
 * it: the record the fragment stage iterates has fixed slots, and which
 * output goes in which is a question about semantics, not about numbering. */
void sgx_shader_prefer_preiterated(int on);
/* Held across a set-compile-clear sequence: the sRGB mask and the iterator
 * preference above are compile-wide, and Mesa compiles from several threads. */
void sgx_shader_compile_lock(void);
void sgx_shader_compile_unlock(void);

/* Which sampler units carry an sRGB view. Set before compiling a fragment
 * program; the conversion GL requires on an sRGB sample is emitted into it,
 * because the part has no sRGB texture format. */
void sgx_shader_srgb_units(unsigned mask);
int sgx_shader_retarget_srgb(struct sgx_shader *sh, unsigned mask);
/* Rebuild a program that reads gl_FrontFacing for the other winding. */
int sgx_shader_retarget_face(struct sgx_shader *sh, unsigned swap);
/* Rebuild a modulate program for vertex colours clamped or not. */
int sgx_shader_retarget_clamp(struct sgx_shader *sh, unsigned clamp);
unsigned sgx_shader_srgb_units_get(void);

/* Which sampler units carry a depth view. The texture unit has no depth
 * format on this core and the ISP stores a 24-bit integer, so the sample
 * comes back as four bytes and the program reassembles the depth. */
void sgx_shader_depth_units(unsigned mask);
int sgx_shader_retarget_depth(struct sgx_shader *sh, unsigned mask);
unsigned sgx_shader_depth_units_get(void);

/* Which units sample a texture whose width or height is not a power of two
 * with a repeating wrap, by axis, so that the program wraps the coordinate
 * itself - the unit's own REPEAT wraps at the padded power of two. One byte
 * per treatment, indexed by texture unit. */
#define SGX_NPOT_REPEAT_S(m)	((m) & 0xffu)
#define SGX_NPOT_REPEAT_T(m)	(((m) >> 8) & 0xffu)
#define SGX_NPOT_MIRROR_S(m)	(((m) >> 16) & 0xffu)
#define SGX_NPOT_MIRROR_T(m)	(((m) >> 24) & 0xffu)
#define SGX_NPOT_KEY(rs, rt, ms, mt)					\
	(((rs) & 0xffu) | (((rt) & 0xffu) << 8) |			\
	 (((ms) & 0xffu) << 16) | (((mt) & 0xffu) << 24))

void sgx_shader_npot_units(unsigned mask);
unsigned sgx_shader_npot_units_get(void);
int sgx_shader_retarget_npot(struct sgx_shader *sh, unsigned mask);
/* Whether a program compiled now reads the face bit inverted: set from the
 * rasterizer's winding and the target's flip, sgx_face_swap_of(). */
void sgx_shader_face_swap(int swap);
void sgx_shader_f16_out(int pass);

/* What a sampled value means is the view's business, not the texture's:
 * GL_ALPHA reads (0,0,0,a) out of the one byte the part fetched and
 * GL_LUMINANCE reads (l,l,l,1). This core has no texture swizzle -
 * SGX_FEATURE_TAG_SWIZZLE is 543 and later - so it belongs in the program,
 * which makes the program depend on the views bound under it.
 *
 * One entry per unit: four channels, three bits each, 0-3 selecting a
 * sampled channel and 4 and 5 the constants zero and one. That is Gallium's
 * own PIPE_SWIZZLE numbering, mapped explicitly rather than assumed. */
#define SGX_SWZ_ZERO		4u
#define SGX_SWZ_ONE		5u
#define SGX_SWZ_CHAN(k, i)	(((k) >> ((i) * 3)) & 7u)
#define SGX_SWZ_MAKE(r, g, b, a) \
	((uint16_t)((r) | ((g) << 3) | ((b) << 6) | ((a) << 9)))
#define SGX_SWZ_IDENTITY	SGX_SWZ_MAKE(0u, 1u, 2u, 3u)

/* Registers one sampler state block takes in the secondary bank:
 * {ctl, fmt, addr}. The backend's SMP_SLOT, which sgx_context.h asserts
 * its own copy against. */
#define SGX_SMP_SLOT_REGS	3u

/* Where a sample of unit `unit`, plane `chunk`, reads its {ctl, fmt, addr}
 * block: the layout the backend laid down, so the descriptor writer and the
 * code cannot disagree about it. nu is how many units the caller means to
 * describe, which only the fallback for a program that reported no layout
 * needs. *nchunks, when given, receives the unit's plane count.
 *
 * The two numbers this returns and the sa register the compiled SMP names
 * are checked against each other by the shader host test: they were four
 * registers apart on the float textures, and the part read the shifted
 * words as an address and faulted. */
unsigned sgx_shader_smp_reg(const struct sgx_shader *sh, unsigned unit,
			    unsigned chunk, unsigned nu, unsigned *nchunks);

void sgx_shader_swz_units(const uint16_t *swz, unsigned n);
int sgx_shader_swz_differs(const struct sgx_shader *sh, const uint16_t *swz,
			   unsigned n);
int sgx_shader_retarget_swz(struct sgx_shader *sh, const uint16_t *swz,
			    unsigned n);

/* What a unit's fetch returns, one byte per unit: the compiler's
 * UIR_TEXCLASS_* in the low nibble and the plane count less one above it.
 * Zero is a packed 8888 texel in one plane, the identity the lookup
 * supplies past the end of an array. */
#define SGX_TEXKEY(cls, chunks)	((unsigned char)((cls) | (((chunks) - 1u) << 4)))
#define SGX_TEXKEY_CLASS(k)	((k) & 0xfu)
#define SGX_TEXKEY_CHUNKS(k)	((((k) >> 4) & 0xfu) + 1u)
void sgx_shader_cls_units(const unsigned char *cls, unsigned n);
int sgx_shader_cls_differs(const struct sgx_shader *sh,
			   const unsigned char *cls, unsigned n);
int sgx_shader_retarget_cls(struct sgx_shader *sh, const unsigned char *cls,
			    unsigned n);

/* A unit whose sampler wraps to the border colour on some axes. The sample
 * is taken with clamp-to-edge and mixed with the colour by the share of its
 * footprint that lies outside the texture; GL_CLAMP clamps the coordinate
 * to [0, 1] first. Zeroed whole, pad included, since keys are compared as
 * memory. */
struct sgx_border_unit {
	unsigned char axes;	/* bit 0 s, 1 t, 2 r                  */
	unsigned char clamp;	/* of those, GL_CLAMP's               */
	unsigned char linear;	/* filtered, else nearest             */
	unsigned char rect;	/* coordinates in texels, not [0, 1]  */
	float size[3];		/* texels of the base level per axis  */
	float rgba[4];
};
void sgx_shader_border_units(const struct sgx_border_unit *b, unsigned n);
int sgx_shader_border_differs(const struct sgx_shader *sh,
			      const struct sgx_border_unit *b, unsigned n);
int sgx_shader_retarget_border(struct sgx_shader *sh,
			       const struct sgx_border_unit *b, unsigned n);

/* A texture size query: width, height, depth and levels of a unit's view,
 * folded into the program as constants and rebuilt when they change. */
#define SGX_TXQ_DW 4u
void sgx_shader_txq_sizes(const float *sz, unsigned n);
int sgx_shader_txq_differs(const struct sgx_shader *sh, const float *sz,
			   unsigned n);
int sgx_shader_retarget_txq(struct sgx_shader *sh, const float *sz,
			    unsigned n);
/* Whether the stages have native integers (SGX_INTEGERS) */
int sgx_integers(void);

/* A shadow sampler's key: the comparison plus one in the low byte, the
 * view swizzle above it; zero for a unit with no comparison. */
#define SGX_CMPKEY(func, swz)	((uint32_t)(((func) + 1u) | ((uint32_t)(swz) << 8)))
#define SGX_CMPKEY_FUNC(k)	(((k) & 0xffu) - 1u)
#define SGX_CMPKEY_SWZ(k)	((uint16_t)((k) >> 8))
int sgx_shader_cmp_differs(const struct sgx_shader *sh, const uint32_t *cmp,
			   unsigned n);
void sgx_shader_vtx_layout(const unsigned char *sem, const unsigned char *idx,
			   const unsigned char *slot, unsigned n);

/* The same with the emitted dword each output starts at, so a coordinate set
 * narrower than four floats does not leave the sets behind it where the
 * iterator does not read them. */
void sgx_shader_vtx_layout_dw(const unsigned char *sem,
			      const unsigned char *idx,
			      const unsigned char *slot,
			      const unsigned char *dw, unsigned n);
void sgx_shader_vtx_pack_colour(int on);

enum sgx_shader_status
sgx_shader_from_tgsi_io(struct sgx_shader *sh, int stage,
			const struct tgsi_insn *insns, unsigned n,
			const struct uir_binding *bindings, unsigned nbindings,
			const struct tgsi_io *io, char *err, unsigned errn);

const char *sgx_shader_status_name(enum sgx_shader_status st);

#endif
