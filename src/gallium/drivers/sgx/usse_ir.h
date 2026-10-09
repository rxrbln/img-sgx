/*
 * usse_ir.h - shared IR contract for the SGX535 USSE compiler
 *
 * This header is the interface between the three halves of the compiler:
 * the GLSL ES front end and the fixed-function generator both PRODUCE it,
 * the backend CONSUMES it. It is deliberately fixed: change it only by
 * agreement, because three independent implementations depend on it.
 *
 * Design notes:
 *  - Vector-first. SGX535 is a 4-wide float unit with per-channel write
 *    masks and source swizzles, so the IR keeps vectors intact rather than
 *    scalarising and asking the backend to re-vectorise.
 *  - Virtual registers, unbounded. The backend allocates to the real banks
 *    (temporary r, primary attribute pa, secondary attribute sa, output o).
 *  - Not SSA. Straight-line GL shaders gain little from it and the backend
 *    needs live ranges, not phi nodes. Blocks exist for control flow only.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef USSE_IR_H
#define USSE_IR_H

#include <stdint.h>
#include <stddef.h>

#define UIR_MAX_SRC 4
/* Uniform vec4s a program may name. */
#define UIR_MAX_UNIFORM 64

/* Register classes. The backend maps UIR_REG_VIRT onto real banks; the other
 * classes are fixed by the hardware ABI and must not be reallocated. */
enum uir_regclass {
	UIR_REG_VIRT = 0,	/* virtual, backend-allocated                */
	UIR_REG_IN,		/* shader input: pa bank (iterated/attribute)*/
	UIR_REG_UNIFORM,	/* constant: sa bank, PDS-loaded             */
	UIR_REG_OUT,		/* shader output: position / colour          */
	UIR_REG_IMM,		/* literal, see uir_ref.imm                  */
	UIR_REG_TEXCOORD,	/* iterated texture coordinate set           */
	UIR_REG_SAMPLER		/* texture unit index, SMP operand only      */
};

/* Scalar type of a value. SGX535 has native f32 plus packed integer formats;
 * GLSL ES 1.00 needs only float/int/bool, but the packed types matter for
 * texture results and for the blend/combine chain, which runs in i8. */
enum uir_type {
	UIR_F32 = 0,
	UIR_I32,
	UIR_I16,
	UIR_I8,		/* the fixed-function combine chain works here */
	UIR_I10
};

/* One operand. A swizzle is 8 bits, 2 per channel, selecting src channel
 * 0..3 for dst channel x,y,z,w -- identity is 0xe4 (w=3,z=2,y=1,x=0). */
struct uir_ref {
	enum uir_regclass cls;
	uint32_t index;		/* register number within the class      */
	uint8_t swizzle;	/* 0xe4 = .xyzw identity                 */
	uint8_t negate;		/* apply unary minus after swizzle       */
	uint8_t absolute;	/* apply abs() before negate             */
	/* Valid only when cls == UIR_REG_IMM. Integer ops read immu: a float
	 * copy can quiet an int that happens to be a signalling NaN pattern. */
	union {
		float imm[4];
		uint32_t immu[4];
	};
};

