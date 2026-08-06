/*
 * usse_backend.h - backend-private entry point and register map
 *
 * uir_codegen() in usse_ir.h returns only the register counts. A driver also
 * needs to know where each binding landed and what the constant pool holds,
 * so the backend exposes an extended form here rather than changing the
 * shared IR contract.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef USSE_BACKEND_H
#define USSE_BACKEND_H

#include "usse_ir.h"
#include "usse_isa.h"

#define USSE_MAX_POOL	64

struct usse_pool_entry {
	float v[4];
	uint32_t sa_base;
};

struct usse_map_entry {
	enum uir_regclass cls;
	uint32_t index;
	uint32_t base;		/* first hardware register  */
	uint32_t count;		/* always 4 in this backend */
};

struct usse_layout {
	struct usse_map_entry *map;
	size_t nmap, map_cap;

	struct usse_pool_entry pool[USSE_MAX_POOL];
	size_t npool;
	uint32_t pool_base;	/* first sa register of the constant pool */

	/* Instructions the backend could not lower. Non-zero means the code is
	 * incomplete; see usse_codegen_ex() opt_allow_unlowered. */
	unsigned nunlowered;
	char unlowered[256];
};

/* As uir_codegen(), plus the layout and an optional listing of the intended
 * instructions (listing_cap entries). allow_unlowered turns a missing lowering
 * from a hard error into a counted, reported omission. */
int usse_codegen_ex(const struct uir_shader *s,
		    const struct uir_codegen_opts *opts,
		    uint64_t *out, size_t out_cap,
		    struct uir_codegen_result *res,
		    struct usse_layout *lay,
		    struct usse_insn *listing, size_t listing_cap,
		    int allow_unlowered,
		    char *err, size_t errn);

void usse_layout_free(struct usse_layout *lay);

#endif /* USSE_BACKEND_H */
