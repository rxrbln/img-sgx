/* TGSI token decoding - see tgsi_parse.h.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include "tgsi_parse.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

/* Field extraction. Transcribed from Mesa's struct declarations, LSB first,
 * which is the order those bit-fields are laid out in by every compiler Mesa
 * supports. See the header for why this is not a struct. */
#define F(w, lo, bits)	(((w) >> (lo)) & ((1u << (bits)) - 1u))

/* struct tgsi_header / tgsi_processor */
#define HDR_TYPE(w)	F(w, 0, 4)

/* struct tgsi_instruction */
#define INS_TYPE(w)	F(w, 0, 4)
#define INS_NRTOK(w)	F(w, 4, 8)
#define INS_OPCODE(w)	F(w, 12, 8)
#define INS_SAT(w)	F(w, 20, 1)
#define INS_NDST(w)	F(w, 21, 2)
#define INS_NSRC(w)	F(w, 23, 4)
#define INS_LABEL(w)	F(w, 27, 1)
#define INS_TEXTURE(w)	F(w, 28, 1)

/* struct tgsi_instruction_texture */
#define TEX_TARGET(w)	F(w, 0, 8)
#define TEX_NOFFSETS(w)	F(w, 8, 4)

/* struct tgsi_dst_register */
static int tgsi_probe(void)
{
	static int on = -1;

	if (on < 0)
		on = getenv("SGX_TGSI_PROBE") != NULL;
	return on;
}

#define DST_FILE(w)	F(w, 0, 4)
#define DST_MASK(w)	F(w, 4, 4)
#define DST_INDIRECT(w)	F(w, 8, 1)
#define DST_DIM(w)	F(w, 9, 1)
#define DST_INDEX(w)	F(w, 10, 16)

/* struct tgsi_src_register */
#define SRC_FILE(w)	F(w, 0, 4)
#define SRC_INDIRECT(w)	F(w, 4, 1)
#define SRC_DIM(w)	F(w, 5, 1)
#define SRC_INDEX(w)	F(w, 6, 16)
#define SRC_SWZ_X(w)	F(w, 22, 2)
#define SRC_SWZ_Y(w)	F(w, 24, 2)
#define SRC_SWZ_Z(w)	F(w, 26, 2)
#define SRC_SWZ_W(w)	F(w, 28, 2)
#define SRC_ABS(w)	F(w, 30, 1)
#define SRC_NEG(w)	F(w, 31, 1)

/* struct tgsi_dimension - the second index of a two-dimensional register,
 * which is what nir_to_tgsi gives every uniform: CONST[buffer][register]. */
#define DIM_INDIRECT(w)	F(w, 0, 1)
#define DIM_DIM(w)	F(w, 1, 1)
#define DIM_INDEX(w)	F(w, 16, 16)

/* struct tgsi_immediate */
#define IMM_TYPE(w)	F(w, 0, 4)
#define IMM_NRTOK(w)	F(w, 4, 14)

/* struct tgsi_declaration. The optional tokens follow the range in the order
 * Mesa's own parser reads them: dimension, interpolation, semantic. */
#define DCL_FILE(w)	F(w, 12, 4)
#define DCL_DIM(w)	F(w, 20, 1)
#define DCL_SEM(w)	F(w, 21, 1)
#define DCL_INTERP(w)	F(w, 22, 1)
#define DCL_FIRST(w)	F(w, 0, 16)
#define DCL_LAST(w)	F(w, 16, 16)
#define SEM_NAME(w)	F(w, 0, 8)
#define SEM_INDEX(w)	F(w, 8, 16)
#define INTERP_MODE(w)	F(w, 0, 4)
#define TGSI_FILE_IN	2
#define TGSI_FILE_OUT	3
#define TGSI_FILE_SV	8

#define TOKEN_DECLARATION	0
#define TOKEN_IMMEDIATE		1
#define TOKEN_INSTRUCTION	2
#define TOKEN_PROPERTY		3

