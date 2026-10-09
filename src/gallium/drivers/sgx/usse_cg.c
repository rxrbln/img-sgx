/*
 * usse_cg.c - instruction selection, register allocation and code emission
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "usse_backend.h"

#define QUAD		4		/* hardware registers per IR value */
#define NOREG		0xFFFFFFFFu
#define DEFAULT_TEMPS	64
/* Scratch quads a lowering may name; see scratch_q(). */
/* Four for the lowerings, and one more reserved for the write-after-read fix
 * in emit_vec() - which runs inside a lowering and so must not take a quad
 * that lowering is still holding. */
#define SCRATCH_QUADS	5u
#define SCRATCH_WAR	4u
/* Registers a sampler's state block takes in the sa bank: {ctl, fmt, addr}.
 * Must match SGX_SMP_SLOT in the driver. */
#define SMP_SLOT	3u

/* MOE per-slot request: increment 1, increment 0, or a swizzle. */
#define MOE_INC1	0x0000
#define MOE_INC0	0x0001
#define MOE_SWZ(b)	(0x100 | (b))

struct opnd {
	uint8_t bank;
	uint8_t base;
	uint8_t swz;
	uint8_t neg, abs;
};

/* frag_modulate: each channel of a value as a product of packed 8888 sources,
 * every factor read in the channel it is written to. */
#define U8_MAXREG	16u
#define U8_MAXF		4u
enum { U8F_TEX, U8F_FLT, U8F_IMM };
struct u8_fac {
	uint8_t kind;
	uint8_t pa;			/* U8F_TEX: the texel's register    */
	uint8_t byte;			/* U8F_IMM: this channel's value    */
	enum uir_regclass cls;		/* U8F_FLT: the float source        */
	uint32_t index;
};
struct u8_prod {
	unsigned n;			/* no factor at all is one          */
	struct u8_fac f[U8_MAXF];
};
struct u8_reg {
	enum uir_regclass cls;
	uint32_t index;
	unsigned set;			/* channels written                 */
	int flt;			/* unpacked to its float registers  */
	struct u8_prod ch[4];
};

struct cg {
	const struct uir_shader *s;
	struct uir_codegen_opts opts;
	uint64_t *out;
	size_t cap, n;
	struct usse_insn *listing;
	size_t lcap;
	struct usse_layout *lay;
	char *err;
	size_t errn;
	int failed, allow_unlowered, fragment, frag_out_packed;
	int frag_out_rgba;
	int frag_tex_preiterated, frag_tex_pa_base;
	/* Invalid instances of a quad compute too: a derivative or a sample's
	 * level differences across all four */
	int helpers;
	unsigned char frag_tex_slot[32];
	int frag_tex_slot_set;
	int vtx_uniform_pa_base, vtx_no_pool, vtx_limm, frag_in_bases;
	int vtx_imm;		/* materialise immediates as LIMM      */
	uint32_t uni_temp;		/* scratch quads the uniforms land in */
	uint32_t uni_live[UIR_MAX_UNIFORM];	/* where uniform i is, this insn */
	uint32_t imm_live[UIR_MAX_SRC];	/* where source k's immediate is */
	const struct uir_ref *cur_src;	/* this instruction's source array */
	unsigned uni_used;		/* scratch quads taken, this insn */
	struct uir_limm_ref limm[UIR_MAX_LIMM];
	uint32_t nlimm;
	const unsigned char *vtx_out_slot;
	const unsigned char *vtx_out_dw;
	/* Which o[] slots the program writes. The MTE emits every dword up to
	 * the highest one, so a slot skipped between two written ones is
	 * still sent - as whatever the register held. */
	uint32_t out_slot_written;

	uint32_t *vbase, *vfirst, *vlast;
	uint8_t *vwidth;
	uint8_t *vused;		/* components any def writes or any read selects */
	uint8_t *uni_reach;	/* components of each uniform that are read */
	uint8_t *uni_umask;	/* which components those reads actually select */
	uint8_t *uni_base;	/* sa register each uniform starts at */
	uint32_t uni_cap;	/* entries each of the three holds */
	uint32_t uni_regs;	/* registers the uniforms take together */
	int relax_budget;	/* measuring pass: do not enforce max_temps */
	uint32_t *scratch_at;	/* scratch base per instruction */
	uint32_t *scratch_need;	/* registers of scratch each one reaches */
	uint8_t *scratch_w;	/* per instruction, per quad: width reached */
	uint32_t scratch_base[SCRATCH_QUADS];	/* this instruction's quads */
	uint8_t scratch_qwidth[SCRATCH_QUADS];	/* widths, this instruction */
	int scratch_placed;	/* quads have bases of their own */
	uint32_t outreg_hole;	/* fragment output stand-in, or NOREG */
	uint32_t *vorder;	/* values by where their range starts */
	uint32_t fixed_top;	/* first register above the whole-program areas */
	uint32_t nvirt;

	uint32_t nin, ntc, nuni, nout, nsamp;
	uint32_t coord_f16;	/* a sample took the packed-f16 coordinate */
	uint32_t tc_base;		/* pa base of the first texcoord set */
	uint32_t smp_base;		/* sa base of sampler 0's block */
	/* Quad of temporaries each packed input is unpacked into, or NOREG. */
	uint32_t in_unpack[16];
	uint32_t ntemps, npa, nsa;

	struct uir_literal pool[UIR_MAX_POOL];
	uint8_t pool_scalar[UIR_MAX_POOL];	/* quad holds shared scalars */
	uint8_t pool_used[UIR_MAX_POOL];	/* which components are taken */
	uint8_t pool_spill[UIR_MAX_POOL];	/* materialised, not banked */
	uint32_t pool_reads[UIR_MAX_POOL];	/* reads, to pick the spill */
	uint8_t last_op;		/* what the previous slot holds     */
	uint8_t in_war_fix;		/* emit_vec() is already fixing one */
	uint32_t pairfix;		/* padding inserted to split pairs  */
	/* Samples whose wait is deferred to the first use of their result:
	 * the register each writes and the DRC it counts on */
	struct { uint8_t bank, num; } pend[14];
	unsigned npend, pend_drc[2], drc_next, flushing;
	uint32_t npool, pool_base;	/* literal pool, sa bank            */
	uint32_t nkept;			/* pool entries the bank holds      */
	int imm_temp;		/* a literal the bank cannot hold goes to a temp */
	uint32_t scratch;		/* base of the scratch registers   */
	uint32_t scratch_regs;		/* how many are allocated          */
	uint32_t scratch_used;		/* most any one instruction took   */
	uint8_t scratch_off[SCRATCH_QUADS];	/* logical quad -> offset    */
	unsigned scratch_nreg;		/* registers handed out, this insn */
	uint32_t fragout;		/* stand-in for the fragment output */
	/* And for the second colour of a dual source blend, when the program
	 * declares one. Never written to the output bank: the blend reads it
	 * where it lies. */
	uint32_t fragout1;
	int has_fragout1;
	/* frag_modulate: the program runs as 8-bit products, its values
	 * tracked here rather than computed, and the output is packed. */
	int u8, mod_done;
	unsigned u8_n;
	struct u8_reg u8_reg[U8_MAXREG];
	uint32_t killreg;		/* discard condition, kept until EMIT */
	int uses_kill, killed;
	/* Punch-through with feedback: the pool entry holding the two
	 * feedback words, their sa register, and where phase 1 starts. */
	int pt;
	uint32_t pt_poolidx, pt_sa, pt_phase1;

	uint16_t moe[4];
	int moe_known;
	/* What the next instruction emitted needs of the MOE. emit() puts the
	 * state right, so a caller that programs nothing gets the canonical
	 * increment-1 on every slot it steps. */
	uint16_t moe_req[4];
	int moe_req_set;
	uint8_t *label_target;		/* label ids a branch names */
	int eff;			/* SGX_EFF_TRACE */
	int moe_old;			/* SGX_MOE_OLD: the state churn back */

	/* The EFO formation pass works on the finished instruction stream, so
	 * it needs every word back in decoded form together with the MOE
	 * state each one ran under. Kept only when the pass is on. */
	int efo;
	struct usse_insn *slist;
	uint16_t (*smoe)[4];
	size_t scap;

	uint32_t *labelpc;
	uint32_t reg_values;	/* registers the values themselves took */
	uint8_t last_end;
	struct usse_insn last_in;	/* the last instruction emitted */
	uint8_t end_folded;		/* the closing move went into it */
	uint32_t ntemps_prev;		/* ntemps before the last one */
	uint64_t end_fold_word;		/* and that instruction unfolded */
	/* direct: target is an address (a branch island), not a label */
	struct { uint32_t at, target; uint8_t pred, direct; } *fix;
	size_t nfix, fix_cap;
};

static void fail(struct cg *c, const char *fmt, ...)
{
	va_list ap;

	if (c->failed)
		return;
	c->failed = 1;
	if (c->err && c->errn) {
		va_start(ap, fmt);
		vsnprintf(c->err, c->errn, fmt, ap);
		va_end(ap);
	}
}

/* Register counts are what the driver builds its PDS data segment from, so
 * they track what the code actually references, not what was reserved. */
static void note_use(struct cg *c, const struct usse_operand *o)
{
	uint32_t top = (uint32_t)o->num + 1;

	switch (o->bank) {
	case USSE_TEMP: if (top > c->ntemps) c->ntemps = top; break;
	case USSE_PA:   if (top > c->npa)    c->npa = top;    break;
	case USSE_SA:   if (top > c->nsa)    c->nsa = top;    break;
	default: break;
	}
}

static unsigned chan(unsigned swz, unsigned k);
static uint32_t smp_slot_of(const struct cg *c, unsigned unit);
static uint32_t smp_slots_total(const struct cg *c);

/* How far above its base register an operand reaches over `span` iterations.
 *
 * The MOE slot the instruction runs under decides the step, and adding
 * span - 1 regardless assumed every slot was increment-1: an operand held at
 * increment-0 was reported three registers too high, and one in swizzle mode
 * was reported by its iteration count rather than by the channels the swizzle
 * actually selects - "mov r0.xy, r4" under swizzle(zwzw) reads r6 and r7 and
 * was counted as reaching r5. slot 0 is the destination, 1..3 the sources. */
static unsigned moe_reach(const struct cg *c, unsigned slot, unsigned span)
{
	unsigned i, top = 0;
	uint16_t m;

	if (!span)
		return 0;
	if (!c->moe_known || slot > 3)
		return span - 1u;
	m = c->moe[slot];
	if (m == MOE_INC0)
		return 0;
	if (!(m & 0x100))
		return span - 1u;
	for (i = 0; i < span && i < 4; i++)
		if (chan(m & 0xFFu, i) > top)
			top = chan(m & 0xFFu, i);
	return top;
}

/* The register offset one MOE slot applies at iteration k. */
static unsigned moe_off(uint16_t m, unsigned k)
{
	if (m == MOE_INC0)
		return 0;
	if (m & 0x100)
		return chan(m & 0xFFu, k);
	return k;
}

/* Whether two slot programmings name the same registers over `span`
 * iterations. An unused slot - span 0 - always does, which is what lets a
 * state a previous instruction left stand for one that does not step it.
 *
 * The equivalence is exact, not a heuristic: increment-1 and swizzle(xyzw)
 * both give offsets 0,1,2,3, and at one iteration every increment gives 0.
 * A swizzle has four channels, so nothing beyond four iterations is
 * comparable against one. */
static int moe_slot_same(uint16_t a, uint16_t b, unsigned span)
{
	unsigned k;

	if (a == b)
		return 1;
	if (span > 4 && ((a | b) & 0x100))
		return 0;
	for (k = 0; k < span; k++)
		if (moe_off(a, k) != moe_off(b, k))
			return 0;
	return 1;
}

/* The cheapest MOE programming for a swizzled operand read over `span`
 * iterations, and the register offset that goes with it.
 *
 * Swizzle mode is only needed where the channels are neither all the same nor
 * consecutive. A replicate is increment 0 on the channel's own register, and
 * a consecutive run is increment 1 on the first of them - and those two are
 * the states every other instruction is already in, where a swizzle is a
 * state nothing else shares. It is what made the four multiply-adds of a
 * matrix product carry four SMLSIs where they need one. */
static uint16_t moe_slot_for(const struct cg *c, unsigned swz, unsigned span,
			     unsigned *off)
{
	unsigned c0 = chan(swz, 0), k, rep = 1, run = 1;

	*off = 0;
	if (c->moe_old)
		return swz == UIR_SWZ_XYZW ? MOE_INC1 : MOE_SWZ(swz);
	if (span > 4)
		return MOE_SWZ(swz);
	for (k = 1; k < span; k++) {
		if (chan(swz, k) != c0)
			rep = 0;
		if (chan(swz, k) != c0 + k)
			run = 0;
	}
	if (run) {
		*off = c0;
		return MOE_INC1;
	}
	if (rep) {
		*off = c0;
		return MOE_INC0;
	}
	return MOE_SWZ(swz);
}

/* How many iterations an instruction runs. */
static unsigned insn_span(const struct usse_insn *in)
{
	unsigned span;

	if (in->repeat)
		span = in->repeat;
	else	/* mask mode stops after the highest enabled iteration */
		span = in->mask & 8 ? 4 : (in->mask & 4 ? 3 :
			(in->mask & 2 ? 2 : (in->mask & 1 ? 1 : 0)));
	/* An instruction with neither a repeat nor a mask still names its
	 * registers once. */
	if (!span && usse_op_has_dst(in->op))
		span = 1;
	return span;
}

/* How many iterations each MOE slot is stepped over: 0 where the instruction
 * does not use the slot at all.
 *
 * A sample is the exception. Its coordinate operand names the first of two or
 * three registers the unit reads for itself, and its state operand a block of
 * them; whether the MOE steps those is not established, so a sample asks for
 * the canonical state on every slot, which is what the code that emitted one
 * straight used to program by hand. */
static void insn_spans(const struct usse_insn *in, unsigned sp[4])
{
	unsigned slots = usse_op_srcs(in->op), span = insn_span(in), i;

	if (in->op == USSE_SMP) {
		for (i = 0; i < 4; i++)
			sp[i] = 4;
		return;
	}
	sp[0] = usse_op_has_dst(in->op) ? span : 0;
	for (i = 0; i < 3; i++)
		sp[i + 1] = ((slots >> i) & 1) ? span : 0;
}

/* The instructions the part will not take two of in one pair. The full list
 * also names LAPC, moves to and from the link register, PCOEFF and
 * LOCK/RELEASE; this backend emits none of those, so a branch is all that can
 * reach the rule here. */
static int pair_ctrl(unsigned op)
{
	return op == USSE_BR || op == USSE_BA;
}

static void emit(struct cg *c, struct usse_insn *in);
static void moe_reconcile(struct cg *c, const struct usse_insn *in);

static void wdf_flush(struct cg *c);
static int wdf_needed(const struct cg *c, const struct usse_insn *in);

static void emit(struct cg *c, struct usse_insn *in)
{
	const char *e = NULL;
	unsigned slots, i, span;
	uint64_t w;

	if (c->failed)
		return;
	if (c->npend && !c->flushing && wdf_needed(c, in))
		wdf_flush(c);
	moe_reconcile(c, in);
	if (c->failed)
		return;
	/* The USSE fetches instructions in pairs and refuses two branches in
	 * one. An instruction landing on an odd slot pairs with the one
	 * before it, so a NOP there splits them and the branch starts a pair
	 * of its own. Which pairs are illegal therefore depends on parity,
	 * and an unrelated instruction added anywhere earlier moves the
	 * breakage somewhere else - see work/win-gma500/. */
	if ((c->n & 1) && pair_ctrl(c->last_op) && pair_ctrl(in->op) &&
	    !getenv("SGX_NO_PAIRFIX")) {
		struct usse_insn pad;
		uint32_t at0 = (uint32_t)c->n;

		memset(&pad, 0, sizeof pad);
		pad.op = USSE_NOP;
		emit(c, &pad);
		/* A branch records its fixup before it is emitted, so the one
		 * just taken names the padding rather than the branch it was
		 * meant for. */
		for (i = 0; i < c->nfix; i++)
			if (c->fix[i].at == at0)
				c->fix[i].at = (uint32_t)c->n;
		c->pairfix++;
	}
	/* Every instruction but a sample. .skipinv drops the instruction for
	 * the invalid pixels of a quad, so a sample carrying it never issues
	 * its dependent read for those lanes while the wdf that follows still
	 * waits on the counter - the task never resumes and the render stalls
	 * with no fault to explain it. The vendor's own output carries no
	 * .skipinv on a sample either. */
	if (in->op != USSE_SMP)
		in->skipinv = !c->helpers || in->dst.bank == USSE_OUT ||
			      in->dst.bank == USSE_PA;
	/* Whether the program as emitted so far terminates. */
	c->last_end = in->end;

	/* An instruction with neither a repeat nor a mask still names its
	 * registers once. LIMM carries neither, so every literal a vertex
	 * program loads was counted as touching no register at all - the
	 * quad was reported only as far as whatever read it back happened to
	 * reach, up to three registers short. */
	slots = usse_op_srcs(in->op);
	span = insn_span(in);
	c->ntemps_prev = c->ntemps;
	if (span) {
		struct usse_operand o = in->dst;

		o.num = (uint8_t)(o.num + moe_reach(c, 0, span));
		note_use(c, &o);
		note_use(c, &in->dst);
		for (i = 0; i < 3; i++) {
			if (!((slots >> i) & 1))
				continue;
			note_use(c, &in->src[i]);
			o = in->src[i];
			o.num = (uint8_t)(o.num + moe_reach(c, i + 1u, span));
			note_use(c, &o);
		}
	}
	/* A sample's coordinate operand names its first register and the unit
	 * reads smp_dim of them, so counting the named one alone reported a
	 * volume's program as reading one primary attribute where it reads
	 * three. */
	if (in->op == USSE_SMP && in->smp_dim > 1) {
		struct usse_operand o = in->src[0];

		o.num = (uint8_t)(o.num + in->smp_dim - 1u);
		note_use(c, &o);
	}
	if (usse_encode(in, &w, &e) != 0) {
		/* The sa layout goes in the message: X takes the driver's
		 * stderr away, so the shader info log is the only channel. */
		{
			char pm[128];
			unsigned k, o = 0, live = 0;

			for (k = 0; k < c->nuni; k++) {
				unsigned b, m = c->uni_umask[k];

				for (b = 0; b < 4; b++)
					live += (m >> b) & 1u;
			}
			for (k = 0; k < c->npool && o + 4 < sizeof pm; k++)
				o += (unsigned)snprintf(pm + o, sizeof pm - o,
							"%x,", c->pool_used[k]);
			pm[o ? o - 1 : 0] = 0;
			fail(c, "instruction %zu: %s (%s) [sa: %u uniform(s) "
				"reaching %u, live %u; %u sampler; pool from "
				"%u, %u entries used %s]", c->n,
			     e ? e : "encode failed", usse_op_name(in->op),
			     c->nuni, c->uni_regs, live, c->nsamp,
			     c->pool_base, c->npool, pm);
		}
		return;
	}
	if (c->efo) {
		if (c->n >= c->scap) {
			size_t nc = c->scap ? c->scap * 2 : 256;
			struct usse_insn *ni = realloc(c->slist, nc * sizeof *ni);
			uint16_t (*nm)[4] = realloc(c->smoe, nc * sizeof *nm);

			if (ni) c->slist = ni;
			if (nm) c->smoe = nm;
			if (!ni || !nm) {
				fail(c, "out of memory");
				return;
			}
			c->scap = nc;
		}
		c->slist[c->n] = *in;
		memcpy(c->smoe[c->n], c->moe, sizeof c->moe);
	}
	/* SGX_EFF_TRACE: every register this instruction actually names, per
	 * iteration, with the MOE it runs under already applied - so an SMLSI
	 * itself prints nothing.
	 *
	 * This is what makes a change to the MOE provable rather than
	 * plausible. Reprogramming the state less often, or naming a register
	 * differently because the state differs, is sound exactly when this
	 * trace does not move; a change that alters which register an
	 * iteration reads shows up here as a diff, where the instruction
	 * counts and the encoder checks show nothing. */
	if (c->eff && in->op != USSE_SMLSI) {
		unsigned k;

		fprintf(stderr, "%s m%x r%u", usse_op_name(in->op),
			in->mask, in->repeat);
		if (in->end) fprintf(stderr, " end");
		if (in->pred) fprintf(stderr, " p%u", in->pred);
		for (k = 0; k < span; k++) {
			if (usse_op_has_dst(in->op))
				fprintf(stderr, " |%u d=%u:%u", k, in->dst.bank,
					in->dst.num + moe_off(c->moe[0], k));
			else
				fprintf(stderr, " |%u", k);
			for (i = 0; i < 3; i++) {
				if (!((slots >> i) & 1))
					continue;
				fprintf(stderr, " s%u=%u:%u%s%s", i,
					in->src[i].bank,
					in->src[i].num +
					moe_off(c->moe[i + 1u], k),
					in->src[i].neg ? "n" : "",
					in->src[i].abs ? "a" : "");
			}
		}
		fputc('\n', stderr);
	}
	if (c->listing && c->n < c->lcap)
		c->listing[c->n] = *in;
	if (c->out && c->n < c->cap)
		c->out[c->n] = w;
	else if (c->out && c->n >= c->cap) {
		fail(c, "output buffer holds %zu instructions, need more", c->cap);
		return;
	}
	c->last_op = (uint8_t)in->op;
	c->last_in = *in;
	c->n++;
}

/* Program the MOE. The state is written whole - one SMLSI carries all four
 * slots - so this is the only place the recorded state changes. */
static void emit_smlsi(struct cg *c, const uint16_t want[4])
{
	struct usse_insn in;
	unsigned i;

	memset(&in, 0, sizeof in);
	in.op = USSE_SMLSI;
	for (i = 0; i < 4; i++) {
		if (want[i] & 0x100) {
			in.moe_isswz[i] = 1;
			in.moe_swz[i] = (uint8_t)(want[i] & 0xFF);
		} else {
			in.moe_inc[i] = (want[i] == MOE_INC0) ? 0 : 1;
		}
	}
	memcpy(c->moe, want, 4 * sizeof want[0]);
	c->moe_known = 1;
	emit(c, &in);
}

static const uint16_t moe_default[4] = {
	MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1
};

/* Whether the state in force redirects the registers of an instruction that
 * runs once. Only a swizzle can: every increment contributes nothing at
 * iteration 0. */
static int moe_shifts_first(const uint16_t m[4])
{
	unsigned i;

	for (i = 0; i < 4; i++)
		if (moe_off(m[i], 0))
			return 1;
	return 0;
}

/* usc2's rule, groupinst.c:8561-8582: a state that shifts nothing on its
 * first iteration cannot affect an unrepeated instruction, so a block with
 * several predecessors can rely on that much even where the state itself is
 * not known. Restoring it before a branch and before a join is what makes the
 * state at a label worth something rather than nothing - without it every
 * label cost an SMLSI, and this front end ends every shader with one. */
static void moe_block_end(struct cg *c)
{
	if (c->moe_old)
		return;
	if (c->moe_known && moe_shifts_first(c->moe))
		emit_smlsi(c, moe_default);
}

/* A join. The state is no longer exact, but moe_block_end() has established
 * on every path here that it shifts no register at iteration 0, so the
 * default stands in for it: instructions that run once may rely on it, and
 * anything repeated reprograms the state outright. */
static void moe_join(struct cg *c)
{
	if (!c->moe_old)
		memcpy(c->moe, moe_default, sizeof c->moe);
	c->moe_known = 0;
}

/* Say what the next instruction emitted needs of the MOE. Nothing is emitted
 * here: emit() decides, from what the instruction actually steps, whether the
 * state in force already names the same registers.
 *
 * This used to program the state eagerly whenever it differed by a memcmp,
 * which is what made 32% of this backend's output SMLSI: every scalar
 * instruction asked for the canonical increments although at one iteration no
 * increment applies, and every request named all four slots although most
 * instructions step two. */
static void moe_need(struct cg *c, const uint16_t want[4])
{
	memcpy(c->moe_req, want, 4 * sizeof want[0]);
	c->moe_req_set = 1;
}

/* Put the state right for one instruction, if it is not already.
 *
 * A caller that programmed nothing gets increment 1 on every slot it steps,
 * which is the canonical state and what every straight-emitted instruction in
 * this backend used to ask for by hand. */
static void moe_reconcile(struct cg *c, const struct usse_insn *in)
{
	uint16_t want[4];
	unsigned sp[4], i;
	int need = 0, req = c->moe_req_set;

	c->moe_req_set = 0;
	if (in->op == USSE_SMLSI)
		return;
	insn_spans(in, sp);
	if (c->moe_old)
		for (i = 0; i < 4; i++)
			sp[i] = 4;
	for (i = 0; i < 4; i++)
		want[i] = req ? c->moe_req[i] : MOE_INC1;
	for (i = 0; i < 4; i++) {
		if (!sp[i])
			continue;
		/* Where the state is not exact it is still known to shift
		 * nothing at iteration 0, which is all a slot stepped once
		 * asks of it. */
		if (!c->moe_known && sp[i] > 1) {
			need = 1;
			continue;
		}
		if (c->moe_old ? c->moe[i] != want[i]
			       : !moe_slot_same(c->moe[i], want[i], sp[i]))
			need = 1;
	}
	if (!need)
		return;
	/* A slot this instruction does not step is left as it stands where
	 * that is known, so putting one slot right does not force the next
	 * instruction to put another back. */
	for (i = 0; i < 4; i++)
		if (!sp[i])
			want[i] = c->moe_known ? c->moe[i] : MOE_INC1;
	emit_smlsi(c, want);
}

static unsigned popcount4(unsigned m)
{
	return ((m >> 0) & 1) + ((m >> 1) & 1) + ((m >> 2) & 1) + ((m >> 3) & 1);
}

static unsigned chan(unsigned swz, unsigned k)
{
	return (swz >> (2 * k)) & 3;
}

static unsigned mask_width(unsigned mask);
static struct opnd scratch_qw(struct cg *c, unsigned no, unsigned w);

/* Emit one IR-level vector operation. slots is a bitmask of the USSE source
 * slots used; a single-channel mask is resolved to plain scalar registers so
 * no MOE programming is needed. */
/* Whether a vector write clobbers a register a later iteration of the same
 * instruction reads; iterations run up the mask, or down when reverse. */
static int war_hazard(const struct opnd *d, unsigned mask,
		      const struct opnd s[3], unsigned slots, int reverse)
{
	unsigned i, k1, k2;

	for (i = 0; i < 3; i++) {
		if (!((slots >> i) & 1) || s[i].bank != d->bank)
			continue;
		for (k2 = 0; k2 < 4; k2++) {
			unsigned r = s[i].base + chan(s[i].swz, k2);

			if (!((mask >> k2) & 1))
				continue;
			for (k1 = 0; k1 < 4; k1++)
				if (((mask >> k1) & 1) &&
				    (reverse ? k1 > k2 : k1 < k2) &&
				    d->base + k1 == r)
					return 1;
		}
	}
	return 0;
}

static unsigned insn_span(const struct usse_insn *in);

/* Whether emit_vec will split this write a channel at a time */
static int needs_per_channel(struct cg *c, unsigned mask,
			     const struct opnd s[3], unsigned slots)
{
	struct usse_insn in;
	unsigned i, off, span;

	memset(&in, 0, sizeof in);
	in.repeat = mask == 0xF ? 4 : 0;
	in.mask = mask == 0xF ? 0 : (uint8_t)mask;
	span = insn_span(&in);
	for (i = 0; i < 3; i++)
		if (((slots >> i) & 1) &&
		    (moe_slot_for(c, s[i].swz, span, &off) & 0x100))
			return 1;
	return 0;
}

static void emit_vec(struct cg *c, unsigned uop, const struct opnd *d,
		     unsigned mask, const struct opnd s[3], unsigned slots,
		     const struct usse_insn *proto)
{
	struct usse_insn in = *proto;
	uint16_t want[4] = { MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1 };
	unsigned i, span;

	if (!mask)
		return;
	in.op = (uint8_t)uop;

	/* MOV has no source negate/absolute; min(x,x) applies them and takes
	 * any bank, so it is the cheapest legal carrier. */
	if (uop == USSE_MOV && (s[1].neg || s[1].abs)) {
		struct opnd s2[3];

		memcpy(s2, s, sizeof s2);
		s2[2] = s2[1];
		emit_vec(c, USSE_MIN, d, mask, s2, 0x6, proto);
		return;
	}

	if (popcount4(mask) == 1) {
		unsigned k = mask & 1 ? 0 : (mask & 2 ? 1 : (mask & 4 ? 2 : 3));

		in.mask = 1;
		in.repeat = 0;
		in.dst.bank = d->bank;
		in.dst.num = (uint8_t)(d->base + k);
		for (i = 0; i < 3; i++) {
			if (!((slots >> i) & 1))
				continue;
			in.src[i].bank = s[i].bank;
			in.src[i].num = (uint8_t)(s[i].base + chan(s[i].swz, k));
			in.src[i].neg = s[i].neg;
			in.src[i].abs = s[i].abs;
		}
		moe_need(c, want);
		emit(c, &in);
		return;
	}

	/* A destination that shares a register with a source read through a
	 * swizzle is a write-after-read hazard. The MOE steps the destination
	 * one register an iteration while a swizzled source keeps reading the
	 * registers it started from, so the first iteration overwrites what
	 * the later ones still need - where the IR means all sources read
	 * before anything is written.
	 *
	 * It is what made a vec3 divided by a scalar come out shifted:
	 * `frcp r0, sa3` then `fmad r0.xyz, r0, sa0, sa4` computed (0,0,5)
	 * where (0,5,10) belongs, because iterations one and two read the r0
	 * that iteration zero had already written. glmark2's ideas logo and
	 * its cast shadow rendered white for it - see
	 * work/hw-features/sgx_egl_vec3div.c.
	 *
	 * The result goes to a scratch quad of its own and is copied back.
	 * Only when the swizzle really differs: a destination and source
	 * stepping together read and write the same register each iteration,
	 * which is safe and much the commoner shape. */
	if (popcount4(mask) > 1 && !c->in_war_fix) {
		unsigned hazard = 0, w = mask_width(mask);

		/* SGX_WAR_TRACE reports every vector emission this looks at,
		 * which is how a destination that had already been moved away
		 * from its source was told from one that had not. */
		if (getenv("SGX_WAR_TRACE"))
			fprintf(stderr, "war: op %u dst bank %u base %u mask "
				"%x slots %x | s0 bank %u base %u swz %x | "
				"s1 %u/%u/%x | s2 %u/%u/%x\n", uop, d->bank,
				d->base, mask, slots, s[0].bank, s[0].base,
				s[0].swz, s[1].bank, s[1].base, s[1].swz,
				s[2].bank, s[2].base, s[2].swz);

		hazard = war_hazard(d, mask, s, slots, 0);
		if (hazard && !war_hazard(d, mask, s, slots, 1) &&
		    !getenv("SGX_MOE_SWZ") && needs_per_channel(c, mask, s, slots))
			hazard = 0;
		if (hazard) {
			struct opnd t = scratch_qw(c, SCRATCH_WAR, w);
			struct opnd mv[3];

			c->in_war_fix = 1;
			emit_vec(c, uop, &t, mask, s, slots, proto);
			memset(mv, 0, sizeof mv);
			mv[1] = t;
			emit_vec(c, USSE_MOV, d, mask, mv, 0x2, proto);
			c->in_war_fix = 0;
			return;
		}
	}

	if (mask == 0xF) {
		in.repeat = 4;
		in.mask = 0;
	} else {
		in.repeat = 0;
		in.mask = (uint8_t)mask;
	}
	span = insn_span(&in);
	/* A channel at a time where an operand would need the MOE's swizzle
	 * mode: measured on the part, a .yxzw read that way came back with
	 * its first two channels zero in every source slot and bank, where
	 * replicates and runs, which are increment modes, are right.
	 * SGX_MOE_SWZ keeps the swizzle mode for probing it. */
	if (!getenv("SGX_MOE_SWZ")) {
		for (i = 0; i < 3; i++) {
			unsigned off;

			if (!((slots >> i) & 1))
				continue;
			if (!(moe_slot_for(c, s[i].swz, span, &off) & 0x100))
				continue;
			/* one at a time; backwards when only forwards clobbers */
			if (war_hazard(d, mask, s, slots, 0) &&
			    !war_hazard(d, mask, s, slots, 1)) {
				for (i = 4; i-- > 0; )
					if ((mask >> i) & 1)
						emit_vec(c, uop, d, 1u << i, s,
							 slots, proto);
				return;
			}
			for (i = 0; i < 4; i++)
				if ((mask >> i) & 1)
					emit_vec(c, uop, d, 1u << i, s, slots,
						 proto);
			return;
		}
	}
	in.dst.bank = d->bank;
	in.dst.num = (uint8_t)d->base;
	for (i = 0; i < 3; i++) {
		unsigned off;

		if (!((slots >> i) & 1))
			continue;
		want[i + 1] = moe_slot_for(c, s[i].swz, span, &off);
		in.src[i].bank = s[i].bank;
		in.src[i].num = (uint8_t)(s[i].base + off);
		in.src[i].neg = s[i].neg;
		in.src[i].abs = s[i].abs;
	}
	moe_need(c, want);
	emit(c, &in);
}

static struct opnd konst_swz(unsigned num, unsigned swz, int neg)
{
	struct opnd o;

	memset(&o, 0, sizeof o);
	o.bank = USSE_CONST;
	o.base = (uint8_t)num;
	o.swz = (uint8_t)swz;
	o.neg = (uint8_t)(neg != 0);
	return o;
}

static struct opnd konst(unsigned num, int neg)
{
	return konst_swz(num, UIR_SWZ_XYZW, neg);
}

static struct opnd temp(unsigned base)
{
	struct opnd o;

	memset(&o, 0, sizeof o);
	o.bank = USSE_TEMP;
	o.base = (uint8_t)base;
	o.swz = UIR_SWZ_XYZW;
	return o;
}

/* A scratch quad. No scratch value outlives the instruction that took it -
 * that is why a discard keeps its condition in killreg instead - so the quads
 * a lowering names are handed out per instruction and reused by the next one.
 * A sample names quads two and three and so used to reserve four; it takes
 * two. What a shader pays is the most any single instruction asked for. */
/* Registers a copy of this mask occupies: the channels above it are left
 * undefined by the copy itself, so nothing may read them. */
static unsigned mask_width(unsigned mask)
{
	if (!mask)
		return QUAD;
	return mask & 8 ? 4 : mask & 4 ? 3 : mask & 2 ? 2 : 1;
}

static struct opnd scratch_qw(struct cg *c, unsigned no, unsigned w)
{
	static int fixed = -1;

	if (no >= SCRATCH_QUADS) {
		fail(c, "scratch quad %u out of range", no);
		no = 0;
	}
	if (!w || w > QUAD)
		w = QUAD;
	/* SGX_SCRATCH_FIXED restores the quad-per-name layout this replaced,
	 * so the two can be compared on hardware. */
	if (fixed < 0)
		fixed = getenv("SGX_SCRATCH_FIXED") != NULL;
	if (fixed) {
		if (QUAD * (no + 1u) > c->scratch_used)
			c->scratch_used = QUAD * (no + 1u);
		return temp(c->scratch + QUAD * no);
	}
	/* Each logical quad has a base of its own, so they can be put in
	 * separate holes among the values. Packed into one block they needed a
	 * single free run as wide as every quad together - twelve registers for
	 * alacritty's fragment program, which never fits - where four apiece
	 * usually does. */
	if (w > c->scratch_qwidth[no])
		c->scratch_qwidth[no] = (uint8_t)w;
	if (c->scratch_off[no] == 0xff) {
		c->scratch_off[no] = (uint8_t)c->scratch_nreg;
		c->scratch_nreg += w;
		if (c->scratch_nreg > c->scratch_used)
			c->scratch_used = c->scratch_nreg;
	}
	if (c->scratch_placed)
		return temp(c->scratch_base[no]);
	return temp(c->scratch + c->scratch_off[no]);
}

