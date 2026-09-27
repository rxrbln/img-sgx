/*
 * Whether a fragment program's discard can fire under the constants bound.
 *
 * A program that can discard is punch-through, and the part cannot remove a
 * hidden punch-through pixel before shading it. ioquake3's opengl2 renderer
 * puts a discard behind a uniform in every surface's program and sets that
 * uniform to "no alpha test" for nearly all of them, so every surface paid
 * for every pixel it covered. Evaluating the program with its constants known
 * and its inputs and texels unknown says when no kill is reachable; the draw
 * then runs a variant without the kills as an opaque object.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "sgx_killspec.h"

/* TGSI opcodes, Mesa's numbering */
enum {
	K_MOV = 1, K_MUL = 7, K_ADD = 8, K_MIN = 12, K_MAX = 13, K_SLT = 14,
	K_SGE = 15, K_MAD = 16, K_KILL = 39, K_SEQ = 45, K_SGT = 47,
	K_SLE = 49, K_SNE = 50, K_CMP = 66, K_BRK = 73, K_IF = 74, K_UIF = 75,
	K_ELSE = 77, K_ENDIF = 78, K_NOT = 85, K_AND = 89, K_OR = 90,
	K_XOR = 92, K_CONT = 96, K_BGNLOOP = 99, K_ENDLOOP = 101,
	K_FSEQ = 108, K_FSGE = 109, K_FSLT = 110, K_FSNE = 111,
	K_KILL_IF = 116, K_END = 117, K_USEQ = 136, K_USNE = 140,
	K_UCMP = 158
};

struct kval {
	uint32_t v[4];
	uint8_t known;		/* bit per channel */
};

struct keval {
	const struct tgsi_insn *in;
	unsigned n;
	const uint32_t *k;
	unsigned nk;
	unsigned ntemp;
};

static float fbits(uint32_t u)
{
	float f;

	memcpy(&f, &u, sizeof f);
	return f;
}

static uint32_t bitsf(float f)
{
	uint32_t u;

	memcpy(&u, &f, sizeof u);
	return u;
}

/* A source as the instruction reads it, per destination channel */
static void kread(const struct keval *e, const struct kval *t,
		  const struct tgsi_src *s, struct kval *o)
{
	unsigned c;

	o->known = 0;
	for (c = 0; c < 4; c++) {
		unsigned ch = (s->swizzle >> (2 * c)) & 3u;
		uint32_t v = 0;
		int known = 0;

		switch (s->file) {
		case TGSI_F_IMMEDIATE:
			memcpy(&v, &s->imm[ch], sizeof v);
			known = 1;
			break;
		case TGSI_F_CONSTANT:
			if (4u * s->index + ch < e->nk) {
				v = e->k[4u * s->index + ch];
				known = 1;
			}
			break;
		case TGSI_F_TEMPORARY:
			if (s->index < e->ntemp &&
			    (t[s->index].known & (1u << ch))) {
				v = t[s->index].v[ch];
				known = 1;
			}
			break;
		default:
			break;
		}
		if (s->absolute)
			v &= 0x7fffffffu;
		if (s->negate)
			v ^= 0x80000000u;
		o->v[c] = v;
		if (known)
			o->known |= (uint8_t)(1u << c);
	}
}

static int fzero(uint32_t v)
{
	return (v & 0x7fffffffu) == 0;
}

