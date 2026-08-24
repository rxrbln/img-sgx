/* TGSI token decoding - see tgsi_parse.h.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include "tgsi_parse.h"

#include <string.h>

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

/* struct tgsi_dst_register */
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

/* struct tgsi_immediate */
#define IMM_TYPE(w)	F(w, 0, 4)
#define IMM_NRTOK(w)	F(w, 4, 14)

#define TOKEN_DECLARATION	0
#define TOKEN_IMMEDIATE		1
#define TOKEN_INSTRUCTION	2
#define TOKEN_PROPERTY		3

const char *tgsi_parse_status_name(enum tgsi_parse_status st)
{
	switch (st) {
	case TGSI_PARSE_OK:		return "ok";
	case TGSI_PARSE_TRUNCATED:	return "token stream is truncated";
	case TGSI_PARSE_BAD_TOKEN:	return "unhandled token type";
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
	float imm[TGSI_PARSE_MAX_IMM][4];
	unsigned nimm = 0, i = 0, n = 0;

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
			/* A label or texture token sits between the
			 * instruction and its registers. Skipping it would
			 * decode the label as a destination register. */
			if (INS_LABEL(t))
				at++;
			if (INS_TEXTURE(t))
				at++;
			if (ndst > 1 || nsrc > 4)
				return TGSI_PARSE_BAD_TOKEN;
			if (at + ndst + nsrc > i + 1 + nrtok)
				return TGSI_PARSE_TRUNCATED;

			o = &out[n];
			memset(o, 0, sizeof(*o));
			o->opcode = INS_OPCODE(t);
			o->saturate = (unsigned char)INS_SAT(t);
			if (ndst) {
				uint32_t d = tokens[at++];

				o->dst.file = (enum tgsi_file)DST_FILE(d);
				o->dst.index = (unsigned)index_of(DST_INDEX(d));
				o->dst.writemask = (unsigned char)DST_MASK(d);
				if (DST_INDIRECT(d) || DST_DIM(d))
					return TGSI_PARSE_BAD_TOKEN;
			}
			for (k = 0; k < nsrc; k++) {
				uint32_t sw = tokens[at++];
				struct tgsi_src *s = &o->src[k];

				if (SRC_INDIRECT(sw) || SRC_DIM(sw))
					return TGSI_PARSE_BAD_TOKEN;
				s->file = (enum tgsi_file)SRC_FILE(sw);
				s->index = (unsigned)index_of(SRC_INDEX(sw));
				s->swizzle = (unsigned char)
					(SRC_SWZ_X(sw) | (SRC_SWZ_Y(sw) << 2) |
					 (SRC_SWZ_Z(sw) << 4) |
					 (SRC_SWZ_W(sw) << 6));
				s->absolute = (unsigned char)SRC_ABS(sw);
				s->negate = (unsigned char)SRC_NEG(sw);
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
			i += nrtok;
			continue;
		}
		return TGSI_PARSE_BAD_TOKEN;
	}

	*ninsns = n;
	return TGSI_PARSE_OK;
}