static struct opnd scratch_q(struct cg *c, unsigned no)
{
	return scratch_qw(c, no, QUAD);
}

/* Every instruction starts with all four quads unclaimed. */
static void scratch_reset(struct cg *c)
{
	memset(c->scratch_off, 0xff, sizeof c->scratch_off);
	memset(c->scratch_qwidth, 0, sizeof c->scratch_qwidth);
	c->scratch_nreg = 0;
}

/* src0 of the MAD family and the MOVC condition can only name the temporary
 * or primary attribute bank; anything else is copied into a scratch quad. */
static struct opnd legal_src0(struct cg *c, struct opnd v, unsigned scratch_no,
			      unsigned mask)
{
	struct usse_insn proto;
	struct opnd s[3], t;

	if (v.bank == USSE_TEMP || v.bank == USSE_PA)
		return v;
	memset(&proto, 0, sizeof proto);
	memset(s, 0, sizeof s);
	t = scratch_qw(c, scratch_no, mask_width(mask));
	s[1] = v;
	emit_vec(c, USSE_MOV, &t, mask ? mask : 0xF, s, 0x2, &proto);
	return t;
}

/* Copy a value into scratch so that forms without source modifiers, or that
 * need consecutive registers, can use it. */
static struct opnd flatten_w(struct cg *c, struct opnd v, unsigned scratch_no,
			     unsigned mask, unsigned w);

static struct opnd flatten(struct cg *c, struct opnd v, unsigned scratch_no,
			   unsigned mask)
{
	return flatten_w(c, v, scratch_no, mask, mask_width(mask));
}

static struct opnd flatten_w(struct cg *c, struct opnd v, unsigned scratch_no,
			     unsigned mask, unsigned w)
{
	struct usse_insn proto;
	struct opnd s[3], t;

	if (!v.neg && !v.abs && v.swz == UIR_SWZ_XYZW)
		return v;
	memset(&proto, 0, sizeof proto);
	memset(s, 0, sizeof s);
	t = scratch_qw(c, scratch_no, w);
	s[1] = v;
	emit_vec(c, USSE_MOV, &t, mask ? mask : 0xF, s, 0x2, &proto);
	return t;
}

/* --- register layout --------------------------------------------------- */

static void note_map(struct cg *c, enum uir_regclass cls, uint32_t idx, uint32_t base)
{
	struct usse_map_entry *m;

	if (!c->lay)
		return;
	if (c->lay->nmap == c->lay->map_cap) {
		size_t nc = c->lay->map_cap ? c->lay->map_cap * 2 : 16;
		m = realloc(c->lay->map, nc * sizeof *m);
		if (!m)
			return;
		c->lay->map = m;
		c->lay->map_cap = nc;
	}
	m = &c->lay->map[c->lay->nmap++];
	m->cls = cls;
	m->index = idx;
	m->base = base;
	m->count = QUAD;
}

/* Interns one vec4 literal and returns the sa register it starts at. Entries
 * are deduplicated on the exact bit pattern, so -0.0 and 0.0 stay distinct. */
/* Interns one vec4 literal and returns the sa register it starts at, with the
 * component to read it from in *comp - four when the whole quad is the value.
 *
 * A literal whose four channels are equal is a scalar, and a scalar can be read
 * from any component, so four of them share one quad and the reader is given a
 * swizzle that picks its own. The bank holds thirty-two registers and a quad
 * apiece is what put alacritty's fragment program past it: seven uniforms and
 * two literal quads came to thirty-six. */
/* The two values the hardware holds outright, so a literal equal to one of
 * them costs no bank register at all. */
/* The hardware constant bank, sgxdefs.h:7653. Only the values that are exact
 * in binary floating point are listed: the bank also holds e, 1/e, sqrt2,
 * 1/sqrt2, the pi family at 32-38 and Taylor coefficients at 40-44, but which
 * f32 the silicon holds for those is not established, and folding a literal
 * onto a value that differs in the last bit would be silently wrong.
 *
 * 48-51 are four zeroes and 52-55 four ones, which is why those two alone can
 * be read as a whole quad; every other entry is a single register. */
static const struct { uint8_t num; float v; } hw_const[] = {
	{  3, 1.0f },      {  4, 2.0f },       {  5, 4.0f },
	{  6, 8.0f },      {  7, 16.0f },      {  8, 32.0f },
	{  9, 64.0f },     { 10, 128.0f },     { 11, 256.0f },
	{ 12, 512.0f },    { 13, 1024.0f },
	{ 14, 0.5f },      { 15, 0.25f },      { 16, 0.125f },
	{ 17, 0.0625f },   { 18, 0.03125f },   { 19, 0.015625f },
	{ 20, 1.0f / 128.0f },   { 21, 1.0f / 256.0f },
	{ 22, 1.0f / 512.0f },   { 23, 1.0f / 1024.0f },
	{ 24, 1.0f / 2048.0f },  { 25, 1.0f / 4096.0f },
	{ 26, 1.0f / 8192.0f },  { 27, 1.0f / 16384.0f },
	{ 39, 1.0f / 65536.0f },
};

/* Whether the bank is used past zero and one. Off: see fold_hw_const(). */
static int hwconst_wanted(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("SGX_HWCONST");

		on = e && *e && *e != '0';
	}
	return on;
}

static int hw_const_scalar(uint32_t f, unsigned *num)
{
	unsigned k;

	for (k = 0; k < sizeof hw_const / sizeof hw_const[0]; k++)
		if (!memcmp(&hw_const[k].v, &f, sizeof f)) {
			*num = hw_const[k].num;
			return 1;
		}
	return 0;
}

/* Whether this *read* of a literal can come from the bank, which depends on
 * the swizzle as much as on the value. The front end packs unrelated scalars
 * into one vec4 - Mesa hands us #(0.25,0.125,0.0625,1) and reads .zzzz of it -
 * so the question is not "is this quad a bank value" but "does this read
 * select one component that is". A replicated swizzle selects one; anything
 * else needs the quad in the bank, and an entry's neighbours are unrelated
 * values. The two runs of four - 48-51 zeroes, 52-55 ones - are the exception
 * and can be read whole.
 *
 * Returns the register and the swizzle to read it with; the operand's register
 * number is base plus the swizzle's channel, see emit_vec(). */
static int imm_hw_const(const struct uir_ref *r, int fragment, unsigned *num,
			unsigned *swz)
{
	uint32_t e[4];
	int one = 1, zero = 1, same = 1;
	unsigned k;

	/* The swizzle picks the channel, abs applies to it and the negate
	 * comes last - so work out what each channel of this read is actually
	 * worth and look *that* up. Folding the value and dropping the
	 * modifiers reads -1.0 as +1.0, which is how varyuni turned black. */
	/* As bits, abs and negate being the sign bit, so -0 and an integer
	 * are never mistaken for another value. */
	for (k = 0; k < 4; k++) {
		uint32_t f = r->immu[chan(r->swizzle, k)];

		if (r->absolute)
			f &= 0x7fffffffu;
		if (r->negate)
			f ^= 0x80000000u;
		e[k] = f;
		if (f != 0x3f800000u)
			one = 0;
		if (f != 0u)
			zero = 0;
		if (f != e[0])
			same = 0;
	}
	/* Replicated, so every channel reads the entry the DDK names first.
	 * The bank holds each of these values four times over - 48..51 zero,
	 * 52..55 one, ZERO/ZERO4..6 and FLOAT1/FLOAT1_2..4 - and reading the
	 * run as a quad picks a different entry per channel: a literal in the
	 * w channel took base + 3, entry 55.
	 *
	 * Entry 55 stops the render the same way entry 14 does. A vertex
	 * program that writes vec4(d, d, d, 1.0) reads it for the alpha and
	 * loses every frame, while the same program writing a two-component
	 * varying does not - identical instruction count, identical temporary
	 * count, and c55 the only difference in the emitted code.
	 *
	 * The duplicates buy nothing, so none of them are used. */
	/* A fragment program reads none of the bank. Entry 14 stops the render
	 * outright and so does entry 52, the DDK's FLOAT1 - the canonical one,
	 * which this used to keep on the grounds that it was proven. It is
	 * not: the same shader taking its literal 1.0 from a secondary
	 * attribute instead runs at 21 ms where the bank read loses every
	 * frame, and that one instruction is the only difference between the
	 * two programs.
	 *
	 * The vertex stage is not affected - its own programs read 48 and 52
	 * and retire - so this is a fragment-side restriction rather than a
	 * bad entry. SGX_HWCONST=1 puts the fold back. */
	if (fragment && !hwconst_wanted())
		return 0;
	*swz = UIR_SWZ_XXXX;
	if (one) {
		*num = USSE_C_ONE;
		return 1;
	}
	if (zero) {
		*num = USSE_C_ZERO;
		return 1;
	}
	/* Zero and one are folded above and are proven on both stages. The
	 * rest of the bank is not: a fragment program reading entry 14, the
	 * DDK's FLOAT1OVER2, never retires. The core makes no progress at
	 * all, every clock gate stays open, and the kernel times the render
	 * out as a locked core.
	 *
	 * That one instruction is the whole of it. Diffing the emitted code
	 * for a shader that stalls against the same shader with this fold
	 * off leaves a single line - `mov r2, c14` against `mov r2, sa0` -
	 * and the frame time goes from 177 ms to 30. It is what held every
	 * glmark2 scene with a varying wider than two components down, build
	 * and shading among them, because those are the ones that need a
	 * literal the narrow shaders happened to take from a uniform.
	 *
	 * An earlier note here recorded the opposite, that a fragment program
	 * reads 0.5 from entry 14 correctly. Whatever that measured, it does
	 * not hold for the shapes glmark2 draws.
	 *
	 * So the bank is used for the two values that are proven and the rest
	 * comes from the secondary attributes, which costs a register and
	 * works. SGX_HWCONST=1 puts the wider fold back for whoever wants to
	 * establish which entries are safe; it is not a per-entry blocklist
	 * because nothing has established that 14 is the only bad one. */
	if (!hwconst_wanted())
		return 0;
	if (!fragment)
		return 0;
	/* Anything else has to be one value in every channel: an entry's
	 * neighbours in the bank are unrelated, so only a replicated read can
	 * come from it. */
	if (!same || !hw_const_scalar(e[0], num))
		return 0;
	*swz = UIR_SWZ_XXXX;
	return 1;
}

/* What the uniforms take in the sa bank. Wanted twice: to lay them out, and
 * before that to tell whether the literal pool will still fit behind them. */
static unsigned uni_span(const struct cg *c)
{
	unsigned i, b = 0, nopack = getenv("SGX_NO_UNI_PACK") != NULL;

	if (!c->fragment && c->vtx_uniform_pa_base)
		return 0;
	for (i = 0; i < c->nuni; i++)
		b += (!nopack && c->uni_reach[i]) ? c->uni_reach[i] :
						    (unsigned)QUAD;
	return b;
}

/* Returns the entry index, not the register: a spilled entry has no register.
 * Callers that want one read pool[index].sa_base. */
/* Compared and copied as bits: a float compare merges 0 and -0 and a float
 * copy can quiet an integer that looks like a signalling NaN. */
static uint32_t pool_add_c(struct cg *c, const uint32_t v[4], unsigned *comp)
{
	struct uir_literal *e;
	uint32_t i, k;
	int scalar = v[0] == v[1] && v[1] == v[2] && v[2] == v[3];

	*comp = 4;
	for (i = 0; i < c->npool; i++)
		if (!memcmp(c->pool[i].bits, v, 4 * sizeof(uint32_t)))
			return i;
	if (scalar)
		for (i = 0; i < c->npool; i++) {
			if (!c->pool_scalar[i])
				continue;
			for (k = 0; k < 4; k++)
				if (c->pool_used[i] & (1u << k)) {
					if (c->pool[i].bits[k] == v[0]) {
						*comp = k;
						return i;
					}
				} else {
					c->pool[i].bits[k] = v[0];
					memcpy(&c->pool[i].v[k],
					       &c->pool[i].bits[k],
					       sizeof c->pool[i].v[k]);
					c->pool_used[i] |= 1u << k;
					*comp = k;
					return i;
				}
		}
	if (c->npool == UIR_MAX_POOL) {
		fail(c, "constant pool full (%d vec4 entries)", UIR_MAX_POOL);
		return 0;
	}
	e = &c->pool[c->npool];
	memcpy(e->bits, v, 4 * sizeof(uint32_t));
	memcpy(e->v, v, 4 * sizeof(uint32_t));
	e->sa_base = c->pool_base + QUAD * c->nkept++;
	e->sa_count = QUAD;
	c->pool_scalar[c->npool] = (uint8_t)scalar;
	c->pool_used[c->npool] = scalar ? 1u : 0xfu;
	if (scalar)
		*comp = 0;
	return c->npool++;
}



static struct opnd resolve(struct cg *c, const struct uir_ref *r)
{
	struct opnd o;

	memset(&o, 0, sizeof o);
	o.swz = r->swizzle;
	o.neg = r->negate;
	o.abs = r->absolute;

	switch (r->cls) {
	case UIR_REG_VIRT:
		if (r->index >= c->nvirt || c->vbase[r->index] == NOREG) {
			fail(c, "virtual register v%u was never defined", r->index);
			o.bank = USSE_TEMP;
			return o;
		}
		o.bank = USSE_TEMP;
		o.base = (uint8_t)c->vbase[r->index];
		return o;
	case UIR_REG_IN:
		/* Unpacked at entry, so the program reads floats. */
		if (r->index < 16 && c->in_unpack[r->index] != NOREG) {
			o.bank = USSE_TEMP;
			o.base = (uint8_t)c->in_unpack[r->index];
			return o;
		}
		o.bank = USSE_PA;
		o.base = (uint8_t)(c->frag_in_bases && r->index < 16 ?
				   c->opts.frag_in_base[r->index] :
				   QUAD * r->index);
		return o;
	case UIR_REG_TEXCOORD:
		o.bank = USSE_PA;
		o.base = (uint8_t)(c->tc_base + QUAD * r->index);
		return o;
	case UIR_REG_UNIFORM:
		/* Materialised into temporaries by LIMM, so they cost no
		 * attribute register at all. */
		if (!c->fragment && c->vtx_limm) {
			if (r->index >= UIR_MAX_UNIFORM ||
			    c->uni_live[r->index] == NOREG) {
				fail(c, "uniform %u was not materialised",
				     r->index);
				o.bank = USSE_TEMP;
				return o;
			}
			o.bank = USSE_TEMP;
			o.base = (uint8_t)c->uni_live[r->index];
			return o;
		}
		/* Non-zero says the uniforms were placed in the primary bank
		 * at that offset; zero leaves them in the secondary one. */
		if (!c->fragment && c->vtx_uniform_pa_base) {
			o.bank = USSE_PA;
			o.base = (uint8_t)(c->vtx_uniform_pa_base +
					   QUAD * r->index);
			return o;
		}
		o.bank = USSE_SA;
		/* Where the layout pass actually put it, not a quad per
		 * uniform. The two disagreed: alloc_regs() packs each uniform
		 * into the components it is read through and reports those
		 * bases to the driver, which fills the bank to match - while
		 * this read sa[4 * i] regardless. A program with two uniforms
		 * therefore got the first, because 4 * 0 is 0, and read the
		 * second out of a register nothing had written. */
		o.base = (uint8_t)((c->uni_base && r->index < c->nuni) ?
				   c->uni_base[r->index] :
				   QUAD * r->index);
		return o;
	case UIR_REG_OUT:
		if (c->fragment) {
			o.bank = USSE_TEMP;
			/* The index decides which colour: a dual source
			 * program writes its second into its own quad, and
			 * the two used to share one - both outputs landing on
			 * the same registers. */
			o.base = (uint8_t)((r->index && c->has_fragout1) ?
					   c->fragout1 : c->fragout);
		} else {
			unsigned slot = r->index;

			if (c->vtx_out_slot && slot < 16)
				slot = c->vtx_out_slot[slot];
			o.bank = USSE_OUT;
			/* The packed offset when the caller supplied one,
			 * so a set narrower than four floats does not leave
			 * the sets behind it two dwords out from where the
			 * iterator reads them. */
			o.base = (uint8_t)((c->vtx_out_dw && r->index < 16) ?
					   c->vtx_out_dw[r->index] :
					   QUAD * slot);
			if (slot < 32)
				c->out_slot_written |= 1u << slot;
		}
		return o;
	case UIR_REG_IMM:
		/* A vertex program cannot reach the literal pool: the pool
		 * lives in the secondary attribute bank, and this stage has
		 * no secondary PDS program to fill it. The two values the
		 * hardware holds outright cover what a vertex program
		 * actually needs - the 1.0 a position's w is set to and the
		 * 0.0 a multiply is lowered against - and anything else has
		 * to be refused rather than read as whatever the bank held. */
		/* Materialised in front of the instruction that reads it,
		 * which resolve() finds by where the operand sits in that
		 * instruction's source array. */
		if ((c->vtx_imm || c->imm_temp) && c->cur_src &&
		    r >= c->cur_src && r < c->cur_src + UIR_MAX_SRC) {
			size_t k = (size_t)(r - c->cur_src);

			if (c->imm_live[k] != NOREG) {
				o.bank = USSE_TEMP;
				o.base = (uint8_t)c->imm_live[k];
				return o;
			}
		}
		/* The two values the hardware holds outright cost no bank
		 * register, so fold them in every program rather than only in
		 * a vertex one that has no pool to fall back on: the X
		 * server's composite needed 130 registers of a 128-register
		 * bank, and its literal zeroes and ones were 4 of them. */
		{
			unsigned hw, hwswz;

			/* The modifiers are already in the value chosen, so
			 * the operand carries neither. */
			if (imm_hw_const(r, c->fragment, &hw, &hwswz))
				return konst_swz(hw, hwswz, 0);
		}
		if (!c->fragment && c->vtx_no_pool) {
			fail(c, "a vertex program has no literal pool, so the "
			     "constant %g cannot be reached", (double)r->imm[0]);
			o.bank = USSE_TEMP;
			return o;
		}
		{
			unsigned comp;

			o.bank = USSE_SA;
			o.base = (uint8_t)c->pool[pool_add_c(c, r->immu,
							     &comp)].sa_base;
			/* A scalar sharing a quad is read from its own
			 * component; every channel of it held the same value
			 * before, so replacing the swizzle changes nothing
			 * except where it is read from. */
			if (comp < 4)
				o.swz = (uint8_t)UIR_SWZ(comp, comp, comp,
							 comp);
			return o;
		}
	default:
		fail(c, "register class %d cannot be used as a value", (int)r->cls);
		o.bank = USSE_TEMP;
		return o;
	}
}

/* An operation that works channel by channel reads a source channel only
 * where it writes one, so its destination mask bounds what the source has to
 * hold. The rest - dot products, normalise, a sample coordinate, a discard or
 * a branch condition - consume the whole vector whatever they write. */
static int elementwise(enum uir_op op)
{
	switch (op) {
	case UIR_MOV: case UIR_ADD: case UIR_SUB: case UIR_MUL: case UIR_MAD:
	case UIR_DDX: case UIR_DDY:
	case UIR_MIN: case UIR_MAX: case UIR_FRC: case UIR_FLOOR:
	case UIR_RCP: case UIR_RSQ: case UIR_LOG2: case UIR_EXP2:
	case UIR_SQRT: case UIR_SLT: case UIR_SGE: case UIR_SEQ:
	case UIR_SNE: case UIR_CMP:
		return 1;
	default:
		return 0;
	}
}

/* Widest channel any read of this reference can touch, bounded by the
 * channels the reading instruction actually produces. Counting all four of an
 * identity swizzle gave every value a whole quad and put shaders that branch
 * past the temporary count the hardware can name. */
static unsigned swz_reach(const struct uir_ref *r, unsigned mask)
{
	unsigned i, m = 0;

	for (i = 0; i < 4; i++)
		if ((mask >> i) & 1 && chan(r->swizzle, i) + 1 > m)
			m = chan(r->swizzle, i) + 1;
	return m;
}

/* Which source components the reads select, as against how far they reach: a
 * uniform read only at .w reaches four registers but uses one. */
static unsigned swz_mask(const struct uir_ref *r, unsigned mask)
{
	unsigned i, m = 0;

	for (i = 0; i < 4; i++)
		if ((mask >> i) & 1)
			m |= 1u << chan(r->swizzle, i);
	return m;
}

/* --- live-range splitting ---------------------------------------------- */

/* The front end numbers a value once and reuses it: one TGSI temporary holds
 * unrelated quantities at different points of the program. Liveness then fuses
 * them into a single value running from the first definition to the last use,
 * as wide as the widest use - so a scalar sharing a number with a vector costs
 * four registers for the length of the shader. Splitting each number into its
 * def-use webs gives the allocator the ranges the program really has.
 *
 * A web is the transitive closure of "this use reads that definition", taken
 * per component: a partial write must not appear to kill the definition that
 * supplies the other channels.
 *
 * Measured on the X server's glyph composite, the shader this was written for:
 * thirteen values reaching thirty-two registers become fifty-nine webs
 * reaching twenty-seven. */

#define SPLIT_MAX_WORDS	(16u * 1024u * 1024u)	/* reaching-set budget */
#define SPLIT_MAX_ITERS	4096u

static uint32_t uf_find(uint32_t *p, uint32_t x)
{
	while (p[x] != x) {
		p[x] = p[p[x]];
		x = p[x];
	}
	return x;
}

static void uf_union(uint32_t *p, uint32_t a, uint32_t b)
{
	a = uf_find(p, a);
	b = uf_find(p, b);
	if (a != b)
		p[a] = b;
}

/* Which components of a source an instruction reads, matching what scan()
 * charges the value for. */
static unsigned src_rmask(const struct uir_insn *n, unsigned j)
{
	return elementwise(n->op) ? n->writemask :
	       (n->op == UIR_TEX && j == 0) ? 0x3u : 0xfu;
}

static unsigned insn_succs(const struct uir_shader *s, const uint32_t *lbl,
			   size_t i, size_t *sv)
{
	const struct uir_insn *n = &s->insns[i];
	unsigned k = 0;

	if (n->op == UIR_BR) {
		if (n->branch_target <= s->next_label &&
		    lbl[n->branch_target] != NOREG)
			sv[k++] = lbl[n->branch_target];
		return k;
	}
	if (i + 1 < s->ninsns)
		sv[k++] = i + 1;
	if (n->op == UIR_BRC && n->branch_target <= s->next_label &&
	    lbl[n->branch_target] != NOREG)
		sv[k++] = lbl[n->branch_target];
	return k;
}

/* Which IR operations write their destination. An instruction that does not
 * still carries a zeroed dst, which reads as virtual register 0 - counting
 * those as writes made every value 0 look many-times-written and stopped both
 * passes below from firing at all. */
static int ir_has_dst(enum uir_op op)
{
	switch (op) {
	case UIR_NOP: case UIR_KILL: case UIR_EMIT:
	case UIR_BR: case UIR_BRC: case UIR_LABEL: case UIR_RET:
		return 0;
	default:
		return 1;
	}
}

/* Compose two swizzles: read `outer` through `inner`. Both are two bits a
 * channel, x in the low pair. */
static uint8_t swz_compose(uint8_t inner, uint8_t outer)
{
	unsigned k, r = 0;

	for (k = 0; k < 4; k++)
		r |= chan(inner, chan(outer, k)) << (2 * k);
	return (uint8_t)r;
}

/* Copy propagation.
 *
 * `mov vD, vS.swz` where vD is a virtual written exactly once and read only
 * further down the same straight-line run, and vS is not written again before
 * the last of those reads, is a rename: every read of vD becomes a read of vS
 * through the composed swizzle, and the move goes. 391 of the 1814
 * instructions this backend emitted for its own corpus were moves.
 *
 * Confined to one run of instructions on purpose. A value that crosses a
 * branch or a label needs a real liveness analysis to propagate, and getting
 * that wrong on a branchy shader is exactly what live-range splitting in this
 * file already does - which is why that one is behind SGX_SPLIT. A run ends
 * at a label and at a branch, so no path but the fall-through can reach the
 * uses this rewrites.
 *
 * Refuses, and each refusal is a case that would be wrong:
 *   - a partial write, which leaves the other channels of vD to some other
 *     instruction;
 *   - a saturating move, or one with a modifier the reader would have to
 *     carry;
 *   - a second write of vD anywhere, so the read that follows may not be of
 *     this value;
 *   - a write of vS between the move and the last read of vD, which is the
 *     write the copy existed to get out of the way of;
 *   - a destination or a source that is not a virtual: an output, an input
 *     or a uniform is placed by the hardware ABI, not by the allocator.
 */
int usse_ir_copy_prop(struct uir_shader *s)
{
	size_t n = s->ninsns, i, j;
	uint32_t *ndef;
	int removed = 0, again = 1;
	unsigned pass;

	if (!n || !s->nvirt)
		return 0;
	ndef = calloc(s->nvirt, sizeof *ndef);
	if (!ndef)
		return 0;
	for (i = 0; i < n; i++)
		if (ir_has_dst(s->insns[i].op) &&
		    s->insns[i].dst.cls == UIR_REG_VIRT &&
		    s->insns[i].dst.index < s->nvirt)
			ndef[s->insns[i].dst.index]++;

	/* Deleting one copy can expose the next in a chain, so this runs to a
	 * fixed point. The bound is a bound, not an expectation. */
	for (pass = 0; again && pass < 8; pass++) {
		again = 0;
		for (i = 0; i < n; i++) {
			struct uir_insn *m = &s->insns[i];
			size_t last = i, end;
			uint32_t D, S;
			int ok = 1;

			if (m->op != UIR_MOV || m->saturate ||
			    m->writemask != 0xF)
				continue;
			if (m->dst.cls != UIR_REG_VIRT ||
			    m->src[0].cls != UIR_REG_VIRT)
				continue;
			if (m->src[0].negate || m->src[0].absolute)
				continue;
			D = m->dst.index;
			S = m->src[0].index;
			if (D >= s->nvirt || S >= s->nvirt || D == S)
				continue;
			if (ndef[D] != 1)
				continue;

			/* The run this move sits in. */
			for (end = i + 1; end < n; end++) {
				enum uir_op o = s->insns[end].op;

				if (o == UIR_LABEL)
					break;
				if (o == UIR_BR || o == UIR_BRC) {
					end++;
					break;
				}
			}

			/* Every read of vD must be inside it, and nothing may
			 * write vS before the last of them. */
			for (j = 0; j < n && ok; j++) {
				const struct uir_insn *u = &s->insns[j];
				unsigned k;

				if (j == i)
					continue;
				for (k = 0; k < u->nsrc; k++) {
					if (u->src[k].cls != UIR_REG_VIRT ||
					    u->src[k].index != D)
						continue;
					if (j < i || j >= end)
						ok = 0;
					else if (j > last)
						last = j;
				}
			}
			if (!ok || last == i)
				continue;
			for (j = i + 1; j <= last; j++)
				if (ir_has_dst(s->insns[j].op) &&
				    s->insns[j].dst.cls == UIR_REG_VIRT &&
				    s->insns[j].dst.index == S)
					ok = 0;
			if (!ok)
				continue;

			for (j = i + 1; j <= last; j++) {
				struct uir_insn *u = &s->insns[j];
				unsigned k;

				for (k = 0; k < u->nsrc; k++) {
					if (u->src[k].cls != UIR_REG_VIRT ||
					    u->src[k].index != D)
						continue;
					u->src[k].index = S;
					u->src[k].swizzle =
						swz_compose(m->src[0].swizzle,
							    u->src[k].swizzle);
				}
			}
			ndef[D] = 0;
			memset(m, 0, sizeof *m);
			m->op = UIR_NOP;
			m->dst.index = s->nvirt;	/* named by nothing */
			removed++;
			again = 1;
		}
	}
	free(ndef);
	/* Compacted rather than left as NOPs: the scan that follows records a
	 * value's first and last instruction, and a dead one still standing
	 * where the copy was would hold a live range open across it. */
	if (removed) {
		size_t k = 0;

		for (i = 0; i < n; i++)
			if (s->insns[i].op != UIR_NOP)
				s->insns[k++] = s->insns[i];
		s->ninsns = k;
	}
	return removed;
}

/* A dot product broadcast into a quad, made scalar.
 *
 * DP3 and DP4 replicate one number across the destination mask, so the
 * backend accumulated into a scratch register and then copied it out four
 * times - `fdp.repeat3 r8` then `mov.repeat4 r0, r8`. Every channel of the
 * result is the same number, so a reader can take it from one register
 * through .xxxx and the copy goes with the other three registers. It is what
 * the vendor's own output does: the dot lands in one place and everything
 * reads it there.
 *
 * Sound because the value is a broadcast: any swizzle of it selects the same
 * number, so rewriting every read to .xxxx cannot change what is read. The
 * conditions are that nothing else writes the value - a second write would
 * fill channels this no longer writes - and that every read comes after the
 * write, so no read is of the wider form. */
/* A vector write whose destination is one of its own swizzled sources has
 * to go through scratch and be copied back. Give the result a new virtual
 * instead, where that cannot change what any read sees: the channels it
 * leaves unwritten are dead, and up to the next write of the register - a
 * whole one, or none - there is no label or branch. */
int usse_ir_rename_hazards(struct uir_shader *s)
{
	size_t n = s->ninsns, i, j, k;
	int renamed = 0;

	for (i = 0; i < n; i++) {
		struct uir_insn *in = &s->insns[i];
		unsigned wm = in->writemask ? in->writemask : 0xfu;
		unsigned need = 0, ch;
		uint32_t v = in->dst.index;
		int hazard = 0, ok = 1;
		size_t last = n;

		if (!ir_has_dst(in->op) || in->dst.cls != UIR_REG_VIRT ||
		    (wm & (wm - 1u)) == 0 || in->op == UIR_BRC)
			continue;
		for (k = 0; k < in->nsrc && k < UIR_MAX_SRC; k++)
			if (in->src[k].cls == UIR_REG_VIRT &&
			    in->src[k].index == v &&
			    in->src[k].swizzle != UIR_SWZ_XYZW)
				hazard = 1;
		if (!hazard)
			continue;
		for (j = i + 1; j < n && ok; j++) {
			const struct uir_insn *r = &s->insns[j];

			if (r->op == UIR_LABEL || r->op == UIR_BR ||
			    r->op == UIR_BRC || r->op == UIR_RET) {
				ok = 0;
				break;
			}
			for (k = 0; k < r->nsrc && k < UIR_MAX_SRC; k++)
				if (r->src[k].cls == UIR_REG_VIRT &&
				    r->src[k].index == v)
					for (ch = 0; ch < 4; ch++)
						need |= 1u << chan(r->src[k].swizzle,
								   ch);
			if (ir_has_dst(r->op) && r->dst.cls == UIR_REG_VIRT &&
			    r->dst.index == v) {
				if ((r->writemask ? r->writemask : 0xfu) != 0xfu)
					ok = 0;
				last = j;
				break;
			}
		}
		if (!ok || (need & ~wm))
			continue;
		in->dst.index = s->nvirt++;
		for (j = i + 1; j < n && j <= last; j++) {
			struct uir_insn *r = &s->insns[j];

			for (k = 0; k < r->nsrc && k < UIR_MAX_SRC; k++)
				if (r->src[k].cls == UIR_REG_VIRT &&
				    r->src[k].index == v)
					r->src[k].index = in->dst.index;
		}
		renamed++;
	}
	return renamed;
}

int usse_ir_dot_scalarise(struct uir_shader *s)
{
	size_t n = s->ninsns, i, j;
	uint32_t *ndef;
	int done = 0;

	if (!n || !s->nvirt)
		return 0;
	ndef = calloc(s->nvirt, sizeof *ndef);
	if (!ndef)
		return 0;
	for (i = 0; i < n; i++)
		if (ir_has_dst(s->insns[i].op) &&
		    s->insns[i].dst.cls == UIR_REG_VIRT &&
		    s->insns[i].dst.index < s->nvirt)
			ndef[s->insns[i].dst.index]++;

	for (i = 0; i < n; i++) {
		struct uir_insn *d = &s->insns[i];
		uint32_t D;
		int ok = 1;

		if ((d->op != UIR_DP3 && d->op != UIR_DP4) || d->saturate)
			continue;
		if (d->dst.cls != UIR_REG_VIRT || d->dst.index >= s->nvirt)
			continue;
		if (popcount4(d->writemask) < 2)
			continue;
		D = d->dst.index;
		if (ndef[D] != 1)
			continue;
		for (j = 0; j < n && ok; j++) {
			const struct uir_insn *u = &s->insns[j];
			unsigned k;

			if (j == i)
				continue;
			for (k = 0; k < u->nsrc; k++)
				if (u->src[k].cls == UIR_REG_VIRT &&
				    u->src[k].index == D && j < i)
					ok = 0;
		}
		if (!ok)
			continue;
		for (j = i + 1; j < n; j++) {
			struct uir_insn *u = &s->insns[j];
			unsigned k;

			for (k = 0; k < u->nsrc; k++)
				if (u->src[k].cls == UIR_REG_VIRT &&
				    u->src[k].index == D)
					u->src[k].swizzle = UIR_SWZ_XXXX;
		}
		d->writemask = 1;
		done++;
	}
	free(ndef);
	return done;
}

/* Returns a renumbered copy, or NULL to compile the shader as it stands -
 * splitting is an optimisation, so running out of room for the analysis or
 * failing to converge costs registers, not correctness. */
static struct uir_shader *split_ranges(const struct uir_shader *s)
{
	size_t n = s->ninsns, i;
	uint32_t nv = s->nvirt, ndef = 0, bw, nnew = 0, iters = 0;
	uint32_t *defid = NULL, *parent = NULL, *in = NULL, *tmp = NULL;
	uint32_t *lbl = NULL, *newidx = NULL;
	struct uir_insn *ins = NULL;
	struct uir_shader *out = NULL;
	uint64_t need;
	unsigned j, k;
	int changed;

	if (!nv || !n)
		return NULL;

	defid = malloc(n * sizeof *defid);
	lbl = malloc(((size_t)s->next_label + 1) * sizeof *lbl);
	if (!defid || !lbl)
		goto done;
	for (i = 0; i <= s->next_label; i++)
		lbl[i] = NOREG;
	for (i = 0; i < n; i++) {
		const struct uir_insn *ni = &s->insns[i];

		if (ni->op == UIR_LABEL && ni->label_id <= s->next_label)
			lbl[ni->label_id] = (uint32_t)i;
		defid[i] = (ni->dst.cls == UIR_REG_VIRT && ni->dst.index < nv) ?
			   ndef++ : NOREG;
	}
	if (!ndef)
		goto done;

	bw = (ndef + 31u) / 32u;
	need = (uint64_t)n * nv * 4u * bw;
	if (need > SPLIT_MAX_WORDS)
		goto done;