enum uir_op {
	UIR_NOP = 0,
	UIR_MOV,
	UIR_ADD, UIR_SUB, UIR_MUL, UIR_MAD,	/* MAD = a*b + c           */
	UIR_MIN, UIR_MAX,
	UIR_FRC, UIR_FLOOR,
	UIR_RCP, UIR_RSQ, UIR_LOG2, UIR_EXP2, UIR_SQRT,
	UIR_DP3, UIR_DP4,			/* replicate to dst mask   */
	UIR_CROSS, UIR_NRM,
	UIR_SLT, UIR_SGE, UIR_SEQ, UIR_SNE,	/* 1.0 / 0.0 result        */
	UIR_CMP,				/* src0 < 0 ? src1 : src2  */
	UIR_TEX,		/* sample: src0 = coord, src1 = UIR_REG_SAMPLER */
	UIR_TEXPROJ,		/* as TEX, coord divided by .w                  */
	UIR_TEXLOD,		/* as TEX, src2.x = explicit LOD                */
	UIR_KILL,		/* discard if src0 < 0 (alpha test, discard)    */
	UIR_EMIT,		/* emit the shader output; backend places it    */
	UIR_BR,			/* unconditional, target = branch_target        */
	UIR_BRC,		/* branch if src0 != 0                          */
	UIR_LABEL,
	UIR_RET,
	/* Screen-space derivatives. The part has them - DSX and DSY, group
	 * 0x04 - and Imagination's own compiler emits "fdsx r0, r0, r0" for
	 * dFdx, both sources the same register, which is the form below. */
	UIR_DDX, UIR_DDY,
	/* The face the fragment belongs to, as a float: +1.0 where bit 0 of
	 * the USE's BFCONTROL register is clear, -1.0 where it is set. Read
	 * the way the vendor's compiler reads it (usc2/icvt_f32.c
	 * UF_MISC_FACETYPE), so it needs no varying; which winding sets the
	 * bit is the driver's to say (sgx_face_swap_of(), measured). */
	UIR_FACE,
	/* As TEX, src2.x = a LOD bias the unit adds to the level it computed
	 * (the SMP's LODM_BIAS mode; TEXLOD is LODM_REPLACE). */
	UIR_TEXBIAS,
	/* 32-bit integer ops, per channel, no source modifiers. Compares
	 * write ~0 or 0, the Gallium boolean. */
	UIR_IADD, UIR_IMUL, UIR_UMAD, UIR_INEG, UIR_IABS, UIR_ISSG,
	UIR_AND, UIR_OR, UIR_XOR, UIR_NOT,
	UIR_SHL, UIR_ISHR, UIR_USHR,
	UIR_IMIN, UIR_IMAX, UIR_UMIN, UIR_UMAX,
	UIR_ISLT, UIR_ISGE, UIR_USLT, UIR_USGE, UIR_USEQ, UIR_USNE,
	UIR_UDIV, UIR_UMOD, UIR_IDIV, UIR_IMOD,
	UIR_I2F, UIR_U2F, UIR_F2I, UIR_F2U,
	/* float compares with an integer boolean result */
	UIR_FSLT, UIR_FSGE, UIR_FSEQ, UIR_FSNE,
	UIR_UCMP,		/* src0 != 0 ? src1 : src2, bitwise      */
	/* Lowered by the driver, which knows the sizes: texelFetch at the
	 * integer coordinate and level in src0 (xyz, w), textureSize at the
	 * level in src0.x. src1 is the sampler. */
	UIR_TXF, UIR_TXQ,
	UIR_OP_COUNT
};

/* Whether an op reads its sources as integers. */
static inline int uir_op_int_src(enum uir_op op)
{
	return (op >= UIR_IADD && op <= UIR_IMOD) || op == UIR_I2F ||
	       op == UIR_U2F || op == UIR_UCMP;
}

struct uir_insn {
	enum uir_op op;
	enum uir_type type;	/* precision the op runs at              */
	struct uir_ref dst;
	uint8_t writemask;	/* bit0=x .. bit3=w; 0xf = all           */
	uint8_t saturate;	/* clamp result to [0,1]                 */
	struct uir_ref src[UIR_MAX_SRC];
	unsigned nsrc;
	uint32_t branch_target;	/* label id for UIR_BR / UIR_BRC         */
	uint32_t label_id;	/* for UIR_LABEL                         */
	/* Coordinate components a UIR_TEX* reads: 3 for a volume or a
	 * cube, else two (zero is two, so an emitted sample need not say). */
	uint8_t tex_dim;
	const char *comment;	/* optional, carried into asm output     */
};

enum uir_stage {
	UIR_STAGE_VERTEX = 0,
	UIR_STAGE_FRAGMENT
};

/* Declares what the shader expects the driver to have set up: which pa
 * registers hold which iterated value, which sa registers hold which
 * uniform. The driver needs this to build the PDS program, so it is part
 * of the compiler's output, not a side note. */
struct uir_binding {
	enum uir_regclass cls;
	uint32_t index;		/* register index within the class       */
	uint32_t slot;		/* attribute slot / uniform offset       */
	uint8_t components;	/* 1..4                                  */
	const char *name;	/* may be NULL for fixed-function        */
};

struct uir_shader {
	enum uir_stage stage;
	struct uir_insn *insns;
	size_t ninsns;
	size_t insns_cap;

	struct uir_binding *bindings;
	size_t nbindings;
	size_t bindings_cap;