/* One channel of an ALU result; returns 0 when it is not known */
static int kalu(unsigned op, const struct kval *a, const struct kval *b,
		const struct kval *c, unsigned ch, uint32_t *r)
{
	int ka = (a->known >> ch) & 1, kb = (b->known >> ch) & 1;
	int kc = (c->known >> ch) & 1;
	uint32_t x = a->v[ch], y = b->v[ch], z = c->v[ch];
	float fx = fbits(x), fy = fbits(y), fz = fbits(z);

	switch (op) {
	case K_MOV:
		*r = x;
		return ka;
	case K_MUL:
		/* nothing times zero is anything but zero here */
		if ((ka && fzero(x)) || (kb && fzero(y))) {
			*r = 0;
			return 1;
		}
		*r = bitsf(fx * fy);
		return ka && kb;
	case K_MAD:
		if (((ka && fzero(x)) || (kb && fzero(y))) && kc) {
			*r = z;
			return 1;
		}
		*r = bitsf(fx * fy + fz);
		return ka && kb && kc;
	case K_ADD: *r = bitsf(fx + fy); return ka && kb;
	case K_MIN: *r = bitsf(fx < fy ? fx : fy); return ka && kb;
	case K_MAX: *r = bitsf(fx > fy ? fx : fy); return ka && kb;
	case K_SLT: *r = bitsf(fx < fy ? 1.0f : 0.0f); return ka && kb;
	case K_SGE: *r = bitsf(fx >= fy ? 1.0f : 0.0f); return ka && kb;
	case K_SEQ: *r = bitsf(fx == fy ? 1.0f : 0.0f); return ka && kb;
	case K_SNE: *r = bitsf(fx != fy ? 1.0f : 0.0f); return ka && kb;
	case K_SGT: *r = bitsf(fx > fy ? 1.0f : 0.0f); return ka && kb;
	case K_SLE: *r = bitsf(fx <= fy ? 1.0f : 0.0f); return ka && kb;
	case K_FSLT: *r = fx < fy ? ~0u : 0u; return ka && kb;
	case K_FSGE: *r = fx >= fy ? ~0u : 0u; return ka && kb;
	case K_FSEQ: *r = fx == fy ? ~0u : 0u; return ka && kb;
	case K_FSNE: *r = fx != fy ? ~0u : 0u; return ka && kb;
	case K_USEQ: *r = x == y ? ~0u : 0u; return ka && kb;
	case K_USNE: *r = x != y ? ~0u : 0u; return ka && kb;
	case K_NOT: *r = ~x; return ka;
	case K_AND:
		if ((ka && !x) || (kb && !y)) {
			*r = 0;
			return 1;
		}
		*r = x & y;
		return ka && kb;
	case K_OR:
		if ((ka && x == ~0u) || (kb && y == ~0u)) {
			*r = ~0u;
			return 1;
		}
		*r = x | y;
		return ka && kb;
	case K_XOR: *r = x ^ y; return ka && kb;
	case K_CMP:
		if (ka) {
			*r = fx < 0.0f ? y : z;
			return fx < 0.0f ? kb : kc;
		}
		*r = y;
		return kb && kc && y == z;
	case K_UCMP:
		if (ka) {
			*r = x ? y : z;
			return x ? kb : kc;
		}
		*r = y;
		return kb && kc && y == z;
	default:
		return 0;
	}
}

/* The index of the instruction closing the block opened at i: its ELSE
 * (else_at) and its ENDIF or ENDLOOP */
static unsigned kclose(const struct keval *e, unsigned i, unsigned *else_at)
{
	unsigned depth = 0, j;

	*else_at = 0;
	for (j = i + 1; j < e->n; j++) {
		unsigned op = e->in[j].opcode;

		if (op == K_IF || op == K_UIF || op == K_BGNLOOP)
			depth++;
		else if (op == K_ENDIF || op == K_ENDLOOP) {
			if (!depth)
				return j;
			depth--;
		} else if (op == K_ELSE && !depth)
			*else_at = j;
	}
	return e->n;
}

static void kmerge(struct kval *t, const struct kval *o, unsigned n)
{
	unsigned i, c;

	for (i = 0; i < n; i++)
		for (c = 0; c < 4; c++)
			if (!((o[i].known >> c) & 1) ||
			    t[i].v[c] != o[i].v[c])
				t[i].known &= (uint8_t)~(1u << c);
}