/* Which of the several checks behind TGSI_PARSE_BAD_TOKEN actually fired.
 * "unhandled token type" was the answer for indirect addressing, a second
 * destination and an unknown token alike, which are different features with
 * different work behind them. Set on the way out; the compile lock in the
 * driver is what makes one static safe. */
static const char *tgsi_bad_reason = "unhandled token type";

#define BAD(why) (tgsi_bad_reason = (why), TGSI_PARSE_BAD_TOKEN)

const char *tgsi_parse_status_name(enum tgsi_parse_status st)
{
	switch (st) {
	case TGSI_PARSE_OK:		return "ok";
	case TGSI_PARSE_TRUNCATED:	return "token stream is truncated";
	case TGSI_PARSE_BAD_TOKEN:	return tgsi_bad_reason;
	case TGSI_PARSE_TOO_MANY:	return "too many instructions";
	case TGSI_PARSE_TOO_MANY_IMM:	return "too many immediates";
	case TGSI_PARSE_BAD_IMMEDIATE:	return "immediate is not four floats";
	case TGSI_PARSE_BAD_HEADER:	return "bad header";
	}
	return "?";
}

/* An index is 16 bits and declared signed in Mesa's struct, so it has to be
 * sign-extended. Reading it as unsigned makes a relative index into a very
 * large positive one, which indexes out of the register file rather than
 * failing. */
static int index_of(uint32_t raw)
{
	int v = (int)raw;

	return (v & 0x8000) ? (v | ~0xffff) : v;
}

enum tgsi_parse_status tgsi_parse_tokens(const uint32_t *tokens, unsigned ntok,
					 struct tgsi_insn *out, unsigned cap,
					 unsigned *ninsns, int *stage)
{
	return tgsi_parse_tokens_io(tokens, ntok, out, cap, ninsns, stage,
				    NULL);
}

/* Record one declaration's semantic against every register it covers. */
static void io_note(struct tgsi_io *io, unsigned file, unsigned first,
		    unsigned last, unsigned name, unsigned index)
{
	uint8_t *sem, *idx;
	unsigned *n, r;

	if (!io)
		return;
	if (file == TGSI_FILE_IN) {
		sem = io->in_semantic; idx = io->in_index; n = &io->nin;
	} else if (file == TGSI_FILE_OUT) {
		sem = io->out_semantic; idx = io->out_index; n = &io->nout;
	} else {
		return;
	}
	for (r = first; r <= last && r < TGSI_PARSE_MAX_IO; r++) {
		sem[r] = (uint8_t)name;
		idx[r] = (uint8_t)(index + (r - first));
		if (r + 1 > *n)
			*n = r + 1;
	}
}

/* A system value's declaration index is only meaningful against its
 * declaration, so the operand is renamed to the semantic the declaration
 * carries (tgsi_to_uir.h: TGSI_SEM_FACE), and the translator never sees the
 * index at all. Declarations precede instructions in a token stream. */
static void sv_note(uint8_t *sv_sem, unsigned first, unsigned last,
		    unsigned name)
{
	unsigned r;

	for (r = first; r <= last && r < TGSI_PARSE_MAX_IO; r++)
		sv_sem[r] = (uint8_t)name;
}

enum tgsi_parse_status tgsi_parse_tokens_io(const uint32_t *tokens,
					    unsigned ntok,
					    struct tgsi_insn *out, unsigned cap,
					    unsigned *ninsns, int *stage,
					    struct tgsi_io *io)
{
	float imm[TGSI_PARSE_MAX_IMM][4];
	uint8_t sv_sem[TGSI_PARSE_MAX_IO];
	unsigned nimm = 0, i = 0, n = 0;

	memset(sv_sem, 0xff, sizeof sv_sem);
	if (io) {
		memset(io, 0, sizeof *io);
		memset(io->in_semantic, 0xff, sizeof io->in_semantic);
		memset(io->out_semantic, 0xff, sizeof io->out_semantic);
	}

	if (!tokens || !out || !ninsns || ntok < 2)
		return TGSI_PARSE_BAD_HEADER;
	*ninsns = 0;