	uint32_t nvirt;		/* number of virtual registers used      */
	uint32_t next_label;

	/* Fragment only: set if the shader can discard, which forces the
	 * backend to keep the depth write until after the kill. */
	uint8_t uses_kill;
};

/* --- construction helpers; implemented in usse_ir.c ------------------- */

struct uir_shader *uir_shader_new(enum uir_stage stage);
void		   uir_shader_free(struct uir_shader *s);
struct uir_insn	  *uir_emit(struct uir_shader *s, enum uir_op op);
uint32_t	   uir_alloc_virt(struct uir_shader *s);
uint32_t	   uir_alloc_label(struct uir_shader *s);
int		   uir_add_binding(struct uir_shader *s,
				   const struct uir_binding *b);

/* Reference builders. */
struct uir_ref	   uir_reg(enum uir_regclass cls, uint32_t index);
struct uir_ref	   uir_imm4(float x, float y, float z, float w);
struct uir_ref	   uir_imm1(float v);
struct uir_ref	   uir_swz(struct uir_ref r, uint8_t swizzle);
struct uir_ref	   uir_neg(struct uir_ref r);

#define UIR_SWZ(x, y, z, w)  ((uint8_t)((x) | ((y) << 2) | ((z) << 4) | ((w) << 6)))
#define UIR_SWZ_XYZW	     UIR_SWZ(0, 1, 2, 3)	/* 0xe4 */
#define UIR_SWZ_XXXX	     UIR_SWZ(0, 0, 0, 0)
#define UIR_SWZ_WWWW	     UIR_SWZ(3, 3, 3, 3)

/* Text form, for tests and for eyeballing front-end output. Round-trips:
 * uir_print then uir_parse must produce an identical shader. */
int		   uir_print(const struct uir_shader *s, char *buf, size_t n);
struct uir_shader *uir_parse(const char *text, char *err, size_t errn);

/* Structural validation: operand counts, mask/swizzle sanity, undefined
 * register reads, branches to missing labels. Returns 0 on success. */
int		   uir_validate(const struct uir_shader *s,
				char *err, size_t errn);

/* --- backend entry point ---------------------------------------------- */