/* Evaluate [from, to); 1 when a kill can fire, -1 when out of memory */
static int keval_range(const struct keval *e, struct kval *t, unsigned from,
		       unsigned to)
{
	unsigned i = from, j, c;

	while (i < to) {
		const struct tgsi_insn *in = &e->in[i];
		struct kval a, b, cc;

		switch (in->opcode) {
		case K_END:
			return 0;
		case K_KILL:
			return 1;
		case K_KILL_IF:
			kread(e, t, &in->src[0], &a);
			for (c = 0; c < 4; c++)
				if (!((a.known >> c) & 1) || fbits(a.v[c]) < 0.0f)
					return 1;
			i++;
			continue;
		case K_IF: case K_UIF: {
			unsigned el, end = kclose(e, i, &el), stop;
			int cond = -1, r;

			kread(e, t, &in->src[0], &a);
			if (a.known & 1)
				cond = in->opcode == K_UIF ? a.v[0] != 0 :
				       fbits(a.v[0]) != 0.0f;
			stop = el ? el : end;
			if (cond == 1)
				r = keval_range(e, t, i + 1, stop);
			else if (cond == 0)
				r = el ? keval_range(e, t, el + 1, end) : 0;
			else {
				struct kval *o = malloc(e->ntemp * sizeof *o);

				if (!o)
					return -1;
				memcpy(o, t, e->ntemp * sizeof *o);
				r = keval_range(e, t, i + 1, stop);
				if (!r && el)
					r = keval_range(e, o, el + 1, end);
				kmerge(t, o, e->ntemp);
				free(o);
			}
			if (r)
				return r;
			i = end + 1;
			continue;
		}
		case K_BGNLOOP: {
			unsigned el, end = kclose(e, i, &el);

			/* A loop is not iterated: a kill in it may fire, and
			 * whatever it writes is unknown after it */
			for (j = i + 1; j < end; j++) {
				if (e->in[j].opcode == K_KILL ||
				    e->in[j].opcode == K_KILL_IF)
					return 1;
				if (e->in[j].dst.file == TGSI_F_TEMPORARY &&
				    e->in[j].dst.index < e->ntemp)
					t[e->in[j].dst.index].known &=
						(uint8_t)~e->in[j].dst.writemask;
			}
			i = end + 1;
			continue;
		}
		default:
			break;
		}
		if (in->dst.file == TGSI_F_TEMPORARY && in->dst.index < e->ntemp) {
			struct kval *d = &t[in->dst.index];
			unsigned wm = in->dst.writemask ? in->dst.writemask : 0xfu;

			memset(&b, 0, sizeof b);
			memset(&cc, 0, sizeof cc);
			kread(e, t, &in->src[0], &a);
			if (in->nsrc > 1)
				kread(e, t, &in->src[1], &b);
			if (in->nsrc > 2)
				kread(e, t, &in->src[2], &cc);
			for (c = 0; c < 4; c++) {
				uint32_t r;

				if (!((wm >> c) & 1))
					continue;
				if (!in->saturate && kalu(in->opcode, &a, &b, &cc,
							  c, &r)) {
					d->v[c] = r;
					d->known |= (uint8_t)(1u << c);
				} else {
					d->known &= (uint8_t)~(1u << c);
				}
			}
		}
		i++;
	}
	return 0;
}

int sgx_kill_possible(const struct tgsi_insn *in, unsigned n,
		      const uint32_t *k, unsigned nk)
{
	struct keval e = { in, n, k, nk, 0 };
	struct kval *t;
	unsigned i, s;
	int r;

	for (i = 0; i < n; i++) {
		if (in[i].dst.file == TGSI_F_TEMPORARY &&
		    in[i].dst.index + 1u > e.ntemp)
			e.ntemp = in[i].dst.index + 1u;
		for (s = 0; s < in[i].nsrc; s++)
			if (in[i].src[s].file == TGSI_F_TEMPORARY &&
			    in[i].src[s].index + 1u > e.ntemp)
				e.ntemp = in[i].src[s].index + 1u;
	}
	t = calloc(e.ntemp ? e.ntemp : 1u, sizeof *t);
	if (!t)
		return 1;
	r = keval_range(&e, t, 0, n);
	free(t);
	return r != 0;
}

unsigned sgx_strip_kills(const struct tgsi_insn *in, unsigned n,
			 struct tgsi_insn *out)
{
	unsigned i, m = 0;