	in = calloc((size_t)need, sizeof *in);
	tmp = calloc((size_t)nv * 4u * bw, sizeof *tmp);
	parent = malloc(ndef * sizeof *parent);
	if (!in || !tmp || !parent)
		goto done;
	for (i = 0; i < ndef; i++)
		parent[i] = (uint32_t)i;

	/* Reaching definitions, per value and per component. */
	do {
		changed = 0;
		if (++iters > SPLIT_MAX_ITERS)
			goto done;
		for (i = 0; i < n; i++) {
			const struct uir_insn *ni = &s->insns[i];
			size_t sv[2], w, base = i * nv * 4u * bw;
			unsigned ns;

			memcpy(tmp, in + base,
			       (size_t)nv * 4u * bw * sizeof *tmp);
			if (defid[i] != NOREG) {
				uint32_t d = ni->dst.index;

				for (k = 0; k < 4; k++) {
					uint32_t *q;

					if (!((ni->writemask >> k) & 1))
						continue;
					q = tmp + ((size_t)d * 4u + k) * bw;
					memset(q, 0, bw * sizeof *q);
					q[defid[i] / 32u] |=
						1u << (defid[i] % 32u);
				}
			}
			ns = insn_succs(s, lbl, i, sv);
			for (j = 0; j < ns; j++) {
				uint32_t *dst = in + sv[j] * nv * 4u * bw;

				for (w = 0; w < (size_t)nv * 4u * bw; w++)
					if ((dst[w] | tmp[w]) != dst[w]) {
						dst[w] |= tmp[w];
						changed = 1;
					}
			}
		}
	} while (changed);

	/* Every definition a use can read becomes one value. */
	for (i = 0; i < n; i++) {
		const struct uir_insn *ni = &s->insns[i];

		for (j = 0; j < ni->nsrc; j++) {
			unsigned rm = src_rmask(ni, j);
			uint32_t v = ni->src[j].index, first = NOREG;

			if (ni->src[j].cls != UIR_REG_VIRT || v >= nv)
				continue;
			for (k = 0; k < 4; k++) {
				const uint32_t *q;
				uint32_t b;

				if (!((rm >> k) & 1))
					continue;
				q = in + (i * nv * 4u +
					  (size_t)v * 4u + chan(ni->src[j].swizzle, k)) * bw;
				for (b = 0; b < ndef; b++) {
					if (!((q[b / 32u] >> (b % 32u)) & 1))
						continue;
					if (first == NOREG)
						first = b;
					else
						uf_union(parent, first, b);
				}
			}
		}
	}

	/* A value some definition writes only part of is left whole. Splitting
	 * such a value hands its webs registers of their own, but a partial
	 * write leaves the components it did not touch belonging to whichever
	 * web wrote them, and the interval model does not describe that - the
	 * webs overlap in a way the allocator cannot see, and glamor's
	 * composite rendered its early-return arm unconditionally. Bisected to
	 * one value (SGX_SPLIT_MAX), and every definition of it was a single
	 * component: `rcp.f32.x v5` then `rcp.f32.y v5`, read as `.xy`.
	 *
	 * Values written whole - which is what the front end's reused
	 * temporaries are - still split, and that is where the registers come
	 * from. */
	if (!getenv("SGX_SPLIT_PARTIAL")) {
		uint32_t a, b;

		for (a = 0; a < nv; a++) {
			uint32_t firstd = NOREG;
			int partial = 0;

			for (b = 0; b < n; b++)
				if (defid[b] != NOREG &&
				    s->insns[b].dst.index == a &&
				    s->insns[b].writemask != 0xf)
					partial = 1;
			if (!partial)
				continue;
			for (b = 0; b < n; b++)
				if (defid[b] != NOREG &&
				    s->insns[b].dst.index == a) {
					if (firstd == NOREG)
						firstd = defid[b];
					else
						uf_union(parent, firstd,
							 defid[b]);
				}
		}
	}
	/* SGX_SPLIT_MAX=n splits only the first n values the front end
	 * numbered and leaves the rest fused, which bisects a miscompile down
	 * to the one value whose splitting causes it. */
	{
		const char *e = getenv("SGX_SPLIT_MAX");
		uint32_t lim = (e && *e) ? (uint32_t)strtoul(e, NULL, 0) : nv;
		uint32_t a, b;

		for (a = lim; a < nv; a++) {
			uint32_t firstd = NOREG;

			for (b = 0; b < n; b++)
				if (defid[b] != NOREG &&
				    s->insns[b].dst.index == a) {
					if (firstd == NOREG)
						firstd = defid[b];
					else
						uf_union(parent, firstd,
							 defid[b]);
				}
		}
	}
	newidx = malloc(ndef * sizeof *newidx);
	ins = malloc(n * sizeof *ins);
	out = malloc(sizeof *out);
	if (!newidx || !ins || !out) {
		free(ins); free(out); ins = NULL; out = NULL;
		goto done;
	}
	for (i = 0; i < ndef; i++)
		newidx[i] = NOREG;
	for (i = 0; i < ndef; i++) {
		uint32_t r = uf_find(parent, (uint32_t)i);

		if (newidx[r] == NOREG)
			newidx[r] = nnew++;
	}

	memcpy(ins, s->insns, n * sizeof *ins);
	for (i = 0; i < n; i++) {
		struct uir_insn *ni = &ins[i];

		for (j = 0; j < ni->nsrc; j++) {
			unsigned rm = src_rmask(&s->insns[i], j);
			uint32_t v = ni->src[j].index, first = NOREG;

			if (ni->src[j].cls != UIR_REG_VIRT || v >= nv)
				continue;
			for (k = 0; k < 4 && first == NOREG; k++) {
				const uint32_t *q;
				uint32_t b;

				if (!((rm >> k) & 1))
					continue;
				q = in + (i * nv * 4u +
					  (size_t)v * 4u + chan(ni->src[j].swizzle, k)) * bw;
				for (b = 0; b < ndef; b++)
					if ((q[b / 32u] >> (b % 32u)) & 1) {
						first = b;
						break;
					}
			}
			/* Read before anything wrote it: keep a value of its
			 * own so the backend still names it in the diagnostic
			 * rather than silently aliasing another. */
			ni->src[j].index = first == NOREG ? nnew++ :
					   newidx[uf_find(parent, first)];
		}
		if (defid[i] != NOREG)
			ni->dst.index = newidx[uf_find(parent, defid[i])];
	}

	*out = *s;
	out->insns = ins;
	out->insns_cap = n;
	out->nvirt = nnew;
	ins = NULL;
done:
	free(defid);
	free(lbl);
	free(in);
	free(tmp);
	free(parent);
	free(newidx);
	free(ins);
	return out;
}

/* scan() allocates the per-value arrays, so trying a second shader form means
 * releasing the first. */
static void free_scan(struct cg *c)
{
	free(c->vbase);
	free(c->vfirst);
	free(c->vlast);
	free(c->vwidth);
	free(c->vused);
	c->vbase = NULL;
	c->vfirst = NULL;
	c->vlast = NULL;
	c->vwidth = NULL;
	c->vused = NULL;
}

/* Uniform indices arrive one at a time during the scan, so the two per-uniform
 * arrays grow to the highest index seen rather than being sized up front. */
static int uni_room(struct cg *c, unsigned index)
{
	unsigned want = index + 1, cap = c->uni_cap;
	uint8_t *p;

	if (want <= c->uni_cap)
		return 1;
	while (cap < want)
		cap = cap ? 2u * cap : 8u;
	p = realloc(c->uni_reach, cap);
	if (!p) {
		fail(c, "out of memory");
		return 0;
	}
	memset(p + c->uni_cap, 0, cap - c->uni_cap);
	c->uni_reach = p;
	p = realloc(c->uni_umask, cap);
	if (!p) {
		fail(c, "out of memory");
		return 0;
	}
	memset(p + c->uni_cap, 0, cap - c->uni_cap);
	c->uni_umask = p;
	p = realloc(c->uni_base, cap);
	if (!p) {
		fail(c, "out of memory");
		return 0;
	}
	memset(p + c->uni_cap, 0, cap - c->uni_cap);
	c->uni_base = p;
	c->uni_cap = cap;
	return 1;
}

static void scan(struct cg *c)
{
	const struct uir_shader *s = c->s;
	size_t i, j;
	unsigned k;

	c->nvirt = s->nvirt;
	c->vbase = malloc((c->nvirt + 1) * sizeof *c->vbase);
	c->vfirst = malloc((c->nvirt + 1) * sizeof *c->vfirst);
	c->vlast = malloc((c->nvirt + 1) * sizeof *c->vlast);
	c->vwidth = malloc((c->nvirt + 1) * sizeof *c->vwidth);
	c->vused = calloc(c->nvirt + 1, sizeof *c->vused);
	if (!c->vbase || !c->vfirst || !c->vlast || !c->vwidth || !c->vused) {
		fail(c, "out of memory");
		return;
	}
	for (i = 0; i < c->nvirt; i++) {
		c->vbase[i] = NOREG;
		c->vfirst[i] = NOREG;
		c->vlast[i] = 0;
		c->vwidth[i] = 1;
	}

	for (i = 0; i < s->ninsns; i++) {
		const struct uir_insn *n = &s->insns[i];

		if (n->dst.cls == UIR_REG_VIRT && n->dst.index < c->nvirt) {
			unsigned w = n->writemask & 8 ? 4 : (n->writemask & 4 ? 3 :
				     (n->writemask & 2 ? 2 : 1));

			if (c->vfirst[n->dst.index] == NOREG)
				c->vfirst[n->dst.index] = (uint32_t)i;
			c->vlast[n->dst.index] = (uint32_t)i;
			if (w > c->vwidth[n->dst.index])
				c->vwidth[n->dst.index] = (uint8_t)w;
			c->vused[n->dst.index] |= (uint8_t)n->writemask;
		}
		if (n->dst.cls == UIR_REG_OUT && n->dst.index + 1 > c->nout)
			c->nout = n->dst.index + 1;
		for (j = 0; j < n->nsrc; j++) {
			const struct uir_ref *r = &n->src[j];

			switch (r->cls) {
			case UIR_REG_VIRT:
				if (r->index < c->nvirt) {
					/* A two-dimensional sample takes x
					 * and y of its coordinate; only a
					 * projected one goes on to read w. */
					unsigned rm =
						elementwise(n->op) ?
						n->writemask :
						(n->op == UIR_TEX && j == 0) ?
						0x3 : 0xf;
					unsigned w = swz_reach(r, rm);

					if (c->vfirst[r->index] == NOREG)
						c->vfirst[r->index] = (uint32_t)i;
					c->vlast[r->index] = (uint32_t)i;
					if (w > c->vwidth[r->index])
						c->vwidth[r->index] = (uint8_t)w;
					for (k = 0; k < 4; k++)
						if ((rm >> k) & 1)
							c->vused[r->index] |=
								(uint8_t)(1u << chan(r->swizzle, k));
				}
				break;
			case UIR_REG_IN:
				if (r->index + 1 > c->nin) c->nin = r->index + 1;
				break;
			case UIR_REG_TEXCOORD:
				if (r->index + 1 > c->ntc) c->ntc = r->index + 1;
				break;
			case UIR_REG_UNIFORM: {
				unsigned rm = elementwise(n->op) ?
					      n->writemask : 0xfu;
				unsigned w = swz_reach(r, rm ? rm : 0xfu);

				if (r->index + 1 > c->nuni)
					c->nuni = r->index + 1;
				if (!uni_room(c, r->index))
					return;
				if (w > c->uni_reach[r->index])
					c->uni_reach[r->index] = (uint8_t)w;
				c->uni_umask[r->index] |=
					(uint8_t)swz_mask(r, rm ? rm : 0xfu);
				break;
			}
			case UIR_REG_SAMPLER:
				if (r->index + 1 > c->nsamp) c->nsamp = r->index + 1;
				break;
			/* Built here rather than lazily in resolve() so
			 * alloc_regs() knows what the pool costs before it
			 * places it, and can spill what will not fit. */
			case UIR_REG_IMM: {
				unsigned hw, hwswz, comp;

				/* Only where resolve() will read it from the
				 * bank: a vertex program materialises its
				 * literals instead, and giving it a pool here
				 * made the frame refuse the upload. */
				if (c->vtx_imm ||
				    (!c->fragment && c->vtx_no_pool))
					break;
				if (!imm_hw_const(r, c->fragment, &hw, &hwswz))
					c->pool_reads[pool_add_c(c, r->immu,
								 &comp)]++;
				break;
			}
			default:
				break;
			}
		}
	}

	for (i = 0; i < s->nbindings; i++) {
		const struct uir_binding *b = &s->bindings[i];

		switch (b->cls) {
		case UIR_REG_IN:       if (b->index + 1 > c->nin) c->nin = b->index + 1; break;
		case UIR_REG_TEXCOORD: if (b->index + 1 > c->ntc) c->ntc = b->index + 1; break;
		case UIR_REG_UNIFORM:  if (b->index + 1 > c->nuni) c->nuni = b->index + 1; break;
		case UIR_REG_OUT:      if (b->index + 1 > c->nout) c->nout = b->index + 1; break;
		default: break;
		}
	}

	/* A forward branch stays inside the linear range it spans, but a
	 * backward one means a value defined late can be read again early, so
	 * anything live inside a loop is extended to cover the whole loop. */
	for (i = 0; i < s->ninsns; i++) {
		const struct uir_insn *n = &s->insns[i];
		size_t lo;
		int found = 0;

		if (n->op != UIR_BR && n->op != UIR_BRC)
			continue;
		for (lo = 0; lo < i; lo++)
			if (s->insns[lo].op == UIR_LABEL &&
			    s->insns[lo].label_id == n->branch_target) {
				found = 1;
				break;
			}
		if (!found)
			continue;
		for (j = 0; j < c->nvirt; j++) {
			if (c->vfirst[j] == NOREG)
				continue;
			if (c->vlast[j] < lo || c->vfirst[j] > i)
				continue;
			if (c->vfirst[j] > lo) c->vfirst[j] = (uint32_t)lo;
			if (c->vlast[j] < i) c->vlast[j] = (uint32_t)i;
		}
	}
}

/* How many materialising slots the program actually reaches. The area above
 * the values was sized for the most an instruction could possibly ask for -
 * four quads, sixteen registers - and a program whose busiest instruction
 * materialises one paid for four all the same. The task's temporary count is
 * five bits, so sixteen registers of headroom is the difference between a
 * program the part can run and one it refuses.
 *
 * Counted the way materialise_uniforms() spends them: one slot per distinct
 * uniform an instruction reads, one per immediate source. */
static unsigned max_materialised(const struct cg *c)
{
	unsigned i, best = 0;

	if ((!c->vtx_imm && !c->imm_temp) || !c->s)
		return 0;
	for (i = 0; i < c->s->ninsns; i++) {
		const struct uir_insn *n = &c->s->insns[i];
		unsigned seen[UIR_MAX_SRC], nseen = 0, used = 0, sx, k;

		for (sx = 0; sx < n->nsrc && sx < UIR_MAX_SRC; sx++) {
			if (n->src[sx].cls == UIR_REG_IMM) {
				used++;
				continue;
			}
			if (!c->vtx_limm ||
			    n->src[sx].cls != UIR_REG_UNIFORM)
				continue;
			for (k = 0; k < nseen; k++)
				if (seen[k] == n->src[sx].index)
					break;
			if (k < nseen)
				continue;	/* the same one twice */
			if (nseen < UIR_MAX_SRC)
				seen[nseen++] = n->src[sx].index;
			used++;
		}
		if (used > best)
			best = used;
	}
	return best > UIR_MAX_SRC ? UIR_MAX_SRC : best;
}

/* Scratch is claimed and released within one instruction, so it does not need
 * registers of its own stacked above every value: at each instruction it can
 * sit in whatever the values live there are not using. Returns 0 if there is
 * no room at some instruction, which is a real refusal. */
static int place_scratch(struct cg *c, uint32_t *peak, uint32_t budget)
{
	size_t n = c->s ? c->s->ninsns : 0, i;
	uint32_t words = (budget + 31u) / 32u, top = *peak, smax = top;
	uint32_t v, t, q, *occ;

	free(c->scratch_at);
	c->scratch_at = NULL;
	c->scratch_placed = 0;
	c->outreg_hole = NOREG;
	c->fixed_top = top;
	c->scratch = top;
	/* Off by default. Placing scratch in the holes between live values is
	 * sound in principle and wrong somewhere in practice: glamor's masked
	 * composite - two samplers, each correct on its own - comes back white
	 * with it and correct without, and so does the feature suite's
	 * glamormask and glamor composite, 85 of 99 against 83. The live
	 * intervals are not the reason; SGX_CHECK_LIVE reports every one of
	 * them covering its range. So something occupies a register that this
	 * occupancy map does not model, and until that is found the
	 * optimisation is not worth what it breaks: measured, it buys nothing
	 * anyway - glmark2-drm build 14 and 14, shading 15 and 15, texture 31
	 * against 29, ioquake3 9.6 either way. SGX_SCRATCH_PLACE turns it back
	 * on. */
	if (!c->scratch_regs || !n || !getenv("SGX_SCRATCH_PLACE")) {
		*peak = top + c->scratch_regs;
		return 1;
	}
	occ = calloc(n * words, sizeof *occ);
	c->scratch_at = malloc(n * SCRATCH_QUADS * sizeof *c->scratch_at);
	if (!c->scratch_need)
		c->scratch_need = calloc(n, sizeof *c->scratch_need);
	/* Nothing measured on the first pass, so the quads keep the packed
	 * block and this does nothing until there is something to place. */
	if (!c->scratch_w) {
		c->scratch_w = calloc(n * SCRATCH_QUADS, sizeof *c->scratch_w);
		free(occ);
		free(c->scratch_at);
		c->scratch_at = NULL;
		*peak = top + c->scratch_regs;
		return 1;
	}
	if (!occ || !c->scratch_at) {
		free(occ);
		free(c->scratch_at);
		c->scratch_at = NULL;
		*peak = top + c->scratch_regs;
		return 1;	/* placing it is an optimisation, not a duty */
	}
	for (v = 0; v < c->nvirt; v++) {
		if (c->vfirst[v] == NOREG || c->vbase[v] == NOREG)
			continue;
		for (t = c->vfirst[v]; t <= c->vlast[v] && t < n; t++)
			for (q = 0; q < c->vwidth[v]; q++) {
				uint32_t r = c->vbase[v] + q;

				if (r < budget)
					occ[t * words + r / 32u] |=
						1u << (r % 32u);
			}
	}
	/* The materialising slots live for the whole program. An unpacked
	 * input does not: it is unpacked at entry and read until its last use,
	 * and after that its quad is as free as any dead value's. Holding it
	 * to the end kept the output stand-in from ever finding a hole. */
	{
		uint32_t last_in[16], b;

		for (b = 0; b < 16; b++)
			last_in[b] = 0;
		for (i = 0; i < n; i++) {
			const struct uir_insn *ni = &c->s->insns[i];
			unsigned j;

			for (j = 0; j < ni->nsrc; j++)
				if (ni->src[j].cls == UIR_REG_IN &&
				    ni->src[j].index < 16)
					last_in[ni->src[j].index] =
						(uint32_t)i;
		}
		for (i = 0; i < n; i++)
			for (q = c->reg_values; q < top && q < budget; q++) {
				uint32_t live = 1, b2;

				for (b2 = 0; b2 < 16; b2++)
					if (c->in_unpack[b2] != NOREG &&
					    q >= c->in_unpack[b2] &&
					    q < c->in_unpack[b2] + QUAD) {
						live = (uint32_t)i <=
						       last_in[b2];
						break;
					}
				if (live)
					occ[i * words + q / 32u] |=
						1u << (q % 32u);
			}
	}

	/* The fragment output stand-in and the discard condition are live over
	 * a known stretch too - the output from the first write to the end,
	 * the discard from its first kill - so they go in holes as well rather
	 * than on top of everything. */
	if (c->fragment) {
		uint32_t first_out = (uint32_t)n, i2, base, k;

		for (i2 = 0; i2 < n; i2++)
			if (c->s->insns[i2].dst.cls == UIR_REG_OUT ||
			    c->s->insns[i2].op == UIR_EMIT) {
				first_out = i2;
				break;
			}
		for (base = 0; base + QUAD <= budget; base++) {
			uint32_t ok = 1;

			for (i2 = first_out; i2 < n && ok; i2++)
				for (k = 0; k < QUAD; k++)
					if (occ[i2 * words +
						(base + k) / 32u] &
					    (1u << ((base + k) % 32u))) {
						ok = 0;
						break;
					}
			if (ok)
				break;
		}
		if (base + QUAD <= budget) {
			c->outreg_hole = base;
			for (i2 = first_out; i2 < n; i2++)
				for (k = 0; k < QUAD; k++)
					occ[i2 * words + (base + k) / 32u] |=
						1u << ((base + k) % 32u);
			if (base + QUAD > smax)
				smax = base + QUAD;
		}
	}
	for (i = 0; i < n; i++) {
		unsigned q;

		for (q = 0; q < SCRATCH_QUADS; q++) {
			uint32_t base, need = c->scratch_w ?
				c->scratch_w[i * SCRATCH_QUADS + q] : 0;
			uint32_t k;

			c->scratch_at[i * SCRATCH_QUADS + q] = 0;
			if (!need)
				continue;
			for (base = 0; base + need <= budget; base++) {
				uint32_t ok = 1;

				for (k = 0; k < need; k++)
					if (occ[i * words +
						(base + k) / 32u] &
					    (1u << ((base + k) % 32u))) {
						ok = 0;
						break;
					}
				if (ok)
					break;
			}
			if (base + need > budget) {
				free(occ);
				return 0;
			}
			c->scratch_at[i * SCRATCH_QUADS + q] = base;
			/* Taken, so the next quad of this instruction goes
			 * somewhere else. */
			for (k = 0; k < need; k++)
				occ[i * words + (base + k) / 32u] |=
					1u << ((base + k) % 32u);
			if (base + need > smax)
				smax = base + need;
		}
	}
	c->scratch_placed = 1;
	free(occ);
	c->scratch = c->scratch_at[0];
	*peak = smax > top ? smax : top;
	return 1;
}

/* Does each value's linear interval actually cover where it is live? The
 * allocator reuses a register the moment one interval ends, so an interval
 * that is not a superset of the real live range hands two live values the same
 * register. On straight-line code [first, last] is trivially a superset; with
 * branches it need not be, and that is the shape that miscompiles.
 * SGX_CHECK_LIVE reports every value it is wrong for. */
static void check_live(struct cg *c)
{
	const struct uir_shader *s = c->s;
	size_t n = s->ninsns, i;
	uint32_t *lbl, *live, nv = c->nvirt, w, bw;
	int changed, bad = 0;

	if (!nv || !n)
		return;
	bw = (nv + 31u) / 32u;
	lbl = malloc(((size_t)s->next_label + 1) * sizeof *lbl);
	live = calloc((n + 1) * bw, sizeof *live);	/* LIVE_IN per insn */
	if (!lbl || !live) {
		free(lbl);
		free(live);
		return;
	}
	for (i = 0; i <= s->next_label; i++)
		lbl[i] = NOREG;
	for (i = 0; i < n; i++)
		if (s->insns[i].op == UIR_LABEL &&
		    s->insns[i].label_id <= s->next_label)
			lbl[s->insns[i].label_id] = (uint32_t)i;

	do {
		changed = 0;
		for (i = n; i-- > 0; ) {
			const struct uir_insn *ni = &s->insns[i];
			uint32_t *in = live + i * bw, out[64], j;
			size_t sv[2];
			unsigned ns, k;

			if (bw > 64)
				goto done;
			memset(out, 0, bw * sizeof *out);
			ns = insn_succs(s, lbl, i, sv);
			for (k = 0; k < ns; k++)
				for (j = 0; j < bw; j++)
					out[j] |= live[sv[k] * bw + j];
			if (ni->dst.cls == UIR_REG_VIRT && ni->dst.index < nv &&
			    ni->writemask == 0xf)
				out[ni->dst.index / 32u] &=
					~(1u << (ni->dst.index % 32u));
			for (k = 0; k < ni->nsrc; k++)
				if (ni->src[k].cls == UIR_REG_VIRT &&
				    ni->src[k].index < nv)
					out[ni->src[k].index / 32u] |=
						1u << (ni->src[k].index % 32u);
			for (j = 0; j < bw; j++)
				if ((in[j] | out[j]) != in[j]) {
					in[j] |= out[j];
					changed = 1;
				}
		}
	} while (changed);

	for (w = 0; w < nv; w++) {
		if (c->vfirst[w] == NOREG)
			continue;
		for (i = 0; i < n; i++)
			/* Only past the end matters: the allocator hands the
			 * register to the next value the moment vlast passes,
			 * so a value still live after it is the hazard. Live
			 * before vfirst is read-modify-write on components
			 * nothing has written yet, which is harmless. */
			if ((live[i * bw + w / 32u] >> (w % 32u)) & 1 &&
			    (uint32_t)i > c->vlast[w]) {
				fprintf(stderr, "sgx: check_live: v%u live at "
					"%u but its interval is [%u..%u]\n",
					w, (unsigned)i, c->vfirst[w],
					c->vlast[w]);
				bad++;
				break;
			}
	}
	if (!bad)
		fprintf(stderr, "sgx: check_live: %u value(s), every interval "
			"covers its live range\n", nv);
done:
	free(lbl);
	free(live);
}

/* The register budget a pass is held to.
 *
 * The measuring pass is meant to be the relaxed one - how much scratch the
 * code reaches is only known once it has been emitted - but it was handed
 * DEFAULT_TEMPS outright, which is stricter than the caller's own count
 * whenever that is larger. A program needing sixty-eight of the ninety-six
 * the driver allows was refused by the loose pass and never reached the
 * strict one: glmark2's terrain noise shader, to the register. */
static uint32_t cg_budget(const struct cg *c)
{
	uint32_t want = c->opts.max_temps ? (uint32_t)c->opts.max_temps :
					    DEFAULT_TEMPS;

	if (c->relax_budget && want < DEFAULT_TEMPS)
		want = DEFAULT_TEMPS;
	return want;
}

/* Everything placed above the values - the uniform staging quads, the unpacked
 * inputs, the output stand-in, the discard flag - has to fit the same budget.
 * Growing past it unchecked produced a register number the encoding cannot
 * hold, reported half a shader later as "past the 127 the encoding holds"
 * rather than as the allocation failure it is. */
static int take_regs(struct cg *c, uint32_t *peak, uint32_t n, uint32_t budget,
		     const char *what)
{
	if (*peak + n > budget) {
		fail(c, "out of temporary registers: the %s needs %u more "
			"than the %u available", what, n, budget);
		return 0;
	}
	*peak += n;
	return 1;
}

static int alloc_regs(struct cg *c)
{
	/* The measuring pass is not held to the hardware's count: how much
	 * scratch the code reaches is only known once it has been emitted, and
	 * refusing a shader against the worst-case estimate turned away
	 * programs that fit comfortably once the real figure was in. */
	uint32_t budget = cg_budget(c);
	uint32_t *freeat;
	uint32_t i, k, ix, next = 0, peak = 0;

	/* The sa bank holds 128 registers and a large program can want more:
	 * shed the least-read literals into the instruction stream until what
	 * is left fits. Decided here, ahead of the staging quads a
	 * materialised literal needs. */
	{
		unsigned base = uni_span(c) + SMP_SLOT * smp_slots_total(c);
		uint32_t kept = c->npool;

		memset(c->pool_spill, 0, sizeof c->pool_spill);
		while (kept && base + QUAD * kept > UIR_SA_BANK) {
			uint32_t worst = c->npool;

			for (i = 0; i < c->npool; i++)
				if (!c->pool_spill[i] &&
				    (worst == c->npool ||
				     c->pool_reads[i] < c->pool_reads[worst]))
					worst = i;
			if (worst == c->npool)
				break;
			c->pool_spill[worst] = 1;
			kept--;
		}
		c->imm_temp = kept != c->npool;
	}

	/* Texture coordinates follow the inputs; with explicit bases the
	 * inputs are not four registers apart, so it is the end of the last
	 * one that they follow. */
	c->tc_base = QUAD * c->nin;
	if (c->frag_in_bases && c->nin) {
		/* frag_in_base holds one entry per input the frame can carry;
		 * nin is whatever index the shader read highest, so a program
		 * naming IN[16] and up indexed it off the end. */
		if (c->nin > sizeof c->opts.frag_in_base /
			      sizeof c->opts.frag_in_base[0]) {
			fail(c, "%u fragment inputs, the frame carries %u",
			     c->nin, (unsigned)(sizeof c->opts.frag_in_base /
					sizeof c->opts.frag_in_base[0]));
			return -1;
		}
		c->tc_base = (uint32_t)c->opts.frag_in_base[c->nin - 1] + QUAD;
	}

	freeat = calloc(budget + 1, sizeof *freeat);
	if (!freeat) { fail(c, "out of memory"); return -1; }
	for (i = 0; i < budget; i++)
		freeat[i] = NOREG;

	/* Values take only as many registers as any use of them reaches. */
	{
		static int noreuse = -1;

		if (noreuse < 0)
			noreuse = getenv("SGX_NO_REUSE") != NULL;
		/* SGX_NO_REUSE gives every value a register of its own. It
		 * tells a wrong live range from a wrong renumbering: with no
		 * reuse an interval cannot be too short to matter. */
		if (noreuse)
			for (i = 0; i < c->nvirt; i++)
				if (c->vfirst[i] != NOREG) {
					if (next + c->vwidth[i] > budget)
						break;
					c->vbase[i] = next;
					next += c->vwidth[i];
					if (next > peak)
						peak = next;
				}
	}
	/* In order of where each value starts, not by its number. The scan
	 * hands a register on when the last value in it died, and `freeat`
	 * remembers only that one - so a value considered out of order can be
	 * placed in a register whose earlier occupant is still live. Splitting
	 * makes that reachable: it turns six values into ninety-one, and their
	 * numbers no longer run in the order their ranges begin. */
	if (!c->vorder)
		c->vorder = malloc((c->nvirt + 1) * sizeof *c->vorder);
	if (c->vorder) {
		uint32_t a, b, t;

		for (a = 0; a < c->nvirt; a++)
			c->vorder[a] = a;
		for (a = 1; a < c->nvirt; a++)		/* insertion sort */
			for (b = a; b && c->vfirst[c->vorder[b]] <
				       c->vfirst[c->vorder[b - 1]]; b--) {
				t = c->vorder[b];
				c->vorder[b] = c->vorder[b - 1];
				c->vorder[b - 1] = t;
			}
	}
	for (ix = 0; ix < c->nvirt; ix++) {
		uint32_t w;

		i = c->vorder ? c->vorder[ix] : ix;
		w = c->vwidth[i];
		if (c->vfirst[i] == NOREG || c->vbase[i] != NOREG)
			continue;
		for (k = 0; k + w <= budget; k++) {
			uint32_t q, ok = 1;

			for (q = 0; q < w; q++)
				if (freeat[k + q] != NOREG && freeat[k + q] >= c->vfirst[i])
					ok = 0;
			if (!ok)
				continue;
			c->vbase[i] = k;
			for (q = 0; q < w; q++)
				freeat[k + q] = c->vlast[i];
			if (k + w > peak)
				peak = k + w;
			break;
		}
		if (c->vbase[i] == NOREG) {
			fail(c, "out of temporary registers: v%u needs %u of the "
				"%u available (raise uir_codegen_opts.max_temps)",
			     i, w, budget);
			free(freeat);
			return -1;
		}
	}
	free(freeat);

	/* Scratch and the fragment output stand-in sit above the allocated
	 * values, so a shader that needs neither pays for neither. */
	{
		uint32_t vpeak = peak;	/* what the values themselves took */

		c->reg_values = vpeak;
	}
	/* Three scratch quads, not one per uniform: an instruction reads at
	 * most three of them, so this is what a program of any uniform count
	 * costs. Holding them all at once needed four temporaries each, and
	 * the task's temporary count is five bits. */
	if (c->vtx_imm || c->imm_temp) {
		unsigned nm = getenv("SGX_IMM_WORST") ? UIR_MAX_SRC :
			      max_materialised(c);

		c->uni_temp = peak;
		if (!take_regs(c, &peak, QUAD * nm, budget,
			       "uniform staging quads"))
			return -1;
	}
	/* A quad per packed or half-float input, unpacked into at entry. */
	for (i = 0; i < 16; i++)
		c->in_unpack[i] = NOREG;
	if (c->fragment && (c->opts.frag_in_packed | c->opts.frag_in_f16))
		for (i = 0; i < c->nin && i < 16; i++)
			if ((c->opts.frag_in_packed | c->opts.frag_in_f16) &
			    (1u << i)) {
				c->in_unpack[i] = peak;
				if (!take_regs(c, &peak, QUAD, budget,
					       "unpacked input"))
					return -1;
			}
	if (!place_scratch(c, &peak, budget)) {
		fail(c, "out of temporary registers: no room for the %u "
			"scratch register(s) an instruction needs within %u",
		     c->scratch_regs, budget);
		return -1;
	}
	if (c->fragment) {
		if (c->outreg_hole != NOREG) {
			c->fragout = c->outreg_hole;
		} else {
			c->fragout = peak;
			if (!take_regs(c, &peak, QUAD, budget,
				       "fragment output stand-in"))
				return -1;
		}
		/* A second declared output is a dual source blend's other
		 * colour. It needs a quad of its own, and it is not written
		 * to the pixel: the blend names this register. */
		if (c->nout > 1u) {
			c->fragout1 = peak;
			c->has_fragout1 = 1;
			if (!take_regs(c, &peak, QUAD, budget,
				       "second fragment colour"))
				return -1;
		}
	}
	/* One register, not a quad: the discard writes its condition with a
	 * single-component mask and the test names the same register as a
	 * suppressed destination, so the other three were never touched. */
	if (c->uses_kill) {
		c->killreg = peak;
		if (!take_regs(c, &peak, 1u, budget, "discard flag"))
			return -1;
	}
	if (getenv("SGX_REG_BREAKDOWN")) {
		uint32_t v, reach = 0, live = 0, nv = 0;

		/* What the values cost against what they use: a value is given
		 * as many registers as its highest component reaches, so one
		 * touched only at .w costs four. The difference is what
		 * compacting the components would return. */
		for (v = 0; v < c->nvirt; v++) {
			unsigned m = c->vused[v], b, pc = 0;

			if (c->vfirst[v] == NOREG)
				continue;
			nv++;
			reach += c->vwidth[v];
			for (b = 0; b < 4; b++)
				pc += (m >> b) & 1;
			live += pc ? pc : 1;
		}
		fprintf(stderr, "sgx: regs: values %u, unpack+imm %u, "
			"scratch %u, out %u, discard %u = %u (budget %u)\n",
			c->reg_values, c->fixed_top - c->reg_values,
			c->scratch_regs, c->fragment ? QUAD : 0u,
			c->uses_kill ? 1u : 0u, peak, budget);
		fprintf(stderr, "sgx: regs: %u value(s), reach %u register(s), "
			"components actually used %u\n", nv, reach, live);
		if (c->pairfix)
			fprintf(stderr, "sgx: regs: %u padding instruction(s) "
				"to split branch pairs\n", c->pairfix);
		if (getenv("SGX_REG_VALUES"))
			for (v = 0; v < c->nvirt; v++) {
				if (c->vfirst[v] == NOREG)
					continue;
				fprintf(stderr, "sgx: regs:   v%-3u width %u "
					"used %x  live [%u..%u]  at %u\n",
					v, c->vwidth[v], c->vused[v],
					c->vfirst[v], c->vlast[v],
					c->vbase[v]);
			}
	}
	if (peak > budget) {
		fail(c, "out of temporary registers: %u needed, %u available "
			"(values reach %u, scratch %u, output %u, discard %u)",
		     peak, budget, c->fixed_top, c->scratch_regs,
		     c->fragment ? QUAD : 0u,
		     c->uses_kill ? 1u : 0u);
		return -1;
	}

	for (i = 0; i < c->nin; i++)
		note_map(c, UIR_REG_IN, i, QUAD * i);
	for (i = 0; i < c->ntc; i++)
		note_map(c, UIR_REG_TEXCOORD, i, c->tc_base + QUAD * i);
	/* Uniforms take the registers they are read through, not a quad each.
	 * Six of alacritty's seven are scalars, which is twenty-eight
	 * registers of a thirty-two register bank spent on eight registers of
	 * values. The driver gathers them into this layout, so the two must
	 * agree. The vertex path keeps the quad stride: its uniforms are
	 * primary attributes the vertex PDS brings in as one block. */
	{
		unsigned b = 0;

		int nopack = getenv("SGX_NO_UNI_PACK") != NULL;

		if (c->nuni && !uni_room(c, c->nuni - 1))
			return -1;
		for (i = 0; i < c->nuni; i++) {
			unsigned w = (!nopack && c->uni_reach[i]) ?
				     c->uni_reach[i] : (unsigned)QUAD;

			if (!c->fragment && c->vtx_uniform_pa_base) {
				note_map(c, UIR_REG_UNIFORM, i,
					 c->vtx_uniform_pa_base + QUAD * i);
				continue;
			}
			c->uni_base[i] = (uint8_t)b;
			note_map(c, UIR_REG_UNIFORM, i, b);
			b += w;
		}
		c->uni_regs = b;
		if (getenv("SGX_DUMP_UNI"))
			for (i = 0; i < c->nuni; i++)
				fprintf(stderr, "sgx: uniform %u reach %u at "
					"%u\n", i, c->uni_reach[i],
					c->uni_base[i]);
	}
	for (i = 0; i < c->nout; i++)
		note_map(c, UIR_REG_OUT, i,
			 QUAD * ((c->vtx_out_slot && i < 16 && !c->fragment) ?
				 c->vtx_out_slot[i] : i));
	/* sa layout: uniforms, then one texture state block per sampler - three
	 * dwords used of the quad reserved, {ctl, fmt, addr}, consecutive
	 * because the sample names only the first - then
	 * the literal pool. Sampler blocks are sized at one quad; the real
	 * descriptor width is not established, see README. */
	{
		/* Vertex uniforms that became primary attributes leave no
		 * hole in the sa bank, so what follows starts at zero. */
		unsigned usa = c->uni_regs;

		/* Three registers per sampler, not a quad: the block is
		 * {ctl, fmt, addr} and the sample names only the first, so the
		 * fourth was reserved and never read. The bank holds
		 * thirty-two registers and the X server's masked composite
		 * wanted thirty-six; two samplers give back exactly the four
		 * it was over by. The driver writes the descriptors at this
		 * same stride - see ctx_write_sampler_slots(). */
		c->smp_base = usa;
		for (i = 0; i < c->nsamp; i++)
			note_map(c, UIR_REG_SAMPLER, i,
				 usa + SMP_SLOT * smp_slot_of(c, i));
		c->pool_base = usa + SMP_SLOT * smp_slots_total(c);
	}
	if (c->lay)
		c->lay->pool_base = c->pool_base;
	/* Densely over the entries the bank keeps: a spilled one is written
	 * in front of the instruction that reads it and needs no register. */
	{
		uint32_t b = c->pool_base;

		for (i = 0; i < c->npool; i++)
			if (!c->pool_spill[i]) {
				c->pool[i].sa_base = b;
				b += QUAD;
			}
		c->nkept = (b - c->pool_base) / QUAD;
		c->nsa = b;
	}
	return 0;
}