struct uir_codegen_opts {
	int optimise;		/* 0 = none, 1 = peephole, 2 = full      */
	int max_temps;		/* hardware temp budget; 0 = default      */
	int allow_dual_issue;
	/* The fragment output is already in the render target's format, so
	 * ending the program is a move rather than a float-to-unorm8 pack.
	 * Which applies depends on how the attributes are delivered: the
	 * captured frame hands the fragment program a packed 8888 dword in a
	 * primary attribute, and packing that again produces nonsense. */
	int frag_out_packed;
	/* A half-float target stored as two planes, rendered one per pass:
	 * 1 packs x and y as an f16 pair into the output, 2 packs z and w. */
	int frag_out_f16;
	/* The program only moves and multiplies pre-fetched 8888 texels and
	 * colours, constants and immediates known to lie in [0,1]: each output
	 * channel is built as a product of packed dwords by masked sopwm,
	 * instead of unpacking to floats and packing back. */
	int frag_modulate;
	/* Punch-through with visibility feedback, the vendor's form: a PCOEFF
	 * preamble, the program's discard reaching the ISP through ATST8 at
	 * the end of phase 0, and a one-instruction phase 1. frag_pt_pa is
	 * the first of the three primary attributes the plane-coefficient
	 * iteration fills; it has to be at least one. The two feedback words
	 * take a quad of the literal pool, which the driver writes per draw. */
	int frag_pt;
	unsigned frag_pt_pa;
	/* The value came out of the record's packed colour, which the MTE
	 * packs in the opposite byte order to the one the pack path writes
	 * for the target - so this program's pack runs reversed. Only a
	 * pass-through of that colour sets it; everything else, including
	 * every program that computes, keeps the ordinary order. */
	int frag_out_reverse;
	/* The texel is not sampled by the program. On the frame this driver
	 * builds, the texture unit samples per fragment and the result is
	 * delivered as a primary attribute - pa0 is the iterated colour and
	 * pa[1 + u] is unit u's texel, measured on a two-unit frame. A TEX is
	 * then a read of that register rather than an SMP, and the coordinate
	 * is the iterated one, so a computed coordinate has no path and is
	 * refused rather than sampled at the wrong place.
	 *
	 * Zero keeps the general form: the program issues SMP itself. */
	/* Pack the pixel red first. The record a hardware vertex program
	 * writes carries the colour in the order the shader computed it,
	 * where the draw module's record carries it blue first. */
	int frag_out_rgba;
	int frag_tex_preiterated;
	/* Which primary attribute unit 0's texel arrives in. One, measured on
	 * the captured frame; the field exists so the driver can sweep it on
	 * hardware rather than the number being written in twice. */
	int frag_tex_pa_base;
	/* The texture issue whose texel sampler n reads, when
	 * frag_tex_slot_set: texels follow issue order, and a program that
	 * samples only unit 1 has its one texel from issue 0. */
	unsigned char frag_tex_slot[32];
	int frag_tex_slot_set;
	/* Inputs delivered as one packed 8888 dword rather than four floats,
	 * by index. The frame hands a varying over that way for a good deal
	 * less than it costs to iterate it as a coordinate set - measured, the
	 * same scene renders in 5 ms against 106 - but a program that computes
	 * with the value needs floats, so each one is unpacked into a quad of
	 * temporaries at entry and read from there. */
	unsigned frag_in_packed;
	/* Inputs the iterator delivers as half floats rather than as one
	 * register a component, by index. The DOUTI's USEFORMAT field says
	 * F16, two components share a register, and the value keeps a float's
	 * range - so unlike a packed 8888 varying this one can carry a
	 * computed quantity. The unpack is the same shape: a quad of
	 * temporaries at entry, read from there. An index may not be in both
	 * this and frag_in_packed. */
	unsigned frag_in_f16;
	/* The record's colour slot is packed low byte first for a varying the
	 * draw module reorders into it, and in the shader's own order for one
	 * the frame iterates onto its own DOUTI. The unpack has to follow. */
	int frag_packed_rgba;
	/* Write the colour output in the order the record's colour slot is
	 * packed from - blue first, the draw module's order. The slot stays
	 * four floats: the MTE reads the base colour as F32 x4 and the
	 * iterator packs it into the one dword a packed-colour issue
	 * delivers. Set only for a transform paired with a fragment program
	 * that takes a packed colour. */
	int vtx_pack_colour;
	/* Where each fragment input sits in the primary attribute bank. The
	 * default is four registers per input, which is right when every
	 * input is an iterated vector; it is wrong the moment the frame
	 * delivers a packed colour (one register) or a sampled texel (one)
	 * alongside them, so the driver hands the real bases in. Zero entries
	 * with frag_in_bases clear keep the default. */
	unsigned char frag_in_base[16];
	int frag_in_bases;
	/* Where a vertex program's uniforms live. The fragment stage reads
	 * them out of the secondary attribute bank, which a secondary PDS
	 * program fills; the vertex stage has no such program in the captured
	 * frame, and the stock driver instead has the vertex PDS DMA them
	 * into the primary attributes just past the vertex record. Non-zero
	 * puts uniform i at pa[base + 4*i]; zero keeps the sa form. */
	int vtx_uniform_pa_base;
	/* Where each vertex output goes. The record the fragment stage
	 * iterates has fixed slots - position, colour, coordinate - and a
	 * shader's outputs are numbered in declaration order, which is not
	 * the same thing. Output i is emitted to o[4 * vtx_out_slot[i]] when
	 * vtx_out_slots is non-zero; otherwise output i goes to o[4 * i]. */
	/* A vertex program has no literal pool it can reach: the pool lives in
	 * the secondary attribute bank and this stage has nothing that fills
	 * it. Set for any vertex program, whatever bank its uniforms are in,
	 * so that an immediate is resolved to the hardware's own 0.0 and 1.0
	 * or refused - never placed in a pool the driver would then have to
	 * upload somewhere. */
	int vtx_no_literal_pool;
	/* Materialise a vertex program's uniforms as LIMM immediates in the
	 * instruction stream rather than reading them from an attribute bank.
	 * The primary bank is 32 registers deep and the vertex record is in
	 * front of them, which caps a program at eighteen uniform dwords; the
	 * secondary bank is not reachable on this stage. An immediate needs no
	 * register at all, and the driver rewrites the program every flush
	 * anyway, so it can patch the values in without recompiling - the
	 * result reports where they sit. */
	int vtx_uniform_limm;
	/* How many output slots the MTE emits per vertex, which is the
	 * record's width in quads. The backend fills the ones the program
	 * does not write: the part emits them whatever they hold. Zero means
	 * the caller does not know and only the gaps below the highest
	 * written slot are filled. */
	unsigned vtx_out_slots_emitted;
	unsigned char vtx_out_slot[16];
	int vtx_out_slots;
	/* Where each vertex output starts, in emitted dwords. The slot map
	 * above puts output i at 4 * slot, which is a quad per slot; the
	 * iterator instead packs the coordinate sets by their own widths
	 * behind the eight fixed dwords, so the two only agree while every
	 * set is four wide. This carries the packed offset so they agree for
	 * any width. Used when vtx_out_dwords is non-zero. */
	unsigned char vtx_out_dw[16];
	int vtx_out_dwords;
	/* What each sampler unit's fetch delivers, so the backend can turn it
	 * into four floats. The unit returns one register per plane in the
	 * surface's own form: four bytes for the 8-bit formats (and 4444,
	 * 1555, 565, ETC1, which the TAG expands), one float for F32, one or
	 * two halves for F16 and F1616, and likewise the 16-bit normalised
	 * forms. A format wider than a register is stored as several planes
	 * ("chunks", the DDK's word) each described by a state block of its
	 * own, sampled separately - sgx535pixfmts.h has RGBA32F as four F32
	 * chunks and RGBA16F as two F1616. Both arrays hold ntex_units
	 * entries and are the caller's; unit u past the end, or a NULL
	 * array, is U8888 in one chunk. */
#define UIR_TEXCLASS_U8888	0
#define UIR_TEXCLASS_F32	1
#define UIR_TEXCLASS_F16	2
#define UIR_TEXCLASS_F1616	3
#define UIR_TEXCLASS_U16	4
#define UIR_TEXCLASS_S16	5
#define UIR_TEXCLASS_U1616	6
#define UIR_TEXCLASS_S1616	7
	const unsigned char *tex_class;
	const unsigned char *tex_chunks;
	unsigned ntex_units;
	/* Fuse pairs of single-iteration multiply-adds into EFO instructions.
	 * Zero follows SGX_EFO in the environment, which is how the driver
	 * reaches it and which is off unless it is set; 1 turns the pass on
	 * and -1 off whatever the environment says, so a test can compile the
	 * same shader both ways in one process. */
	int efo;
};