	for (i = 0; i < n; i++)
		if (in[i].opcode != K_KILL && in[i].opcode != K_KILL_IF)
			out[m++] = in[i];
	return m;
}

/* The branches the constants decide. The same walk, with each known value
 * carrying the constant dwords it came from (dw words a channel), and the
 * program re-emitted with every decided IF reduced to the arm taken. */
struct bspec {
	struct keval e;
	unsigned dw;
	uint32_t *key;
	struct tgsi_insn *out;
	unsigned m, decided;
};

static void bdep_or(uint32_t *d, const uint32_t *s, unsigned dw)
{
	unsigned w;

	for (w = 0; w < dw; w++)
		d[w] |= s[w];
}

/* kread, and per destination channel the constants the value came from */
static void bread(const struct bspec *b, const struct kval *t,
		  const uint32_t *tdep, const struct tgsi_src *s,
		  struct kval *o, uint32_t *odep)
{
	unsigned c, dw = b->dw;

	kread(&b->e, t, s, o);
	memset(odep, 0, 4 * dw * sizeof *odep);
	for (c = 0; c < 4; c++) {
		unsigned ch = (s->swizzle >> (2 * c)) & 3u;

		if (s->file == TGSI_F_CONSTANT &&
		    4u * s->index + ch < b->e.nk) {
			unsigned bit = 4u * s->index + ch;

			odep[c * dw + bit / 32] |= 1u << (bit % 32);
		} else if (s->file == TGSI_F_TEMPORARY &&
			   s->index < b->e.ntemp) {
			memcpy(odep + c * dw,
			       tdep + (s->index * 4u + ch) * dw,
			       dw * sizeof *odep);
		}
	}
}

static void bmerge(struct kval *t, uint32_t *tdep, const struct kval *o,
		   const uint32_t *odep, unsigned ntemp, unsigned dw)
{
	unsigned i, c;

	kmerge(t, o, ntemp);
	for (i = 0; i < ntemp; i++)
		for (c = 0; c < 4; c++)
			if ((t[i].known >> c) & 1)
				bdep_or(tdep + (i * 4u + c) * dw,
					odep + (i * 4u + c) * dw, dw);
}

