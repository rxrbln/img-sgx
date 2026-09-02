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
	uint32_t npool, pool_base;	/* literal pool, sa bank            */
	uint32_t nkept;			/* pool entries the bank holds      */
	int imm_temp;		/* a literal the bank cannot hold goes to a temp */
	uint32_t scratch;		/* base of the scratch registers   */
	uint32_t scratch_regs;		/* how many are allocated          */
	uint32_t scratch_used;		/* most any one instruction took   */
	uint8_t scratch_off[SCRATCH_QUADS];	/* logical quad -> offset    */
	unsigned scratch_nreg;		/* registers handed out, this insn */
	uint32_t fragout;		/* stand-in for the fragment output */
	uint32_t killreg;		/* discard condition, kept until EMIT */
	int uses_kill, killed;

	uint16_t moe[4];
	int moe_known;

	uint32_t *labelpc;
	uint32_t reg_values;	/* registers the values themselves took */
	uint8_t last_end;
	struct { uint32_t at, target; uint8_t pred; } *fix;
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

/* The instructions the part will not take two of in one pair. The full list
 * also names LAPC, moves to and from the link register, PCOEFF and
 * LOCK/RELEASE; this backend emits none of those, so a branch is all that can
 * reach the rule here. */
static int pair_ctrl(unsigned op)
{
	return op == USSE_BR || op == USSE_BA;
}

static void emit(struct cg *c, struct usse_insn *in)
{
	const char *e = NULL;
	unsigned slots, i, span;
	uint64_t w;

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
		in->skipinv = 1;
	/* Whether the program as emitted so far terminates. */
	c->last_end = in->end;

	slots = usse_op_srcs(in->op);
	if (in->repeat)
		span = in->repeat;
	else	/* mask mode stops after the highest enabled iteration */
		span = in->mask & 8 ? 4 : (in->mask & 4 ? 3 :
			(in->mask & 2 ? 2 : (in->mask & 1 ? 1 : 0)));
	/* An instruction with neither a repeat nor a mask still names its
	 * registers once. LIMM carries neither, so every literal a vertex
	 * program loads was counted as touching no register at all - the
	 * quad was reported only as far as whatever read it back happened to
	 * reach, up to three registers short. */
	if (!span && usse_op_has_dst(in->op))
		span = 1;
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
	if (c->listing && c->n < c->lcap)
		c->listing[c->n] = *in;
	if (c->out && c->n < c->cap)
		c->out[c->n] = w;
	else if (c->out && c->n >= c->cap) {
		fail(c, "output buffer holds %zu instructions, need more", c->cap);
		return;
	}
	c->last_op = (uint8_t)in->op;
	c->n++;
}