#define UIR_MAX_LIMM	128u
/* A limm ref whose dword carries this bit names a sampler state word, index
 * SMP_SLOT * slot + word, rather than a uniform dword: a vertex program has
 * no secondary bank, so it loads its texture state as immediates. */
#define UIR_LIMM_SMP	0x80000000u

/* Where a uniform's four LIMM instructions sit, when they were materialised
 * into the instruction stream: instruction `insn` carries uniform dword
 * `dword`. The driver patches each one's immediate as the values change. */
struct uir_limm_ref {
	uint32_t insn, dword;
};

/* Literal pool. A compiled shader does not carry its constants inline: it
 * reads them out of the secondary attribute bank, and the driver has to have
 * put them there before the program runs (a secondary PDS program does it,
 * see work/uniform-abi/). One entry is one vec4 occupying sa_count
 * consecutive sa registers starting at sa_base; bits[] is the value in the
 * exact dword order the driver uploads. */
#define UIR_MAX_POOL	64

/* The secondary attribute bank, in 32-bit registers: uniforms, the per-sampler
 * state blocks and the literal pool all come out of it
 * (EURASIA_USE_SECATTR_BANK_SIZE). */
#define UIR_SA_BANK	128

struct uir_literal {
	float	 v[4];		/* the constant, as the compiler saw it   */
	uint32_t bits[4];	/* v[] as raw IEEE-754 dwords, low first  */
	uint32_t sa_base;	/* first secondary attribute register     */
	uint32_t sa_count;	/* registers occupied; 4 in this backend  */
};

/* Emits 64-bit USSE instructions into out[], returns the count written,
 * or negative on failure. The backend also fills the PDS-relevant register
 * counts the driver needs to build its data segment, and the literal pool
 * the driver must upload into the secondary attributes. */