static int bspec_range(struct bspec *b, struct kval *t, uint32_t *tdep,
		       unsigned from, unsigned to)
{
	const struct keval *e = &b->e;
	unsigned i = from, j, c, dw = b->dw;
	uint32_t *sd = malloc(3 * 4 * dw * sizeof *sd);

	if (!sd)
		return -1;
	while (i < to) {
		const struct tgsi_insn *in = &e->in[i];
		struct kval a, bb, cc;

		switch (in->opcode) {
		case K_IF: case K_UIF: {
			unsigned el, end = kclose(e, i, &el), stop;

			bread(b, t, tdep, &in->src[0], &a, sd);
			stop = el ? el : end;
			if (end >= to)
				goto verbatim;
			if (a.known & 1) {
				int cond = in->opcode == K_UIF ? a.v[0] != 0 :
					   fbits(a.v[0]) != 0.0f;

				bdep_or(b->key, sd, dw);
				b->decided++;
				if (cond && bspec_range(b, t, tdep, i + 1,
							stop) < 0)
					goto oom;
				if (!cond && el && bspec_range(b, t, tdep,
							       el + 1, end) < 0)
					goto oom;
			} else {
				size_t tn = e->ntemp * sizeof *t;
				size_t dn = (size_t)e->ntemp * 4u * dw *
					    sizeof *tdep;
				struct kval *o = malloc(tn ? tn : 1);
				uint32_t *od = malloc(dn ? dn : 1);

				if (!o || !od) {
					free(o);
					free(od);
					goto oom;
				}
				memcpy(o, t, tn);
				memcpy(od, tdep, dn);
				b->out[b->m++] = *in;
				if (bspec_range(b, t, tdep, i + 1, stop) < 0 ||
				    (el && (b->out[b->m++] = e->in[el],
					    bspec_range(b, o, od, el + 1,
							end) < 0))) {
					free(o);
					free(od);
					goto oom;
				}
				bmerge(t, tdep, o, od, e->ntemp, dw);
				b->out[b->m++] = e->in[end];
				free(o);
				free(od);
			}
			i = end + 1;
			continue;
		}
		case K_BGNLOOP: {
			unsigned el, end = kclose(e, i, &el);

			if (end >= to)
				goto verbatim;
			/* not iterated: copied, and what it writes unknown */
			for (j = i; j <= end; j++) {
				b->out[b->m++] = e->in[j];
				if (e->in[j].dst.file == TGSI_F_TEMPORARY &&
				    e->in[j].dst.index < e->ntemp)
					t[e->in[j].dst.index].known &=
						(uint8_t)~e->in[j].dst.writemask;
			}
			i = end + 1;
			continue;
		}
		default:
			break;
		}
		b->out[b->m++] = *in;
		if (in->dst.file == TGSI_F_TEMPORARY && in->dst.index < e->ntemp) {
			struct kval *d = &t[in->dst.index];
			unsigned wm = in->dst.writemask ? in->dst.writemask : 0xfu;

			memset(&bb, 0, sizeof bb);
			memset(&cc, 0, sizeof cc);
			memset(sd, 0, 3 * 4 * dw * sizeof *sd);
			bread(b, t, tdep, &in->src[0], &a, sd);
			if (in->nsrc > 1)
				bread(b, t, tdep, &in->src[1], &bb, sd + 4 * dw);
			if (in->nsrc > 2)
				bread(b, t, tdep, &in->src[2], &cc,
				      sd + 8 * dw);
			for (c = 0; c < 4; c++) {
				uint32_t r, *dd = tdep +
					(in->dst.index * 4u + c) * dw;

				if (!((wm >> c) & 1))
					continue;
				if (!in->saturate && kalu(in->opcode, &a, &bb,
							  &cc, c, &r)) {
					d->v[c] = r;
					d->known |= (uint8_t)(1u << c);
					memcpy(dd, sd + c * dw, dw * sizeof *dd);
					bdep_or(dd, sd + (4 + c) * dw, dw);
					bdep_or(dd, sd + (8 + c) * dw, dw);
				} else {
					d->known &= (uint8_t)~(1u << c);
				}
			}
		}
		i++;
	}
	free(sd);
	return 0;
verbatim:
	/* a block running past the range: copy the rest as it is */
	for (; i < to; i++)
		b->out[b->m++] = e->in[i];
	free(sd);
	return 0;
oom:
	free(sd);
	return -1;
}

unsigned sgx_branch_spec(const struct tgsi_insn *in, unsigned n,
			 const uint32_t *k, unsigned nk,
			 struct tgsi_insn *out, uint32_t *key)
{
	struct bspec b;
	struct kval *t;
	uint32_t *tdep;
	unsigned i, s;
	int r;

	memset(&b, 0, sizeof b);
	b.e.in = in;
	b.e.n = n;
	b.e.k = k;
	b.e.nk = nk;
	b.dw = (nk + 31u) / 32u ? (nk + 31u) / 32u : 1u;
	b.key = key;
	b.out = out;
	for (i = 0; i < n; i++) {
		if (in[i].dst.file == TGSI_F_TEMPORARY &&
		    in[i].dst.index + 1u > b.e.ntemp)
			b.e.ntemp = in[i].dst.index + 1u;
		for (s = 0; s < in[i].nsrc; s++)
			if (in[i].src[s].file == TGSI_F_TEMPORARY &&
			    in[i].src[s].index + 1u > b.e.ntemp)
				b.e.ntemp = in[i].src[s].index + 1u;
	}
	t = calloc(b.e.ntemp ? b.e.ntemp : 1u, sizeof *t);
	tdep = calloc((size_t)(b.e.ntemp ? b.e.ntemp : 1u) * 4u * b.dw,
		      sizeof *tdep);
	r = t && tdep ? bspec_range(&b, t, tdep, 0, n) : -1;
	free(t);
	free(tdep);
	return r < 0 || !b.decided ? 0 : b.m;
}