/* Unpack every packed input into its quad, before the program runs.
 *
 * The frame can hand a varying over as one packed 8888 dword in a primary
 * attribute instead of iterating it as a coordinate set, and it is far cheaper
 * that way - the same scene renders in 5 ms against 106. A program that only
 * moves the value to the output can read the dword as it stands; one that
 * computes with it needs the four bytes as floats, which is the same unpack
 * the pre-iterated texel gets. */
/* Which predicate carries "this fragment survives", p0..p3 as 1..4. */
#define SGX_PRED_SURVIVE	2u

/* "This fragment survives" is written by the kill test, which sits wherever
 * the discard is - so a path that never reaches a discard never writes it, and
 * the closing move into o0 is predicated on whatever the register held. It
 * happened to read true often enough to look right; alacritty's glyph passes,
 * which discard only on their background pass, then wrote nothing once that
 * pass started discarding as it should. Zero plus zero is positive-or-zero, so
 * the same test the kill uses sets it true at entry. */
static void emit_kill_init(struct cg *c)
{
	struct usse_insn proto;

	if (!c->fragment || !c->uses_kill)
		return;
	memset(&proto, 0, sizeof proto);
	proto.op = USSE_TEST;
	proto.skipinv = 1;
	proto.mask = 1;
	proto.test_type = USSE_TEST_POZ;
	proto.test_alu = USSE_TEST_FADD;
	proto.test_pdst = SGX_PRED_SURVIVE - 1;
	proto.dst.bank = USSE_TEMP;
	proto.dst.num = (uint8_t)c->killreg;
	proto.src[1].bank = USSE_CONST;
	proto.src[1].num = USSE_C_ZERO;
	proto.src[2].bank = USSE_CONST;
	proto.src[2].num = USSE_C_ZERO;
	emit(c, &proto);
}

static void emit_in_unpack(struct cg *c)
{
	/* Measured: reading x from the low byte instead swaps red and blue on
	 * every packed varying - "glamor mask" then wants ff0000 and gets
	 * 0000ff. The iterator packs in the texel's order. */
	static const uint8_t byte[4] = { 2, 1, 0, 3 };
	/* SGX_PACKED_ORDER=rgba reads x from the low byte instead, which says
	 * which order the record's colour slot is actually packed in. */
	static const uint8_t rgba[4] = { 0, 1, 2, 3 };
	const uint8_t *ord = (c->opts.frag_packed_rgba ||
			      getenv("SGX_PACKED_ORDER")) ? rgba : byte;
	struct usse_insn proto;
	unsigned i, k;

	if (!c->fragment || !(c->opts.frag_in_packed | c->opts.frag_in_f16))
		return;
	for (i = 0; i < c->nin && i < 16; i++) {
		uint8_t src;

		if (c->in_unpack[i] == NOREG)
			continue;
		/* the 8-bit form reads a packed colour as it is */
		if (c->u8 && !(c->opts.frag_in_f16 & (1u << i)))
			continue;
		src = (uint8_t)(c->frag_in_bases ?
				c->opts.frag_in_base[i] : QUAD * i);
		/* SGX_PACKED_BASE sweeps the register the packed varying is
		 * read from, to find where the iterator actually delivers it. */
		{
			const char *e = getenv("SGX_PACKED_BASE");

			if (e && *e)
				src = (uint8_t)strtoul(e, NULL, 0);
		}
		/* Half floats: two components a register, and the component
		 * field of a pack is a BYTE offset into the source, so the
		 * halves are at 0 and 2 - the vendor's encoder refuses
		 * anything else (usp/hwinst.c, "Byte-offset must be 0 or 2")
		 * and its own vertex unpack computes the same pair,
		 * (j * 2) >> 2 for the register and (j * 2) % 4 for the byte
		 * (opengles2/use.c:1516-1517). No scale: the value is already
		 * a float, not a normalised integer. */
		if (c->opts.frag_in_f16 & (1u << i)) {
			for (k = 0; k < QUAD; k++) {
				memset(&proto, 0, sizeof proto);
				proto.op = USSE_UNPCKF32F16;
				proto.mask = 1;
				proto.bytemask = 0xF;
				proto.dst.bank = USSE_TEMP;
				proto.dst.num = (uint8_t)(c->in_unpack[i] + k);
				proto.src[1].bank = USSE_PA;
				proto.src[1].num = (uint8_t)(src + k / 2u);
				proto.src[1].comp = (uint8_t)(2u * (k % 2u));
				proto.src[2] = proto.src[1];
				emit(c, &proto);
			}
			continue;
		}
		for (k = 0; k < QUAD; k++) {
			memset(&proto, 0, sizeof proto);
			proto.op = USSE_UNPCKF32U8;
			proto.mask = 1;
			proto.scale = 1;
			proto.bytemask = 0xF;	/* an f32 is written whole */
			proto.dst.bank = USSE_TEMP;
			proto.dst.num = (uint8_t)(c->in_unpack[i] + k);
			proto.src[1].bank = USSE_PA;
			proto.src[1].num = src;
			proto.src[1].comp = ord[k];
			proto.src[2] = proto.src[1];
			emit(c, &proto);
		}
	}
}

/* --- lowering ---------------------------------------------------------- */

static void lower_saturate(struct cg *c, const struct opnd *d, unsigned mask)
{
	struct usse_insn proto;
	struct opnd s[3];

	memset(&proto, 0, sizeof proto);
	memset(s, 0, sizeof s);
	s[1] = *d;
	s[1].swz = UIR_SWZ_XYZW;
	s[2] = konst(USSE_C_ZERO, 0);
	emit_vec(c, USSE_MAX, d, mask, s, 0x6, &proto);
	s[2] = konst(USSE_C_ONE, 0);
	emit_vec(c, USSE_MIN, d, mask, s, 0x6, &proto);
}

static void lower_dot(struct cg *c, const struct uir_insn *n, unsigned terms)
{
	struct usse_insn proto;
	struct opnd s[3], t, d;
	uint16_t want[4];
	unsigned i, single;

	memset(&proto, 0, sizeof proto);
	memset(s, 0, sizeof s);
	s[1] = resolve(c, &n->src[0]);
	s[2] = resolve(c, &n->src[1]);
	d = resolve(c, &n->dst);

	/* A single-channel result can be accumulated straight into the
	 * destination register, as the vendor does; otherwise it lands in a
	 * scratch and is replicated. */
	single = popcount4(n->writemask) == 1;
	if (single) {
		unsigned k = n->writemask & 1 ? 0 : (n->writemask & 2 ? 1 :
			     (n->writemask & 4 ? 2 : 3));

		t = d;
		t.base = (uint8_t)(d.base + k);
	} else {
		t = scratch_q(c, 0);
	}

	/* The dot accumulates over `terms` iterations into one register, so the
	 * destination must not advance. Confirmed by vendor code (f06-dot). */
	want[0] = MOE_INC0;
	for (i = 0; i < 2; i++)
		want[i + 2] = s[i + 1].swz == UIR_SWZ_XYZW ? MOE_INC1
							   : MOE_SWZ(s[i + 1].swz);
	want[1] = MOE_INC1;
	moe_need(c, want);

	proto.repeat = (uint8_t)terms;
	proto.op = USSE_DP;
	proto.dst.bank = t.bank;
	proto.dst.num = t.base;
	proto.src[1].bank = s[1].bank; proto.src[1].num = s[1].base;
	proto.src[1].neg = s[1].neg;   proto.src[1].abs = s[1].abs;
	proto.src[2].bank = s[2].bank; proto.src[2].num = s[2].base;
	proto.src[2].neg = s[2].neg;   proto.src[2].abs = s[2].abs;
	emit(c, &proto);
	if (single)
		return;

	/* Replicate the scalar across the destination mask. */
	memset(&proto, 0, sizeof proto);
	memset(s, 0, sizeof s);
	s[1] = t;
	s[1].swz = UIR_SWZ_XXXX;
	emit_vec(c, USSE_MOV, &d, n->writemask, s, 0x2, &proto);
}

/* dst = test(a - b) ? 1 : 0, or with invert the other way round. SGE is the
 * inverted form: a >= b is !(a - b < 0). It used to be lowered as b - a < 0,
 * which is a > b - the equal case came out 0, so step(x, x) and any
 * comparison against the value's own bound went the wrong way. movc's .tn is
 * a strict less-than-zero test (usedisasm.c maps EXTSIGNED to
 * USEASM_TEST_LTZERO), and a - a is +0.0, which it does not take. */
static void lower_cmpset(struct cg *c, const struct uir_insn *n, unsigned test,
			 int invert)
{
	struct usse_insn proto;
	struct opnd s[3], t, d;
	struct opnd a = resolve(c, &n->src[0]);
	struct opnd b = resolve(c, &n->src[1]);

	memset(&proto, 0, sizeof proto);
	memset(s, 0, sizeof s);
	t = scratch_q(c, 0);
	d = resolve(c, &n->dst);

	/* t = a - b, as -b + a when only b can be src0 */
	s[1] = konst(USSE_C_ONE, 0);
	if (a.bank != USSE_TEMP && a.bank != USSE_PA &&
	    (b.bank == USSE_TEMP || b.bank == USSE_PA)) {
		s[0] = b;
		s[0].neg = !s[0].neg;
		s[2] = a;
	} else {
		s[0] = legal_src0(c, a, 1, n->writemask);
		s[2] = b;
		s[2].neg = !s[2].neg;
	}
	emit_vec(c, USSE_MAD, &t, n->writemask, s, 0x7, &proto);

	memset(&proto, 0, sizeof proto);
	memset(s, 0, sizeof s);
	proto.movc_test = (uint8_t)test;
	s[0] = t;
	s[1] = konst(invert ? USSE_C_ZERO : USSE_C_ONE, 0);
	s[2] = konst(invert ? USSE_C_ONE : USSE_C_ZERO, 0);
	emit_vec(c, USSE_MOVC, &d, n->writemask, s, 0x7, &proto);
}

/* Put the uniforms one instruction reads into scratch quads with LIMM, right
 * in front of it. The values are left at zero: the driver patches them in as
 * they change, which is why the map of instruction to uniform dword is
 * reported rather than assumed. */
static void materialise_uniforms(struct cg *c, const struct uir_insn *n)
{
	struct usse_insn in;
	unsigned s, k;

	if (!c->vtx_imm && !c->imm_temp)
		return;
	for (s = 0; s < UIR_MAX_UNIFORM; s++)
		c->uni_live[s] = NOREG;
	for (s = 0; s < UIR_MAX_SRC; s++)
		c->imm_live[s] = NOREG;
	c->uni_used = 0;
	c->cur_src = n->src;

	/* Uniforms move to temps only where they have no bank to live in,
	 * which is the vertex path: a fragment program reads them from the sa
	 * bank and materialises its spilled literals alone. */
	for (s = 0; c->vtx_limm && c->vtx_imm && s < n->nsrc; s++) {
		unsigned u = n->src[s].index;

		if (n->src[s].cls != UIR_REG_UNIFORM)
			continue;
		if (u >= UIR_MAX_UNIFORM) {
			fail(c, "uniform %u is past the %u this handles", u,
			     UIR_MAX_UNIFORM);
			return;
		}
		if (c->uni_live[u] != NOREG)
			continue;	/* already in a scratch quad */
		if (c->uni_used >= UIR_MAX_SRC) {
			fail(c, "more than %u distinct uniforms in one "
				"instruction", UIR_MAX_SRC);
			return;
		}
		c->uni_live[u] = c->uni_temp + QUAD * c->uni_used++;
		for (k = 0; k < QUAD; k++) {
			if (c->nlimm >= UIR_MAX_LIMM) {
				fail(c, "more than %u materialised uniform "
					"dwords", UIR_MAX_LIMM);
				return;
			}
			memset(&in, 0, sizeof in);
			in.op = USSE_LIMM;
			in.dst.bank = USSE_TEMP;
			in.dst.num = (uint8_t)(c->uni_live[u] + k);
			in.imm = 0;
			c->limm[c->nlimm].insn = (uint32_t)c->n;
			c->limm[c->nlimm].dword = QUAD * u + k;
			c->nlimm++;
			emit(c, &in);
		}
	}

	/* An immediate goes the same way, and needs no patching later: its
	 * value is known here. This is what lets a vertex program use a
	 * constant other than the hardware's own 0.0 and 1.0. */
	for (s = 0; s < n->nsrc; s++) {
		unsigned hw, hwswz, comp;

		if (n->src[s].cls != UIR_REG_IMM)
			continue;
		/* A vertex program has no pool and materialises every
		 * literal; a fragment one materialises only what the bank
		 * could not hold. */
		if (!c->vtx_imm) {
			if (imm_hw_const(&n->src[s], c->fragment, &hw, &hwswz))
				continue;
			if (!c->pool_spill[pool_add_c(c, n->src[s].immu,
						      &comp)])
				continue;
		}
		/* imm_live is indexed by the source number, so that is what
		 * bounds it - testing the count of materialised operands let
		 * a fifth source write past the array and over cur_src. */
		if (s >= UIR_MAX_SRC || c->uni_used >= UIR_MAX_SRC) {
			fail(c, "more than %u materialised operands in one "
				"instruction", UIR_MAX_SRC);
			return;
		}
		c->imm_live[s] = c->uni_temp + QUAD * c->uni_used++;
		for (k = 0; k < QUAD; k++) {
			memset(&in, 0, sizeof in);
			in.op = USSE_LIMM;
			in.dst.bank = USSE_TEMP;
			in.dst.num = (uint8_t)(c->imm_live[s] + k);
			memcpy(&in.imm, &n->src[s].imm[k], 4);
			emit(c, &in);
		}
	}
}

/* Ends a fragment program: the packed pixel moves into o0. A shader that
 * discards selects between it and o0's incoming value first - the destination,
 * which the read-modify-write object type preloads - so a discarded fragment
 * leaves the pixel it found. */
/* The vendor's punch-through preamble (opengles2/use.c:3661-3683): a NOP and
 * PCOEFF, which hands the ISP the depth plane the three coefficient
 * attributes carry. Operands skewed by one register, as the MOE steps them
 * over its two iterations; src2 is the second feedback word. */
static void emit_pt_preamble(struct cg *c)
{
	static const float markf[4] = { -1.5e30f, 2.5e29f, -3.5e28f, 4.5e27f };
	uint32_t mark[4];
	struct usse_insn in;
	unsigned comp, p = c->opts.frag_pt_pa;

	if (!c->pt)
		return;
	memcpy(mark, markf, sizeof mark);
	c->pt_poolidx = pool_add_c(c, mark, &comp);
	if (c->failed)
		return;
	c->pt_sa = c->pool[c->pt_poolidx].sa_base;
	if (c->pt_sa + 1u > 0x7fu) {
		fail(c, "punch-through feedback words past sa127");
		return;
	}
	memset(&in, 0, sizeof in);
	in.op = USSE_NOP;
	emit(c, &in);
	memset(&in, 0, sizeof in);
	in.op = USSE_RAW;
	in.raw_w1 = 0xF8300004u;
	in.imm = 0xB0000000u | ((p - 1u) & 0x7fu) << 14 |
		 ((p + 1u) & 0x7fu) << 7 | ((c->pt_sa + 1u) & 0x7fu);
	emit(c, &in);
}

/* Phase 1 of a punch-through program: it runs for the pixels the ISP kept
 * and writes their colour out of the primary attribute phase 0 left it in.
 * It starts on an instruction pair (usp/uspshader.c:795-800), and a blend
 * the driver appends behind this move runs in it too. */
static void emit_pt_phase1(struct cg *c)
{
	struct usse_insn in;

	if (!c->pt)
		return;
	memset(&in, 0, sizeof in);
	in.op = USSE_NOP;
	if (c->n & 1)
		emit(c, &in);
	c->pt_phase1 = (uint32_t)c->n;
	memset(&in, 0, sizeof in);
	in.op = USSE_MOV;
	in.mask = 1;
	in.dst.bank = USSE_OUT;
	in.dst.num = 0;
	in.src[1].bank = USSE_PA;
	in.src[1].num = (uint8_t)c->opts.frag_pt_pa;
	in.end = 1;
	emit(c, &in);
}

/* The instruction that computed the fragment's colour writes o0 and ends the
 * program itself, saving the move a pixel - when it wrote the whole register
 * unpredicated and nothing branches past it. */
static int end_fold(struct cg *c)
{
	struct usse_insn in = c->last_in;
	const char *e = NULL;
	uint32_t i;
	uint64_t w;

	if (!c->n || getenv("SGX_NO_END_FOLD") || in.pred || in.end ||
	    in.dst.bank != USSE_TEMP || in.dst.num != c->fragout ||
	    in.repeat > 1)
		return 0;
	if (!((in.op == USSE_SOPWM && in.sop_wmask == 0xfu) ||
	      (in.op == USSE_MOV && in.mask == 1) || in.op == USSE_LIMM))
		return 0;
	for (i = 0; c->labelpc && c->s && i <= c->s->next_label; i++)
		if (c->labelpc[i] == (uint32_t)c->n)
			return 0;
	if (usse_encode(&c->last_in, &c->end_fold_word, &e) != 0)
		return 0;
	in.dst.bank = USSE_OUT;
	in.dst.num = 0;
	in.end = 1;
	if (usse_encode(&in, &w, &e) != 0)
		return 0;
	/* its old destination no longer counts, its sources still do */
	c->ntemps = c->ntemps_prev;
	for (i = 0; i < 3; i++)
		if ((usse_op_srcs(in.op) >> i) & 1)
			note_use(c, &in.src[i]);
	if (c->out && c->n <= c->cap)
		c->out[c->n - 1] = w;
	if (c->listing && c->n - 1 < c->lcap)
		c->listing[c->n - 1] = in;
	if (c->efo && c->slist)
		c->slist[c->n - 1] = in;
	c->last_in = in;
	c->last_end = 1;
	c->end_folded = 1;
	return 1;
}

static void emit_frag_tail(struct cg *c)
{
	struct usse_insn proto;

	/* Punch-through: ATST8 tells the ISP which pixels survive - p1 -
	 * ending phase 0. The ISP commits their depth and drops the rest
	 * (use.c:3686-3706), and phase 1 writes the colour of those left.
	 * Written to o0 in phase 0 instead, every pixel kept it: measured,
	 * the discard did nothing. */
	if (c->pt) {
		memset(&proto, 0, sizeof proto);
		proto.op = USSE_MOV;
		proto.mask = 1;
		/* Temporaries do not survive into phase 1; a primary
		 * attribute does, and ATST8 names it (use.c:3690). */
		proto.dst.bank = USSE_PA;
		proto.dst.num = (uint8_t)c->opts.frag_pt_pa;
		proto.src[1].bank = USSE_TEMP;
		proto.src[1].num = (uint8_t)c->fragout;
		emit(c, &proto);
		memset(&proto, 0, sizeof proto);
		proto.op = USSE_RAW;
		proto.raw_w1 = 0xF9340406u;
		proto.imm = 0xF0000000u |
			    (c->opts.frag_pt_pa & 0x7fu) << 21 |
			    (c->opts.frag_pt_pa & 0x7fu) << 14 |
			    (c->pt_sa & 0x7fu) << 7 |
			    ((c->pt_sa + 1u) & 0x7fu);
		emit(c, &proto);
		return;
	}

	if (!c->uses_kill && end_fold(c))
		return;
	/* Without .end the USSE runs on into whatever follows it in memory. */
	memset(&proto, 0, sizeof proto);
	proto.op = USSE_MOV;
	proto.mask = 1;
	proto.dst.bank = USSE_OUT;
	proto.dst.num = 0;
	proto.src[1].bank = USSE_TEMP;
	proto.src[1].num = (uint8_t)c->fragout;
	proto.skipinv = c->uses_kill;
	proto.pred = c->uses_kill ? SGX_PRED_SURVIVE : 0;
	proto.end = !c->uses_kill;
	emit(c, &proto);
	if (!c->uses_kill)
		return;
	/* The program ends on its own instruction rather than on the
	 * predicated one: whether .end is honoured when the predicate is false
	 * is not established, and a program that runs off its end stalls the
	 * raster. */
	memset(&proto, 0, sizeof proto);
	proto.op = USSE_NOP;
	proto.end = 1;
	emit(c, &proto);
}

/* Record that the branch about to be emitted targets a label, so the offset
 * can be filled in once every label's address is known. */
static int branch_fixup(struct cg *c, uint32_t target, uint8_t pred)
{
	if (c->nfix == c->fix_cap) {
		size_t nc = c->fix_cap ? c->fix_cap * 2 : 8;
		void *p = realloc(c->fix, nc * sizeof *c->fix);

		if (!p) { fail(c, "out of memory"); return -1; }
		c->fix = p;
		c->fix_cap = nc;
	}
	c->fix[c->nfix].at = (uint32_t)c->n;
	c->fix[c->nfix].target = target;
	/* The fixup rebuilds the branch from scratch, so the predicate it was
	 * emitted with has to survive here or a conditional branch is patched
	 * into an unconditional one - every if taken, every loop endless. */
	c->fix[c->nfix].pred = pred;
	c->fix[c->nfix].direct = 0;
	c->nfix++;
	return 0;
}

static uint32_t fix_dest(const struct cg *c, size_t i)
{
	return c->fix[i].direct ? c->fix[i].target : c->labelpc[c->fix[i].target];
}

/* Open four slots at the even address p: br over them, nop, the island's br
 * to dest, nop. An even count keeps every later pair as it was. */
static void island_insert(struct cg *c, uint32_t p, uint32_t dest)
{
	struct usse_insn nop;
	uint64_t w = 0;
	const char *e = NULL;
	uint32_t i;
	size_t k;

	if ((c->out && c->n + 4 > c->cap) || (c->listing && c->n + 4 > c->lcap)) {
		fail(c, "output buffer holds %zu instructions, need more", c->cap);
		return;
	}
	if (c->nfix + 2 > c->fix_cap) {
		size_t nc = c->fix_cap * 2 + 2;
		void *np = realloc(c->fix, nc * sizeof *c->fix);

		if (!np) { fail(c, "out of memory"); return; }
		c->fix = np;
		c->fix_cap = nc;
	}
	if (c->out)
		memmove(c->out + p + 4, c->out + p, (c->n - p) * sizeof *c->out);
	if (c->listing)
		memmove(c->listing + p + 4, c->listing + p,
			(c->n - p) * sizeof *c->listing);
	for (i = 0; i <= c->s->next_label; i++)
		if (c->labelpc[i] != 0xffffffffu && c->labelpc[i] >= p)
			c->labelpc[i] += 4;
	for (k = 0; k < c->nfix; k++) {
		if (c->fix[k].at >= p)
			c->fix[k].at += 4;
		if (c->fix[k].direct && c->fix[k].target >= p)
			c->fix[k].target += 4;
	}
	for (k = 0; k < c->nlimm; k++)
		if (c->limm[k].insn >= p)
			c->limm[k].insn += 4;
	if (c->pt && c->pt_phase1 >= p)
		c->pt_phase1 += 4;
	if (dest >= p)
		dest += 4;
	c->n += 4;

	memset(&nop, 0, sizeof nop);
	nop.op = USSE_NOP;
	nop.skipinv = 1;
	if (usse_encode(&nop, &w, &e) != 0) {
		fail(c, "island: %s", e ? e : "encode failed");
		return;
	}
	for (i = 0; i < 4; i++) {
		if (c->out)
			c->out[p + i] = w;
		if (c->listing)
			c->listing[p + i] = nop;
	}
	c->fix[c->nfix].at = p;
	c->fix[c->nfix].target = p + 4;
	c->fix[c->nfix].pred = 0;
	c->fix[c->nfix].direct = 1;
	c->fix[c->nfix + 1].at = p + 2;
	c->fix[c->nfix + 1].target = dest;
	c->fix[c->nfix + 1].pred = 0;
	c->fix[c->nfix + 1].direct = 1;
	c->nfix += 2;
}

/* A branch reaches 2048 instructions either way. One further away goes
 * through an island half that far, so the islands inserted later between
 * the two cannot push it out of reach; the island's own branch may need
 * another. */
static void branch_islands(struct cg *c)
{
	size_t i, nisl = 0;

	for (i = 0; i < c->nfix && !c->failed; i++) {
		uint32_t at = c->fix[i].at, dest, p;
		long off;

		if (!c->fix[i].direct && (c->fix[i].target > c->s->next_label ||
		    c->labelpc[c->fix[i].target] == 0xffffffffu))
			continue;
		dest = fix_dest(c, i);
		off = (long)dest - (long)at;
		if (off >= -2048 && off <= 2047)
			continue;
		if (++nisl > c->n / 64u + 4u) {
			fail(c, "branch islands do not converge");
			break;
		}
		p = off > 0 ? (at + 1024u) & ~1u : (at - 1024u) & ~1u;
		island_insert(c, p, dest);
		if (c->failed)
			break;
		/* the branch, now past p or not, goes to the island */
		c->fix[i].target = p + 2;
		c->fix[i].direct = 1;
		i = (size_t)-1;
	}
}

/* Where a sampler's descriptor sits in the secondary bank. The register field
 * is seven bits, and the value was truncated to it before the encoder could
 * complain - a program with enough uniforms wrapped back into range and read
 * three unrelated floats as {ctl, fmt, addr}, which faults or never returns. */
/* What the frame delivers for a sampler unit, from the options: the class
 * of the register the fetch returns and how many planes the surface is
 * stored in. Past the caller's array both are the packed 8888 default. */
static unsigned tex_class_of(const struct cg *c, unsigned unit)
{
	if (c->opts.tex_class && unit < c->opts.ntex_units)
		return c->opts.tex_class[unit];
	return UIR_TEXCLASS_U8888;
}

static unsigned tex_chunks_of(const struct cg *c, unsigned unit)
{
	if (c->opts.tex_chunks && unit < c->opts.ntex_units &&
	    c->opts.tex_chunks[unit] > 1)
		return c->opts.tex_chunks[unit];
	return 1;
}

/* Sampler u's first state block, unit-major over the chunks before it. */
static uint32_t smp_slot_of(const struct cg *c, unsigned unit)
{
	uint32_t s = 0;
	unsigned u;

	for (u = 0; u < unit; u++)
		s += tex_chunks_of(c, u);
	return s;
}

static uint32_t smp_slots_total(const struct cg *c)
{
	return smp_slot_of(c, c->nsamp);
}

/* Where the sample reads its {ctl, fmt, addr} block. This has to be the layout
 * alloc_regs() laid down - smp_base, then SMP_SLOT registers a block, a block
 * per chunk - and not a formula of its own. A quad per uniform and a quad per
 * sampler happened to agree with it for as long as both were true; once
 * uniforms were packed to the widths they are read through, the sample went on
 * reading where the literal pool now starts and alacritty's glyphs sampled
 * constants. */
static int smp_desc_reg(struct cg *c, uint32_t index, uint32_t chunk,
			uint8_t *out)
{
	uint32_t r = c->smp_base + SMP_SLOT * (smp_slot_of(c, index) + chunk);

	if (r > 127u) {
		fail(c, "sampler %u chunk %u needs sa%u, past the %u the "
			"encoding reaches", index, chunk, r, 127u);
		return -1;
	}
	*out = (uint8_t)r;
	return 0;
}

/* The state operand of a sample: the sa block the driver fills for a
 * fragment program; for a vertex program, which has no secondary bank, three
 * temporaries loaded with LIMMs the driver patches like its uniforms. */
static int smp_state(struct cg *c, uint32_t index, uint32_t chunk,
		     struct usse_operand *o)
{
	struct usse_insn in;
	struct opnd t;
	uint16_t req[4];
	uint32_t slot, j;
	int req_set;

	if (c->fragment || !c->vtx_limm) {
		o->bank = USSE_SA;
		return smp_desc_reg(c, index, chunk, &o->num);
	}
	slot = smp_slot_of(c, index) + chunk;
	t = scratch_qw(c, 0, SMP_SLOT);
	/* the MOE state asked for is the sample's, not the loads' */
	memcpy(req, c->moe_req, sizeof req);
	req_set = c->moe_req_set;
	c->moe_req_set = 0;
	for (j = 0; j < SMP_SLOT; j++) {
		if (c->nlimm >= UIR_MAX_LIMM) {
			fail(c, "more than %u materialised dwords", UIR_MAX_LIMM);
			return -1;
		}
		memset(&in, 0, sizeof in);
		in.op = USSE_LIMM;
		in.dst.bank = USSE_TEMP;
		in.dst.num = (uint8_t)(t.base + j);
		c->limm[c->nlimm].insn = (uint32_t)c->n;
		c->limm[c->nlimm].dword = UIR_LIMM_SMP | (SMP_SLOT * slot + j);
		c->nlimm++;
		emit(c, &in);
	}
	memcpy(c->moe_req, req, sizeof req);
	c->moe_req_set = req_set;
	o->bank = USSE_TEMP;
	o->num = t.base;
	return 0;
}

/* Channels of instruction idx's result read before each is written again.
 * Conservative: control flow ends the walk with every channel live. */
static unsigned dst_live_chans(const struct cg *c, size_t idx)
{
	const struct uir_insn *n = &c->s->insns[idx];
	unsigned need = 0, killed = 0, j, i, k;

	if (n->dst.cls != UIR_REG_VIRT)
		return 0xf;
	for (j = (unsigned)idx + 1; j < c->s->ninsns && killed != 0xf; j++) {
		const struct uir_insn *in = &c->s->insns[j];
		int ew;

		switch (in->op) {
		case UIR_LABEL: case UIR_BR: case UIR_BRC: case UIR_RET:
			return need | (~killed & 0xfu);
		case UIR_MOV: case UIR_ADD: case UIR_SUB: case UIR_MUL:
		case UIR_MAD: case UIR_MIN: case UIR_MAX: case UIR_FRC:
		case UIR_FLOOR: case UIR_SLT: case UIR_SGE: case UIR_SEQ:
		case UIR_SNE: case UIR_CMP:
			ew = 1;
			break;
		default:
			ew = in->op >= UIR_IADD && in->op <= UIR_UCMP;
			break;
		}
		for (i = 0; i < in->nsrc && i < UIR_MAX_SRC; i++) {
			const struct uir_ref *r = &in->src[i];
			unsigned rm = ew && in->writemask ? in->writemask : 0xfu;

			if (r->cls != UIR_REG_VIRT || r->index != n->dst.index)
				continue;
			for (k = 0; k < 4; k++)
				if (rm & (1u << k)) {
					unsigned ch = chan(r->swizzle, k);

					if (!(killed & (1u << ch)))
						need |= 1u << ch;
				}
		}
		if (in->dst.cls == UIR_REG_VIRT && in->dst.index == n->dst.index &&
		    in->op != UIR_BRC && in->op != UIR_KILL)
			killed |= in->writemask ? in->writemask : 0xfu;
	}
	return need;
}

/* The packed 8888 dword's first byte is blue, the order the pixel back end
 * reads: byte k of the texel for channel r, g, b, a. */
static const uint8_t u8888_byte[4] = { 2, 1, 0, 3 };

/* One unpack, emitted straight: byte or half `comp` of src into dst as a
 * float, scaled to [0, 1] when the source is normalised. */
static void emit_unpack(struct cg *c, unsigned op, uint8_t dst, uint8_t sbank,
			uint8_t src, unsigned comp, int scale)
{
	struct usse_insn p;

	memset(&p, 0, sizeof p);
	p.op = (uint8_t)op;
	p.mask = 1;
	p.scale = (uint8_t)scale;
	p.bytemask = 0xF;	/* an f32 is written whole */
	p.dst.bank = USSE_TEMP;
	p.dst.num = dst;
	p.src[1].bank = sbank;
	p.src[1].num = src;
	p.src[1].comp = (uint8_t)comp;
	p.src[2] = p.src[1];
	emit(c, &p);
}