struct uir_codegen_result {
	uint32_t ntemps;	/* r registers used                       */
	/* Where a fragment program's second colour ended up, for a dual
	 * source blend to name. A fragment output is a temporary here - the
	 * pixel is written by the epilogue - so the second one is simply
	 * another temporary, and it never reaches the pixel back end at all:
	 * the blend reads it as SOP3's src0. has_src1 is zero for the usual
	 * program, which declares one output. */
	uint32_t src1_reg;
	uint32_t has_src1;
	uint32_t nprimattr;	/* pa registers read                      */
	/* Under frag_pt: where phase 1 starts, in instructions, and the dword
	 * of the pool the two feedback words go in. */
	uint32_t pt_phase1;
	uint32_t pt_pool_dw;
	/* The closing move folded into the last instruction: that
	 * instruction as it was, writing end_fold_reg, for a blend to splice */
	uint32_t end_fold, end_fold_reg;
	uint64_t end_fold_word;
	uint32_t nsecattr;	/* sa registers the driver must provide   */
	uint32_t ninsns;

	/* The constant pool. Deduplicated, allocated above the uniforms and
	 * the per-sampler state blocks, so pool_base is where the driver's
	 * upload starts and pool_dwords is how much of it there is. */
	struct uir_literal pool[UIR_MAX_POOL];
	uint32_t npool;		/* entries in pool[]                      */
	uint32_t pool_base;	/* sa register of pool[0]                 */
	/* Where the per-sampler state blocks start, which is where the SMP
	 * instructions this codegen emitted read them from. The driver cannot
	 * infer it: nuniform is the count the program declares and it
	 * under-reports, so a descriptor placed from it landed on a uniform
	 * the shader samples with and the sample read zeros from the block
	 * the code actually names. */
	uint32_t smp_base;	/* sa register of sampler 0's block       */
	/* One state block per chunk, unit-major: sampler u's chunk k reads
	 * block smp_slot[u] + k, at smp_base + 3 * that. nsamp entries,
	 * released by uir_codegen_result_fini(); nsmp_slots is the total. */
	unsigned char *smp_slot;
	uint32_t nsamp, nsmp_slots;
	uint32_t pool_dwords;	/* dwords to upload, 4 * npool            */
	/* Uniforms the program reads, in quads. A fragment program's uniform
	 * i is sa[4 * i], below the sampler blocks and the pool, so the driver
	 * has to upload this much before them. */
	uint32_t nuniform;
	/* Where each uniform sits in the secondary attribute bank and how many
	 * registers it takes. Uniforms are packed to the components they are
	 * read through rather than a quad apiece, so the driver has to gather
	 * them into this layout instead of copying the block. Both hold
	 * nuniform entries and are released by uir_codegen_result_fini(). */
	uint8_t *uni_base;
	uint8_t *uni_width;

	/* Uniforms materialised as immediates, when vtx_uniform_limm was on.
	 * They are emitted first and in order, so instruction 4 * i + c
	 * carries uniform dword 4 * i + c, but the map is reported rather
	 * than assumed. */
	struct uir_limm_ref limm[UIR_MAX_LIMM];
	uint32_t nlimm;

	/* The program discards, and ends by selecting between the pixel it
	 * computed and o0's incoming value. The driver has to draw it with the
	 * read-modify-write object type so that o0 arrives holding the
	 * destination. */
	uint32_t uses_kill;

	/* The program samples with a coordinate it packed to f16 in a
	 * temporary. The unit ignores that operand and stays at texel
	 * (0,0), so every pixel of the draw comes back one colour
	 * (work/smp-reverse README section 4). A computed coordinate goes
	 * as f32 registers now, so only SGX_SMP_F16_COORD asks for this;
	 * the flag stays so the driver can say what the escape costs. */
	uint32_t coord_f16;
};

/* Releases what a result carries. Safe on a zeroed result and on one from a
 * failed codegen, and idempotent. */
void uir_codegen_result_fini(struct uir_codegen_result *res);

int uir_codegen(const struct uir_shader *s,
		const struct uir_codegen_opts *opts,
		uint64_t *out, size_t out_cap,
		struct uir_codegen_result *res,
		char *err, size_t errn);

#endif /* USSE_IR_H */