	/* The header is two tokens: a tgsi_header and a tgsi_processor. The
	 * processor is what says vertex or fragment. */
	if (stage)
		*stage = HDR_TYPE(tokens[1]) == 0 ? 0 : 1;
	i = 2;

	while (i < ntok) {
		uint32_t t = tokens[i];
		unsigned type = INS_TYPE(t);

		if (type == TOKEN_INSTRUCTION) {
			unsigned nrtok = INS_NRTOK(t);
			unsigned ndst = INS_NDST(t), nsrc = INS_NSRC(t);
			unsigned k, at = i + 1;
			struct tgsi_insn *o;

			/* An instruction's NrTokens counts the tokens that
			 * follow it, not itself: tgsi_default_instruction()
			 * starts it at zero and instruction_grow() raises it
			 * once per token added. So END, which has none, has a
			 * count of zero and is not truncated. A declaration
			 * and an immediate are the other way round - Mesa's
			 * own parser reads their data as NrTokens - 1 - which
			 * is why they are stepped over differently below. */
			if (i + 1 + nrtok > ntok)
				return TGSI_PARSE_TRUNCATED;
			if (n >= cap)
				return TGSI_PARSE_TOO_MANY;
			unsigned char target = 0;

			/* A label or texture token sits between the
			 * instruction and its registers. Skipping it would
			 * decode the label as a destination register. The
			 * texture token's target is kept: a volume or cube
			 * sample reads three coordinate components. */
			if (INS_LABEL(t))
				at++;
			/* The texture token names the target, which decides
			 * whether the sample is one this part takes and how
			 * many coordinate components it reads. An offset
			 * list (textureOffset) follows it, one token each,
			 * and has no hardware form here. */
			if (INS_TEXTURE(t)) {
				if (at >= i + 1 + nrtok)
					return TGSI_PARSE_TRUNCATED;
				target = (unsigned char)TEX_TARGET(tokens[at]);
				if (TEX_NOFFSETS(tokens[at]))
					return BAD("a texture offset");
				at++;
			}
			if (ndst > 1 || nsrc > 4)
				return BAD("more than one destination or four sources");
			/* Each source may carry a dimension token of its own,
			 * so this is the minimum, not the exact size; the
			 * reads below are bounds-checked one at a time. */
			if (at + ndst + nsrc > i + 1 + nrtok)
				return TGSI_PARSE_TRUNCATED;

			o = &out[n];
			memset(o, 0, sizeof(*o));
			o->opcode = INS_OPCODE(t);
			o->saturate = (unsigned char)INS_SAT(t);
			o->tex_target = target;
			if (ndst) {
				uint32_t d = tokens[at++];

				o->dst.file = (enum tgsi_file)DST_FILE(d);
				o->dst.index = (unsigned)index_of(DST_INDEX(d));
				o->dst.writemask = (unsigned char)DST_MASK(d);
				if (DST_INDIRECT(d) || DST_DIM(d))
					return BAD("indirect or dimensioned destination");
			}
			for (k = 0; k < nsrc; k++) {
				uint32_t sw;
				struct tgsi_src *s = &o->src[k];

				if (at >= i + 1 + nrtok)
					return TGSI_PARSE_TRUNCATED;
				sw = tokens[at++];
				if (SRC_INDIRECT(sw))
					return BAD("indirectly addressed source");
				/* A dimension names the constant buffer. One
				 * buffer is bound here, so buffer 0 is the
				 * whole of what can be decoded - and it is
				 * what every uniform in a nir_to_tgsi program
				 * is written as, so refusing it outright
				 * refused every shader with a uniform. */
				if (SRC_DIM(sw)) {
					uint32_t dim;

					if (at >= i + 1 + nrtok)
						return TGSI_PARSE_TRUNCATED;
					dim = tokens[at++];
					if (DIM_INDIRECT(dim) || DIM_DIM(dim) ||
					    index_of(DIM_INDEX(dim)) != 0)
						return BAD("a constant buffer other than 0");
				}
				s->file = (enum tgsi_file)SRC_FILE(sw);
				s->index = (unsigned)index_of(SRC_INDEX(sw));
				s->swizzle = (unsigned char)
					(SRC_SWZ_X(sw) | (SRC_SWZ_Y(sw) << 2) |
					 (SRC_SWZ_Z(sw) << 4) |
					 (SRC_SWZ_W(sw) << 6));
				/* SGX_TGSI_PROBE prints the token a source
				 * decodes from. The field offsets are a
				 * reverse engineered struct layout, so being
				 * able to check one against its decode is
				 * worth the two lines. */
				if (tgsi_probe())
					fprintf(stderr, "tgsi: src token %08x -> "
						"file %u index %u swz %02x\n",
						sw, (unsigned)s->file,
						s->index,
						(unsigned)s->swizzle);
				s->absolute = (unsigned char)SRC_ABS(sw);
				s->negate = (unsigned char)SRC_NEG(sw);
				if (s->file == TGSI_F_SYSTEM_VALUE) {
					if (s->index >= TGSI_PARSE_MAX_IO ||
					    sv_sem[s->index] == 0xff)
						return BAD("a system value with no declaration");
					s->index = sv_sem[s->index];
				}
				/* The decoded form carries values, not indices,
				 * so an immediate is resolved here. */
				if (s->file == TGSI_F_IMMEDIATE) {
					if (s->index >= nimm)
						return TGSI_PARSE_BAD_IMMEDIATE;
					memcpy(s->imm, imm[s->index],
					       sizeof(s->imm));
				}
			}
			o->nsrc = nsrc;
			n++;
			i += 1 + nrtok;
			continue;
		}

		if (type == TOKEN_IMMEDIATE) {
			unsigned nrtok = IMM_NRTOK(t);

			if (!nrtok || i + nrtok > ntok)
				return TGSI_PARSE_TRUNCATED;
			/* one token of header plus four of data */
			if (nrtok != 5)
				return TGSI_PARSE_BAD_IMMEDIATE;
			if (nimm >= TGSI_PARSE_MAX_IMM)
				return TGSI_PARSE_TOO_MANY_IMM;
			memcpy(imm[nimm], &tokens[i + 1], 4 * sizeof(float));
			nimm++;
			i += nrtok;
			continue;
		}

		if (type == TOKEN_DECLARATION || type == TOKEN_PROPERTY) {
			unsigned nrtok = INS_NRTOK(t);

			/* Declarations carry the binding information a driver
			 * needs, but the count field is in the same place, so
			 * they can at least be stepped over correctly. */
			if (!nrtok || i + nrtok > ntok)
				return TGSI_PARSE_TRUNCATED;
			if (type == TOKEN_DECLARATION && DCL_SEM(t) &&
			    nrtok >= 3) {
				unsigned at = i + 2 + DCL_DIM(t) +
					      DCL_INTERP(t);

				if (at < i + nrtok && DCL_FILE(t) == TGSI_FILE_SV)
					sv_note(sv_sem,
						DCL_FIRST(tokens[i + 1]),
						DCL_LAST(tokens[i + 1]),
						SEM_NAME(tokens[at]));
				else if (at < i + nrtok && io)
					io_note(io, DCL_FILE(t),
						DCL_FIRST(tokens[i + 1]),
						DCL_LAST(tokens[i + 1]),
						SEM_NAME(tokens[at]),
						SEM_INDEX(tokens[at]));
				if (at < i + nrtok && io && DCL_INTERP(t) &&
				    DCL_FILE(t) == TGSI_FILE_IN) {
					unsigned r, ip = INTERP_MODE(
						tokens[i + 2 + DCL_DIM(t)]);

					for (r = DCL_FIRST(tokens[i + 1]);
					     r <= DCL_LAST(tokens[i + 1]) &&
					     r < TGSI_PARSE_MAX_IO; r++)
						io->in_interp[r] = (uint8_t)(ip + 1u);
				}
			}
			i += nrtok;
			continue;
		}
		return BAD("a token type this parser does not know");
	}

	*ninsns = n;
	return TGSI_PARSE_OK;
}