static void emit_wdf(struct cg *c, unsigned drc)
{
	struct usse_insn p;

	if (getenv("SGX_NO_WDF"))
		return;
	memset(&p, 0, sizeof p);
	p.op = USSE_WDF;
	p.smp_drc = (uint8_t)drc;
	emit(c, &p);
	/* A probe: how many waits it takes. If one wait retires one
	 * outstanding read rather than all of them, more of them should help
	 * in proportion. */
	{
		const char *e = getenv("SGX_WDF_COUNT");
		unsigned k, extra = e && *e ? (unsigned)atoi(e) : 0;

		for (k = 1; k < extra; k++) {
			memset(&p, 0, sizeof p);
			p.op = USSE_WDF;
			emit(c, &p);
		}
	}
}

/* Whether an operand reaches a register a deferred sample still writes;
 * every operand is taken to reach three above its base, which covers any
 * repeat or swizzle the MOE may apply */
static int wdf_touches(const struct cg *c, const struct usse_operand *o)
{
	unsigned k;

	for (k = 0; k < c->npend; k++)
		if (o->bank == c->pend[k].bank &&
		    c->pend[k].num >= o->num && c->pend[k].num <= o->num + 3u)
			return 1;
	return 0;
}

static int wdf_needed(const struct cg *c, const struct usse_insn *in)
{
	unsigned slots = usse_op_srcs(in->op), i;

	if (in->end || in->syncstart || in->op == USSE_BR ||
	    in->op == USSE_BA || in->op == USSE_EMIT || in->op == USSE_WDF)
		return 1;
	/* another sample writing the same register is ordered behind it */
	if (in->op == USSE_SMP)
		return wdf_touches(c, &in->src[0]);
	if (usse_op_has_dst(in->op) && wdf_touches(c, &in->dst))
		return 1;
	for (i = 0; i < 3; i++)
		if (((slots >> i) & 1) && wdf_touches(c, &in->src[i]))
			return 1;
	return 0;
}

static void wdf_flush(struct cg *c)
{
	uint16_t req[4];
	int req_set = c->moe_req_set;
	unsigned d;

	/* the MOE state asked for belongs to the instruction being emitted,
	 * not to the waits put in front of it */
	memcpy(req, c->moe_req, sizeof req);
	c->moe_req_set = 0;
	c->flushing = 1;
	for (d = 0; d < 2; d++)
		if (c->pend_drc[d])
			emit_wdf(c, d);
	c->flushing = 0;
	memcpy(c->moe_req, req, sizeof req);
	c->moe_req_set = req_set;
	c->npend = 0;
	c->pend_drc[0] = c->pend_drc[1] = 0;
}

/* Emit a sample and its wait. The wait goes where the result is first
 * needed rather than right behind it (usc2 finalise.c InsertWaitsBP), the
 * two DRCs taking alternate samples, seven at most each; SGX_NO_WDF_DEFER
 * waits behind every sample. */
static void emit_smp(struct cg *c, struct usse_insn *in)
{
	unsigned d;

	if (getenv("SGX_NO_WDF_DEFER") || in->end) {
		emit(c, in);
		emit_wdf(c, in->smp_drc);
		return;
	}
	d = c->drc_next;
	c->drc_next ^= 1u;
	if (c->pend_drc[d] >= 7u ||
	    c->npend >= sizeof c->pend / sizeof c->pend[0])
		wdf_flush(c);
	in->smp_drc = (uint8_t)d;
	emit(c, in);
	c->pend[c->npend].bank = in->dst.bank;
	c->pend[c->npend].num = in->dst.num;
	c->npend++;
	c->pend_drc[d]++;
}

/* How many channels a class delivers per chunk. */
static unsigned tex_class_chans(unsigned cls)
{
	switch (cls) {
	case UIR_TEXCLASS_F1616: case UIR_TEXCLASS_U1616:
	case UIR_TEXCLASS_S1616:
		return 2;
	case UIR_TEXCLASS_U8888:
		return 4;
	default:
		return 1;
	}
}

/* Where the chunks' registers go. A float chunk is already the channel it
 * stands for, so it lands in the destination directly - chunk k is channel
 * k. Anything else is unpacked afterwards, so the raw registers go to
 * scratch; a packed 8888 texel keeps the old in-place unpack, which writes
 * the quad back to front so the source survives. */
static struct opnd smp_raw_dest(struct cg *c, struct opnd d, unsigned cls,
				unsigned nchunk)
{
	if (cls == UIR_TEXCLASS_F32 || cls == UIR_TEXCLASS_U8888 ||
	    d.bank != USSE_TEMP)
		return d;
	return scratch_qw(c, 1, nchunk);
}

/* Four floats out of what the unit delivered. The channels the format
 * does not carry read as GL says a texture without them samples: zero,
 * and one for alpha. */
static void smp_unpack_class(struct cg *c, struct opnd d, struct opnd raw,
			     unsigned cls, unsigned nchunk, unsigned live)
{
	static const uint16_t reset[4] = {
		MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1
	};
	unsigned chans = tex_class_chans(cls) * nchunk, k, op, scale = 1;

	if (chans > QUAD)
		chans = QUAD;
	moe_need(c, reset);
	switch (cls) {
	case UIR_TEXCLASS_U8888:
		/* Back to front: the texel sits in the first register of the
		 * quad it unpacks into, so writing that one first would
		 * destroy the source the other three still read. */
		for (k = QUAD; k-- > 0; )
			if (live & (1u << k))
				emit_unpack(c, USSE_UNPCKF32U8,
					    (uint8_t)(d.base + k), raw.bank,
					    raw.base, u8888_byte[k], 1);
		return;
	case UIR_TEXCLASS_F32:
		break;
	case UIR_TEXCLASS_F16: case UIR_TEXCLASS_F1616:
		op = USSE_UNPCKF32F16; scale = 0;
		goto halves;
	case UIR_TEXCLASS_U16: case UIR_TEXCLASS_U1616:
		op = USSE_UNPCKF32U16;
		goto halves;
	case UIR_TEXCLASS_S16: case UIR_TEXCLASS_S1616:
		op = USSE_UNPCKF32S16;
halves:
		/* Channel j is half j % per of chunk j / per, low half first.
		 * The component a pack names is a BYTE offset into the source
		 * register, so the halves of a 16-bit format are 0 and 2 -
		 * the vendor's own encoder refuses anything else for U16, S16
		 * and F16 (usp/hwinst.c HWInstEncodePCKUNPCKInstNonVec,
		 * "Byte-offset must be 0 or 2"). Naming them 0 and 1 read the
		 * low half correctly and the high half as zero: RGBA16F came
		 * back with red and blue right and green zero. */
		for (k = 0; k < chans; k++) {
			unsigned per = tex_class_chans(cls);

			emit_unpack(c, op, (uint8_t)(d.base + k), raw.bank,
				    (uint8_t)(raw.base + k / per),
				    2u * (k % per), (int)scale);
		}
		break;
	default:
		fail(c, "texel class %u has no unpack", cls);
		return;
	}
	for (k = chans; k < QUAD; k++) {
		struct usse_insn p;

		memset(&p, 0, sizeof p);
		p.op = USSE_MOV;
		p.mask = 1;
		p.dst.bank = USSE_TEMP;
		p.dst.num = (uint8_t)(d.base + k);
		p.src[1].bank = USSE_CONST;
		p.src[1].num = k == 3 ? USSE_C_ONE : USSE_C_ZERO;
		emit(c, &p);
	}
}

/* ---- 32-bit integers ------------------------------------------------------
 *
 * The part has no 32-bit integer ALU: sums and products are built from the
 * 16x16+32 IMAE and a PCKUNPCK that joins two halves, per channel, the way
 * the vendor's compiler does on this core (work/int32/VENDOR-INT.md). */

/* One register of an operand, for the channel the destination's k reads. */
static struct usse_operand iop(const struct opnd *o, unsigned k)
{
	struct usse_operand r;

	memset(&r, 0, sizeof r);
	r.bank = o->bank;
	r.num = (uint8_t)(o->base + chan(o->swz, k));
	return r;
}

static struct usse_operand ireg(unsigned num)
{
	struct usse_operand r;

	memset(&r, 0, sizeof r);
	r.bank = USSE_TEMP;
	r.num = (uint8_t)num;
	return r;
}

static struct usse_operand iimm(unsigned v)
{
	struct usse_operand r;

	memset(&r, 0, sizeof r);
	r.bank = USSE_IMMB;
	r.num = (uint8_t)v;
	return r;
}

static struct usse_operand ihalf(struct usse_operand r, int hi)
{
	r.comp = hi ? 2 : 0;
	return r;
}

/* Emit one single-channel instruction. */
static void ione(struct cg *c, struct usse_insn *in)
{
	static const uint16_t want[4] = {
		MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1
	};

	in->mask = 1;
	in->repeat = 0;
	moe_need(c, want);
	emit(c, in);
}

static void iemit(struct cg *c, unsigned op, struct usse_operand d,
		  struct usse_operand s0, struct usse_operand s1,
		  struct usse_operand s2)
{
	struct usse_insn in;

	memset(&in, 0, sizeof in);
	in.op = (uint8_t)op;
	in.dst = d;
	in.src[0] = s0;
	in.src[1] = s1;
	in.src[2] = s2;
	ione(c, &in);
}

static void ilimm(struct cg *c, unsigned num, uint32_t v)
{
	struct usse_insn in;

	memset(&in, 0, sizeof in);
	in.op = USSE_LIMM;
	in.dst = ireg(num);
	in.imm = v;
	emit(c, &in);
}

static struct u8_reg *u8_find(struct cg *c, enum uir_regclass cls,
			      uint32_t index, int create)
{
	unsigned i;

	for (i = 0; i < c->u8_n; i++)
		if (c->u8_reg[i].cls == cls && c->u8_reg[i].index == index)
			return &c->u8_reg[i];
	if (!create || c->u8_n >= U8_MAXREG)
		return NULL;
	memset(&c->u8_reg[c->u8_n], 0, sizeof c->u8_reg[0]);
	c->u8_reg[c->u8_n].cls = cls;
	c->u8_reg[c->u8_n].index = index;
	return &c->u8_reg[c->u8_n++];
}

/* Channel ch of an operand as a product. A factor lands in the byte of the
 * channel it is read in, so a source channel other than ch has to be a value
 * that is the same in every byte - a constant. */
static int u8_value(struct cg *c, const struct uir_ref *r, unsigned ch,
		    struct u8_prod *out)
{
	unsigned sc = (r->swizzle >> (2u * ch)) & 3u;
	const struct u8_reg *v;

	memset(out, 0, sizeof *out);
	if (r->negate || r->absolute)
		return -1;
	switch (r->cls) {
	case UIR_REG_IMM:
		if (!(r->imm[sc] >= 0.0f && r->imm[sc] <= 1.0f))
			return -1;
		if (r->imm[sc] == 1.0f)
			return 0;
		out->n = 1;
		out->f[0].kind = U8F_IMM;
		out->f[0].byte = (uint8_t)(r->imm[sc] * 255.0f + 0.5f);
		return 0;
	case UIR_REG_IN:
		/* A packed colour is a factor as it arrived, like a texel */
		if (r->index < 16 && (c->opts.frag_in_packed & (1u << r->index)) &&
		    !(c->opts.frag_in_f16 & (1u << r->index))) {
			if (sc != ch || c->opts.frag_packed_rgba)
				return -1;
			out->n = 1;
			out->f[0].kind = U8F_TEX;
			out->f[0].pa = (uint8_t)(c->frag_in_bases ?
				c->opts.frag_in_base[r->index] :
				QUAD * r->index);
			return 0;
		}
		/* fall through */
	case UIR_REG_UNIFORM:
		if (sc != ch)
			return -1;
		out->n = 1;
		out->f[0].kind = U8F_FLT;
		out->f[0].cls = r->cls;
		out->f[0].index = r->index;
		return 0;
	case UIR_REG_VIRT:
	case UIR_REG_OUT:
		v = u8_find(c, r->cls, r->index, 0);
		if (!v || !(v->set & (1u << sc)))
			return -1;
		*out = v->ch[sc];
		if (sc != ch) {
			unsigned k;

			for (k = 0; k < out->n; k++)
				if (out->f[k].kind != U8F_IMM)
					return -1;
		}
		return 0;
	default:
		return -1;
	}
}

/* A MOV or MUL, tracked rather than emitted. */
static void u8_eval(struct cg *c, const struct uir_insn *n, size_t idx)
{
	struct u8_prod a, b;
	struct u8_reg *d;
	unsigned ch, k;

	if ((n->dst.cls != UIR_REG_VIRT &&
	     !(n->dst.cls == UIR_REG_OUT && n->dst.index == 0)) ||
	    !(d = u8_find(c, n->dst.cls, n->dst.index, 1))) {
		fail(c, "instruction %zu: not a value the 8-bit form tracks",
		     idx);
		return;
	}
	for (ch = 0; ch < 4; ch++) {
		if (!((n->writemask ? n->writemask : 0xfu) & (1u << ch)))
			continue;
		if (u8_value(c, &n->src[0], ch, &a) ||
		    (n->op == UIR_MUL && u8_value(c, &n->src[1], ch, &b))) {
			fail(c, "instruction %zu: an operand the 8-bit form "
				"cannot read", idx);
			return;
		}
		if (n->op == UIR_MUL) {
			if (a.n + b.n > U8_MAXF) {
				fail(c, "instruction %zu: more than %u factors",
				     idx, U8_MAXF);
				return;
			}
			for (k = 0; k < b.n; k++)
				a.f[a.n++] = b.f[k];
		}
		d->ch[ch] = a;
		d->set |= 1u << ch;
	}
}

static int u8_same(const struct u8_fac *a, const struct u8_fac *b)
{
	if (a->kind != b->kind)
		return 0;
	if (a->kind == U8F_TEX)
		return a->pa == b->pa;
	if (a->kind == U8F_FLT)
		return a->cls == b->cls && a->index == b->index;
	return 1;
}

static int u8_cmp(const void *x, const void *y)
{
	const struct u8_fac *a = x, *b = y;

	if (a->kind != b->kind)
		return a->kind < b->kind ? -1 : 1;
	if (a->pa != b->pa)
		return a->pa < b->pa ? -1 : 1;
	if (a->cls != b->cls)
		return a->cls < b->cls ? -1 : 1;
	return a->index < b->index ? -1 : a->index > b->index;
}

/* The operand one factor reads, for the channels in wm: a texel as it
 * arrived, a float source packed in front, or a constant made here. */
static struct opnd u8_source(struct cg *c, const struct u8_prod *p,
			     const unsigned *pos, unsigned off, unsigned wm,
			     const struct u8_fac *flt, unsigned nflt,
			     unsigned slot)
{
	static const uint8_t bit[4] = { USSE_SOP_WM_R, USSE_SOP_WM_G,
					USSE_SOP_WM_B, USSE_SOP_WM_A };
	const struct u8_fac *f = NULL;
	struct opnd o;
	uint32_t v = 0;
	unsigned ch, k;

	memset(&o, 0, sizeof o);
	for (ch = 0; ch < 4; ch++)
		if (wm & bit[ch]) {
			f = &p[ch].f[pos[ch] + off];
			v |= (uint32_t)f->byte << (8u * u8888_byte[ch]);
		}
	if (f->kind == U8F_TEX) {
		o.bank = USSE_PA;
		o.base = f->pa;
		return o;
	}
	if (f->kind == U8F_FLT) {
		for (k = 0; k < nflt && !u8_same(&flt[k], f); k++)
			;
		return scratch_qw(c, k, 1);
	}
	o = scratch_qw(c, nflt + slot, 1);
	ilimm(c, o.base, v);
	return o;
}

/* A product set built as packed bytes in register dst: the float sources
 * packed once each, then per step one sopwm for each set of channels that
 * share a source, masked to them. A first step that multiplies two sources for
 * every one of its channels takes both at once. */
static void u8_build(struct cg *c, const struct u8_prod *src,
		     unsigned chmask, unsigned dst)
{
	static const uint16_t reset[4] = {
		MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1
	};
	static const unsigned char pk[2][3] = { { 0x6, 1, 0 }, { 0x9, 2, 3 } };
	static const uint8_t bit[4] = { USSE_SOP_WM_R, USSE_SOP_WM_G,
					USSE_SOP_WM_B, USSE_SOP_WM_A };
	struct u8_prod p[4];
	struct u8_fac flt[SCRATCH_QUADS - 2u];
	unsigned pos[4] = { 0, 0, 0, 0 }, started = 0, nflt = 0, ones = 0;
	unsigned ch, j, k;
	struct usse_insn in;

	if (c->opts.frag_out_reverse || c->frag_out_rgba) {
		fail(c, "the 8-bit form packs in the pixel's own order");
		return;
	}
	/* Every channel a constant: the packed dword is known */
	if (chmask == 0xfu) {
		uint32_t v = 0;

		for (ch = 0; ch < 4; ch++) {
			if (src[ch].n > 1 ||
			    (src[ch].n && src[ch].f[0].kind != U8F_IMM))
				break;
			v |= (uint32_t)(src[ch].n ? src[ch].f[0].byte : 0xffu)
			     << (8u * u8888_byte[ch]);
		}
		if (ch == 4) {
			ilimm(c, dst, v);
			return;
		}
	}
	for (ch = 0; ch < 4; ch++) {
		/* Channels not asked for count as done */
		if (!(chmask & (1u << ch))) {
			memset(&p[ch], 0, sizeof p[ch]);
			started |= bit[ch];
			continue;
		}
		p[ch] = src[ch];
		qsort(p[ch].f, p[ch].n, sizeof p[ch].f[0], u8_cmp);
		if (!p[ch].n)
			ones |= bit[ch];
		for (j = 0; j < p[ch].n; j++) {
			if (p[ch].f[j].kind != U8F_FLT)
				continue;
			for (k = 0; k < nflt && !u8_same(&flt[k], &p[ch].f[j]);
			     k++)
				;
			if (k < nflt)
				continue;
			if (nflt == SCRATCH_QUADS - 2u) {
				fail(c, "more than %u float operands in the "
					"8-bit form", SCRATCH_QUADS - 2u);
				return;
			}
			flt[nflt++] = p[ch].f[j];
		}
	}
	moe_need(c, reset);
	for (k = 0; k < nflt; k++) {
		struct uir_ref r;
		struct opnd t = scratch_qw(c, k, 1), o;
		unsigned h;

		memset(&r, 0, sizeof r);
		r.cls = flt[k].cls;
		r.index = flt[k].index;
		r.swizzle = UIR_SWZ_XYZW;
		o = resolve(c, &r);
		for (h = 0; h < 2; h++) {
			memset(&in, 0, sizeof in);
			in.op = USSE_PCKU8F32;
			in.mask = 1;
			in.scale = 1;
			in.bytemask = pk[h][0];
			in.dst.bank = USSE_TEMP;
			in.dst.num = t.base;
			in.src[1].bank = o.bank;
			in.src[1].num = (uint8_t)(o.base + chan(o.swz, pk[h][1]));
			in.src[2].bank = o.bank;
			in.src[2].num = (uint8_t)(o.base + chan(o.swz, pk[h][2]));
			emit(c, &in);
		}
	}
	if (ones)
		ilimm(c, dst, 0xffffffffu);
	for (;;) {
		struct opnd s1, s2;
		unsigned c0 = 4, wm = 0, first, fuse;

		for (ch = 0; ch < 4 && c0 == 4; ch++)
			if (pos[ch] < p[ch].n)
				c0 = ch;
		if (c0 == 4)
			break;
		first = !(started & bit[c0]);
		for (ch = c0; ch < 4; ch++)
			if (pos[ch] < p[ch].n &&
			    (!(started & bit[ch])) == first &&
			    u8_same(&p[ch].f[pos[ch]], &p[c0].f[pos[c0]]))
				wm |= bit[ch];
		fuse = first;
		for (ch = 0; ch < 4 && fuse; ch++)
			if ((wm & bit[ch]) &&
			    (pos[ch] + 1u >= p[ch].n ||
			     !u8_same(&p[ch].f[pos[ch] + 1u],
				      &p[c0].f[pos[c0] + 1u])))
				fuse = 0;
		memset(&in, 0, sizeof in);
		in.op = USSE_SOPWM;
		in.mask = 1;
		in.dst.bank = USSE_TEMP;
		in.dst.num = (uint8_t)dst;
		if (first) {
			s1 = u8_source(c, p, pos, 0, wm, flt, nflt, 0);
			s2 = fuse ? u8_source(c, p, pos, 1, wm, flt, nflt, 1) :
				    s1;
		} else {
			s1 = temp(dst);
			s2 = u8_source(c, p, pos, 0, wm, flt, nflt, 0);
		}
		in.src[1].bank = s1.bank;
		in.src[1].num = s1.base;
		in.src[2].bank = s2.bank;
		in.src[2].num = s2.base;
		/* src1 times src2, or src1 times one for a copy */
		in.sop_sel1 = first && !fuse ? USSE_SOP_ZERO : USSE_SOP_SRC2;
		in.sop_mod1 = first && !fuse;
		in.sop_sel2 = USSE_SOP_ZERO;
		in.sop_cop = USSE_SOP_ADD;
		in.sop_aop = USSE_SOP_ADD;
		in.sop_wmask = (uint8_t)wm;
		emit(c, &in);
		for (ch = 0; ch < 4; ch++)
			if (wm & bit[ch])
				pos[ch] += fuse ? 2u : 1u;
		started |= wm;
	}
}

static void lower_insn(struct cg *c, const struct uir_insn *n, size_t idx);

static int u8_deferred_op(enum uir_op op)
{
	return op == UIR_SLT || op == UIR_SGE || op == UIR_SEQ ||
	       op == UIR_SNE || op == UIR_KILL;
}

/* A discard's compares read tracked values as floats: each is built packed in
 * the discard register, its bytes unpacked into the value's own registers, and
 * the compares and the discard are then lowered as a float program would. */
static void emit_u8_deferred(struct cg *c)
{
	static const uint16_t reset[4] = {
		MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1
	};
	const struct uir_shader *s = c->s;
	uint32_t base = c->scratch, bases[SCRATCH_QUADS];
	uint8_t off[SCRATCH_QUADS], qw[SCRATCH_QUADS];
	unsigned nreg = c->scratch_nreg, ch;
	size_t j, k;

	for (j = 0; s && j < s->ninsns; j++) {
		const struct uir_insn *n = &s->insns[j];

		if (!u8_deferred_op(n->op))
			continue;
		if (!c->uses_kill) {
			fail(c, "a compare in the 8-bit form without a discard");
			return;
		}
		for (k = 0; k < n->nsrc; k++) {
			struct u8_reg *v;
			struct uir_ref r;
			struct opnd d;

			size_t q;

			if (n->src[k].cls != UIR_REG_VIRT)
				continue;
			/* a compare's own result is the float lowering's */
			for (q = 0; q < j; q++)
				if (u8_deferred_op(s->insns[q].op) &&
				    s->insns[q].op != UIR_KILL &&
				    s->insns[q].dst.cls == UIR_REG_VIRT &&
				    s->insns[q].dst.index == n->src[k].index)
					break;
			if (q < j)
				continue;
			v = u8_find(c, UIR_REG_VIRT, n->src[k].index, 0);
			if (!v) {
				fail(c, "instruction %zu: a compare of a value "
				     "the 8-bit form does not track", j);
				return;
			}
			if (v->flt)
				continue;
			u8_build(c, v->ch, v->set, c->killreg);
			memset(&r, 0, sizeof r);
			r.cls = UIR_REG_VIRT;
			r.index = v->index;
			r.swizzle = UIR_SWZ_XYZW;
			d = resolve(c, &r);
			moe_need(c, reset);
			for (ch = 0; ch < 4; ch++)
				if (v->set & (1u << ch))
					emit_unpack(c, USSE_UNPCKF32U8,
						    (uint8_t)(d.base +
							      chan(d.swz, ch)),
						    USSE_TEMP,
						    (uint8_t)c->killreg,
						    u8888_byte[ch], 1);
			v->flt = 1;
		}
	}
	memcpy(bases, c->scratch_base, sizeof bases);
	memcpy(off, c->scratch_off, sizeof off);
	memcpy(qw, c->scratch_qwidth, sizeof qw);
	c->u8 = 0;
	for (j = 0; s && j < s->ninsns; j++)
		if (u8_deferred_op(s->insns[j].op))
			lower_insn(c, &s->insns[j], j);
	c->u8 = 1;
	c->scratch = base;
	c->scratch_nreg = nreg;
	memcpy(c->scratch_base, bases, sizeof bases);
	memcpy(c->scratch_off, off, sizeof off);
	memcpy(c->scratch_qwidth, qw, sizeof qw);
}

/* The tracked output, in the fragment output's register. */
static void emit_u8(struct cg *c)
{
	const struct u8_reg *out = u8_find(c, UIR_REG_OUT, 0, 0);

	if (!out || out->set != 0xfu) {
		fail(c, "the 8-bit form's output is not written in every "
			"channel");
		return;
	}
	u8_build(c, out->ch, 0xfu, c->fragout);
	emit_u8_deferred(c);
	c->mod_done = 1;
}

/* d = hilo(s0) * hilo(s1) + s2 as the given type; s0 must be temp or pa */
static void iimae(struct cg *c, struct usse_operand d, struct usse_operand s0,
		  struct usse_operand s1, struct usse_operand s2, unsigned type)
{
	struct usse_insn in;

	memset(&in, 0, sizeof in);
	in.op = USSE_IMAE;
	in.dst = d;
	in.src[0] = s0;
	in.src[1] = s1;
	in.src[2] = s2;
	in.imae_src2type = (uint8_t)type;
	ione(c, &in);
}

static void ibit(struct cg *c, unsigned op, struct usse_operand d,
		 struct usse_operand a, struct usse_operand b)
{
	struct usse_insn in;

	memset(&in, 0, sizeof in);
	in.op = (uint8_t)op;
	in.dst = d;
	in.src[1] = a;
	in.src[2] = b;
	/* a bitwise src2 immediate is read from the full-width field */
	if (b.bank == USSE_IMMB)
		in.imm = b.num;
	ione(c, &in);
}

/* A bitwise op against a full 32-bit constant, fitted as a rotated one */
static void ibitk(struct cg *c, unsigned op, struct usse_operand d,
		  struct usse_operand a, uint32_t k)
{
	struct usse_insn in;

	memset(&in, 0, sizeof in);
	in.op = (uint8_t)op;
	in.dst = d;
	in.src[1] = a;
	in.src[2].bank = USSE_IMMB;
	in.imm = k;
	ione(c, &in);
}

/* d = the low halves of lo and hi joined: lo[15:0] | hi[15:0] << 16 */
static void ijoin(struct cg *c, struct usse_operand d, struct usse_operand lo,
		  struct usse_operand hi)
{
	struct usse_insn in;

	memset(&in, 0, sizeof in);
	in.op = USSE_PCK;
	in.pck_dfmt = USSE_PCK_U16;
	in.pck_sfmt = USSE_PCK_U16;
	in.bytemask = 0xf;
	in.dst = d;
	in.src[1] = ihalf(lo, 0);
	in.src[2] = ihalf(hi, 0);
	ione(c, &in);
}

static void imovc(struct cg *c, unsigned test, struct usse_operand d,
		  struct usse_operand s0, struct usse_operand s1,
		  struct usse_operand s2)
{
	struct usse_insn in;

	memset(&in, 0, sizeof in);
	in.op = USSE_MOVC;
	in.movc_test = (uint8_t)test;
	in.movc_type = USSE_MOVC_I32;
	in.dst = d;
	in.src[0] = s0;
	in.src[1] = s1;
	in.src[2] = s2;
	ione(c, &in);
}

/* A source src0 can name: temp or pa, else copied into register num */
static struct usse_operand ilegal0(struct cg *c, struct usse_operand s,
				   unsigned num)
{
	struct usse_operand none;

	if (s.bank == USSE_TEMP || s.bank == USSE_PA)
		return s;
	memset(&none, 0, sizeof none);
	iemit(c, USSE_MOV, ireg(num), none, s, none);
	return ireg(num);
}

/* d = a + b; t is three working registers, a must be src0-legal */
static void iadd(struct cg *c, struct usse_operand d, struct usse_operand a,
		 struct usse_operand b, unsigned t)
{
	iimae(c, ireg(t), ihalf(a, 0), iimm(1), ihalf(b, 0), USSE_IMAE_Z16);
	iimae(c, ireg(t + 1), ihalf(a, 1), iimm(1), ihalf(b, 1),
	      USSE_IMAE_Z16);
	iimae(c, ireg(t + 2), ihalf(ireg(t), 1), iimm(1), ireg(t + 1),
	      USSE_IMAE_U32);
	ijoin(c, d, ireg(t), ireg(t + 2));
}

/* d = ~0 where a < b unsigned, else 0: the carry of b + ~a is b > a */
static void iult(struct cg *c, struct usse_operand d, struct usse_operand a,
		 struct usse_operand b, unsigned t)
{
	struct usse_operand na = ireg(t + 3);

	ibitk(c, USSE_XOR, na, a, 0xffffffffu);
	b = ilegal0(c, b, t + 2);
	iimae(c, ireg(t), ihalf(b, 0), iimm(1), ihalf(na, 0), USSE_IMAE_Z16);
	iimae(c, ireg(t + 1), ihalf(b, 1), iimm(1), ihalf(na, 1),
	      USSE_IMAE_Z16);
	iimae(c, ireg(t + 2), ihalf(ireg(t), 1), iimm(1), ireg(t + 1),
	      USSE_IMAE_U32);
	ibit(c, USSE_SHL, ireg(t + 2), ireg(t + 2), iimm(15));
	ibit(c, USSE_ASR, d, ireg(t + 2), iimm(31));
}

/* d = ~0 where a < b signed: the unsigned compare with the signs flipped */
static void islt(struct cg *c, struct usse_operand d, struct usse_operand a,
		 struct usse_operand b, unsigned t, unsigned u)
{
	ibitk(c, USSE_XOR, ireg(u), a, 0x80000000u);
	ibitk(c, USSE_XOR, ireg(u + 1), b, 0x80000000u);
	iult(c, d, ireg(u), ireg(u + 1), t);
}

/* d = a * b, the low 32 bits */
static void imul(struct cg *c, struct usse_operand d, struct usse_operand a,
		 struct usse_operand b, unsigned t, unsigned u)
{
	a = ilegal0(c, a, u);
	b = ilegal0(c, b, u + 1);
	iimae(c, ireg(t), ihalf(a, 0), ihalf(b, 0), iimm(0), USSE_IMAE_U32);
	iimae(c, ireg(t + 1), ihalf(a, 1), ihalf(b, 0), ihalf(ireg(t), 1),
	      USSE_IMAE_Z16);
	iimae(c, ireg(t + 2), ihalf(b, 1), ihalf(a, 0), ireg(t + 1),
	      USSE_IMAE_U32);
	ijoin(c, d, ireg(t), ireg(t + 2));
}

/* d = -a: ~a + 1 */
static void ineg(struct cg *c, struct usse_operand d, struct usse_operand a,
		 unsigned t)
{
	ibitk(c, USSE_XOR, ireg(t + 3), a, 0xffffffffu);
	iimae(c, ireg(t), ihalf(ireg(t + 3), 0), iimm(1), iimm(1),
	      USSE_IMAE_Z16);
	iimae(c, ireg(t + 2), ihalf(ireg(t), 1), iimm(1), ihalf(ireg(t + 3), 1),
	      USSE_IMAE_Z16);
	ijoin(c, d, ireg(t), ireg(t + 2));
}

/* d = float(a), signed or not: hi * 65536 + lo, both halves exact */
static void itof(struct cg *c, struct usse_operand d, struct usse_operand a,
		 int sgn, unsigned t)
{
	struct usse_insn in;

	memset(&in, 0, sizeof in);
	in.op = USSE_PCK;
	in.pck_dfmt = USSE_PCK_F32;
	in.pck_sfmt = USSE_PCK_U16;
	in.bytemask = 0xf;
	in.dst = ireg(t);
	in.src[1] = ihalf(a, 0);
	in.src[2] = ihalf(a, 0);
	ione(c, &in);
	in.pck_sfmt = (uint8_t)(sgn ? USSE_PCK_S16 : USSE_PCK_U16);
	in.dst = ireg(t + 1);
	in.src[1] = ihalf(a, 1);
	in.src[2] = ihalf(a, 1);
	ione(c, &in);
	ilimm(c, t + 2, 0x47800000u);			/* 65536.0 */
	iemit(c, USSE_MAD, d, ireg(t + 1), ireg(t + 2), ireg(t));
}

/* d = int(a) toward zero (sgn) or uint(a) toward -inf (floor, a >= 0).
 * Out of range and NaN are undefined in GLSL and are not clamped. */
static void ftoi(struct cg *c, struct usse_operand d, struct usse_operand a,
		 int sgn, unsigned t)
{
	struct usse_operand x = ilegal0(c, a, t + 3), zero;
	struct usse_insn in;

	memset(&zero, 0, sizeof zero);
	zero.bank = USSE_CONST;
	zero.num = USSE_C_ZERO;
	/* t0 = -floor(|x|), t1 = floor(|x|), t = x < 0 ? t0 : t1 */
	memset(&in, 0, sizeof in);
	in.op = USSE_SUBFLR;
	in.dst = ireg(t);
	in.src[1] = zero;
	in.src[2] = x;
	in.src[2].abs = (uint8_t)sgn;
	ione(c, &in);
	memset(&in, 0, sizeof in);
	in.op = USSE_MIN;
	in.dst = ireg(t + 1);
	in.src[1] = ireg(t);
	in.src[1].neg = 1;
	in.src[2] = ireg(t);
	in.src[2].neg = 1;
	ione(c, &in);
	if (sgn) {
		memset(&in, 0, sizeof in);
		in.op = USSE_MOVC;
		in.movc_test = USSE_MOVC_TN;
		in.dst = ireg(t + 2);
		in.src[0] = x;
		in.src[1] = ireg(t);
		in.src[2] = ireg(t + 1);
		ione(c, &in);
	} else {
		iemit(c, USSE_MOV, ireg(t + 2), zero, ireg(t + 1), zero);
	}
	/* s = v / 65536; hi = floor(s); lo = (s - hi) * 65536 */
	ilimm(c, t + 3, 0x37800000u);			/* 1/65536 */
	iemit(c, USSE_MAD, ireg(t), ireg(t + 2), ireg(t + 3), zero);
	memset(&in, 0, sizeof in);
	in.op = USSE_SUBFLR;
	in.dst = ireg(t + 1);
	in.src[1] = ireg(t);
	in.src[2] = ireg(t);
	ione(c, &in);
	ilimm(c, t + 3, 0x47800000u);			/* 65536.0 */
	memset(&in, 0, sizeof in);
	in.op = USSE_MAD;
	in.dst = ireg(t + 2);
	in.src[0] = ireg(t);
	in.src[1] = iimm(0);
	in.src[1].bank = USSE_CONST;
	in.src[1].num = USSE_C_ONE;
	in.src[2] = ireg(t + 1);
	in.src[2].neg = 1;
	ione(c, &in);					/* hi = s - frac */
	iemit(c, USSE_MAD, ireg(t + 1), ireg(t + 1), ireg(t + 3), zero);
	memset(&in, 0, sizeof in);
	in.op = USSE_PCK;
	in.pck_dfmt = (uint8_t)(sgn ? USSE_PCK_S16 : USSE_PCK_U16);
	in.pck_sfmt = USSE_PCK_F32;
	in.bytemask = 0xc;
	in.dst = d;
	in.src[1] = ireg(t + 2);
	in.src[2] = ireg(t + 2);
	ione(c, &in);
	in.pck_dfmt = USSE_PCK_U16;
	in.bytemask = 0x3;
	in.src[1] = ireg(t + 1);
	in.src[2] = ireg(t + 1);
	ione(c, &in);
}