/* Reconcile the MOE to what the next instruction needs. */
static void set_moe(struct cg *c, const uint16_t want[4])
{
	struct usse_insn in;
	unsigned i;

	if (c->moe_known && !memcmp(c->moe, want, 4 * sizeof want[0]))
		return;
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
	emit(c, &in);
	memcpy(c->moe, want, 4 * sizeof want[0]);
	c->moe_known = 1;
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
static void emit_vec(struct cg *c, unsigned uop, const struct opnd *d,
		     unsigned mask, const struct opnd s[3], unsigned slots,
		     const struct usse_insn *proto)
{
	struct usse_insn in = *proto;
	uint16_t want[4] = { MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1 };
	unsigned i, identity = 1;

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
		set_moe(c, want);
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

		for (i = 0; i < 3; i++) {
			if (!((slots >> i) & 1))
				continue;
			if (s[i].bank != d->bank || s[i].swz == UIR_SWZ_XYZW)
				continue;
			if (s[i].base < d->base + w && d->base < s[i].base + QUAD)
				hazard = 1;
		}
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

	for (i = 0; i < 3; i++)
		if (((slots >> i) & 1) && s[i].swz != UIR_SWZ_XYZW)
			identity = 0;
	if (!identity)
		for (i = 0; i < 3; i++)
			if ((slots >> i) & 1)
				want[i + 1] = MOE_SWZ(s[i].swz);

	if (mask == 0xF) {
		in.repeat = 4;
		in.mask = 0;
	} else {
		in.repeat = 0;
		in.mask = (uint8_t)mask;
	}
	in.dst.bank = d->bank;
	in.dst.num = (uint8_t)d->base;
	for (i = 0; i < 3; i++) {
		if (!((slots >> i) & 1))
			continue;
		in.src[i].bank = s[i].bank;
		in.src[i].num = (uint8_t)s[i].base;
		in.src[i].neg = s[i].neg;
		in.src[i].abs = s[i].abs;
	}
	set_moe(c, want);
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

	if (on < 0)
		on = getenv("SGX_HWCONST") != NULL;
	return on;
}

static int hw_const_scalar(float f, unsigned *num)
{
	unsigned k;

	for (k = 0; k < sizeof hw_const / sizeof hw_const[0]; k++)
		if (hw_const[k].v == f) {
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
	float e[4];
	int one = 1, zero = 1, same = 1;
	unsigned k;

	/* The swizzle picks the channel, abs applies to it and the negate
	 * comes last - so work out what each channel of this read is actually
	 * worth and look *that* up. Folding the value and dropping the
	 * modifiers reads -1.0 as +1.0, which is how varyuni turned black. */
	for (k = 0; k < 4; k++) {
		float f = r->imm[chan(r->swizzle, k)];

		if (r->absolute)
			f = f < 0.0f ? -f : f;
		if (r->negate)
			f = -f;
		e[k] = f;
		if (f != 1.0f)
			one = 0;
		if (f != 0.0f)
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
static uint32_t pool_add_c(struct cg *c, const float v[4], unsigned *comp)
{
	struct uir_literal *e;
	uint32_t i, k;
	int scalar = v[0] == v[1] && v[1] == v[2] && v[2] == v[3];

	*comp = 4;
	for (i = 0; i < c->npool; i++)
		if (!memcmp(c->pool[i].v, v, 4 * sizeof(float)))
			return i;
	if (scalar)
		for (i = 0; i < c->npool; i++) {
			if (!c->pool_scalar[i])
				continue;
			for (k = 0; k < 4; k++)
				if (c->pool_used[i] & (1u << k)) {
					if (c->pool[i].v[k] == v[0]) {
						*comp = k;
						return i;
					}
				} else {
					c->pool[i].v[k] = v[0];
					memcpy(&c->pool[i].bits[k],
					       &c->pool[i].v[k],
					       sizeof c->pool[i].bits[k]);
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
	memcpy(e->v, v, 4 * sizeof(float));
	for (k = 0; k < 4; k++)
		memcpy(&e->bits[k], &e->v[k], sizeof e->bits[k]);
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
			o.base = (uint8_t)c->fragout;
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
			o.base = (uint8_t)c->pool[pool_add_c(c, r->imm,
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
					c->pool_reads[pool_add_c(c, r->imm,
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
	uint32_t budget = c->relax_budget ? DEFAULT_TEMPS :
			  c->opts.max_temps ? (uint32_t)c->opts.max_temps :
					      DEFAULT_TEMPS;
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
	/* A quad per packed input, unpacked into at entry. */
	for (i = 0; i < 16; i++)
		c->in_unpack[i] = NOREG;
	if (c->fragment && c->opts.frag_in_packed)
		for (i = 0; i < c->nin && i < 16; i++)
			if (c->opts.frag_in_packed & (1u << i)) {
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

	if (!c->fragment || !c->opts.frag_in_packed)
		return;
	for (i = 0; i < c->nin && i < 16; i++) {
		uint8_t src;

		if (c->in_unpack[i] == NOREG)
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
	set_moe(c, want);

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

	/* t = a - b */
	s[0] = legal_src0(c, a, 1, n->writemask);
	s[1] = konst(USSE_C_ONE, 0);
	s[2] = b;
	s[2].neg = !s[2].neg;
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
			if (!c->pool_spill[pool_add_c(c, n->src[s].imm,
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
static void emit_frag_tail(struct cg *c)
{
	struct usse_insn proto;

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
	c->nfix++;
	return 0;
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
			     unsigned cls, unsigned nchunk)
{
	static const uint16_t reset[4] = {
		MOE_INC1, MOE_INC1, MOE_INC1, MOE_INC1
	};
	unsigned chans = tex_class_chans(cls) * nchunk, k, op, scale = 1;

	if (chans > QUAD)
		chans = QUAD;
	set_moe(c, reset);
	switch (cls) {
	case UIR_TEXCLASS_U8888:
		/* Back to front: the texel sits in the first register of the
		 * quad it unpacks into, so writing that one first would
		 * destroy the source the other three still read. */
		for (k = QUAD; k-- > 0; )
			emit_unpack(c, USSE_UNPCKF32U8, (uint8_t)(d.base + k),
				    raw.bank, raw.base, u8888_byte[k], 1);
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

	switch (n->op) {
	case UIR_NOP:
	case UIR_RET:
		return;

	case UIR_LABEL:
		if (n->label_id < c->s->next_label)
			c->labelpc[n->label_id] = (uint32_t)c->n;
		c->moe_known = 0;	/* a join point: state is not known here */
		return;

	case UIR_MOV:
		d = resolve(c, &n->dst);
		s[1] = resolve(c, &n->src[0]);
		emit_vec(c, USSE_MOV, &d, mask, s, 0x2, &proto);
		break;

	case UIR_ADD:
	case UIR_SUB:
		d = resolve(c, &n->dst);
		s[0] = legal_src0(c, resolve(c, &n->src[0]), 0, mask);
		s[1] = konst(USSE_C_ONE, 0);
		s[2] = resolve(c, &n->src[1]);
		if (n->op == UIR_SUB)
			s[2].neg = !s[2].neg;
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
			set_moe(c, want);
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
						n->src[1].index);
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
				set_moe(c, reset);
				for (k = 0; k < QUAD; k++)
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
			set_moe(c, reset);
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
				if (smp_desc_reg(c, unit, k, &proto.src[1].num))
					return;
				emit(c, &proto);
				emit_wdf(c, 0);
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
			unsigned nc = n->tex_dim == 3 ? 3u : 2u;

			coord = flatten_w(c, coord, 3, (1u << nc) - 1u, nc);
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

			set_moe(c, want);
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
				if (smp_desc_reg(c, unit, k, &proto.src[1].num))
					return;
				/* No .syncs. SyncStart on a sample forces a
				 * deschedule the task never resumes from: the
				 * read never completes, the wait on it never
				 * returns, and the render stalls with no fault
				 * to explain it. The vendor's own output
				 * carries neither .syncs nor .skipinv on a
				 * sample. */
				emit(c, &proto);
				/* The sample is a dependent read: without
				 * waiting on it the program reads the texel
				 * register before the texture unit has written
				 * it. The vendor emits one of these after
				 * every sample. */
				emit_wdf(c, proto.smp_drc);
			}
		}

smp_unpack:
		/* What lands is one register per chunk holding the texel in
		 * the surface's own form, not four floats. A program that
		 * computes with it needs the channels as floats. */
		if (!c->frag_out_packed && d.bank == USSE_TEMP)
			smp_unpack_class(c, d, raw, cls, nchunk);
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
		proto.test_chan = 0;
		proto.test_pdst = 0;		/* p0 */
		/* The vector write is suppressed, so the destination is only
		 * a placeholder the encoding still needs. */
		emit_vec(c, USSE_TEST, &bd, 0x1, s, 0x6, &proto);
		if (branch_fixup(c, n->branch_target, 1))
			return;
		memset(&proto, 0, sizeof proto);
		proto.op = USSE_BR;
		proto.skipinv = 1;
		proto.pred = 1;			/* p0 */
		emit(c, &proto);
		c->moe_known = 0;
		break;
	}

	case UIR_BR:
		if (branch_fixup(c, n->branch_target, 0))
			return;
		memset(&proto, 0, sizeof proto);
		proto.op = USSE_BR;
		emit(c, &proto);
		c->moe_known = 0;
		break;

	case UIR_EMIT:
		if (c->fragment && c->frag_out_packed) {
			emit_frag_tail(c);
		} else if (c->fragment) {
			struct pkstep { unsigned bm, s1, s2; };
			static const struct pkstep pk_rgb[2] = {
				{ 0x6, 1, 0 }, { 0x9, 2, 3 }
			};
			static const struct pkstep pk_bgr[2] = {
				{ 0x6, 1, 2 }, { 0x9, 0, 3 }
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
			set_moe(c, reset);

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
				set_moe(c, reset);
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

	c->n = 0;
	c->last_op = 0;
	c->pairfix = 0;
	c->nfix = 0;
	/* The pool is not cleared: scan() built it from the shader, and it is
	 * the same for every emit pass. Rebuilding it here would drop the
	 * spill marks alloc_regs() made against these very indices. */
	c->nlimm = 0;
	c->ntemps = 0;
	c->npa = 0;
	c->nsa = 0;
	c->killed = 0;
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

int usse_codegen_ex(const struct uir_shader *s,
		    const struct uir_codegen_opts *opts,
		    uint64_t *out, size_t out_cap,
		    struct uir_codegen_result *res,
		    struct usse_layout *lay,
		    struct usse_insn *listing, size_t listing_cap,
		    int allow_unlowered,
		    char *err, size_t errn)
{
	struct cg c;
	struct uir_shader *split = NULL;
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
	c.frag_out_rgba = opts && opts->frag_out_rgba;
	c.uses_kill = c.fragment && s->uses_kill;
	c.frag_tex_preiterated = opts && opts->frag_tex_preiterated;
	/* Zero is a real base, not "unset": the texel registers are handed out
	 * in issue order, so a program whose every set is a sampled coordinate
	 * - no iterated colour in front of them - has its first texel in pa0.
	 * Treating zero as unset put both texels one register too high and the
	 * second landed on one nothing wrote, which reads as one: every masked
	 * composite came out with the mask fully opaque. Negative means unset. */
	c.frag_tex_pa_base = (opts && opts->frag_tex_pa_base >= 0) ?
			     opts->frag_tex_pa_base : 1;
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
		emit_kill_init(&c);
		emit_in_unpack(&c);
		for (i = 0; i < s->ninsns && !c.failed; i++)
			lower_insn(&c, &s->insns[i], i);
		c.relax_budget = 0;
		if (c.failed)
			break;
		if (c.scratch_used < c.scratch_regs)
			c.scratch_regs = c.scratch_used;
		else if (pass)
			break;	/* held to the real count, nothing left to trim */
	}

	/* Branch offsets are relative to the following instruction; the base is
	 * an assumption, see README "what is not verified". */
	for (i = 0; i < c.nfix && !c.failed; i++) {
		struct usse_insn b;
		uint64_t w;
		const char *e = NULL;
		long off;

		if (c.fix[i].target > s->next_label ||
		    c.labelpc[c.fix[i].target] == 0xffffffffu) {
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
		off = (long)c.labelpc[c.fix[i].target] - (long)c.fix[i].at;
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
		memcpy(res->limm, c.limm, c.nlimm * sizeof c.limm[0]);
		res->nlimm = c.nlimm;
		res->uses_kill = (uint32_t)c.uses_kill;
		res->coord_f16 = c.coord_f16;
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
	free(c.labelpc);
	free(c.fix);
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
