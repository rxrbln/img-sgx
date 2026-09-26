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

#endif