static void lower_int(struct cg *c, const struct uir_insn *n)
{
	struct opnd a, b, e, d, r;
	unsigned mask = n->writemask ? n->writemask : 0xf, k, i;
	unsigned t, u, x;

	int fsrc = n->op == UIR_F2I || n->op == UIR_F2U ||
		   (n->op >= UIR_FSLT && n->op <= UIR_FSNE);

	for (i = 0; !fsrc && i < n->nsrc && i < UIR_MAX_SRC; i++)
		if (n->src[i].negate || n->src[i].absolute) {
			fail(c, "integer op %d takes no source modifier",
			     (int)n->op);
			return;
		}
	a = resolve(c, &n->src[0]);
	b = n->nsrc > 1 ? resolve(c, &n->src[1]) : a;
	/* float sources keep their modifiers, applied by a copy first */
	if (fsrc && (a.neg || a.abs))
		a = flatten(c, a, 4, mask);
	if (fsrc && n->nsrc > 1 && (b.neg || b.abs))
		b = flatten(c, b, 2, mask);
	e = n->nsrc > 2 ? resolve(c, &n->src[2]) : a;
	d = resolve(c, &n->dst);
	r = scratch_qw(c, 0, mask_width(mask));
	t = scratch_q(c, 1).base;
	u = scratch_q(c, 2).base;
	x = scratch_q(c, 3).base;

	for (k = 0; k < 4; k++) {
		struct usse_operand R = ireg(r.base + k);
		struct usse_operand A = iop(&a, k), B = iop(&b, k);
		struct usse_operand E = iop(&e, k);

		if (!(mask & (1u << k)))
			continue;
		switch (n->op) {
		case UIR_IADD:
			iadd(c, R, ilegal0(c, A, x), B, t);
			break;
		case UIR_IMUL:
			imul(c, R, A, B, t, u);
			break;
		case UIR_UMAD:
			imul(c, ireg(x + 1), A, B, t, u);
			iadd(c, R, ireg(x + 1), E, t);
			break;
		case UIR_INEG:
			ineg(c, R, A, t);
			break;
		case UIR_IABS:
			ineg(c, ireg(u), A, t);
			imovc(c, USSE_MOVC_TN, R, ilegal0(c, A, x), ireg(u), A);
			break;
		case UIR_ISSG:
			ilimm(c, u, 0xffffffffu);
			A = ilegal0(c, A, x);
			imovc(c, USSE_MOVC_TZ, ireg(u + 1), A, iimm(0), iimm(1));
			imovc(c, USSE_MOVC_TN, R, A, ireg(u), ireg(u + 1));
			break;
		case UIR_AND: ibit(c, USSE_AND, R, A, B); break;
		case UIR_OR:  ibit(c, USSE_OR, R, A, B); break;
		case UIR_XOR: ibit(c, USSE_XOR, R, A, B); break;
		case UIR_NOT: ibitk(c, USSE_XOR, R, A, 0xffffffffu); break;
		case UIR_SHL: case UIR_ISHR: case UIR_USHR:
			/* NIR masks the amount to the bit size */
			ibit(c, USSE_AND, ireg(u), B, iimm(31));
			ibit(c, n->op == UIR_SHL ? USSE_SHL :
				n->op == UIR_ISHR ? USSE_ASR : USSE_SHR,
			     R, A, ireg(u));
			break;
		case UIR_USLT: iult(c, R, A, B, t); break;
		case UIR_USGE:
			iult(c, ireg(u), A, B, t);
			ibitk(c, USSE_XOR, R, ireg(u), 0xffffffffu);
			break;
		case UIR_ISLT: islt(c, R, A, B, t, u); break;
		case UIR_ISGE:
			islt(c, ireg(u + 2), A, B, t, u);
			ibitk(c, USSE_XOR, R, ireg(u + 2), 0xffffffffu);
			break;
		case UIR_USEQ: case UIR_USNE:
			/* TESTMASK's lane sense is not established on the part */
			ibit(c, USSE_XOR, ireg(u), A, B);
			ilimm(c, u + 1, 0xffffffffu);
			imovc(c, n->op == UIR_USEQ ? USSE_MOVC_TZ : USSE_MOVC_TNZ,
			      R, ireg(u), ireg(u + 1), iimm(0));
			break;
		case UIR_IMIN: case UIR_IMAX: case UIR_UMIN: case UIR_UMAX:
			if (n->op == UIR_IMIN || n->op == UIR_IMAX)
				islt(c, ireg(u + 2), A, B, t, u);
			else
				iult(c, ireg(u + 2), A, B, t);
			imovc(c, USSE_MOVC_TNZ, R, ireg(u + 2),
			      n->op == UIR_IMIN || n->op == UIR_UMIN ? A : B,
			      n->op == UIR_IMIN || n->op == UIR_UMIN ? B : A);
			break;
		case UIR_UCMP:
			imovc(c, USSE_MOVC_TNZ, R, ilegal0(c, A, x), B, E);
			break;
		case UIR_I2F: case UIR_U2F:
			itof(c, R, A, n->op == UIR_I2F, t);
			break;
		case UIR_F2I: case UIR_F2U:
			ftoi(c, R, A, n->op == UIR_F2I, t);
			break;
		case UIR_FSLT: case UIR_FSGE: case UIR_FSEQ: case UIR_FSNE: {
			struct usse_insn in;

			/* v = a - b, then a float MOVC between ~0 and 0 */
			memset(&in, 0, sizeof in);
			in.op = USSE_MAD;
			in.dst = ireg(t);
			in.src[0] = ilegal0(c, A, x);
			in.src[1].bank = USSE_CONST;
			in.src[1].num = USSE_C_ONE;
			in.src[2] = B;
			in.src[2].neg = 1;
			ione(c, &in);
			ilimm(c, t + 1, 0xffffffffu);
			memset(&in, 0, sizeof in);
			in.op = USSE_MOVC;
			in.movc_test = n->op == UIR_FSLT || n->op == UIR_FSGE ?
				       USSE_MOVC_TN : n->op == UIR_FSEQ ?
				       USSE_MOVC_TZ : USSE_MOVC_TNZ;
			in.dst = R;
			in.src[0] = ireg(t);
			in.src[1] = n->op == UIR_FSGE ? iimm(0) : ireg(t + 1);
			in.src[2] = n->op == UIR_FSGE ? ireg(t + 1) : iimm(0);
			ione(c, &in);
			break;
		}
		default:
			fail(c, "integer op %d has no lowering yet",
			     (int)n->op);
			return;
		}
		if (c->failed)
			return;
	}
	/* Every channel read before any is written: the result goes out last */
	{
		struct opnd s[3];
		struct usse_insn proto;

		memset(s, 0, sizeof s);
		memset(&proto, 0, sizeof proto);
		s[1] = r;
		s[1].swz = UIR_SWZ_XYZW;
		emit_vec(c, USSE_MOV, &d, mask, s, 0x2, &proto);
	}
}

static void lower_insn_body(struct cg *c, const struct uir_insn *n, size_t idx);

/* Each instruction claims its scratch afresh, and how much it reaches differs -
 * most take one quad where the widest takes three. Recording it per
 * instruction lets the placement below ask for that much rather than for the
 * worst case, which is the difference between finding a hole and not. */
static void lower_insn(struct cg *c, const struct uir_insn *n, size_t idx)
{
	unsigned q;

	if (c->scratch_placed && c->s && idx < c->s->ninsns)
		for (q = 0; q < SCRATCH_QUADS; q++)
			c->scratch_base[q] =
				c->scratch_at[idx * SCRATCH_QUADS + q];
	lower_insn_body(c, n, idx);
	if (c->scratch_need && c->s && idx < c->s->ninsns) {
		c->scratch_need[idx] = c->scratch_nreg;
		if (getenv("SGX_SCRATCH_WHO") && c->scratch_nreg >= 8)
			fprintf(stderr, "sgx: scratch: insn %u op %u takes %u "
				"register(s)\n", (unsigned)idx, n->op,
				c->scratch_nreg);
		if (c->scratch_w)
			for (q = 0; q < SCRATCH_QUADS; q++)
				if (c->scratch_qwidth[q] >
				    c->scratch_w[idx * SCRATCH_QUADS + q])
					c->scratch_w[idx * SCRATCH_QUADS + q] =
						c->scratch_qwidth[q];
	}
}

static void lower_insn_body(struct cg *c, const struct uir_insn *n, size_t idx)
{
	if (c->scratch_at && c->s && idx < c->s->ninsns)
		c->scratch = c->scratch_at[idx];
	scratch_reset(c);
	materialise_uniforms(c, n);

	struct usse_insn proto;
	struct opnd s[3], d, t;
	unsigned mask = n->writemask;

	memset(&proto, 0, sizeof proto);
	memset(s, 0, sizeof s);

	if (c->u8)
		switch (n->op) {
		case UIR_MOV:
		case UIR_MUL:
			u8_eval(c, n, idx);
			return;
		case UIR_TEX:
		case UIR_TEXPROJ:
			if (!c->frag_tex_preiterated) {
				fail(c, "instruction %zu: the 8-bit form "
					"reads delivered texels only", idx);
				return;
			}
			break;
		case UIR_SLT:
		case UIR_SGE:
		case UIR_SEQ:
		case UIR_SNE:
		case UIR_KILL:
			/* after the output, at the EMIT */
			return;
		case UIR_EMIT:
			emit_u8(c);
			break;
		case UIR_NOP:
		case UIR_RET:
		case UIR_LABEL:
			break;
		default:
			fail(c, "instruction %zu: op %u is not in the 8-bit "
				"form", idx, (unsigned)n->op);
			return;
		}

	switch (n->op) {
	case UIR_NOP:
	case UIR_RET:
		return;

	case UIR_LABEL: {
		int join = c->moe_old ||
			   (n->label_id <= c->s->next_label &&
			    c->label_target[n->label_id]);

		/* Only a label a branch names is a join. One that nothing
		 * names is fallen into, so the state the instruction before
		 * it left still stands - and every shader this front end
		 * emits ends in such a label. */
		if (join && c->npend)
			wdf_flush(c);
		if (join)
			moe_block_end(c);
		if (n->label_id < c->s->next_label)
			c->labelpc[n->label_id] = (uint32_t)c->n;
		if (join)
			moe_join(c);
		return;
	}

	case UIR_MOV:
		d = resolve(c, &n->dst);
		s[1] = resolve(c, &n->src[0]);
		emit_vec(c, USSE_MOV, &d, mask, s, 0x2, &proto);
		break;

	case UIR_IADD: case UIR_IMUL: case UIR_UMAD: case UIR_INEG:
	case UIR_IABS: case UIR_ISSG: case UIR_AND: case UIR_OR:
	case UIR_XOR: case UIR_NOT: case UIR_SHL: case UIR_ISHR:
	case UIR_USHR: case UIR_IMIN: case UIR_IMAX: case UIR_UMIN:
	case UIR_UMAX: case UIR_ISLT: case UIR_ISGE: case UIR_USLT:
	case UIR_USGE: case UIR_USEQ: case UIR_USNE: case UIR_I2F:
	case UIR_U2F: case UIR_F2I: case UIR_F2U: case UIR_FSLT:
	case UIR_FSGE: case UIR_FSEQ: case UIR_FSNE: case UIR_UCMP:
		lower_int(c, n);
		return;

	case UIR_ADD:
	case UIR_SUB:
		d = resolve(c, &n->dst);
		s[0] = resolve(c, &n->src[0]);
		s[1] = konst(USSE_C_ONE, 0);
		s[2] = resolve(c, &n->src[1]);
		if (n->op == UIR_SUB)
			s[2].neg = !s[2].neg;
		/* The sum commutes: src0 takes whichever operand it can name */
		if (s[0].bank != USSE_TEMP && s[0].bank != USSE_PA &&
		    (s[2].bank == USSE_TEMP || s[2].bank == USSE_PA)) {
			struct opnd tmp = s[0]; s[0] = s[2]; s[2] = tmp;
		}
		s[0] = legal_src0(c, s[0], 0, mask);
		emit_vec(c, USSE_MAD, &d, mask, s, 0x7, &proto);
		break;

	case UIR_MUL:
		d = resolve(c, &n->dst);
		s[0] = resolve(c, &n->src[0]);
		s[1] = resolve(c, &n->src[1]);
		if (s[0].bank != USSE_TEMP && s[0].bank != USSE_PA &&
		    (s[1].bank == USSE_TEMP || s[1].bank == USSE_PA)) {
			struct opnd tmp = s[0]; s[0] = s[1]; s[1] = tmp;
		}
		s[0] = legal_src0(c, s[0], 0, mask);
		s[2] = konst(USSE_C_ZERO, 1);
		emit_vec(c, USSE_MAD, &d, mask, s, 0x7, &proto);
		break;

	case UIR_MAD:
		d = resolve(c, &n->dst);
		s[0] = resolve(c, &n->src[0]);
		s[1] = resolve(c, &n->src[1]);
		if (s[0].bank != USSE_TEMP && s[0].bank != USSE_PA &&
		    (s[1].bank == USSE_TEMP || s[1].bank == USSE_PA)) {
			struct opnd tmp = s[0]; s[0] = s[1]; s[1] = tmp;
		}
		s[0] = legal_src0(c, s[0], 0, mask);
		s[2] = resolve(c, &n->src[2]);
		emit_vec(c, USSE_MAD, &d, mask, s, 0x7, &proto);
		break;

	case UIR_MIN:
	case UIR_MAX:
		d = resolve(c, &n->dst);
		s[1] = resolve(c, &n->src[0]);
		s[2] = resolve(c, &n->src[1]);
		emit_vec(c, n->op == UIR_MIN ? USSE_MIN : USSE_MAX, &d, mask,
			 s, 0x6, &proto);
		break;

	/* Both sources the same register, which is what Imagination's
	 * compiler emits for dFdx: "fdsx r0, r0, r0". Its own model restricts
	 * both sources of a gradient to the temporary and primary attribute
	 * banks (usc2/inst.c g_apfDSXDSYSourceBankRestrictions), so anything
	 * else is copied first. */
	case UIR_DDX:
	case UIR_DDY:
		d = resolve(c, &n->dst);
		s[1] = s[2] = legal_src0(c, resolve(c, &n->src[0]), 0, mask);
		emit_vec(c, n->op == UIR_DDX ? USSE_DSX : USSE_DSY, &d, mask,
			 s, 0x6, &proto);
		break;

	/* The face, the way the vendor's compiler reads it (usc2/icvt_core.c
	 * CheckFaceType, icvt_f32.c UF_MISC_FACETYPE): a bitwise test of bit 0
	 * of the special bank's BFCONTROL register sets a predicate for a
	 * clockwise triangle, +1.0 is written, and the predicated negate turns
	 * it into -1.0 where the bit was set. The bitwise form writes its ALU
	 * result as well as the predicate - the vendor's assembler refuses
	 * the suppressed form - so it lands in a scratch register. The same
	 * TEST-then-predicated pair UIR_BRC emits, on p0. */
	case UIR_FACE: {
		struct opnd bd = scratch_qw(c, 1, 1);

		d = resolve(c, &n->dst);
		memset(&proto, 0, sizeof proto);
		proto.op = USSE_TEST;
		proto.skipinv = 1;
		proto.mask = 1;
		proto.test_type = USSE_TEST_TANZ;
		proto.test_alu = USSE_TEST_ALU_AND;
		proto.test_wr = 1;
		proto.test_pdst = 0;		/* p0 */
		proto.dst.bank = bd.bank;
		proto.dst.num = bd.base;
		proto.src[1].bank = USSE_CONST;
		proto.src[1].num = USSE_G_BFCONTROL;
		proto.src[2].bank = USSE_IMMB;
		proto.src[2].num = 1;
		emit(c, &proto);

		memset(&proto, 0, sizeof proto);
		memset(s, 0, sizeof s);
		s[1] = konst(USSE_C_ONE, 0);
		emit_vec(c, USSE_MOV, &d, mask, s, 0x2, &proto);

		memset(&proto, 0, sizeof proto);
		memset(s, 0, sizeof s);
		proto.pred = 1;			/* p0: clockwise */
		s[1] = konst(USSE_C_ONE, 1);
		s[2] = konst(USSE_C_ONE, 1);
		emit_vec(c, USSE_MIN, &d, mask, s, 0x6, &proto);
		break;
	}

	case UIR_FRC:
		d = resolve(c, &n->dst);
		s[1] = s[2] = resolve(c, &n->src[0]);
		emit_vec(c, USSE_SUBFLR, &d, mask, s, 0x6, &proto);
		break;

	case UIR_FLOOR:
		d = resolve(c, &n->dst);
		t = scratch_q(c, 0);
		s[1] = s[2] = resolve(c, &n->src[0]);
		emit_vec(c, USSE_SUBFLR, &t, mask, s, 0x6, &proto);
		memset(s, 0, sizeof s);
		s[0] = legal_src0(c, resolve(c, &n->src[0]), 1, mask);
		s[1] = konst(USSE_C_ONE, 0);
		s[2] = t;
		s[2].neg = 1;
		emit_vec(c, USSE_MAD, &d, mask, s, 0x7, &proto);
		break;

	case UIR_RCP:
	case UIR_RSQ:
	case UIR_LOG2:
	case UIR_EXP2: {
		unsigned uop = n->op == UIR_RCP ? USSE_RCP :
			       n->op == UIR_RSQ ? USSE_RSQ :
			       n->op == UIR_LOG2 ? USSE_LOG : USSE_EXP;

		d = resolve(c, &n->dst);
		s[1] = resolve(c, &n->src[0]);
		emit_vec(c, uop, &d, mask, s, 0x2, &proto);
		break;
	}

	case UIR_SQRT:
		d = resolve(c, &n->dst);
		t = scratch_q(c, 0);
		s[1] = resolve(c, &n->src[0]);
		emit_vec(c, USSE_RSQ, &t, mask, s, 0x2, &proto);
		memset(s, 0, sizeof s);
		s[1] = t;
		emit_vec(c, USSE_RCP, &d, mask, s, 0x2, &proto);
		break;

	case UIR_DP3:
		lower_dot(c, n, 3);
		break;
	case UIR_DP4:
		lower_dot(c, n, 4);
		break;

	case UIR_NRM: {
		struct uir_insn dot = *n;

		d = resolve(c, &n->dst);
		dot.src[1] = dot.src[0];
		dot.dst.cls = UIR_REG_VIRT;
		dot.writemask = 1;
		/* dot3 of the source with itself, into scratch quad 1 */
		{
			struct usse_insn p2;
			struct opnd ds[3], sc = scratch_q(c, 1);
			uint16_t want[4];
			unsigned i;

			memset(&p2, 0, sizeof p2);
			memset(ds, 0, sizeof ds);
			ds[1] = ds[2] = resolve(c, &n->src[0]);
			want[0] = MOE_INC0;
			want[1] = MOE_INC1;
			for (i = 0; i < 2; i++)
				want[i + 2] = ds[i + 1].swz == UIR_SWZ_XYZW
					    ? MOE_INC1 : MOE_SWZ(ds[i + 1].swz);
			moe_need(c, want);
			p2.op = USSE_DP;
			p2.repeat = 3;
			p2.dst.bank = sc.bank; p2.dst.num = sc.base;
			p2.src[1].bank = ds[1].bank; p2.src[1].num = ds[1].base;
			p2.src[2].bank = ds[2].bank; p2.src[2].num = ds[2].base;
			emit(c, &p2);

			memset(&p2, 0, sizeof p2);
			memset(ds, 0, sizeof ds);
			ds[1] = sc;
			emit_vec(c, USSE_RSQ, &sc, 1, ds, 0x2, &p2);

			memset(&p2, 0, sizeof p2);
			memset(ds, 0, sizeof ds);
			ds[0] = legal_src0(c, resolve(c, &n->src[0]), 0, mask);
			ds[1] = sc;
			ds[1].swz = UIR_SWZ_XXXX;
			ds[2] = konst(USSE_C_ZERO, 1);
			emit_vec(c, USSE_MAD, &d, mask, ds, 0x7, &p2);
		}
		break;
	}

	case UIR_CROSS: {
		static const unsigned ai[3] = { 1, 2, 0 }, bi[3] = { 2, 0, 1 };
		struct opnd a = resolve(c, &n->src[0]), b = resolve(c, &n->src[1]);
		unsigned k;

		d = resolve(c, &n->dst);
		t = scratch_q(c, 0);
		for (k = 0; k < 3; k++) {
			struct usse_insn p2;
			struct opnd cs[3];
			unsigned dm = 1u << k;

			if (!(mask & dm))
				continue;
			memset(&p2, 0, sizeof p2);
			memset(cs, 0, sizeof cs);
			/* t.k = a[ai] * b[bi] */
			cs[0] = a; cs[0].swz = (uint8_t)(chan(a.swz, ai[k]) * 0x55);
			cs[0] = legal_src0(c, cs[0], 1, dm);
			cs[1] = b; cs[1].swz = (uint8_t)(chan(b.swz, bi[k]) * 0x55);
			cs[2] = konst(USSE_C_ZERO, 1);
			emit_vec(c, USSE_MAD, &t, dm, cs, 0x7, &p2);

			memset(&p2, 0, sizeof p2);
			memset(cs, 0, sizeof cs);
			/* d.k = -a[bi] * b[ai] + t.k */
			cs[0] = a; cs[0].swz = (uint8_t)(chan(a.swz, bi[k]) * 0x55);
			cs[0] = legal_src0(c, cs[0], 1, dm);
			cs[0].neg = !cs[0].neg;
			cs[1] = b; cs[1].swz = (uint8_t)(chan(b.swz, ai[k]) * 0x55);
			cs[2] = t;
			emit_vec(c, USSE_MAD, &d, dm, cs, 0x7, &p2);
		}
		break;
	}

	case UIR_SLT: lower_cmpset(c, n, USSE_MOVC_TN, 0); break;
	case UIR_SGE: lower_cmpset(c, n, USSE_MOVC_TN, 1); break;
	case UIR_SEQ: lower_cmpset(c, n, USSE_MOVC_TZ, 0); break;
	case UIR_SNE: lower_cmpset(c, n, USSE_MOVC_TNZ, 0); break;

	case UIR_CMP:
		d = resolve(c, &n->dst);
		proto.movc_test = USSE_MOVC_TN;
		s[1] = flatten(c, resolve(c, &n->src[1]), 1, mask);
		s[2] = flatten(c, resolve(c, &n->src[2]), 2, mask);
		/* movc has no modifiers on the condition either */
		s[0] = legal_src0(c, flatten(c, resolve(c, &n->src[0]), 3, mask),
				  0, mask);
		emit_vec(c, USSE_MOVC, &d, mask, s, 0x7, &proto);
		break;

	case UIR_TEX:
	case UIR_TEXPROJ:
	case UIR_TEXLOD:
	case UIR_TEXBIAS: {
		struct opnd coord = resolve(c, &n->src[0]);
		struct opnd lod;
		unsigned unit, cls, nchunk, k;
		uint8_t lodm = n->op == UIR_TEXLOD ? USSE_SMP_LODM_REPLACE :
			       n->op == UIR_TEXBIAS ? USSE_SMP_LODM_BIAS :
			       USSE_SMP_LODM_NONE;
		/* Where each chunk's register lands before it is unpacked. */
		struct opnd raw;

		if (n->src[1].cls != UIR_REG_SAMPLER) {
			fail(c, "instruction %zu: tex needs a sampler operand", idx);
			return;
		}
		unit = n->src[1].index;
		cls = tex_class_of(c, unit);
		nchunk = tex_chunks_of(c, unit);
		d = resolve(c, &n->dst);
		memset(&lod, 0, sizeof lod);

		/* Delivered rather than sampled: the texel of unit u is
		 * already in pa[1 + u], one register, in the render target's
		 * packed form. */
		if (c->fragment && c->frag_tex_preiterated) {
			struct opnd src[3];
			struct usse_insn p2;

			/* A projected one is delivered too. The record
			 * carries the coordinate already divided, so what
			 * the unit iterates is the projected coordinate and
			 * the texel it fetches is the projected sample. */
			if (n->op != UIR_TEX && n->op != UIR_TEXPROJ) {
				fail(c, "instruction %zu: only a sample is "
					"delivered, plain or projected", idx);
				return;
			}
			if (n->src[0].cls != UIR_REG_IN &&
			    n->src[0].cls != UIR_REG_TEXCOORD) {
				fail(c, "instruction %zu: the coordinate is "
					"the iterated one, so a computed "
					"coordinate cannot be sampled", idx);
				return;
			}
			/* The iterator hands over one packed dword; a float
			 * or 16-bit texel, or one in several planes, is only
			 * reachable by sampling for it. */
			if (cls != UIR_TEXCLASS_U8888 || nchunk > 1) {
				fail(c, "instruction %zu: the iterator delivers "
					"a packed 8888 texel, so unit %u's "
					"format samples for itself", idx, unit);
				return;
			}
			memset(src, 0, sizeof src);
			memset(&p2, 0, sizeof p2);
			/* A move takes its source in slot 1. */
			src[1].bank = USSE_PA;
			src[1].base = (uint8_t)(c->frag_tex_pa_base +
				(c->frag_tex_slot_set && n->src[1].index < 32 ?
				 c->frag_tex_slot[n->src[1].index] :
				 n->src[1].index));
			/* A probe. Where the primary emitter puts the texel
			 * of a second sampled set is not established - see
			 * work/attrib-binding README 13 - and the two are not
			 * contiguous, so sweeping the base alone cannot find
			 * the second. This names it on its own. */
			if (n->src[1].index == 1) {
				const char *e = getenv("SGX_TEX_PA1");

				if (e && *e)
					src[1].base = (uint8_t)atoi(e);
			}
			src[1].swz = UIR_SWZ_XYZW;
			if (c->frag_out_packed) {
				emit_vec(c, USSE_MOV, &d, 1, src, 0x2, &p2);
				break;
			}
			/* Left where it landed: the 8-bit form reads the
			 * dword as a factor of every channel written. */
			if (c->u8) {
				struct u8_reg *v = n->dst.cls == UIR_REG_VIRT ?
					u8_find(c, n->dst.cls, n->dst.index, 1) :
					NULL;

				if (!v) {
					fail(c, "instruction %zu: a texel the "
						"8-bit form cannot track", idx);
					return;
				}
				for (k = 0; k < 4; k++) {
					if (!((mask ? mask : 0xfu) & (1u << k)))
						continue;
					memset(&v->ch[k], 0, sizeof v->ch[k]);
					v->ch[k].n = 1;
					v->ch[k].f[0].kind = U8F_TEX;
					v->ch[k].f[0].pa = src[1].base;
					v->set |= 1u << k;
				}
				break;
			}
			/* The texel arrives as one packed 8888 dword, which a
			 * program that only moves it to the output can hand
			 * over as it stands. One that computes with it needs
			 * four floats, so each byte is unpacked into its own
			 * register - and the dword's first byte is blue, the
			 * order the pixel back end reads. */
			{
				static const uint16_t reset[4] = {
					MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1
				};

				/* Emitted straight, so the MOE has to be put
				 * back first or a swizzle left by the last
				 * vector instruction redirects the source. */
				unsigned live = dst_live_chans(c, idx);

				moe_need(c, reset);
				for (k = 0; k < QUAD; k++)
					if (live & (1u << k))
						emit_unpack(c, USSE_UNPCKF32U8,
							    (uint8_t)(d.base + k),
							    USSE_PA, src[1].base,
							    u8888_byte[k], 1);
			}
			break;
		}
		if (d.bank != USSE_TEMP && d.bank != USSE_PA) {
			fail(c, "instruction %zu: sample destination must be a "
				"temporary", idx);
			return;
		}
		/* The unit's result is in the surface's own form, and only
		 * the packed 8888 one is what the pixel back end reads. */
		if (c->frag_out_packed && cls != UIR_TEXCLASS_U8888) {
			fail(c, "instruction %zu: unit %u's texel is not a "
				"packed 8888 dword, so the program cannot end "
				"in a move of it", idx, unit);
			return;
		}
		/* The LOD operand: one float, read from the x the swizzle
		 * names. The sample form has no modifiers and the constant
		 * banks are not reachable from its third slot, so those are
		 * copied to scratch. */
		if (lodm) {
			struct opnd l = resolve(c, &n->src[2]);

			l.base = (uint8_t)(l.base + chan(l.swz, 0));
			l.swz = UIR_SWZ_XYZW;
			if (l.neg || l.abs || l.bank == USSE_CONST ||
			    l.bank == USSE_IMMB)
				l = flatten_w(c, l, 0, 1, 1);
			lod = l;
		}
		/* A vertex task has no neighbours to take a gradient from, so
		 * its implicit level is level 0, as GLSL defines it there */
		if (!c->fragment && lodm == USSE_SMP_LODM_NONE) {
			struct opnd zs[3];
			struct usse_insn zp;

			memset(zs, 0, sizeof zs);
			memset(&zp, 0, sizeof zp);
			zs[1] = konst(USSE_C_ZERO, 0);
			lod = scratch_qw(c, 2, 1);
			emit_vec(c, USSE_MOV, &lod, 1, zs, 0x2, &zp);
			lodm = USSE_SMP_LODM_REPLACE;
		}
		/* The coordinate comes from the iterator.
		 *
		 * Measured on hardware (work/smp-reverse/README.md section 4):
		 * SMP reads its coordinate from the primary-attribute bank as
		 * an f32 pair and does not consult the register file at all.
		 * A coordinate handed over in a temporary - packed to f16 or
		 * not - leaves the sampler at its default of texel (0,0), so
		 * every pixel comes back the same and a textured draw is one
		 * flat colour. That is what ioquake3's menu rendered as.
		 *
		 * So when the coordinate is an input the iterator delivered,
		 * name that register and sample f32. A projected sample needs
		 * no arithmetic here either: the coordinate set carries the
		 * divisor and the iterator applies it, which is what the
		 * three-floats-projected set encoding is for. */
		if (coord.bank == USSE_PA && !getenv("SGX_SMP_F16_COORD")) {
			static const uint16_t reset[4] = {
				MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1
			};

			/* Emitted straight, like the packs: a swizzle the last
			 * vector instruction left on a source slot moves this
			 * sample's coordinate or state register by that
			 * swizzle's first channel. The f16 path resets the MOE
			 * before its pack; this path went out under whatever
			 * was in force. */
			moe_need(c, reset);
			memset(&proto, 0, sizeof proto);
			proto.op = USSE_SMP;
			/* CDIM: a volume or cube reads a third float, the
			 * next register on from the pair - USE1 [11:10],
			 * EURASIA_USE1_SMP_CDIM_UVS. The set was iterated
			 * three wide for it (sgx_shader.c, volume). */
			proto.smp_dim = n->tex_dim == 3 ? 3 : 2;
			proto.smp_drc = 0;
			proto.smp_f16 = 0;
			proto.smp_lodm = lodm;
			proto.mask = 1;
			proto.src[0].bank = USSE_PA;
			/* A vector is consecutive registers, one component
			 * each - mov.repeat4 r0, pa0 fills r0..r3 - so the
			 * coordinate pair starts at the register holding its
			 * first component, not at the varying's base. Mesa
			 * packs two varyings into one, so a coordinate sitting
			 * at .yz is the ordinary case. */
			proto.src[0].num = (uint8_t)(coord.base +
						     (coord.swz & 3u));
			proto.src[1].bank = USSE_SA;
			proto.src[2].bank = lod.bank;
			proto.src[2].num = lod.base;
			raw = smp_raw_dest(c, d, cls, nchunk);
			for (k = 0; k < nchunk; k++) {
				proto.dst.bank = raw.bank;
				proto.dst.num = (uint8_t)(raw.base + k);
				if (smp_state(c, unit, k, &proto.src[1]))
					return;
				emit_smp(c, &proto);
			}
			goto smp_unpack;
		}
		/* A third component had nowhere to go while the coordinate
		 * was packed into one register as an f16 pair. Delivered as
		 * f32 it is simply the next register, so a computed volume
		 * or cube coordinate is no longer a refusal here. */
		if (n->op == UIR_TEXPROJ) {
			struct usse_insn p2;
			struct opnd ps[3], qd, q = scratch_q(c, 1);

			memset(&p2, 0, sizeof p2);
			memset(ps, 0, sizeof ps);
			/* The coordinate's own swizzle composed, not replaced.
			 * Overwriting it made the reciprocal read the fourth
			 * register of the operand rather than whichever
			 * component the swizzle puts in w - and the multiply
			 * below does compose, so the two halves of the divide
			 * disagreed. Mesa packs two varyings into one input,
			 * so a coordinate reading IN[0].yzxx is the normal
			 * case, not a corner one. */
			{
				unsigned wc = getenv("SGX_TXP_OLD_SWZ") ? 3u :
					      ((coord.swz >> 6) & 3u);

				ps[1] = coord;
				ps[1].swz = (unsigned char)(wc | (wc << 2) |
							    (wc << 4) |
							    (wc << 6));
			}
			emit_vec(c, USSE_RCP, &q, 1, ps, 0x2, &p2);
			memset(&p2, 0, sizeof p2);
			memset(ps, 0, sizeof ps);
			ps[0] = legal_src0(c, coord, 0, 3);
			ps[1] = q;
			ps[1].swz = UIR_SWZ_XXXX;
			ps[2] = konst(USSE_C_ZERO, 1);
			/* Not back into q: the multiply iterates over the
			 * components while reading the reciprocal from q.x, so
			 * writing the first result there left every later
			 * component multiplied by the first quotient instead
			 * of by 1/w. */
			qd = scratch_q(c, 3);
			emit_vec(c, USSE_MAD, &qd, 3, ps, 0x7, &p2);
			coord = qd;
		}
		/* The sample form reads consecutive registers and carries no
		 * source modifiers, so anything else is copied to scratch -
		 * as many as the target has components, since that is what
		 * the unit reads from src0 on. */
		{
			unsigned nc = n->tex_dim == 3 ? 3u : 2u, i;
			unsigned c0 = chan(coord.swz, 0);
			int run = !coord.neg && !coord.abs &&
				  (coord.bank == USSE_TEMP ||
				   coord.bank == USSE_PA) &&
				  !getenv("SGX_SMP_COORD_COPY");

			/* components already in consecutive registers are read
			 * where they are, from the first one on */
			for (i = 1; run && i < nc; i++)
				run = chan(coord.swz, i) == c0 + i;
			if (run) {
				coord.base += c0;
				coord.swz = UIR_SWZ_XYZW;
			} else {
				coord = flatten_w(c, coord, 3, (1u << nc) - 1u,
						  nc);
			}
		}
		if (coord.bank == USSE_CONST || coord.bank == USSE_IMMB) {
			fail(c, "instruction %zu: sample coordinate bank not "
				"addressable", idx);
			return;
		}
		{
			uint16_t want[4] = { MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1 };
			unsigned nc = n->tex_dim == 3 ? 3u : 2u;
			/* The packed form needs a register for the pair, and
			 * one more for the LOD beside it; the f32 form reads
			 * the registers the coordinate is already in. */
			int packed = getenv("SGX_SMP_F16_COORD") != NULL;
			struct opnd cf = packed ?
					 scratch_qw(c, 2, lodm ? 2 : 1) : coord;

			moe_need(c, want);
			/* The coordinate goes to the unit as two (or three)
			 * f32 registers, which is the form the SMP's CTYPE
			 * field calls F32 - EURASIA_USE1_SMP_CTYPE_F32 is 0,
			 * sgxdefs.h:6348 - and the form the vendor's own
			 * compiler emits: usc2's ConvertTextureSampleToUseasm
			 * copies the coordinate register as it stands and tags
			 * a format only when it is F16 or C10 (asm.c:3394).
			 *
			 * This used to pack the pair into one register and
			 * sample it as an f16 pair, on the strength of a
			 * measurement that f32 registers "sampled a coordinate
			 * built from their bit patterns - the low half of an
			 * f32 whose fraction is exact is zero, so one axis was
			 * pinned to zero". That is what an F16 coordinate type
			 * reading two f32 registers does, and it is what the
			 * run that produced it had: the registers changed and
			 * the type did not. Sampling them with the type that
			 * matches costs one instruction and one register less.
			 * SGX_SMP_F16_COORD puts the packed form back. */
			if (packed) {
				memset(&proto, 0, sizeof proto);
				proto.op = USSE_PCKF16F32;
				proto.mask = 1;
				proto.bytemask = 0xF;
				proto.dst.bank = USSE_TEMP;
				proto.dst.num = (uint8_t)cf.base;
				proto.src[1].bank = coord.bank;
				proto.src[1].num = coord.base;
				proto.src[2].bank = coord.bank;
				proto.src[2].num = (uint8_t)(coord.base + 1);
				emit(c, &proto);
				/* The LOD shares the coordinate's type (usc2
				 * asm.c GetTextureSampleSourceFormat reads it
				 * from either), so it is packed too. */
				if (lodm) {
					memset(&proto, 0, sizeof proto);
					proto.op = USSE_PCKF16F32;
					proto.mask = 1;
					proto.bytemask = 0x3;
					proto.dst.bank = USSE_TEMP;
					proto.dst.num = (uint8_t)(cf.base + 1);
					proto.src[1].bank = lod.bank;
					proto.src[1].num = lod.base;
					proto.src[2] = proto.src[1];
					emit(c, &proto);
				}
				c->coord_f16 = 1;
			}

			memset(&proto, 0, sizeof proto);
			proto.op = USSE_SMP;
			proto.smp_dim = (uint8_t)nc;
			proto.smp_drc = getenv("SGX_DRC_PER_SAMPLER") ?
					(unit & 1u) : 0u;
			proto.smp_f16 = packed ? 1 : 0;
			proto.smp_lodm = lodm;
			proto.mask = 1;
			proto.src[0].bank = cf.bank;
			proto.src[0].num = cf.base;
			if (packed) {
				proto.src[2].bank = USSE_TEMP;
				proto.src[2].num = (uint8_t)(cf.base + 1);
			} else {
				proto.src[2].bank = lod.bank;
				proto.src[2].num = lod.base;
			}
			proto.src[1].bank = USSE_SA;
			raw = smp_raw_dest(c, d, cls, nchunk);
			for (k = 0; k < nchunk; k++) {
				proto.dst.bank = raw.bank;
				proto.dst.num = (uint8_t)(raw.base + k);
				if (smp_state(c, unit, k, &proto.src[1]))
					return;
				/* No .syncs. SyncStart on a sample forces a
				 * deschedule the task never resumes from: the
				 * read never completes, the wait on it never
				 * returns, and the render stalls with no fault
				 * to explain it. The vendor's own output
				 * carries neither .syncs nor .skipinv on a
				 * sample. */
				/* The sample is a dependent read: without
				 * waiting on it the program reads the texel
				 * register before the texture unit has written
				 * it. */
				emit_smp(c, &proto);
			}
		}

smp_unpack:
		/* What lands is one register per chunk holding the texel in
		 * the surface's own form, not four floats. A program that
		 * computes with it needs the channels as floats. */
		if (!c->frag_out_packed && d.bank == USSE_TEMP)
			smp_unpack_class(c, d, raw, cls, nchunk,
					 dst_live_chans(c, idx) &
					 (n->writemask ? n->writemask : 0xfu));
		break;
	}

	case UIR_KILL: {
		struct opnd cv, lo;


		/* The condition is kept in a register and applied at the end,
		 * where a movc puts the destination back over any fragment
		 * whose condition went negative. That needs the destination in
		 * o0, which the read-modify-write object type provides - the
		 * result reports it so the driver can select it.
		 *
		 * Depth is still written for a discarded fragment, which GLSL
		 * forbids; a depth-correct discard needs ATST8. */
		cv = flatten(c, resolve(c, &n->src[0]), 1, 0xF);

		/* A discard happens when any channel goes negative, so the
		 * four reduce to their minimum and one condition carries all
		 * of them. */
		memset(&proto, 0, sizeof proto);
		/* Two registers, not a quad: the reduction writes x and y and
		 * the next step reads y. Asking for a quad here and one below
		 * made a discard the widest scratch user in the program -
		 * twelve registers where seven are touched - and that is what
		 * put alacritty's fragment shader past the count a task can
		 * name. */
		lo = scratch_qw(c, 2, 2);
		s[1] = cv;
		s[2] = cv;
		s[2].swz = UIR_SWZ(2, 3, 2, 3);
		emit_vec(c, USSE_MIN, &lo, 0x3, s, 0x6, &proto);

		memset(&proto, 0, sizeof proto);
		d = scratch_qw(c, 3, 1);
		s[1] = lo;
		s[2] = lo;
		s[2].swz = UIR_SWZ(1, 1, 1, 1);
		emit_vec(c, USSE_MIN, &d, 0x1, s, 0x6, &proto);

		/* The movc that applies this tests the sign bit, and a
		 * comparison that came out false and was then negated is
		 * -0.0 - which is not less than zero, but has the bit set.
		 * Adding zero turns it back into +0.0 and leaves every other
		 * value alone. */
		memset(&proto, 0, sizeof proto);
		memset(s, 0, sizeof s);
		s[0] = d;
		s[1] = konst(USSE_C_ONE, 0);
		s[2] = konst(USSE_C_ZERO, 0);
		d = temp(c->killreg);
		emit_vec(c, USSE_MAD, &d, 0x1, s, 0x7, &proto);

		/* The vendor's kill test: adding zero and asking whether the
		 * result is positive or zero leaves "this fragment survives"
		 * in p1, which the closing write is predicated on. The vector
		 * write is suppressed, so the destination is a placeholder.
		 * A second kill predicates its own test on p1. */
		memset(&proto, 0, sizeof proto);
		proto.op = USSE_TEST;
		proto.skipinv = 1;
		proto.mask = 1;
		proto.test_type = USSE_TEST_POZ;
		proto.test_alu = USSE_TEST_FADD;
		proto.test_pdst = SGX_PRED_SURVIVE - 1;
		proto.pred = c->killed ? SGX_PRED_SURVIVE : 0;
		/* The vector write is suppressed, so the destination is a
		 * placeholder - but aim it at the register the condition is
		 * already in, so that a write which is not in fact suppressed
		 * lands somewhere dead rather than on live state. */
		proto.dst.bank = USSE_TEMP;
		proto.dst.num = (uint8_t)c->killreg;
		proto.src[1].bank = USSE_TEMP;
		proto.src[1].num = (uint8_t)c->killreg;
		proto.src[2].bank = USSE_CONST;
		proto.src[2].num = USSE_C_ZERO;
		emit(c, &proto);
		c->killed = 1;
		break;
	}

	/* A conditional branch is two instructions: a TEST sets a predicate
	 * from an ALU result, and the branch carries that predicate. Adding
	 * zero leaves the condition alone, so "does it differ from zero" is
	 * the whole test - which is what UIR_BRC asks. The forms were read
	 * back from Imagination's own disassembler; see USSE_TEST_TANZ. */
	case UIR_BRC: {
		/* One register: the test writes a single component and the
		 * branch reads the predicate, not this. */
		struct opnd bd = scratch_qw(c, 1, 1);

		/* The TEST carries no source modifiers, so the condition is
		 * copied flat first. */
		memset(s, 0, sizeof s);
		s[1] = flatten(c, resolve(c, &n->src[0]), 0, 0xF);
		s[2] = konst(USSE_C_ZERO, 0);
		memset(&proto, 0, sizeof proto);
		proto.skipinv = 1;
		proto.test_type = USSE_TEST_TANZ;
		proto.test_alu = USSE_TEST_ALU_FADD;
		/* An integer condition, ~0 read as a float, is a NaN: and it
		 * with itself; the bitwise form must write its result. */
		if (n->type == UIR_I32) {
			s[2] = s[1];
			proto.test_alu = USSE_TEST_ALU_AND;
			proto.test_wr = 1;
		}
		proto.test_chan = 0;
		proto.test_pdst = 0;		/* p0 */
		/* The vector write is suppressed, so the destination is only
		 * a placeholder the encoding still needs. */
		emit_vec(c, USSE_TEST, &bd, 0x1, s, 0x6, &proto);
		/* Before the fixup is recorded: a reset emitted after it
		 * would take the address the branch was to have. */
		moe_block_end(c);
		if (branch_fixup(c, n->branch_target, 1))
			return;
		memset(&proto, 0, sizeof proto);
		proto.op = USSE_BR;
		proto.skipinv = 1;
		proto.pred = 1;			/* p0 */
		emit(c, &proto);
		break;
	}

	case UIR_BR:
		moe_block_end(c);
		if (branch_fixup(c, n->branch_target, 0))
			return;
		memset(&proto, 0, sizeof proto);
		proto.op = USSE_BR;
		emit(c, &proto);
		break;

	case UIR_EMIT:
		if (c->fragment && c->opts.frag_out_f16 && !c->frag_out_packed &&
		    !c->mod_done) {
			/* The pass's two channels as one f16 pair, in place */
			static const uint16_t reset[4] = {
				MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1
			};
			unsigned lo = c->opts.frag_out_f16 == 2 ? 2u : 0u;

			moe_need(c, reset);
			memset(&proto, 0, sizeof proto);
			proto.op = USSE_PCKF16F32;
			proto.mask = 1;
			proto.bytemask = 0xF;
			proto.dst.bank = USSE_TEMP;
			proto.dst.num = (uint8_t)c->fragout;
			proto.src[1].bank = USSE_TEMP;
			proto.src[1].num = (uint8_t)(c->fragout + lo);
			proto.src[2].bank = USSE_TEMP;
			proto.src[2].num = (uint8_t)(c->fragout + lo + 1u);
			emit(c, &proto);
			emit_frag_tail(c);
		} else if (c->fragment && (c->frag_out_packed || c->mod_done)) {
			emit_frag_tail(c);
		} else if (c->fragment) {
			struct pkstep { unsigned bm, s1, s2; };
			static const struct pkstep pk_rgb[2] = {
				{ 0x6, 1, 0 }, { 0x9, 2, 3 }
			};
			/* The step that reads component 0 goes first. Both
			 * packs write the colour's first register, which is
			 * component 0's own, so a step reading it after the
			 * other has written must read a destroyed float: it
			 * put a corrupted byte 0 - the pixel's blue - whose
			 * value followed red and green. pk_rgb reads it in
			 * its first step already. */
			static const struct pkstep pk_bgr[2] = {
				{ 0x9, 0, 3 }, { 0x6, 1, 2 }
			};
			/* Which byte of the pixel each channel goes in.
			 *
			 * SGX_BGRA swaps them. It exists because glmark2's
			 * shading scene looked like a red model rendered
			 * blue - which it is not: that scene's material is
			 * vec4(0, 0, 1, 1), the model is blue, and the word
			 * glmark2 prints is ABGR rather than ARGB. There is
			 * no channel-order defect. The knob is kept only
			 * because the next person to misread a packed word
			 * will want to rule it out in one run; the default is
			 * correct and the feature suite fails 12 of 26 with
			 * it set. */
			const struct pkstep *pk =
				(c->opts.frag_out_reverse ||
				 getenv("SGX_BGRA")) ? pk_bgr : pk_rgb;
			static const uint16_t reset[4] = {
				MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1
			};
			unsigned k;

			/* The pair below is emitted straight, so it runs under
			 * whatever the last vector instruction left in the
			 * MOE. A source swizzle there is applied to the pack's
			 * own operands: with the colour's yxyy still in force
			 * the second pack read one register past the one it
			 * was given, and the pixel came out white or black
			 * rather than the colour. */
			moe_need(c, reset);

			/* The pair packs into a register, and one move puts it
			 * in the pixel.
			 *
			 * Packing straight into o0 costs an instruction less
			 * and is what this did, but it leaves a program whose
			 * last instruction is a pack. Blending replaces the
			 * closing instruction with the blend, which reads the
			 * destination out of o0 - and with two packs writing
			 * o0, the surviving one destroyed that destination one
			 * instruction before the blend read it. The vendor
			 * never lets a blended program write o0 before the
			 * end; its move into o0 becomes a move into a temp the
			 * moment blending is enabled.
			 *
			 * The pack destination is the colour's own first
			 * register: the second pack reads +2 and +3, which
			 * this does not disturb, and each pack reads its
			 * sources before writing. */
			/* The second colour first, and packed the same way:
			 * a dual source blend reads it as a pixel beside the
			 * destination, not as the four floats the program
			 * computed. Left unpacked it is a float bit pattern
			 * read as four bytes, which is why every factor that
			 * named it came out as nothing at all. */
			if (c->has_fragout1)
				for (k = 0; k < 2; k++) {
					memset(&proto, 0, sizeof proto);
					proto.op = USSE_PCKU8F32;
					proto.mask = 1;
					proto.scale = 1;
					proto.bytemask = (uint8_t)pk[k].bm;
					proto.dst.bank = USSE_TEMP;
					proto.dst.num = (uint8_t)c->fragout1;
					proto.src[1].bank = USSE_TEMP;
					proto.src[1].num =
						(uint8_t)(c->fragout1 + pk[k].s1);
					proto.src[2].bank = USSE_TEMP;
					proto.src[2].num =
						(uint8_t)(c->fragout1 + pk[k].s2);
					emit(c, &proto);
				}
			for (k = 0; k < 2; k++) {
				memset(&proto, 0, sizeof proto);
				proto.op = USSE_PCKU8F32;
				proto.mask = 1;
				proto.scale = 1;
				proto.bytemask = (uint8_t)pk[k].bm;
				proto.dst.bank = USSE_TEMP;
				proto.dst.num = (uint8_t)c->fragout;
				proto.src[1].bank = USSE_TEMP;
				proto.src[1].num = (uint8_t)(c->fragout + pk[k].s1);
				proto.src[2].bank = USSE_TEMP;
				proto.src[2].num = (uint8_t)(c->fragout + pk[k].s2);
				emit(c, &proto);
			}
			emit_frag_tail(c);
		} else {
			unsigned sl, top = 0;

			/* Fill the gaps first. Outputs land at o[4 * slot] and
			 * the slots a program uses need not be contiguous: one
			 * writing a position and a generic leaves the colour
			 * slot between them untouched, and the MTE emits it
			 * anyway. Left unwritten it is whatever the output
			 * bank last held, which the fragment task then reads
			 * as a varying. */
			for (sl = 0; sl < 32; sl++)
				if (c->out_slot_written & (1u << sl))
					top = sl;
			/* Up to what the part emits, not up to the highest
			 * slot the program happens to write. The gaps below
			 * that were filled and the slots above it were not,
			 * so a program writing a position and a colour and
			 * nothing else - which is every fixed-function
			 * transform - left the two slots behind them holding
			 * whatever the output bank had, and the part emitted
			 * them: the tiling engine stopped mid-scene with no
			 * MMU fault and the frame was lost. Intermittently,
			 * because it depends on what the last program left
			 * there. */
			top = top + 1u;
			if (c->opts.vtx_out_slots_emitted > top)
				top = c->opts.vtx_out_slots_emitted;
			if (top > 32u)
				top = 32u;
			for (sl = 0; sl < top; sl++) {
				static const uint16_t reset[4] = {
					MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1
				};

				if (c->out_slot_written & (1u << sl))
					continue;
				/* Emitted straight, so a swizzle the last
				 * vector instruction left in the MOE would
				 * read these constants one register apart. */
				moe_need(c, reset);
				memset(&proto, 0, sizeof proto);
				proto.op = USSE_MOV;
				proto.mask = 0xf;
				proto.repeat = QUAD;
				proto.dst.bank = USSE_OUT;
				proto.dst.num = (uint8_t)(QUAD * sl);
				proto.src[1].bank = USSE_CONST;
				proto.src[1].num = USSE_C_ZERO;
				emit(c, &proto);
			}
			/* The record's colour slot is four floats whichever
			 * stage fills it: the MTE reads the base colour as F32
			 * x4 (sgxdefs.h EURASIA_MTE_OUTPUT_OFFSET_BASECOLOUR
			 * to _OFFSETCOLOUR is sixteen bytes; fftnlgles.c adds
			 * four to the vertex size for EURASIA_MTE_BASE) and it
			 * is the iterator that packs them into the one 8888
			 * dword a packed-colour issue delivers. The draw module
			 * writes them blue first, and the fragment unpack reads
			 * that order, so a transform run on the part has to
			 * write the same: swap red and blue, and leave the four
			 * floats. Packing them here put an 8888 dword where
			 * the MTE reads the first float - a colour with alpha
			 * one is a huge or NaN red - which is a draw that samples
			 * and reads its colour rendering nothing on the part. */
			if (c->opts.vtx_pack_colour &&
			    (c->out_slot_written & (1u << 1))) {
				struct opnd t = scratch_qw(c, 0, 1), s[3], r, b;

				memset(s, 0, sizeof s);
				memset(&r, 0, sizeof r);
				r.bank = USSE_OUT;
				r.base = QUAD;
				r.swz = UIR_SWZ_XYZW;
				b = r;
				b.base = QUAD + 2;
				memset(&proto, 0, sizeof proto);
				s[1] = b;
				emit_vec(c, USSE_MOV, &t, 1, s, 0x2, &proto);
				s[1] = r;
				emit_vec(c, USSE_MOV, &b, 1, s, 0x2, &proto);
				s[1] = t;
				emit_vec(c, USSE_MOV, &r, 1, s, 0x2, &proto);
			}
			memset(&proto, 0, sizeof proto);
			proto.op = USSE_EMIT;
			proto.emit_target = USSE_EMIT_VTX;
			proto.emit_freep = 1;
			proto.end = 1;
			emit(c, &proto);
		}
		break;

	default:
		fail(c, "instruction %zu: opcode %d has no lowering", idx, (int)n->op);
		return;
	}

	if (n->saturate && n->op != UIR_EMIT && n->op != UIR_KILL) {
		struct opnd sd = resolve(c, &n->dst);

		lower_saturate(c, &sd, mask);
	}
}


