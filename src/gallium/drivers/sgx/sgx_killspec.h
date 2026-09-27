/*
 * Whether a fragment program's discard can fire under the bound constants.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef SGX_KILLSPEC_H
#define SGX_KILLSPEC_H

#include <stdint.h>

#include "tgsi_to_uir.h"

/* Non-zero unless no KILL or KILL_IF can fire with the constants k (nk
 * dwords, CONST[0] vec4 by vec4) and every input and texel unknown. */
int sgx_kill_possible(const struct tgsi_insn *in, unsigned n,
		      const uint32_t *k, unsigned nk);

/* The program without its kills, into out (room for n); returns the count */
unsigned sgx_strip_kills(const struct tgsi_insn *in, unsigned n,
			 struct tgsi_insn *out);

/* The program with every IF the constants k decide reduced to the arm taken,
 * into out (room for n). key, (nk + 31) / 32 words zeroed by the caller, gets
 * the constant dwords those decisions read: the result holds while they do.
 * Returns the count, 0 when nothing was decided. */
unsigned sgx_branch_spec(const struct tgsi_insn *in, unsigned n,
			 const uint32_t *k, unsigned nk,
			 struct tgsi_insn *out, uint32_t *key);

#endif
