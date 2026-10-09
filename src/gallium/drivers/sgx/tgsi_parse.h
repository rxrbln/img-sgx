/* TGSI token decoding: real Mesa bytecode into the decoded form the translator
 * takes.
 *
 * tgsi_to_uir.c deliberately takes decoded instructions, so the mapping can be
 * tested without Mesa. This is the other half: a driver is handed a
 * `const struct tgsi_token *`, and something has to turn that into the decoded
 * form. Doing it here rather than calling Mesa's parser means the compiler and
 * its tests need no Mesa tree, which is the same reason the rest of this
 * directory is written the way it is.
 *
 * The token layout is bit-packed and this decodes it with explicit shifts
 * rather than C bit-fields. Bit-field layout is implementation-defined -
 * ordering, straddling and signedness all are - and a struct that happens to
 * match GCC on x86 is a struct that silently stops matching somewhere else.
 * The shifts below are transcribed from Mesa's declarations and each names the
 * field it decodes.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _TGSI_PARSE_H_
#define _TGSI_PARSE_H_

#include <stdint.h>

#include "tgsi_to_uir.h"

enum tgsi_parse_status {
	TGSI_PARSE_OK = 0,
	TGSI_PARSE_TRUNCATED,		/* a token claims more than is there */
	TGSI_PARSE_BAD_TOKEN,		/* a token type with no meaning here */
	TGSI_PARSE_TOO_MANY,		/* more instructions than room       */
	TGSI_PARSE_TOO_MANY_IMM,
	TGSI_PARSE_BAD_IMMEDIATE,	/* an immediate that is not 4 floats */
	TGSI_PARSE_BAD_HEADER
};

const char *tgsi_parse_status_name(enum tgsi_parse_status st);

#define TGSI_PARSE_MAX_IMM	64
#define TGSI_PARSE_MAX_IO	16

/* What the declarations say about a shader's inputs and outputs. The decoded
 * instruction form carries register indices only, and a driver has to know
 * what those indices mean: which output is the position, which varying is a
 * texture coordinate. Indexed by register number; 0xff where nothing was
 * declared. */
struct tgsi_io {
	uint8_t in_semantic[TGSI_PARSE_MAX_IO];
	uint8_t in_index[TGSI_PARSE_MAX_IO];
	uint8_t out_semantic[TGSI_PARSE_MAX_IO];
	uint8_t out_index[TGSI_PARSE_MAX_IO];
	/* 1 + an input's TGSI_INTERPOLATE_*, 0 where none was declared */
	uint8_t in_interp[TGSI_PARSE_MAX_IO];
	unsigned nin, nout;
};

#define TGSI_PARSE_INTERP_CONSTANT	1
#define TGSI_PARSE_INTERP_LINEAR	2
#define TGSI_PARSE_INTERP_PERSPECTIVE	3
#define TGSI_PARSE_INTERP_COLOR		4

/* Decode a token stream. Immediates are resolved into the instructions that
 * use them, because the decoded form carries values rather than indices.
 * *ninsns is set to how many were produced; *stage to 0 for vertex, 1 for
 * fragment, matching UIR_STAGE_*. */
enum tgsi_parse_status tgsi_parse_tokens(const uint32_t *tokens, unsigned ntok,
					 struct tgsi_insn *out, unsigned cap,
					 unsigned *ninsns, int *stage);

/* The same, and the declarations with it. io may be NULL. */
enum tgsi_parse_status tgsi_parse_tokens_io(const uint32_t *tokens,
					    unsigned ntok,
					    struct tgsi_insn *out, unsigned cap,
					    unsigned *ninsns, int *stage,
					    struct tgsi_io *io);

#endif