/* Put everything a lowering pass produced back, so the next one starts from
 * the same state the first did. */
static void reset_emit(struct cg *c)
{
	uint32_t i;

	if (c->eff)
		fprintf(stderr, "--- pass ---\n");
	c->n = 0;
	c->last_op = 0;
	c->pairfix = 0;
	c->nfix = 0;
	c->end_folded = 0;
	/* The pool is not cleared: scan() built it from the shader, and it is
	 * the same for every emit pass. Rebuilding it here would drop the
	 * spill marks alloc_regs() made against these very indices. */
	c->nlimm = 0;
	c->ntemps = 0;
	c->npa = 0;
	c->nsa = 0;
	c->killed = 0;
	c->u8_n = 0;
	c->mod_done = 0;
	c->uni_used = 0;
	c->scratch_used = 0;
	scratch_reset(c);
	c->moe_known = 1;
	memset(c->moe, 0, sizeof c->moe);
	memset(c->uni_live, 0, sizeof c->uni_live);
	memset(c->imm_live, 0, sizeof c->imm_live);
	for (i = 0; i < c->nvirt; i++)
		c->vbase[i] = NOREG;
	if (c->labelpc)
		memset(c->labelpc, 0xff,
		       (size_t)(c->s->next_label + 1) * sizeof *c->labelpc);
	if (c->lay) {
		c->lay->nmap = 0;
		c->lay->npool = 0;
		c->lay->nunlowered = 0;
		c->lay->unlowered[0] = 0;
	}
}

/* --- EFO formation ------------------------------------------------------
 *
 * One EFO carries two multiplies and two adders. Its unified-store
 * destination takes one of the four results and the other two go to the
 * internal registers i0 and i1 (sgxdefs.h:5398-5427), so a pair of
 * independent instructions becomes one instruction plus one internal
 * register that a later instruction reads.
 *
 * What that costs is the internal registers' lifetime. Execution-thread
 * switching happens between instruction pairs and loses i0..i3
 * (usc2/finalise.c:325-333), a WDF or an instruction with .syncs forces a
 * switch after its own pair, and the internal registers are never live
 * across a basic-block boundary. The .nosched flag on either instruction of
 * a pair disables descheduling at the end of the *following* pair
 * (finalise.c:334-341), which is why the flag has to go two pairs before
 * the boundary it protects: usc2 asserts exactly that placement
 * (finalise.c:643 psLastInPair == psInst->psPrev->psPrev->psPrev).
 *
 * The pass runs on the finished stream because that is where the register
 * allocation, the MOE state and the instruction addresses are final. Each
 * candidate is applied to a trial copy and kept only if the copy still
 * encodes, still splits the branch pairs the way emit() does, and can carry
 * every .nosched the internal-register lifetime asks for. Nothing is
 * assumed: a fusion that cannot be made legal is dropped, not patched over.
 */

#define EFO_WINDOW	8u	/* instructions a partner may be away */

/* Why a candidate pair was turned down. SGX_EFO_TRACE prints the tally,
 * which is how the reach of the pass on a given shader is measured rather
 * than guessed. */
enum efo_why {
	EFO_OK = 0,
	EFO_NOT_ALU,	/* not two single-iteration multiply-adds        */
	EFO_NO_SHAPE,	/* no 535 wiring computes both results          */
	EFO_DEPEND,	/* one feeds the other, or something between     */
	EFO_NOT_DEAD,	/* the second result is not read exactly once    */
	EFO_READER,	/* the reader cannot name an internal register   */
	EFO_SCHED,	/* the lifetime cannot be held across a pair     */
	EFO_PAIR,	/* it would put two branches in one pair         */
	EFO_ENCODE,
	EFO_WHY_COUNT
};

static const char *const efo_why_name[EFO_WHY_COUNT] = {
	"formed", "not-alu", "no-shape", "depend", "not-dead", "reader",
	"nosched", "pair", "encode"
};

/* One instruction's view as the pass needs it: what it computes, in three
 * shapes, since the backend lowers MUL and ADD to FMAD as well as MAD. */
enum efo_kind { EFO_NONE = 0, EFO_MUL, EFO_ADD, EFO_MAD };

struct efo_val {
	enum efo_kind kind;
	struct usse_operand d;		/* destination register */
	struct usse_operand a, b, c;	/* a*b + c, a*b, or a + b */
};

/* The banks an EFO operand slot can name. Source 0 has no bank extension
 * and sources 1 and 2 have none either (useasm.c:7994 EncodeSrc0/1/2 with
 * the extension disabled), so the constant bank is out of reach in all
 * three - which is why only the shapes whose constants fall away can fuse. */
static int efo_bank_ok(const struct usse_operand *o, unsigned slot)
{
	if (slot == 0)
		return o->bank == USSE_TEMP || o->bank == USSE_PA;
	return o->bank == USSE_TEMP || o->bank == USSE_PA ||
	       o->bank == USSE_OUT || o->bank == USSE_SA;
}

static int efo_same(const struct usse_operand *x, const struct usse_operand *y)
{
	return x->bank == y->bank && x->num == y->num && x->neg == y->neg &&
	       x->abs == y->abs;
}

static int is_const(const struct usse_operand *o, unsigned base)
{
	return o->bank == USSE_CONST && o->num >= base && o->num < base + 4;
}

/* Classify one emitted instruction. Only a single-iteration FMAD under a
 * MOE with no swizzled slot qualifies: an EFO's second result lands in one
 * internal register, which no repeat steps, and a swizzled slot moves the
 * registers an operand names even for one iteration. */
static int efo_classify(const struct usse_insn *in, const uint16_t moe[4],
			struct efo_val *v)
{
	unsigned i;

	memset(v, 0, sizeof *v);
	if (in->op != USSE_MAD || in->pred || in->end || in->syncstart)
		return 0;
	/* Mask mode gates iterations, so a mask other than the first bit
	 * writes a register above the one named; the EFO the pass builds
	 * runs one iteration and writes the named one. */
	if (in->repeat > 1 || in->mask != 1)
		return 0;
	for (i = 0; i < 4; i++)
		if (moe[i] & 0x100)
			return 0;
	v->d = in->dst;
	if (is_const(&in->src[2], USSE_C_ZERO)) {
		v->kind = EFO_MUL;
		v->a = in->src[0];
		v->b = in->src[1];
	} else if (is_const(&in->src[1], USSE_C_ONE) && !in->src[1].neg) {
		v->kind = EFO_ADD;
		v->a = in->src[0];
		v->b = in->src[2];
	} else {
		v->kind = EFO_MAD;
		v->a = in->src[0];
		v->b = in->src[1];
		v->c = in->src[2];
	}
	return 1;
}

/* The registers one instruction reads or writes, as [first, last] per bank.
 * Mirrors emit()'s own accounting so a range is never understated. */
struct efo_range { uint8_t bank; uint8_t first, last; };

static unsigned efo_span(const struct usse_insn *in)
{
	if (in->repeat)
		return in->repeat;
	if (in->mask & 8) return 4;
	if (in->mask & 4) return 3;
	if (in->mask & 2) return 2;
	if (in->mask & 1) return 1;
	return usse_op_has_dst(in->op) ? 1 : 0;
}

static unsigned efo_step(const uint16_t moe[4], unsigned slot, unsigned span)
{
	unsigned i, top = 0;

	if (!span)
		return 0;
	if (moe[slot] == MOE_INC0)
		return 0;
	if (!(moe[slot] & 0x100))
		return span - 1u;
	for (i = 0; i < span && i < 4; i++)
		if (chan(moe[slot] & 0xFFu, i) > top)
			top = chan(moe[slot] & 0xFFu, i);
	return top;
}

static unsigned efo_reads(const struct usse_insn *in, const uint16_t moe[4],
			  struct efo_range *r)
{
	unsigned slots = usse_op_srcs(in->op), span = efo_span(in), i, n = 0;

	for (i = 0; i < 3; i++) {
		unsigned reach;

		if (!((slots >> i) & 1))
			continue;
		reach = efo_step(moe, i + 1u, span);
		if (in->op == USSE_SMP && i == 0 && in->smp_dim > 1)
			reach += in->smp_dim - 1u;
		r[n].bank = in->src[i].bank;
		r[n].first = in->src[i].num;
		r[n].last = (uint8_t)(in->src[i].num + reach);
		n++;
	}
	return n;
}

static unsigned efo_writes(const struct usse_insn *in, const uint16_t moe[4],
			   struct efo_range *r)
{
	unsigned span = efo_span(in);

	if (!usse_op_has_dst(in->op) || !span)
		return 0;
	r[0].bank = in->dst.bank;
	r[0].first = in->dst.num;
	r[0].last = (uint8_t)(in->dst.num + efo_step(moe, 0, span));
	/* An EFO's implicit results are not in this list; the internal
	 * registers are tracked by efo_schedule() instead. */
	return 1;
}

/* Whether this instruction certainly writes one named register. efo_writes()
 * gives the range an operand may reach, which overstates a masked write -
 * mask 0b0100 names three registers and writes the third. Ending the search
 * for readers on the range would end it at a write that never happens and
 * leave a later reader unaccounted for, so that search uses this instead. */
static int efo_writes_reg(const struct usse_insn *in, const uint16_t moe[4],
			  unsigned bank, unsigned num)
{
	unsigned span = efo_span(in), i;

	if (!usse_op_has_dst(in->op) || !span || in->dst.bank != bank)
		return 0;
	for (i = 0; i < span; i++) {
		unsigned at = in->dst.num;

		if (!in->repeat && !(in->mask & (1u << i)))
			continue;
		if (moe[0] == MOE_INC0)
			;
		else if (moe[0] & 0x100)
			at += chan(moe[0] & 0xFFu, i < 4 ? i : 3);
		else
			at += i;
		if (at == num)
			return 1;
	}
	return 0;
}

static int efo_hits(const struct efo_range *r, unsigned n, unsigned bank,
		    unsigned lo, unsigned hi)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if (r[i].bank == bank && r[i].first <= hi && lo <= r[i].last)
			return 1;
	return 0;
}

/* Does this instruction touch an internal register, either as an operand or
 * as an EFO's implicit result? */
static int efo_touches_ireg(const struct usse_insn *in)
{
	unsigned slots = usse_op_srcs(in->op), i;

	if (in->op == USSE_EFO)
		return 1;
	if (usse_op_has_dst(in->op) && in->dst.bank == USSE_INTERNAL)
		return 1;
	for (i = 0; i < 3; i++)
		if (((slots >> i) & 1) && in->src[i].bank == USSE_INTERNAL)
			return 1;
	return 0;
}

/* Instructions after which the part may switch execution thread, and so
 * lose the internal registers: a WDF and anything carrying .syncs force one
 * (usc2/finalise.c:65 IsDeschedule), and a branch or the end of the program
 * ends the basic block, across which usc2 asserts the internal registers are
 * never live (finalise.c:311, :770). A sample is counted with them: its
 * dependent read is what the following WDF waits on. */
static int efo_is_switch(const struct usse_insn *in)
{
	switch (in->op) {
	case USSE_WDF: case USSE_BA: case USSE_BR: case USSE_EMIT:
	case USSE_SMP:
		return 1;
	default:
		return in->syncstart || in->end;
	}
}

/* Can this instruction read an internal register in the given source slot?
 * Slot 0 reaches i0..i3 as the top four temporaries and slots 1 and 2 reach
 * them through the extended bank; the pack, sample and test forms encode
 * those slots differently, so they are left out. */
static int efo_can_read_ireg(unsigned op)
{
	switch (op) {
	case USSE_MAD: case USSE_ADM: case USSE_MSA: case USSE_SUBFLR:
	case USSE_RCP: case USSE_RSQ: case USSE_LOG: case USSE_EXP:
	case USSE_DP: case USSE_MIN: case USSE_MAX:
	case USSE_MOV: case USSE_MOVC:
		return 1;
	default:
		return 0;
	}
}

/* Can this instruction carry .nosched? A WDF has no such field, and usc2
 * refuses to put the flag on an instruction that itself forces a switch
 * (finalise.c:648 ASSERT(!GetBit(..., INST_SYNCSTART))). */
static int efo_can_nosched(const struct usse_insn *in)
{
	if (in->syncstart || in->op == USSE_WDF)
		return 0;
	return in->op == USSE_EFO || in->op == USSE_PCKU8F32 ||
	       in->op == USSE_UNPCKF32U8 || in->op == USSE_PCKF16F32 ||
	       in->op == USSE_UNPCKF32F16 || in->op == USSE_UNPCKF32U16 ||
	       in->op == USSE_UNPCKF32S16 || in->op == USSE_LIMM ||
	       usse_op_has_dst(in->op);
}

/* Fill in the EFO that computes `p` into its own destination register and
 * `q` into internal register *ireg. Returns 0 when no 535 wiring does it. */
static int efo_build(const struct efo_val *p, const struct efo_val *q,
		     struct usse_insn *out, unsigned *ireg)
{
	struct usse_operand s0, s1, s2;
	unsigned i;

	memset(out, 0, sizeof *out);
	out->op = USSE_EFO;
	out->repeat = 1;
	out->dst = p->d;

	if (p->kind == EFO_MUL && q->kind == EFO_MUL) {
		/* m0 = s0*s1, m1 = s0*s2 (MSRC 0): two products sharing one
		 * multiplicand, q in m0 and p in m1. */
		const struct usse_operand *sh = NULL, *po = NULL, *qo = NULL;

		if (efo_same(&p->a, &q->a))      { sh = &p->a; po = &p->b; qo = &q->b; }
		else if (efo_same(&p->a, &q->b)) { sh = &p->a; po = &p->b; qo = &q->a; }
		else if (efo_same(&p->b, &q->a)) { sh = &p->b; po = &p->a; qo = &q->b; }
		else if (efo_same(&p->b, &q->b)) { sh = &p->b; po = &p->a; qo = &q->a; }
		if (sh) {
			s0 = *sh; s1 = *qo; s2 = *po;
			out->efo_msrc = USSE_EFO_M_S0S1_S0S2;
			out->efo_isrc = USSE_EFO_I_M0M1;
			out->efo_dsrc = USSE_EFO_D_I1;
			out->efo_wi0 = 1;
			*ireg = 0;
			goto place;
		}
		/* m0 = s1*s2, m1 = s0*s0 (MSRC 2): p as the free product and
		 * q as the square of one register. */
		if (efo_same(&q->a, &q->b)) {
			s0 = q->a; s1 = p->a; s2 = p->b;
			out->efo_msrc = USSE_EFO_M_S1S2_S0S0;
			out->efo_isrc = USSE_EFO_I_M0M1;
			out->efo_dsrc = USSE_EFO_D_I0;
			out->efo_wi1 = 1;
			*ireg = 1;
			goto place;
		}
		if (efo_same(&p->a, &p->b)) {
			s0 = p->a; s1 = q->a; s2 = q->b;
			out->efo_msrc = USSE_EFO_M_S1S2_S0S0;
			out->efo_isrc = USSE_EFO_I_M0M1;
			out->efo_dsrc = USSE_EFO_D_I1;
			out->efo_wi0 = 1;
			*ireg = 0;
			goto place;
		}
		return 0;
	}

	if (p->kind == EFO_ADD && q->kind == EFO_ADD) {
		/* a0 = s0+s1, a1 = s2+s0 (ASRC 3): two sums sharing one
		 * addend, p in a0 and q in a1. */
		const struct usse_operand *sh = NULL, *po = NULL, *qo = NULL;

		if (efo_same(&p->a, &q->a))      { sh = &p->a; po = &p->b; qo = &q->b; }
		else if (efo_same(&p->a, &q->b)) { sh = &p->a; po = &p->b; qo = &q->a; }
		else if (efo_same(&p->b, &q->a)) { sh = &p->b; po = &p->a; qo = &q->b; }
		else if (efo_same(&p->b, &q->b)) { sh = &p->b; po = &p->a; qo = &q->a; }
		if (!sh)
			return 0;
		s0 = *sh; s1 = *po; s2 = *qo;
		out->efo_asrc = USSE_EFO_A_S0S1_S2S0;
		out->efo_isrc = USSE_EFO_I_A0A1;
		out->efo_dsrc = USSE_EFO_D_A0;
		out->efo_wi1 = 1;
		*ireg = 1;
		goto place;
	}

	if ((p->kind == EFO_ADD && q->kind == EFO_MUL) ||
	    (p->kind == EFO_MUL && q->kind == EFO_ADD)) {
		/* a0 = s0+s1 with m1 = s0*s2 (ASRC 3, MSRC 0, ISRC 3): a sum
		 * and a product sharing one operand. */
		const struct efo_val *ad = p->kind == EFO_ADD ? p : q;
		const struct efo_val *mu = p->kind == EFO_ADD ? q : p;
		const struct usse_operand *sh = NULL, *ao = NULL, *mo = NULL;

		if (efo_same(&ad->a, &mu->a))      { sh = &ad->a; ao = &ad->b; mo = &mu->b; }
		else if (efo_same(&ad->a, &mu->b)) { sh = &ad->a; ao = &ad->b; mo = &mu->a; }
		else if (efo_same(&ad->b, &mu->a)) { sh = &ad->b; ao = &ad->a; mo = &mu->b; }
		else if (efo_same(&ad->b, &mu->b)) { sh = &ad->b; ao = &ad->a; mo = &mu->a; }
		if (!sh)
			return 0;
		s0 = *sh; s1 = *ao; s2 = *mo;
		out->efo_asrc = USSE_EFO_A_S0S1_S2S0;
		out->efo_msrc = USSE_EFO_M_S0S1_S0S2;
		out->efo_isrc = USSE_EFO_I_A0M1;
		if (p->kind == EFO_ADD) {
			out->efo_dsrc = USSE_EFO_D_I0;	/* a0 */
			out->efo_wi1 = 1;
			*ireg = 1;
		} else {
			out->efo_dsrc = USSE_EFO_D_I1;	/* m1 */
			out->efo_wi0 = 1;
			*ireg = 0;
		}
		goto place;
	}

	if ((p->kind == EFO_MAD && q->kind == EFO_MUL) ||
	    (p->kind == EFO_MUL && q->kind == EFO_MAD)) {
		/* a0 = m0+s2 with m0 = s0*s1 and m1 = s0*s2 (ASRC 1, MSRC 0,
		 * ISRC 3): the vendor's sS0S1S0S2_M0S2. The product has to be
		 * the multiply-add's first multiplicand times its addend. */
		const struct efo_val *ma = p->kind == EFO_MAD ? p : q;
		const struct efo_val *mu = p->kind == EFO_MAD ? q : p;

		if (efo_same(&mu->a, &ma->a) && efo_same(&mu->b, &ma->c)) {
			s0 = ma->a; s1 = ma->b; s2 = ma->c;
		} else if (efo_same(&mu->b, &ma->a) && efo_same(&mu->a, &ma->c)) {
			s0 = ma->a; s1 = ma->b; s2 = ma->c;
		} else {
			return 0;
		}
		out->efo_asrc = USSE_EFO_A_M0S2_I1I0;
		out->efo_msrc = USSE_EFO_M_S0S1_S0S2;
		out->efo_isrc = USSE_EFO_I_A0M1;
		if (p->kind == EFO_MAD) {
			out->efo_dsrc = USSE_EFO_D_I0;	/* a0 */
			out->efo_wi1 = 1;
			*ireg = 1;
		} else {
			out->efo_dsrc = USSE_EFO_D_I1;	/* m1 */
			out->efo_wi0 = 1;
			*ireg = 0;
		}
		goto place;
	}
	return 0;

place:
	if (!efo_bank_ok(&s0, 0) || !efo_bank_ok(&s1, 1) || !efo_bank_ok(&s2, 2))
		return 0;
	/* The whole point is to lose one instruction; an EFO whose
	 * destination is the internal bank would need one more to get the
	 * value out again. */
	if (out->dst.bank != USSE_TEMP && out->dst.bank != USSE_PA &&
	    out->dst.bank != USSE_OUT)
		return 0;
	out->src[0] = s0;
	out->src[1] = s1;
	out->src[2] = s2;
	out->skipinv = 1;
	for (i = 0; i < 3; i++)
		out->src[i].comp = 0;
	return 1;
}

/* A trial copy of the whole stream, so a fusion that turns out to be
 * illegal is dropped rather than patched. */
struct efo_trial {
	struct usse_insn *ins;
	uint16_t (*moe)[4];
	uint32_t *orig;		/* where each instruction started */
	size_t n;
	uint32_t *labelpc;
	uint32_t nlab;
};

static int efo_label_in(const struct efo_trial *t, size_t lo, size_t hi)
{
	uint32_t i;

	for (i = 0; i < t->nlab; i++)
		if (t->labelpc[i] != NOREG && t->labelpc[i] > lo &&
		    t->labelpc[i] <= hi)
			return 1;
	return 0;
}

/* Walk the internal registers' lifetimes and place the .nosched flags they
 * need. Returns 0 when every lifetime can be kept, -1 when one cannot. */
static int efo_schedule(struct efo_trial *t)
{
	size_t i, j, q;
	unsigned r;

	/* Nothing else in this backend sets the flag, so recomputing it from
	 * scratch keeps it exactly where the lifetimes want it after a
	 * deletion has moved the parities. */
	for (i = 0; i < t->n; i++)
		t->ins[i].nosched = 0;

	for (i = 0; i < t->n; i++) {
		if (t->ins[i].op != USSE_EFO)
			continue;
		for (r = 0; r < 2; r++) {
			size_t last = i;

			if (!(r ? t->ins[i].efo_wi1 : t->ins[i].efo_wi0))
				continue;
			for (j = i + 1; j < t->n; j++) {
				struct efo_range rd[3];
				unsigned nr = efo_reads(&t->ins[j], t->moe[j], rd);

				if (efo_hits(rd, nr, USSE_INTERNAL, r, r))
					last = j;
				if (t->ins[j].op == USSE_EFO &&
				    (r ? t->ins[j].efo_wi1 : t->ins[j].efo_wi0))
					break;
				if (efo_writes_reg(&t->ins[j], t->moe[j],
						   USSE_INTERNAL, r))
					break;
			}
			if (last == i)
				continue;	/* written, never read */
			/* Nothing may deschedule, and no other path may join,
			 * while the register holds the value. */
			for (j = i; j < last; j++)
				if (efo_is_switch(&t->ins[j]))
					return -1;
			if (efo_label_in(t, i, last))
				return -1;
			/* A pair boundary sits after every odd slot. The flag
			 * disables descheduling at the end of the pair after
			 * the one carrying it, so it goes two pairs back. */
			for (q = i | 1u; q < last; q += 2) {
				size_t p2;

				if (q < 3)
					return -1;
				p2 = q - 2;
				if (!efo_can_nosched(&t->ins[p2]))
					p2 = q - 3;
				if (!efo_can_nosched(&t->ins[p2]))
					return -1;
				t->ins[p2].nosched = 1;
			}
		}
	}
	return 0;
}

/* emit() splits two branches that would share a pair; after a deletion the
 * parities have moved, so the result has to be checked again rather than
 * padded - padding would cost back what the fusion saved. */
static int efo_pairs_ok(const struct efo_trial *t)
{
	size_t k;

	for (k = 1; k < t->n; k += 2)
		if (pair_ctrl(t->ins[k - 1].op) && pair_ctrl(t->ins[k].op))
			return -1;
	return 0;
}

static int efo_encodes(const struct efo_trial *t)
{
	size_t k;
	uint64_t w;

	for (k = 0; k < t->n; k++)
		if (usse_encode(&t->ins[k], &w, NULL) != 0)
			return -1;
	return 0;
}

/* Every later instruction that reads one register of one bank, up to the
 * point where it is written again. Returns the count, and the single reader
 * in *reader when there is exactly one. */
static unsigned efo_readers(const struct efo_trial *t, size_t from,
			    unsigned bank, unsigned num, size_t *reader)
{
	size_t j;
	unsigned n = 0;

	for (j = from + 1; j < t->n; j++) {
		struct efo_range rd[3];
		unsigned nr = efo_reads(&t->ins[j], t->moe[j], rd);

		if (efo_hits(rd, nr, bank, num, num)) {
			if (!n)
				*reader = j;
			n++;
		}
		if (efo_writes_reg(&t->ins[j], t->moe[j], bank, num))
			break;
	}
	return n;
}

/* Point the reader's sources at the internal register instead. Returns 0
 * when every slot that names the register can be redirected exactly. */
static int efo_redirect(struct efo_trial *t, size_t r, unsigned bank,
			unsigned num, unsigned ireg)
{
	struct usse_insn *in = &t->ins[r];
	unsigned slots = usse_op_srcs(in->op), span = efo_span(in), i, hit = 0;

	if (!efo_can_read_ireg(in->op))
		return -1;
	for (i = 0; i < 3; i++) {
		if (!((slots >> i) & 1))
			continue;
		if (in->src[i].bank != bank)
			continue;
		if (in->src[i].num != num) {
			/* The slot steps over a range that covers it; the
			 * internal register does not step, so it cannot
			 * stand in for one element of that range. */
			if (in->src[i].num <= num &&
			    num <= in->src[i].num + efo_step(t->moe[r], i + 1u, span))
				return -1;
			continue;
		}
		if (efo_step(t->moe[r], i + 1u, span) != 0)
			return -1;
		in->src[i].bank = USSE_INTERNAL;
		in->src[i].num = (uint8_t)ireg;
		hit++;
	}
	return hit ? 0 : -1;
}

static void efo_delete(struct efo_trial *t, size_t at)
{
	uint32_t i;

	memmove(t->ins + at, t->ins + at + 1,
		(t->n - at - 1) * sizeof *t->ins);
	memmove(t->moe + at, t->moe + at + 1,
		(t->n - at - 1) * sizeof *t->moe);
	memmove(t->orig + at, t->orig + at + 1,
		(t->n - at - 1) * sizeof *t->orig);
	t->n--;
	for (i = 0; i < t->nlab; i++)
		if (t->labelpc[i] != NOREG && t->labelpc[i] > at)
			t->labelpc[i]--;
}

/* Try to fuse the instructions at a and b, with `keep` naming which of the
 * two keeps its own destination register - the other one's result lives in
 * an internal register and its single later reader is pointed at that.
 * Returns 0 when the trial holds the fused stream, -1 when it is unchanged. */
static enum efo_why efo_try(struct efo_trial *t, size_t a, size_t b,
			    size_t keep)
{
	struct efo_val va, vb;
	const struct efo_val *p, *q;
	struct usse_insn efo;
	struct efo_range rd[3], wr[2];
	unsigned ireg, nr, nw, k;
	size_t r = 0, j, from;

	if (!efo_classify(&t->ins[a], t->moe[a], &va) ||
	    !efo_classify(&t->ins[b], t->moe[b], &vb))
		return EFO_NOT_ALU;
	p = keep == a ? &va : &vb;
	q = keep == a ? &vb : &va;
	if (!efo_build(p, q, &efo, &ireg))
		return EFO_NO_SHAPE;
	/* The result that goes to an internal register loses its own write,
	 * so it has to be a temporary read exactly once afterwards. */
	if (q->d.bank != USSE_TEMP || efo_same(&va.d, &vb.d))
		return EFO_NOT_DEAD;
	nr = efo_reads(&t->ins[b], t->moe[b], rd);
	if (efo_hits(rd, nr, va.d.bank, va.d.num, va.d.num))
		return EFO_DEPEND;		/* b reads what a writes */
	nr = efo_reads(&t->ins[a], t->moe[a], rd);
	if (efo_hits(rd, nr, vb.d.bank, vb.d.num, vb.d.num))
		return EFO_DEPEND;		/* a reads what b writes */
	/* Both instructions now issue at a's slot, so nothing between may
	 * write what they read, deschedule, or touch the internal registers -
	 * and when b's destination is the one kept, nothing between may read
	 * or write it either, because it is written earlier than it was. */
	nr = efo_reads(&efo, t->moe[a], rd);
	for (j = a + 1; j < b; j++) {
		if (efo_is_switch(&t->ins[j]) || efo_touches_ireg(&t->ins[j]))
			return EFO_DEPEND;
		nw = efo_writes(&t->ins[j], t->moe[j], wr);
		for (k = 0; k < nw; k++)
			if (efo_hits(rd, nr, wr[k].bank, wr[k].first, wr[k].last))
				return EFO_DEPEND;
		if (keep != b)
			continue;
		if (efo_hits(wr, nw, p->d.bank, p->d.num, p->d.num))
			return EFO_DEPEND;
		nw = efo_reads(&t->ins[j], t->moe[j], wr);
		if (efo_hits(wr, nw, p->d.bank, p->d.num, p->d.num))
			return EFO_DEPEND;
	}
	if (efo_label_in(t, a, b))
		return EFO_DEPEND;
	from = keep == a ? b : a;
	if (efo_readers(t, from, q->d.bank, q->d.num, &r) != 1 || r == b)
		return EFO_NOT_DEAD;
	if (efo_redirect(t, r, q->d.bank, q->d.num, ireg) != 0)
		return EFO_READER;
	t->ins[a] = efo;
	efo_delete(t, b);
	return EFO_OK;
}

/* Behind SGX_EFO and off by default: nothing has run this on the part yet,
 * and a wrong internal-register lifetime does not fault, it renders the
 * wrong value or stalls the core. */
static void efo_pass(struct cg *c)
{
	struct efo_trial cur, trial;
	unsigned why[EFO_WHY_COUNT];
	size_t a, b;
	uint32_t i;

	if (!c->efo || c->failed || c->n < 2 || !c->slist)
		return;
	memset(&cur, 0, sizeof cur);
	memset(&trial, 0, sizeof trial);
	memset(why, 0, sizeof why);
	cur.n = trial.n = c->n;
	cur.nlab = trial.nlab = c->s->next_label + 1u;
	cur.ins = malloc(c->n * sizeof *cur.ins);
	cur.moe = malloc(c->n * sizeof *cur.moe);
	cur.orig = malloc(c->n * sizeof *cur.orig);
	cur.labelpc = malloc(cur.nlab * sizeof *cur.labelpc);
	trial.ins = malloc(c->n * sizeof *trial.ins);
	trial.moe = malloc(c->n * sizeof *trial.moe);
	trial.orig = malloc(c->n * sizeof *trial.orig);
	trial.labelpc = malloc(trial.nlab * sizeof *trial.labelpc);
	if (!cur.ins || !cur.moe || !cur.orig || !cur.labelpc || !trial.ins ||
	    !trial.moe || !trial.orig || !trial.labelpc)
		goto out;
	memcpy(cur.ins, c->slist, c->n * sizeof *cur.ins);
	memcpy(cur.moe, c->smoe, c->n * sizeof *cur.moe);
	memcpy(cur.labelpc, c->labelpc, cur.nlab * sizeof *cur.labelpc);
	for (i = 0; i < c->n; i++)
		cur.orig[i] = i;

	for (a = 0; a + 1 < cur.n; a++) {
		unsigned keep, took = 0;

		for (b = a + 1; !took && b < cur.n && b <= a + EFO_WINDOW; b++)
		    for (keep = 0; keep < 2; keep++) {
			trial.n = cur.n;
			memcpy(trial.ins, cur.ins, cur.n * sizeof *cur.ins);
			memcpy(trial.moe, cur.moe, cur.n * sizeof *cur.moe);
			memcpy(trial.orig, cur.orig, cur.n * sizeof *cur.orig);
			memcpy(trial.labelpc, cur.labelpc,
			       cur.nlab * sizeof *cur.labelpc);
			enum efo_why w = efo_try(&trial, a, b, keep ? b : a);

			if (w != EFO_OK) {
				why[w]++;
				continue;
			}
			if (efo_schedule(&trial) != 0)
				w = EFO_SCHED;
			else if (efo_pairs_ok(&trial) != 0)
				w = EFO_PAIR;
			else if (efo_encodes(&trial) != 0)
				w = EFO_ENCODE;
			if (w != EFO_OK) {
				why[w]++;
				continue;
			}
			why[EFO_OK]++;
			memcpy(cur.ins, trial.ins, trial.n * sizeof *cur.ins);
			memcpy(cur.moe, trial.moe, trial.n * sizeof *cur.moe);
			memcpy(cur.orig, trial.orig, trial.n * sizeof *cur.orig);
			memcpy(cur.labelpc, trial.labelpc,
			       cur.nlab * sizeof *cur.labelpc);
			cur.n = trial.n;
			took = 1;
			break;
		    }
	}
	if (getenv("SGX_EFO_TRACE")) {
		struct efo_val v;
		unsigned cand = 0;

		for (a = 0; a < c->n; a++)
			cand += efo_classify(&c->slist[a], c->smoe[a], &v);
		fprintf(stderr, "sgx: efo: %zu instructions, %u fusable,",
			c->n, cand);
		for (i = 0; i < EFO_WHY_COUNT; i++)
			fprintf(stderr, " %s %u", efo_why_name[i], why[i]);
		fprintf(stderr, "\n");
	}
	if (cur.n == c->n)
		goto out;

	/* The branch fixups still name the addresses emission gave them. A
	 * branch is never one of the fused instructions, so each address is
	 * still in the stream; orig[] says where it moved to. */
	for (i = 0; i < c->nfix; i++) {
		uint32_t k;

		for (k = 0; k < cur.n; k++)
			if (cur.orig[k] == c->fix[i].at) {
				c->fix[i].at = k;
				break;
			}
		if (k == cur.n) {
			fail(c, "efo: a branch fixup lost its instruction");
			goto out;
		}
	}
	memcpy(c->slist, cur.ins, cur.n * sizeof *cur.ins);
	memcpy(c->smoe, cur.moe, cur.n * sizeof *cur.moe);
	memcpy(c->labelpc, cur.labelpc, cur.nlab * sizeof *cur.labelpc);
	c->n = cur.n;
	for (i = 0; i < c->n; i++) {
		uint64_t w;
		const char *e = NULL;

		if (usse_encode(&c->slist[i], &w, &e) != 0) {
			fail(c, "efo: %s", e ? e : "encode failed");
			break;
		}
		if (c->out && i < c->cap)
			c->out[i] = w;
		if (c->listing && i < c->lcap)
			c->listing[i] = c->slist[i];
	}
out:
	free(cur.ins); free(cur.moe); free(cur.orig); free(cur.labelpc);
	free(trial.ins); free(trial.moe); free(trial.orig); free(trial.labelpc);
}

/* --- entry points ------------------------------------------------------ */

void uir_codegen_result_fini(struct uir_codegen_result *res)
{
	if (!res)
		return;
	free(res->uni_base);
	free(res->uni_width);
	free(res->smp_slot);
	res->uni_base = NULL;
	res->uni_width = NULL;
	res->smp_slot = NULL;
}

static int codegen_once(const struct uir_shader *s,
			const struct uir_codegen_opts *opts,
			uint64_t *out, size_t out_cap,
			struct uir_codegen_result *res,
			struct usse_layout *lay,
			struct usse_insn *listing, size_t listing_cap,
			int allow_unlowered, int no_rename, int *renamed,
			char *err, size_t errn)
{
	struct cg c;
	struct uir_shader *split = NULL, *propped = NULL;
	size_t i;
	unsigned pass;
	int rc;

	/* Zeroed here rather than where it is filled: res carries allocations
	 * and the caller releases them on every path, including the failures
	 * that return before the fill. */
	if (res)
		memset(res, 0, sizeof *res);
	if (!s) {
		if (err && errn) snprintf(err, errn, "no shader");
		return -1;
	}
	memset(&c, 0, sizeof c);
	c.s = s;
	if (opts) c.opts = *opts;
	c.out = out;
	c.cap = out_cap;
	c.listing = listing;
	c.lcap = listing_cap;
	c.lay = lay;
	c.err = err;
	c.errn = errn;
	c.allow_unlowered = allow_unlowered;
	c.fragment = s->stage == UIR_STAGE_FRAGMENT;
	c.frag_out_packed = opts && opts->frag_out_packed;
	c.u8 = c.fragment && opts && opts->frag_modulate &&
	       !c.frag_out_packed && !opts->frag_out_f16;
	c.frag_out_rgba = opts && opts->frag_out_rgba;
	c.uses_kill = c.fragment && s->uses_kill;
	c.pt = c.uses_kill && opts && opts->frag_pt && opts->frag_pt_pa >= 1u &&
	       opts->frag_pt_pa + 2u < 128u;
	c.frag_tex_preiterated = opts && opts->frag_tex_preiterated;
	if (c.fragment && !getenv("SGX_SKIPINV_ALL")) {
		size_t k;

		for (k = 0; k < s->ninsns && !c.helpers; k++) {
			enum uir_op o = s->insns[k].op;

			c.helpers = o == UIR_DDX || o == UIR_DDY ||
				    (!c.frag_tex_preiterated &&
				     (o == UIR_TEX || o == UIR_TEXPROJ ||
				      o == UIR_TEXBIAS));
		}
	}
	/* Zero is a real base, not "unset": the texel registers are handed out
	 * in issue order, so a program whose every set is a sampled coordinate
	 * - no iterated colour in front of them - has its first texel in pa0.
	 * Treating zero as unset put both texels one register too high and the
	 * second landed on one nothing wrote, which reads as one: every masked
	 * composite came out with the mask fully opaque. Negative means unset. */
	c.frag_tex_pa_base = (opts && opts->frag_tex_pa_base >= 0) ?
			     opts->frag_tex_pa_base : 1;
	if (opts && opts->frag_tex_slot_set) {
		memcpy(c.frag_tex_slot, opts->frag_tex_slot,
		       sizeof c.frag_tex_slot);
		c.frag_tex_slot_set = 1;
	}
	c.vtx_uniform_pa_base = opts ? opts->vtx_uniform_pa_base : 0;
	c.vtx_no_pool = opts ? opts->vtx_no_literal_pool : 0;
	c.frag_in_bases = opts && opts->frag_in_bases;
	c.vtx_limm = opts ? opts->vtx_uniform_limm : 0;
	/* A vertex program has no literal pool, but an immediate needs no
	 * attribute register either: it is written into the instruction
	 * stream in front of the instruction that reads it. That is what the
	 * uniform path already did, and it was reachable only when the driver
	 * put its uniforms there too - so a shader with a plain constant in it
	 * was refused outright. */
	c.vtx_imm = !c.fragment && (c.vtx_limm ||
				    (opts && opts->vtx_no_literal_pool));
	c.vtx_out_slot = (opts && opts->vtx_out_slots) ? opts->vtx_out_slot :
							 NULL;
	c.vtx_out_dw = opts && opts->vtx_out_dwords ? opts->vtx_out_dw : NULL;
	c.moe_known = 1;	/* reset state is increment 1 on every slot */
	/* Off until it has been measured on the part: an internal register
	 * lost to a thread switch renders a wrong value or stalls the core,
	 * and neither reports anything. */
	c.efo = opts && opts->efo ? opts->efo > 0
				  : getenv("SGX_EFO") != NULL;
	c.eff = getenv("SGX_EFF_TRACE") != NULL;
	/* An A/B lever on one binary. Two builds compared against each other
	 * have already reported regressions this project did not have. */
	c.moe_old = getenv("SGX_MOE_OLD") != NULL;
	if (err && errn) err[0] = 0;

	c.labelpc = calloc(s->next_label + 1, sizeof *c.labelpc);
	/* Not zero: zero is instruction 0, so a branch to a label that was
	 * never emitted became a branch to the top of the program. */
	if (c.labelpc)
		memset(c.labelpc, 0xff,
		       (size_t)(s->next_label + 1) * sizeof *c.labelpc);
	if (!c.labelpc) {
		if (err && errn) snprintf(err, errn, "out of memory");
		return -1;
	}
	/* Which labels a branch actually names. One that none does is not a
	 * join - control only falls into it - so the MOE state in force there
	 * is the state the instruction before it left, and need not be
	 * reprogrammed. Every shader this front end emits ends in such a
	 * label. */
	c.label_target = calloc(s->next_label + 1, 1);
	if (!c.label_target) {
		free(c.labelpc);
		if (err && errn) snprintf(err, errn, "out of memory");
		return -1;
	}
	for (i = 0; i < s->ninsns; i++) {
		const struct uir_insn *n = &s->insns[i];

		if ((n->op == UIR_BR || n->op == UIR_BRC) &&
		    n->branch_target <= s->next_label)
			c.label_target[n->branch_target] = 1;
	}

	/* Values as numbered fuse unrelated quantities under one index; split
	 * them before liveness sees them. Splitting is an optimisation, so a
	 * shader too large to analyse simply compiles as it stands. */
	/* Off by default. Splitting is sound on straight-line code and saves
	 * real registers - the X server's glyph shader falls from thirty-two
	 * to twenty-six - but on a branchy program it produces an allocation
	 * the hardware renders wrongly: glamor's composite, which nests an
	 * early return inside two ifs, returned its zero arm unconditionally
	 * and the suite's two glamor cases went from passing to failing. The
	 * webs and the intervals need re-deriving against real control flow
	 * before this can be trusted; SGX_SPLIT turns it on meanwhile. */
	/* Copy propagation runs before anything looks at liveness, so the
	 * allocator sees the shorter form. */
	if (!getenv("SGX_NO_COPYPROP")) {
		struct uir_shader *cp = malloc(sizeof *cp);
		struct uir_insn *ci = s->ninsns ?
			malloc(s->ninsns * sizeof *ci) : NULL;

		if (cp && (ci || !s->ninsns)) {
			*cp = *s;
			if (s->ninsns)
				memcpy(ci, s->insns, s->ninsns * sizeof *ci);
			cp->insns = ci;
			cp->insns_cap = s->ninsns;
			{
				int d = usse_ir_dot_scalarise(cp);
				/* Before the copies: their removal marks a dead
				 * move with the first unused virtual */
				int h = getenv("SGX_NO_RENAME") || no_rename ?
					0 : usse_ir_rename_hazards(cp);
				int k = usse_ir_copy_prop(cp);

				if (renamed)
					*renamed = h > 0;

				if (getenv("SGX_IR_TRACE"))
					fprintf(stderr, "sgx: ir: %d dot(s) "
						"scalarised, %d copy(s) "
						"propagated\n", d, k);
			}
			propped = cp;
			s = cp;
			c.s = cp;
		} else {
			free(ci);
			free(cp);
		}
	}
	if (getenv("SGX_SPLIT") && !getenv("SGX_NO_SPLIT")) {
		split = split_ranges(s);
		if (split) {
			char *saved = c.err;
			uint32_t vsplit, vwhole;

			/* Live ranges are intervals, and two webs that never
			 * overlap in execution can still overlap as intervals -
			 * so the split form is not always the cheaper one.
			 * Allocate both and keep whichever is. The trials must
			 * not leave a diagnostic behind. */
			c.err = NULL;
			c.s = split;
			scan(&c);
			alloc_regs(&c);
			vsplit = c.failed ? NOREG : c.reg_values;
			c.failed = 0;
			free_scan(&c);

			c.s = s;
			scan(&c);
			alloc_regs(&c);
			vwhole = c.failed ? NOREG : c.reg_values;
			c.failed = 0;
			free_scan(&c);
			c.err = saved;

			if (vsplit <= vwhole) {
				s = split;
				c.s = split;
			} else {
				free(split->insns);
				free(split);
				split = NULL;
			}
		}
	}

	scan(&c);
	if (getenv("SGX_CHECK_LIVE"))
		check_live(&c);
	/* Allocate every scratch quad first, then once the code has said which
	 * of them it reaches, lay the registers out again for that many. The
	 * fixed four cost twenty registers of a thirty-one register file and
	 * put glamor's composite shader out of reach of the hardware. */
	c.scratch_regs = SCRATCH_QUADS * QUAD;
	for (pass = 0; pass < 3 && !c.failed; pass++) {
		if (pass)
			reset_emit(&c);
		c.relax_budget = (pass == 0);
		alloc_regs(&c);
		emit_pt_preamble(&c);
		emit_kill_init(&c);
		emit_in_unpack(&c);
		for (i = 0; i < s->ninsns && !c.failed; i++)
			lower_insn(&c, &s->insns[i], i);
		emit_pt_phase1(&c);
		c.relax_budget = 0;
		if (c.failed)
			break;
		if (c.scratch_used < c.scratch_regs)
			c.scratch_regs = c.scratch_used;
		else if (pass)
			break;	/* held to the real count, nothing left to trim */
	}

	efo_pass(&c);
	if (!c.failed)
		branch_islands(&c);

	/* Branch offsets are relative to the following instruction; the base is
	 * an assumption, see README "what is not verified". */
	for (i = 0; i < c.nfix && !c.failed; i++) {
		struct usse_insn b;
		uint64_t w;
		const char *e = NULL;
		long off;

		if (!c.fix[i].direct && (c.fix[i].target > s->next_label ||
		    c.labelpc[c.fix[i].target] == 0xffffffffu)) {
			fail(&c, "branch to undefined label %u",
			     c.fix[i].target);
			break;
		}
		/* The target is the branch's own address plus the offset, not
		 * one past it. Read off the SGX540 microkernel: over its
		 * sixteen relative branches, pc + off lands on a block head
		 * eleven times against two for pc + off + 1, and the clearest
		 * case has pc + off + 1 landing on an instruction that depends
		 * on the one the branch would have skipped. */
		off = (long)fix_dest(&c, i) - (long)c.fix[i].at;
		memset(&b, 0, sizeof b);
		b.op = USSE_BR;
		b.skipinv = 1;
		b.pred = c.fix[i].pred;
		b.offset = (int32_t)off;
		if (usse_encode(&b, &w, &e) != 0) {
			fail(&c, "branch: %s", e ? e : "encode failed");
			break;
		}
		if (out && c.fix[i].at < out_cap)
			out[c.fix[i].at] = w;
		if (listing && c.fix[i].at < listing_cap)
			listing[c.fix[i].at] = b;
	}

	/* A program the USSE would run off the end of is not a program. The
	 * driver checks this too, but every other consumer got a listing that
	 * looked like a success and locked the core when it ran. */
	if (!c.failed && (!c.n || !c.last_end)) {
		fail(&c, c.n ? "last instruction lacks .end; it would run on"
			     : "empty program");
	}

	if (res) {
		memset(res, 0, sizeof *res);
		res->ntemps = c.ntemps;
		res->src1_reg = c.fragout1;
		res->has_src1 = c.has_fragout1 ? 1u : 0u;
		res->nprimattr = c.npa;
		/* Everything the driver must place in the sa bank: uniforms,
		 * the per-sampler state blocks, then the literal pool. */
		res->nsecattr = c.nsa;
		/* Reported here and not in alloc_regs(): the layout is only
		 * final at this point, and printing it earlier gave a
		 * pool_base of zero for every program. pool_scalar says how
		 * many literals are one component, which is what packing the
		 * pool would return. */
		if (getenv("SGX_REG_BREAKDOWN")) {
			uint32_t i, scal = 0;

			for (i = 0; i < c.npool; i++)
				scal += c.pool_scalar[i] ? 1u : 0u;
			fprintf(stderr, "sgx: sa: uniforms to %u, samplers %u, "
				"pool %u (%u scalar) from %u, %u register(s) "
				"of %u\n", c.uni_regs, c.nsamp, c.npool,
				scal, c.pool_base, res->nsecattr,
				(unsigned)UIR_SA_BANK);
			for (i = 0; i < c.npool; i++) {
				unsigned m = c.pool_used[i], b, rch = 0;

				for (b = 0; b < 4; b++)
					if (m & (1u << b))
						rch = b + 1;
				fprintf(stderr, "sgx: sa:   pool %u used %x "
					"reach %u at %u\n", i, m, rch,
					c.pool[i].sa_base);
			}
		}
		res->ninsns = (uint32_t)c.n;
		{
			uint32_t j, kept = 0;

			for (j = 0; j < c.npool; j++)
				if (!c.pool_spill[j])
					res->pool[kept++] = c.pool[j];
			res->npool = kept;
		}
		res->pool_base = c.pool_base;
		res->smp_base = c.smp_base;
		res->nsamp = c.nsamp;
		res->nsmp_slots = smp_slots_total(&c);
		res->smp_slot = c.nsamp ? calloc(c.nsamp, 1) : NULL;
		if (c.nsamp && !res->smp_slot)
			fail(&c, "out of memory");
		for (i = 0; i < c.nsamp && res->smp_slot; i++)
			res->smp_slot[i] = (unsigned char)smp_slot_of(&c, i);
		res->nuniform = c.nuni;
		res->uni_base = c.nuni ? calloc(c.nuni, 1) : NULL;
		res->uni_width = c.nuni ? calloc(c.nuni, 1) : NULL;
		if (c.nuni && (!res->uni_base || !res->uni_width)) {
			fail(&c, "out of memory");
		} else {
			for (i = 0; i < c.nuni; i++) {
				res->uni_base[i] = c.uni_base[i];
				res->uni_width[i] = c.uni_reach[i] ?
						    c.uni_reach[i] :
						    (uint8_t)QUAD;
			}
		}
		res->pool_dwords = QUAD * c.npool;
		if (c.pt) {
			if (c.pool_spill[c.pt_poolidx]) {
				fail(&c, "the feedback words were spilled");
			} else {
				res->pt_phase1 = c.pt_phase1;
				res->pt_pool_dw = c.pt_sa - c.pool_base;
			}
		}
		memcpy(res->limm, c.limm, c.nlimm * sizeof c.limm[0]);
		res->nlimm = c.nlimm;
		res->uses_kill = (uint32_t)c.uses_kill;
		res->coord_f16 = c.coord_f16;
		res->end_fold = c.end_folded;
		res->end_fold_word = c.end_fold_word;
		res->end_fold_reg = c.fragout;
	}
	if (lay) {
		for (i = 0; i < c.npool; i++) {
			memcpy(lay->pool[i].v, c.pool[i].v, sizeof lay->pool[i].v);
			lay->pool[i].sa_base = c.pool[i].sa_base;
		}
		lay->npool = c.npool;
		lay->pool_base = c.pool_base;
	}
	rc = c.failed ? -1 : (int)c.n;

	free(c.uni_reach);
	free(c.uni_umask);
	free(c.uni_base);
	free(c.vbase);
	free(c.vfirst);
	free(c.vlast);
	free(c.vwidth);
	free(c.vused);
	free(c.scratch_at);
	free(c.scratch_need);
	free(c.scratch_w);
	free(c.vorder);
	if (split) {
		free(split->insns);
		free(split);
	}
	if (propped) {
		free(propped->insns);
		free(propped);
	}
	free(c.labelpc);
	free(c.label_target);
	free(c.fix);
	free(c.slist);
	free(c.smoe);
	return rc;
}

/* Renaming a hazard's result gives it a register of its own, which a loop
 * holding both names live can no longer afford: the nested-loop indexing
 * program ran four past the 96. It is an optimisation, so such a program
 * is compiled again without it. */
int usse_codegen_ex(const struct uir_shader *s,
		    const struct uir_codegen_opts *opts,
		    uint64_t *out, size_t out_cap,
		    struct uir_codegen_result *res,
		    struct usse_layout *lay,
		    struct usse_insn *listing, size_t listing_cap,
		    int allow_unlowered,
		    char *err, size_t errn)
{
	int renamed = 0;
	int rc = codegen_once(s, opts, out, out_cap, res, lay, listing,
			      listing_cap, allow_unlowered, 0, &renamed,
			      err, errn);

	if (rc && renamed) {
		uir_codegen_result_fini(res);
		if (err && errn)
			err[0] = 0;
		rc = codegen_once(s, opts, out, out_cap, res, lay, listing,
				  listing_cap, allow_unlowered, 1, NULL,
				  err, errn);
	}
	return rc;
}

int uir_codegen(const struct uir_shader *s, const struct uir_codegen_opts *opts,
		uint64_t *out, size_t out_cap, struct uir_codegen_result *res,
		char *err, size_t errn)
{
	struct usse_layout lay;
	int rc;

	memset(&lay, 0, sizeof lay);
	rc = usse_codegen_ex(s, opts, out, out_cap, res, &lay, NULL, 0, 0, err, errn);
	usse_layout_free(&lay);
	return rc;
}

void usse_layout_free(struct usse_layout *lay)
{
	if (!lay)
		return;
	free(lay->map);
	lay->map = NULL;
	lay->nmap = lay->map_cap = 0;
}
