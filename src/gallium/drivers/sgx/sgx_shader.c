/* Shader objects - see sgx_shader.h.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include "util/simple_mtx.h"

#include "sgx_shader.h"
#include "sgx_context.h"
#include "xpsb_frame.h"
#include "sgx_hwtcl.h"
#include "usse.h"

#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>

const char *sgx_shader_status_name(enum sgx_shader_status st)
{
	switch (st) {
	case SGX_SHADER_OK:			return "ok";
	case SGX_SHADER_TRANSLATE_FAILED:	return "TGSI did not translate";
	case SGX_SHADER_CODEGEN_FAILED:		return "codegen failed";
	case SGX_SHADER_TOO_BIG:		return "program too long";
	case SGX_SHADER_NO_END:			return "program has no end";
	}
	return "?";
}

/* Does the last instruction carry .end?
 *
 * This is checked rather than assumed. A USSE program whose last instruction
 * lacks .end runs on into whatever follows it in memory, and this project has
 * lost a machine to that. The backend sets it, but a shader that reached here
 * without it is one the driver must refuse rather than submit. */
static int ends(const uint64_t *code, unsigned n)
{
	struct usse_insn in;
	char text[256];

	if (!n)
		return 0;
	in.w0 = (uint32_t)(code[n - 1] & 0xffffffffu);
	in.w1 = (uint32_t)(code[n - 1] >> 32);
	text[0] = 0;
	if (usse_disasm(&in, text, sizeof text))
		return 0;
	return strstr(text, ".end") != NULL;
}

/* TGSI semantic names, transcribed rather than included: this file compiles
 * without a Mesa tree, which is what lets the compiler be tested on its own. */
#define SGX_SEM_POSITION	0
#define SGX_SEM_BCOLOR		2
#define SGX_SEM_FOG		3
#define SGX_SEM_PSIZE		4
#define SGX_SEM_GENERIC		5
#define SGX_SEM_FACE		TGSI_SEM_FACE
#define SGX_SEM_TEXCOORD	19

/* Where the frame puts a varying of this semantic, or -1 when no pairing has
 * been settled; see sgx_shader_vtx_layout(). */
static int sgx_vtx_slot_of(unsigned sem, unsigned idx);
static unsigned sgx_vtx_nmap;

/* Whether a vertex output has nowhere to go and its writes are dropped. */
static int sgx_vs_out_dropped(const struct tgsi_io *io, unsigned i)
{
	switch (io->out_semantic[i]) {
	case SGX_SEM_PSIZE:
	case SGX_SEM_BCOLOR:
		return 1;
	case SGX_SEM_FOG:
		return sgx_vtx_nmap &&
		       sgx_vtx_slot_of(SGX_SEM_FOG, io->out_index[i]) < 0;
	default:
		return 0;
	}
}

/* Redirect every write of a dropped output into a virtual register nothing
 * reads, so the program neither emits it nor widens the record for it. */
static int sgx_vs_drop_outputs(struct uir_shader *s, const struct tgsi_io *io)
{
	size_t k;
	unsigned i;
	uint32_t dead[TGSI_PARSE_MAX_IO];

	for (i = 0; i < io->nout && i < TGSI_PARSE_MAX_IO; i++)
		dead[i] = sgx_vs_out_dropped(io, i) ? uir_alloc_virt(s) : ~0u;
	for (k = 0; k < s->ninsns; k++) {
		struct uir_ref *d = &s->insns[k].dst;

		if (d->cls == UIR_REG_OUT && d->index < io->nout &&
		    d->index < TGSI_PARSE_MAX_IO && dead[d->index] != ~0u) {
			d->cls = UIR_REG_VIRT;
			d->index = dead[d->index];
		}
	}
	return 0;
}

/* Which record slot each vertex output belongs in: position, colour, then the
 * coordinate sets. Returns 0 if an output has nowhere to go. */
static int sgx_vs_out_slots(const struct tgsi_io *io, unsigned char *slot,
			    unsigned nout)
{
	unsigned next_tc = 2, i;
	int colour_used = 0;

	for (i = 0; i < nout && i < 16; i++)
		if (io->out_semantic[i] == SGX_SEM_COLOR)
			colour_used = 1;

	if (getenv("SGX_DUMP_VSOUT")) {
		fprintf(sgx_log(), "sgx: vertex outputs:");
		for (i = 0; i < nout && i < 16; i++)
			fprintf(sgx_log(), " [%u]=sem%u", i,
				io->out_semantic[i]);
		fprintf(sgx_log(), "\n");
	}

	for (i = 0; i < nout && i < 16; i++) {
		switch (io->out_semantic[i]) {
		case SGX_SEM_POSITION:
			slot[i] = 0;
			break;
		case SGX_SEM_COLOR:
			{
				int want = sgx_vtx_slot_of(SGX_SEM_COLOR,
							   io->out_index[i]);

				if (want >= 0) {
					slot[i] = (unsigned char)want;
					break;
				}
			}
			slot[i] = 1;
			break;
		/* Dropped: a point never takes the part's transform
		 * (sgx_hwtcl_prim_ok), and two-sided lighting is the draw
		 * module's (sgx_hwtcl_can), so nothing reads these. The
		 * writes go to a dead register, sgx_vs_drop_outputs(). */
		case SGX_SEM_PSIZE:
		case SGX_SEM_BCOLOR:
			slot[i] = 0;
			break;
		case SGX_SEM_FOG:
			/* gl_FogFragCoord: an ordinary varying where the pair
			 * reads it, dropped where the pairing is settled and
			 * does not. */
			if (sgx_vtx_nmap &&
			    sgx_vtx_slot_of(SGX_SEM_FOG, io->out_index[i]) < 0) {
				slot[i] = 0;
				break;
			}
			/* fall through */
		case SGX_SEM_GENERIC:
		case SGX_SEM_TEXCOORD:
			{
				int want = sgx_vtx_slot_of(io->out_semantic[i],
							   io->out_index[i]);

				if (want >= 0) {
					slot[i] = (unsigned char)want;
					break;
				}
			}
			/* By what the frame carries, not by a fixed two:
			 * set k is slot 2 + k, so the sets run out at
			 * 2 + XPSB_NSET_MAX. Written as "> 3" the third
			 * set's varying went to the colour slot - record
			 * dword 4 - while the frame declared three sets and
			 * the iterator read the third at dword 16, which
			 * nothing had written. */
			if (next_tc >= 2u + XPSB_NSET_MAX) {
				/* The record holds the frame's coordinate sets
				 * and a colour. A varying past the sets rides
				 * in the colour slot, packed, and the fragment
				 * stage unpacks it at entry - which is the
				 * shape every capture has, its iterated colour
				 * on useissue 10 while the sets go to the
				 * units. Only one can: they would otherwise
				 * share the one colour register. */
				if (colour_used) {
					fprintf(sgx_log(), "sgx: vertex output %u "
						"(semantic %u) is past the "
						"frame's %u coordinate sets "
						"and the colour slot is "
						"taken\n", i,
						io->out_semantic[i],
						(unsigned)XPSB_NSET_MAX);
					return 0;
				}
				slot[i] = 1;
				colour_used = 1;
				break;
			}
			slot[i] = (unsigned char)next_tc++;
			break;
		default:
			/* Named, so the gap is actionable: the record holds a
			 * position, a colour and two coordinate sets, and
			 * nothing else has anywhere to go. */
			fprintf(sgx_log(), "sgx: vertex output %u has semantic %u,"
				" which the record has no slot for\n", i,
				io->out_semantic[i]);
			return 0;
		}
	}
	return 1;
}

enum sgx_shader_status
sgx_shader_from_tgsi(struct sgx_shader *sh, int stage,
		     const struct tgsi_insn *insns, unsigned n,
		     const struct uir_binding *bindings, unsigned nbindings,
		     char *err, unsigned errn)
{
	return sgx_shader_from_tgsi_io(sh, stage, insns, n, bindings,
				       nbindings, NULL, err, errn);
}

/* Does this fragment program do nothing but move an input to the output?
 * Such a program's colour arrives from the iterator already packed, so the
 * whole program is a move; anything that computes needs its four floats
 * packed instead. Written out rather than assumed, because getting it the
 * wrong way round is a rendering fault that looks like a hardware one. */
static int frag_is_passthrough(const struct tgsi_insn *insns, unsigned n)
{
	unsigned i;
	int moved_in = 0;

	for (i = 0; i < n; i++) {
		const struct tgsi_insn *in = &insns[i];

		if (in->dst.file != TGSI_F_OUTPUT)
			continue;
		/* TGSI_OPCODE_MOV, in Mesa's numbering. Only as a whole
		 * copy: the packed path reorders the bytes on the way out,
		 * so a swizzle or a partial write chose channels in the
		 * wrong order - foo.yxzw came out x, z, y, w. */
		if (in->opcode == 1 && in->nsrc == 1 &&
		    in->src[0].file == TGSI_F_INPUT) {
			if (in->src[0].swizzle != 0xe4 || in->src[0].negate ||
			    in->src[0].absolute || in->dst.writemask != 0xf ||
			    in->saturate)
				return 0;
			moved_in = 1;
			continue;
		}
		/* A sample straight into the output is the same case: the
		 * texel arrives packed and goes out as it stands. TEX, TXP
		 * and TXL. */
		if (in->opcode == 52 || in->opcode == 54 || in->opcode == 72) {
			moved_in = 1;
			continue;
		}
		return 0;
	}
	return moved_in;
}

/* Samples, and moves and products of samples, COLOR inputs, constants and
 * immediates in [0,1]: fixed-function texture combining, which the backend
 * runs as 8-bit products while every operand stays in range. *consts gets the
 * constants read and *colour whether a COLOR input is, for the draw-time
 * check that keeps them in range. */
static int frag_is_modulate(const struct tgsi_insn *insns, unsigned n,
			    const struct tgsi_io *io, uint32_t *consts,
			    int *colour)
{
	int comb = 0;
	unsigned i, k, q;

	*consts = 0;
	*colour = 0;
	if (!io)
		return 0;
	for (i = 0; i < n; i++) {
		const struct tgsi_insn *in = &insns[i];

		/* END */
		if (in->opcode == 117)
			continue;
		/* TEX, TXP: the backend takes delivered texels only */
		if ((in->opcode == 52 || in->opcode == 54) &&
		    in->dst.file == TGSI_F_TEMPORARY)
			continue;
		/* SLT, SGE, SEQ, SNE and KILL_IF, the alpha test: the backend
		 * runs them in float on the values unpacked */
		if (in->opcode == 14 || in->opcode == 15 || in->opcode == 45 ||
		    in->opcode == 50 || in->opcode == 116) {
			if (in->dst.file == TGSI_F_OUTPUT)
				return 0;
			for (k = 0; k < in->nsrc; k++)
				if (in->src[k].file != TGSI_F_TEMPORARY &&
				    in->src[k].file != TGSI_F_CONSTANT &&
				    in->src[k].file != TGSI_F_IMMEDIATE)
					return 0;
			continue;
		}
		if (in->dst.file != TGSI_F_TEMPORARY &&
		    !(in->dst.file == TGSI_F_OUTPUT && in->dst.index == 0))
			return 0;
		/* MOV, MUL */
		if (in->opcode != 1 && in->opcode != 7)
			return 0;
		for (k = 0; k < in->nsrc; k++) {
			const struct tgsi_src *t = &in->src[k];

			if (t->negate || t->absolute)
				return 0;
			switch (t->file) {
			case TGSI_F_TEMPORARY:
				break;
			case TGSI_F_INPUT:
				if (t->index >= 16 ||
				    io->in_semantic[t->index] != SGX_SEM_COLOR)
					return 0;
				*colour = 1;
				break;
			case TGSI_F_CONSTANT:
				if (t->index >= 32)
					return 0;
				*consts |= 1u << t->index;
				break;
			case TGSI_F_IMMEDIATE:
				for (q = 0; q < 4; q++)
					if (!(t->imm[q] >= 0.0f &&
					      t->imm[q] <= 1.0f))
						return 0;
				break;
			default:
				return 0;
			}
		}
		comb = 1;
	}
	return comb;
}

/* Whether the program's inputs can arrive as the iterated colour, one packed
 * dword. Only a program that does nothing but move an input to the output can:
 * anything that computes with an input - including deriving a texture
 * coordinate from it - needs real floats, and a packed dword used as a
 * coordinate samples the same texel everywhere.
 *
 * This is not the same question as whether the *output* is already packed. A
 * program that samples into the output with a computed coordinate has a packed
 * output and float inputs, and answering both with one flag made it read its
 * varying out of the colour register. */
static int frag_in_is_packed_colour(const struct tgsi_insn *insns, unsigned n)
{
	unsigned i;
	int moved_in = 0;

	for (i = 0; i < n; i++) {
		const struct tgsi_insn *in = &insns[i];
		int smp = in->opcode == 52 || in->opcode == 54 ||
			  in->opcode == 68 || in->opcode == 72;
		unsigned k;

		/* An input computed with elsewhere needs its floats: fp-kil's
		 * negative coordinate came over clamped to zero and never
		 * killed. A sample's coordinate is a set of its own. */
		if (in->dst.file != TGSI_F_OUTPUT) {
			for (k = smp ? 1u : 0u; k < in->nsrc && k < 4u; k++)
				if (in->src[k].file == TGSI_F_INPUT)
					return 0;
			continue;
		}
		if (in->opcode != 1 || in->nsrc != 1 ||
		    in->src[0].file != TGSI_F_INPUT)
			return 0;
		/* A whole copy only, as frag_is_passthrough() asks: the
		 * dword's byte order is only right forwarded unchanged. */
		if (in->src[0].swizzle != 0xe4 || in->src[0].negate ||
		    in->src[0].absolute || in->dst.writemask != 0xf ||
		    in->saturate)
			return 0;
		moved_in = 1;
	}
	return moved_in;
}

/* Whether every sample in the program takes its coordinate straight from an
 * iterated set, which is what the texture unit can do on its own. */
/* The sample's coordinate may arrive through a temporary rather than straight
 * from the varying: nir_to_tgsi routes it through one, and insisting on the
 * input itself put every one of the X server's composites onto the
 * shader-issued path - where a second texture unit does not work, so a glyph
 * mask sampled as nothing and no text was drawn. A temporary written exactly
 * once, by a plain move of an input, is that input under another name. */
static int tex_coord_is_input(const struct tgsi_insn *insns, unsigned at,
			      const struct tgsi_src *c)
{
	unsigned i, writes = 0;

	if (c->file == TGSI_F_INPUT)
		return 1;
	if (c->file != TGSI_F_TEMPORARY)
		return 0;
	/* Every write of it, not just one: the coordinate is often moved into
	 * place more than once, and as long as each of them is a plain move of
	 * a varying the temporary still only ever holds that varying. */
	for (i = 0; i < at; i++) {
		const struct tgsi_insn *w = &insns[i];

		if (w->dst.file != TGSI_F_TEMPORARY ||
		    w->dst.index != c->index)
			continue;
		writes++;
		if (w->opcode != 1 /* MOV */ || w->nsrc != 1 ||
		    w->src[0].file != TGSI_F_INPUT ||
		    w->src[0].negate || w->src[0].absolute ||
		    (w->src[0].swizzle & 0x0f) != (0xe4u & 0x0f))
			return 0;
	}
	return writes != 0;
}

/* Which path to compile a fragment program for, when the caller has an
 * opinion: -1 leaves it to the shader's own shape. The vendor's programs
 * hardly ever sample for themselves - two of seventy-nine captured code
 * buffers - and two units on that path do not work here, so the caller tries
 * the iterated one first and only falls back when it will not build. */
static int sgx_preiter_pref = -1;

void sgx_shader_prefer_preiterated(int on)
{
	sgx_preiter_pref = on;
}

/* Which two components of an input a sample takes its coordinate from. The
 * fold in sgx_pipe.c put them in the sample's own swizzle. */
static int frag_coord_comps(const struct tgsi_insn *insns, unsigned n,
			    unsigned in, unsigned char *c0, unsigned char *c1)
{
	unsigned i;

	for (i = 0; i < n; i++) {
		const struct tgsi_src *sr = &insns[i].src[0];

		/* A projected sample too. Matching only TEX left every one of
		 * Mesa's fixed-function programs - which attach a projector,
		 * so they are all TXP - without an answer, and the caller kept
		 * the default .xy. A coordinate Mesa packed at .zw was then
		 * fetched from the wrong two floats of the set: ioquake3's
		 * menu banner came out smeared and its menu text not at all. */
		if ((insns[i].opcode != 52 && insns[i].opcode != 54 &&
		     insns[i].opcode != 72) || !insns[i].nsrc ||
		    sr->file != TGSI_F_INPUT || sr->index != in)
			continue;
		*c0 = (unsigned char)(sr->swizzle & 3u);
		*c1 = (unsigned char)((sr->swizzle >> 2) & 3u);
		return *c0 != *c1;
	}
	return 0;
}

/* The distinct coordinates the samples of one input use, as component pairs.
 * Mesa packs two vec2 varyings into one vec4, so a program that samples a
 * source and a mask - the shape every glyph composite has - reads .xy for one
 * and .zw for the other out of a single varying. Each needs a coordinate set
 * of its own, because a set is what a texture unit samples with. */
static unsigned frag_coord_pairs(const struct tgsi_insn *insns, unsigned n,
				 unsigned in, unsigned char c0[2],
				 unsigned char c1[2])
{
	unsigned i, np = 0;

	for (i = 0; i < n; i++) {
		const struct tgsi_src *sr = &insns[i].src[0];
		unsigned char a, b, k;

		if ((insns[i].opcode != 52 && insns[i].opcode != 54) ||
		    !insns[i].nsrc || sr->file != TGSI_F_INPUT ||
		    sr->index != in)
			continue;
		a = (unsigned char)(sr->swizzle & 3u);
		b = (unsigned char)((sr->swizzle >> 2) & 3u);
		if (a == b)
			continue;
		for (k = 0; k < np; k++)
			if (c0[k] == a && c1[k] == b)
				break;
		if (k < np)
			continue;	/* already have this coordinate */
		if (np == 2)
			return 3;	/* more than the frame can carry */
		c0[np] = a;
		c1[np] = b;
		np++;
	}
	return np;
}

/* Whether a sample of this input reads three coordinate components - a
 * volume or a cube. The set then carries the third float as a coordinate
 * (UVS) rather than as a divisor (UVT), and the sample is CDIM 3. */
/* Whether any sample in the program reads three coordinates - by its
 * target (3D, cube), not by its operand's width. */
static int frag_has_three_coord(const struct tgsi_insn *insns, unsigned n)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if ((insns[i].opcode == 52 || insns[i].opcode == 54 ||
		     insns[i].opcode == 68 || insns[i].opcode == 72) &&
		    tgsi_tex_coord_dim(insns[i].tex_target) == 3)
			return 1;
	return 0;
}

/* Whether any varying is sampled with two different coordinate pairs. Mesa
 * packs two vec2 texcoords into one vec4, so a masked composite reads its
 * source from .xy and its mask from .zw of one input, and the iterator has
 * one coordinate per set. */
static int frag_input_volume(const struct tgsi_insn *insns, unsigned n,
			     unsigned in)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if ((insns[i].opcode == 52 || insns[i].opcode == 54 ||
		     insns[i].opcode == 72) && insns[i].nsrc &&
		    insns[i].src[0].file == TGSI_F_INPUT &&
		    insns[i].src[0].index == in &&
		    tgsi_tex_coord_dim(insns[i].tex_target) == 3)
			return 1;
	return 0;
}

/* Whether a sample of this input is projected. The divide cannot be done in
 * the shader: SMP reads its coordinate from the iterator and never from the
 * register file, so a coordinate computed into a temporary leaves the sampler
 * at texel (0,0) and every pixel comes back the same colour. The iterator
 * divides by the set's third float on the way in, which the set must declare. */
static int frag_input_projected(const struct tgsi_insn *insns, unsigned n,
				unsigned in)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if (insns[i].opcode == 54 && insns[i].nsrc &&
		    insns[i].src[0].file == TGSI_F_INPUT &&
		    insns[i].src[0].index == in)
			return 1;
	return 0;
}

/* Which components of an input the program reads for something other than a
 * sample's coordinate. */
static unsigned frag_input_used(const struct tgsi_insn *insns, unsigned n,
				unsigned in)
{
	unsigned i, k, j, m = 0;

	for (i = 0; i < n; i++)
		for (k = 0; k < insns[i].nsrc; k++) {
			const struct tgsi_src *sr = &insns[i].src[k];

			/* A sample's coordinate operand names the set rather
			 * than reading it. */
			if (k == 0 && (insns[i].opcode == 52 ||
				       insns[i].opcode == 54 ||
				       insns[i].opcode == 72))
				continue;
			if (sr->file != TGSI_F_INPUT || sr->index != in)
				continue;
			for (j = 0; j < 4; j++)
				m |= 1u << ((sr->swizzle >> (2u * j)) & 3u);
		}
	return m;
}

/* Components of an input the program reads that the coordinate does not
 * already carry. Reading the coordinate's own two back - which every glamor
 * composite does, to offset them - still lets the set be a texture unit's;
 * reading past them cannot, because the unit's texel sits where they would
 * arrive. */
static unsigned frag_in_outside(const struct tgsi_insn *insns, unsigned n,
				unsigned in, int sampled)
{
	unsigned used = frag_input_used(insns, n, in);
	unsigned char c0 = 0, c1 = 1;

	if (!sampled)
		return used;
	frag_coord_comps(insns, n, in, &c0, &c1);
	return used & ~((1u << c0) | (1u << c1));
}

/* Whether the program reads the sampled coordinate's own components as
 * values: a sampled set reaches the unit only, so they never arrive (the
 * shadow comparison reads its reference out of the coordinate). */
static int frag_in_coord_read(const struct tgsi_insn *insns, unsigned n,
			      unsigned in)
{
	unsigned char c0 = 0, c1 = 1;

	if (getenv("SGX_NO_COORD_READ"))
		return 0;
	frag_coord_comps(insns, n, in, &c0, &c1);
	return (frag_input_used(insns, n, in) &
		((1u << c0) | (1u << c1))) != 0;
}

static int frag_tex_is_iterated(const struct tgsi_insn *insns, unsigned n)
{
	unsigned i;

	for (i = 0; i < n; i++) {
		const struct tgsi_src *c = &insns[i].src[0];

		/* TXP and TXL carry a projection or an explicit level, which
		 * the iterator does not apply. */
		if (insns[i].opcode == 54 || insns[i].opcode == 72)
			return 0;
		if (insns[i].opcode != 52)
			continue;
		if (!insns[i].nsrc || c->negate || c->absolute ||
		    !tex_coord_is_input(insns, i, c))
			return 0;
		/* Only the two channels a 2D sample reads have to be in
		 * place; TGSI pads the rest. */
		if ((c->swizzle & 0x0f) != (0xe4u & 0x0f))
			return 0;
		/* A volume or a cube samples for itself. The iterator hands
		 * the unit two coordinates and a projection on this core -
		 * TEXPROJ_S, the form that iterates a third for the TAG, is
		 * SGX_FEATURE_CEM_S_USES_PROJ and reserved here (sgxdefs.h:
		 * 3695-3698) - and measured with the set encoded UVS the
		 * slice never reached the unit: TEXPROJ_T divided it by
		 * itself and TEXPROJ_RHW dropped it (work/feat-texunit/hw,
		 * hw2). The USE issue delivers all three floats, and smp3d
		 * reads them. */
		if (tgsi_tex_coord_dim(insns[i].tex_target) == 3)
			return 0;
	}
	return 1;
}

/* Whether anything the program does with a sampled texel is more than handing
 * it straight to the output. Such a program needs the texel as four floats,
 * because a packed dword cannot be added to or multiplied by anything. */
static int frag_computes_with_tex(const struct tgsi_insn *insns, unsigned n)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if (insns[i].opcode == 52 || insns[i].opcode == 54 ||
		    insns[i].opcode == 72)
			if (insns[i].dst.file != TGSI_F_OUTPUT)
				return 1;
	return 0;
}

/* Which shader inputs reach an operand: the input itself, or everything that
 * flowed into the temporary it names. */
static unsigned tgsi_src_inputs(const struct tgsi_src *src,
				const unsigned *temp_in, unsigned ntemp)
{
	if (src->file == TGSI_F_INPUT)
		return 1u << src->index;
	if (src->file == TGSI_F_TEMPORARY && temp_in && src->index < ntemp)
		return temp_in[src->index];
	return 0;
}

/* Which sampler units carry an sRGB view, as a bitmask. GL says an sRGB
 * texture is converted to linear when it is sampled, and this part has no
 * sRGB texture format - the descriptor names the plain 8888 code - so the
 * conversion belongs in the program, right after the sample. The mask is
 * state, not part of the shader, so it is set here in the same way the
 * pre-iterated preference is rather than threaded through every caller. */
/* The sRGB mask and the iterator preference are set, used by the compile that
 * follows, and cleared - which is only sound while one compile runs at a time.
 * Mesa compiles shaders from more than one thread, so the whole set-compile-
 * clear sequence is held under this. It is the driver's only compile-wide
 * state; taking one lock around the sequence is what keeps it honest without
 * threading a parameter through every entry point. */
static simple_mtx_t sgx_compile_mtx = SIMPLE_MTX_INITIALIZER;

void sgx_shader_compile_lock(void)
{
	simple_mtx_lock(&sgx_compile_mtx);
}

void sgx_shader_compile_unlock(void)
{
	simple_mtx_unlock(&sgx_compile_mtx);
}

static unsigned sgx_srgb_mask;

void sgx_shader_srgb_units(unsigned mask)
{
	sgx_srgb_mask = mask;
}

unsigned sgx_shader_srgb_units_get(void)
{
	return sgx_srgb_mask;
}

static unsigned sgx_depth_mask;

void sgx_shader_depth_units(unsigned mask)
{
	sgx_depth_mask = mask;
}

unsigned sgx_shader_depth_units_get(void)
{
	return sgx_depth_mask;
}

static int sgx_face_swap;

void sgx_shader_face_swap(int swap)
{
	sgx_face_swap = swap != 0;
}

/* The pass of a two-plane half-float target the next compile packs for:
 * 0 an ordinary target, 1 red and green, 2 blue and alpha. */
static int sgx_f16_out;

void sgx_shader_f16_out(int pass)
{
	sgx_f16_out = pass;
}

/* gl_FrontFacing without a varying: the ISP sets bit 0 of the USE's global
 * register BFCONTROL for a triangle wound clockwise in device space, and the
 * vendor's compiler reads it with a bitwise test (usc2/icvt_core.c
 * CheckFaceType; icvt_f32.c UF_MISC_FACETYPE gives +1.0/-1.0), then negates
 * the answer under a "swap front face" uniform the GLES driver sets from
 * glFrontFace and the surface's Y inversion (opengles2/uniform.c
 * GLSLBV_PMXSWAPFRONTFACE). Here that uniform is a compile-time sign, since
 * the program is rebuilt when it changes: UIR_FACE is +1.0 where the bit is
 * clear, and sgx_face_swap_of() says whether that is the front. Measured on
 * the booklet (b45eef0): under GL_CCW with no flip the bit is set for the
 * front-facing quad, the opposite of what the cull word's derivation
 * predicted, so the sign is front_ccw XOR the target's flip rather than its
 * inverse.
 *
 * The input is read from a fresh register the face is computed into ahead
 * of everything, and it takes no coordinate set, so it works on both vertex
 * paths: the ISP produces the bit whichever stage transformed the vertex. */
static int sgx_face_apply(struct uir_shader *s, unsigned in, int swap)
{
	uint32_t v = uir_alloc_virt(s);
	size_t k, old = s->ninsns, add = swap ? 2u : 1u;
	struct uir_insn *o;

	if (!uir_emit(s, UIR_FACE))
		return -1;
	if (swap && !uir_emit(s, UIR_MUL))
		return -1;
	/* Ahead of the program: the value is read anywhere in it. */
	memmove(s->insns + add, s->insns, old * sizeof *s->insns);
	o = &s->insns[0];
	memset(o, 0, sizeof *o);
	o->op = UIR_FACE;
	o->type = UIR_F32;
	o->writemask = 0xf;
	o->dst = uir_reg(UIR_REG_VIRT, v);
	if (swap) {
		o = &s->insns[1];
		memset(o, 0, sizeof *o);
		o->op = UIR_MUL;
		o->type = UIR_F32;
		o->writemask = 0xf;
		o->dst = uir_reg(UIR_REG_VIRT, v);
		o->src[0] = uir_reg(UIR_REG_VIRT, v);
		o->src[1] = uir_imm1(-1.0f);
		o->nsrc = 2;
	}
	for (k = add; k < s->ninsns; k++) {
		unsigned j;

		for (j = 0; j < s->insns[k].nsrc; j++) {
			struct uir_ref *r = &s->insns[k].src[j];

			if (r->cls == UIR_REG_IN && r->index == in) {
				r->cls = UIR_REG_VIRT;
				r->index = v;
			}
		}
	}
	return 0;
}

/* The texture unit's REPEAT wraps at a power of two rather than at the
 * texture's own width: a 40-wide texture repeats every 64 texels and the 24
 * between are padding. The coordinate is scaled by the real width, though -
 * measured on the booklet with driver/test/sgx_egl_npot, where every
 * power-of-two width is exact and 24 wraps at 32, 40 at 64, 96 at 128 - so
 * the program's own fractional part is the whole of REPEAT, with no scale to
 * undo afterwards.
 *
 * The vendor never meets this: texmgmt.c forces CLAMP on a non-power-of-two
 * texture, so a repeating sample of one cannot arise on its stack. This
 * driver advertises ARB_texture_non_power_of_two, so the wrap is done in the
 * program instead of taken away from the caller.
 *
 * A projective sample is left alone. Its coordinate is divided by w after
 * this point, so a fraction taken here would be the fraction of the wrong
 * number; that case keeps the hardware wrap and is still wrong for a
 * non-power-of-two texture.
 *
 * Linear filtering has one texel of seam: at the top of the range the unit
 * blends the last texel with the padding beside it rather than with texel
 * zero, which REPEAT would have wrapped to. Point sampling is exact. */
static unsigned sgx_npot_mask;

void sgx_shader_npot_units(unsigned mask)
{
	sgx_npot_mask = mask;
}

unsigned sgx_shader_npot_units_get(void)
{
	return sgx_npot_mask;
}

/* The coordinate components of one sample that the program has to wrap, as a
 * writemask: bit 0 is s, bit 1 is t. */
static unsigned npot_site(const struct uir_insn *n, unsigned mask,
			  unsigned *mirror)
{
	unsigned j;

	*mirror = 0;
	if (n->op != UIR_TEX && n->op != UIR_TEXLOD)
		return 0;
	for (j = 0; j < n->nsrc; j++) {
		unsigned i = n->src[j].index;

		if (n->src[j].cls != UIR_REG_SAMPLER)
			continue;
		if (i >= 8u)
			return 0;
		*mirror = ((SGX_NPOT_MIRROR_S(mask) >> i) & 1u)
			| (((SGX_NPOT_MIRROR_T(mask) >> i) & 1u) << 1);
		return ((SGX_NPOT_REPEAT_S(mask) >> i) & 1u)
		     | (((SGX_NPOT_REPEAT_T(mask) >> i) & 1u) << 1);
	}
	return 0;
}

static unsigned npot_cost(unsigned repeat, unsigned mirror)
{
	if (!repeat && !mirror)
		return 0;
	return 1u + (repeat ? 1u : 0u) + (mirror ? 5u : 0u);
}

static void npot_insn(struct uir_insn *o, enum uir_op op, uint32_t dst,
		      unsigned mask, unsigned nsrc)
{
	memset(o, 0, sizeof *o);
	o->op = op;
	o->type = UIR_F32;
	o->dst = uir_reg(UIR_REG_VIRT, dst);
	o->writemask = (uint8_t)mask;
	o->nsrc = nsrc;
}

/* Returns how many samples were given their own wrap, or -1. The count is
 * what tells the caller the coordinate is computed now: a sample the iterator
 * serves reads the varying the rasteriser produced, which a fraction of it is
 * not, so the two cannot both be chosen. */
/* Replace a fragment program by a probe of what a pixel costs without it */
static void sgx_fs_trivial(struct uir_shader *s, int mode)
{
	struct uir_insn keep, *o;
	size_t i;
	int have = 0;

	for (i = 0; mode == 2 && i < s->ninsns && !have; i++)
		if (s->insns[i].op == UIR_TEX || s->insns[i].op == UIR_TEXPROJ ||
		    s->insns[i].op == UIR_TEXLOD || s->insns[i].op == UIR_TEXBIAS) {
			keep = s->insns[i];
			have = 1;
		}
	s->ninsns = 0;
	if (have) {
		if (keep.src[0].cls != UIR_REG_IN) {
			keep.src[0] = uir_reg(UIR_REG_IN, 0);
			keep.src[0].swizzle = UIR_SWZ(0, 1, 1, 1);
		}
		o = uir_emit(s, keep.op);
		if (o)
			*o = keep;
	}
	o = uir_emit(s, UIR_MOV);
	if (o) {
		o->type = UIR_F32;
		o->writemask = 0xf;
		o->dst = uir_reg(UIR_REG_OUT, 0);
		o->src[0] = have ? keep.dst : uir_imm4(0.5f, 0.25f, 0.75f, 1.0f);
		o->src[0].swizzle = UIR_SWZ_XYZW;
		o->nsrc = 1;
	}
	o = uir_emit(s, UIR_EMIT);
	if (o)
		o->type = UIR_F32;
	s->uses_kill = 0;
}

static int sgx_npot_wrap(struct uir_shader *s, unsigned mask)
{
	size_t r, w, add = 0;
	int sites = 0;
	uint32_t t, t2;

	if (!mask || !s)
		return 0;
	for (r = 0; r < s->ninsns; r++) {
		unsigned mir, rep = npot_site(&s->insns[r], mask, &mir);

		if (npot_cost(rep, mir))
			sites++;
		add += npot_cost(rep, mir);
	}
	if (!add)
		return 0;

	t = uir_alloc_virt(s);
	t2 = uir_alloc_virt(s);

	/* Reserve the room through the shader's own growth, then fill from the
	 * back so nothing is overwritten before it has been moved. */
	w = s->ninsns;
	for (r = 0; r < add; r++)
		if (!uir_emit(s, UIR_MOV))
			return -1;
	r = w;
	w = s->ninsns;
	while (r > 0) {
		struct uir_insn n = s->insns[--r];
		unsigned mir, rep = npot_site(&n, mask, &mir);
		unsigned cost = npot_cost(rep, mir), k = 0;
		struct uir_ref coord = n.src[0];
		struct uir_insn *o;

		if (cost)
			n.src[0] = uir_reg(UIR_REG_VIRT, t);
		s->insns[--w] = n;
		if (!cost)
			continue;
		w -= cost;
		o = &s->insns[w];
		/* The coordinate as the program computed it, so that whatever
		 * swizzle it carried is applied once and the sample then reads
		 * one register. */
		npot_insn(&o[k], UIR_MOV, t, 0xf, 1);
		o[k++].src[0] = coord;
		if (rep) {
			npot_insn(&o[k], UIR_FRC, t, rep, 1);
			o[k++].src[0] = uir_reg(UIR_REG_VIRT, t);
		}
		if (mir) {
			/* min(m, 2 - m) over m = frac(u / 2) * 2, which is the
			 * mirror without a branch. The second term is a MAD
			 * rather than a subtraction from an immediate: an
			 * immediate is a source the backend folds, not one it
			 * takes first. */
			npot_insn(&o[k], UIR_MUL, t, mir, 2);
			o[k].src[0] = uir_reg(UIR_REG_VIRT, t);
			o[k++].src[1] = uir_imm1(0.5f);
			npot_insn(&o[k], UIR_FRC, t, mir, 1);
			o[k++].src[0] = uir_reg(UIR_REG_VIRT, t);
			npot_insn(&o[k], UIR_MUL, t, mir, 2);
			o[k].src[0] = uir_reg(UIR_REG_VIRT, t);
			o[k++].src[1] = uir_imm1(2.0f);
			npot_insn(&o[k], UIR_MAD, t2, mir, 3);
			o[k].src[0] = uir_reg(UIR_REG_VIRT, t);
			o[k].src[1] = uir_imm1(-1.0f);
			o[k++].src[2] = uir_imm1(2.0f);
			npot_insn(&o[k], UIR_MIN, t, mir, 2);
			o[k].src[0] = uir_reg(UIR_REG_VIRT, t);
			o[k++].src[1] = uir_reg(UIR_REG_VIRT, t2);
		}
	}
	return sites;
}

/* Whether a vertex program compiled now should pack its colour output into
 * one dword. It belongs to the pair rather than to the program - the same
 * vertex shader is right either way and only a fragment program that takes a
 * packed colour needs it - so the driver compiles a second form with this set,
 * the same way the sRGB mask is handed over rather than threaded through. */
static int sgx_vtx_pack_colour;

void sgx_shader_vtx_pack_colour(int on)
{
	sgx_vtx_pack_colour = on;
}

/* Where the frame puts each varying, by the semantic that carries it.
 *
 * The frame numbers its coordinate sets sampled first, because the set index
 * is the texissue and the part samples only the low sets. Numbering the
 * transform's outputs by semantic in declaration order instead agrees with
 * that only while the sampled varyings happen to be declared first, and where
 * it does not the transform writes each varying into the other's place. The
 * driver knows both programs when it binds them, so it says here which slot
 * each semantic belongs in and the transform follows the frame rather than
 * guessing. Empty means no pairing has been settled and the old numbering
 * stands. */
static unsigned char sgx_vtx_sem[16], sgx_vtx_idx[16], sgx_vtx_slot[16];
static unsigned char sgx_vtx_dw[16];
static int sgx_vtx_have_dw;

void sgx_shader_vtx_layout(const unsigned char *sem, const unsigned char *idx,
			   const unsigned char *slot, unsigned n)
{
	sgx_shader_vtx_layout_dw(sem, idx, slot, NULL, n);
}

/* The same, with the emitted dword each output starts at. A slot is a quad;
 * the iterator packs the coordinate sets by their own widths behind the eight
 * fixed dwords, so the two part company as soon as a set is narrower than four
 * floats, and the caller has to say where it really put them. */
void sgx_shader_vtx_layout_dw(const unsigned char *sem,
			      const unsigned char *idx,
			      const unsigned char *slot,
			      const unsigned char *dw, unsigned n)
{
	sgx_vtx_nmap = 0;
	sgx_vtx_have_dw = dw != NULL;
	if (!sem || !idx || !slot)
		return;
	for (; sgx_vtx_nmap < n && sgx_vtx_nmap < 16; sgx_vtx_nmap++) {
		sgx_vtx_sem[sgx_vtx_nmap] = sem[sgx_vtx_nmap];
		sgx_vtx_idx[sgx_vtx_nmap] = idx[sgx_vtx_nmap];
		sgx_vtx_slot[sgx_vtx_nmap] = slot[sgx_vtx_nmap];
		sgx_vtx_dw[sgx_vtx_nmap] = dw ? dw[sgx_vtx_nmap] :
			(unsigned char)(4u * slot[sgx_vtx_nmap]);
	}
}

/* The semantic index as well as the name: two varyings of one semantic -
 * generic 0 and generic 1, which is most of what Mesa emits - both matched the
 * first entry and were given the same slot. */
/* The emitted dword for a semantic, falling back to the slot's quad. */
static unsigned char sgx_vtx_dw_of(unsigned sem, unsigned idx,
				   unsigned char slot)
{
	unsigned q;

	for (q = 0; q < sgx_vtx_nmap; q++)
		if (sgx_vtx_sem[q] == sem && sgx_vtx_idx[q] == idx)
			return sgx_vtx_dw[q];
	return (unsigned char)(4u * slot);
}

static int sgx_vtx_slot_of(unsigned sem, unsigned idx)
{
	unsigned q;

	for (q = 0; q < sgx_vtx_nmap; q++)
		if (sgx_vtx_sem[q] == sem && sgx_vtx_idx[q] == idx)
			return sgx_vtx_slot[q];
	return -1;
}

/* c <= 0.04045 ? c / 12.92 : ((c + 0.055) / 1.055) ^ 2.4, on rgb only -
 * alpha is linear by definition. Seven instructions, and the power is
 * exp2(2.4 * log2(x)) because that is what the part has. The argument to the
 * logarithm is (c + 0.055) / 1.055, which is at least 0.052 for any texel, so
 * it never reaches log2(0). */
#define SGX_SRGB_INSNS	7u

static int srgb_site(const struct uir_insn *n, unsigned mask)
{
	unsigned j;

	if (n->op != UIR_TEX && n->op != UIR_TEXPROJ && n->op != UIR_TEXLOD &&
	    n->op != UIR_TEXBIAS)
		return 0;
	for (j = 0; j < n->nsrc; j++)
		if (n->src[j].cls == UIR_REG_SAMPLER)
			return n->src[j].index < 32 &&
			       (mask >> n->src[j].index) & 1;
	return 0;
}

static void srgb_insn(struct uir_insn *o, enum uir_op op, uint32_t dst,
		      unsigned nsrc)
{
	memset(o, 0, sizeof *o);
	o->op = op;
	o->type = UIR_F32;
	o->dst = uir_reg(UIR_REG_VIRT, dst);
	o->writemask = 0x7;		/* rgb; alpha stays as sampled */
	o->nsrc = nsrc;
}

/* Returns 0, or -1 if the conversion could not be built. A sample that writes
 * straight to an output - the shape a shader most naturally has, sample and
 * done - is retargeted to a register of its own, the alpha it fetched is moved
 * out untouched, and the decoded colour is written over it. */
static int sgx_srgb_decode(struct uir_shader *s, unsigned mask)
{
	size_t r, w, nd = 0, nout = 0, iout;
	uint32_t t0, t1, t2, *outv = NULL;

	if (!mask || !s)
		return 0;
	for (r = 0; r < s->ninsns; r++)
		if (srgb_site(&s->insns[r], mask)) {
			if (s->insns[r].dst.cls != UIR_REG_VIRT)
				nout++;
			nd++;
		}
	if (!nd)
		return 0;

	/* One per retargeted sample, taken before the shader grows. */
	if (nout) {
		outv = malloc(nout * sizeof *outv);
		if (!outv)
			return -1;
		for (r = 0; r < nout; r++)
			outv[r] = uir_alloc_virt(s);
	}
	t0 = uir_alloc_virt(s);
	t1 = uir_alloc_virt(s);
	t2 = uir_alloc_virt(s);

	/* Reserve the room through the shader's own growth, then fill it from
	 * the back so nothing is overwritten before it has been moved. */
	w = s->ninsns;
	for (r = 0; r < SGX_SRGB_INSNS * nd + nout; r++)
		if (!uir_emit(s, UIR_MOV)) {
			free(outv);
			return -1;
		}
	r = w;
	w = s->ninsns;
	iout = nout;
	while (r > 0) {
		struct uir_insn n = s->insns[--r];

		if (srgb_site(&n, mask)) {
			struct uir_ref out = n.dst;
			unsigned blk = SGX_SRGB_INSNS;
			struct uir_ref v;
			struct uir_insn *o;

			/* Filled back to front, so the registers are consumed
			 * from the end of the array the forward scan filled. */
			if (out.cls != UIR_REG_VIRT) {
				n.dst = uir_reg(UIR_REG_VIRT, outv[--iout]);
				blk++;
			}
			v = uir_reg(UIR_REG_VIRT, n.dst.index);
			o = &s->insns[w - blk];
			w -= blk;
			srgb_insn(&o[0], UIR_MAD, t0, 3);
			o[0].src[0] = v;
			o[0].src[1] = uir_imm1(1.0f / 1.055f);
			o[0].src[2] = uir_imm1(0.055f / 1.055f);
			srgb_insn(&o[1], UIR_LOG2, t0, 1);
			o[1].src[0] = uir_reg(UIR_REG_VIRT, t0);
			srgb_insn(&o[2], UIR_MUL, t0, 2);
			o[2].src[0] = uir_reg(UIR_REG_VIRT, t0);
			o[2].src[1] = uir_imm1(2.4f);
			srgb_insn(&o[3], UIR_EXP2, t0, 1);
			o[3].src[0] = uir_reg(UIR_REG_VIRT, t0);
			srgb_insn(&o[4], UIR_MUL, t1, 2);
			o[4].src[0] = v;
			o[4].src[1] = uir_imm1(1.0f / 12.92f);
			srgb_insn(&o[5], UIR_ADD, t2, 2);
			o[5].src[0] = v;
			o[5].src[1] = uir_imm1(-0.04045f);
			srgb_insn(&o[6], UIR_CMP, n.dst.index, 3);
			o[6].src[0] = uir_reg(UIR_REG_VIRT, t2);
			o[6].src[1] = uir_reg(UIR_REG_VIRT, t1);
			o[6].src[2] = uir_reg(UIR_REG_VIRT, t0);
			/* Every step above writes a register; the retargeted
			 * sample's own output is written once, at the end,
			 * with the alpha the decode left untouched. */
			if (out.cls != UIR_REG_VIRT) {
				srgb_insn(&o[7], UIR_MOV, 0, 1);
				o[7].dst = out;
				o[7].writemask = 0xf;
				o[7].src[0] = v;
			}
		}
		s->insns[--w] = n;
	}
	free(outv);
	return 0;
}

/* A depth surface sampled as the four bytes it is. The texture unit has no
 * depth format at any width on this core - EURASIA_PDS_DOUTT1_TEXFORMAT_*
 * runs U8 to F32 with no depth row, and the X8U24/U8U24 codes at 21 and 22
 * are behind SGX545/543/544/554 (sgxdefs.h:4607-4619) - and the ISP stores
 * depth as I24ZI8S, a 24-bit integer with the stencil above it (ZLSCTL
 * [19:18] = 1, the 0x00450000 the raster stream carries; measured at a window
 * depth of 0.25 as the 0x00400000 in xpsb_frame.c:3129-3140). So the surface
 * is described as the 32-bit BGRA it is - the vendor's own row for D24X8,
 * sgx535pixfmts.h:774 - and the depth is put back together here.
 *
 * The unit hands the texel over as four bytes in one register, unpacked to
 * floats byte 2, 1, 0, 3 into x, y, z, w (usse_cg.c:2686). The dword is
 * little-endian, so x is z[23:16], y is z[15:8] and z is z[7:0]:
 *
 *   d = (x * 65536 + y * 256 + z) * 255 / (2^24 - 1)
 *     = x * 65536/65793 + y * 256/65793 + z * 1/65793
 *
 * whose three coefficients sum to one exactly, so a fully set depth reads
 * 1.0 rather than one ulp below it. The result goes to all four channels
 * as GL says a depth sample reads - (d, d, d, 1) - so it is right whatever
 * the view swizzle then makes of it, including the identity. */
#define SGX_DEPTH_INSNS	5u
#define SGX_DEPTH_SCALE	65793.0f

static int depth_site(const struct uir_insn *n, unsigned mask)
{
	unsigned j;

	if (n->op != UIR_TEX && n->op != UIR_TEXPROJ && n->op != UIR_TEXLOD &&
	    n->op != UIR_TEXBIAS)
		return 0;
	for (j = 0; j < n->nsrc; j++)
		if (n->src[j].cls == UIR_REG_SAMPLER)
			return n->src[j].index < 32 &&
			       (mask >> n->src[j].index) & 1;
	return 0;
}

static void depth_insn(struct uir_insn *o, enum uir_op op, uint32_t dst,
		       unsigned mask, unsigned nsrc)
{
	memset(o, 0, sizeof *o);
	o->op = op;
	o->type = UIR_F32;
	o->dst = uir_reg(UIR_REG_VIRT, dst);
	o->writemask = (uint8_t)mask;
	o->nsrc = nsrc;
}

/* Returns 0, or -1 if the expansion could not be built. A sample that writes
 * straight to an output is retargeted to a register of its own and moved out
 * once the depth has been assembled, exactly as the sRGB decode does. */
static int sgx_depth_expand(struct uir_shader *s, unsigned mask)
{
	size_t r, w, nd = 0, nout = 0, iout;
	uint32_t t0, *outv = NULL;

	if (!mask || !s)
		return 0;
	for (r = 0; r < s->ninsns; r++)
		if (depth_site(&s->insns[r], mask)) {
			if (s->insns[r].dst.cls != UIR_REG_VIRT)
				nout++;
			nd++;
		}
	if (!nd)
		return 0;

	if (nout) {
		outv = malloc(nout * sizeof *outv);
		if (!outv)
			return -1;
		for (r = 0; r < nout; r++)
			outv[r] = uir_alloc_virt(s);
	}
	t0 = uir_alloc_virt(s);

	w = s->ninsns;
	for (r = 0; r < SGX_DEPTH_INSNS * nd + nout; r++)
		if (!uir_emit(s, UIR_MOV)) {
			free(outv);
			return -1;
		}
	r = w;
	w = s->ninsns;
	iout = nout;
	while (r > 0) {
		struct uir_insn n = s->insns[--r];

		if (depth_site(&n, mask)) {
			struct uir_ref out = n.dst;
			unsigned blk = SGX_DEPTH_INSNS;
			struct uir_ref v;
			struct uir_insn *o;

			if (out.cls != UIR_REG_VIRT) {
				n.dst = uir_reg(UIR_REG_VIRT, outv[--iout]);
				blk++;
			}
			v = uir_reg(UIR_REG_VIRT, n.dst.index);
			o = &s->insns[w - blk];
			w -= blk;
			/* Low byte first, so the two multiply-adds above it
			 * accumulate into one register. */
			depth_insn(&o[0], UIR_MUL, t0, 0x1, 2);
			o[0].src[0] = uir_swz(v, UIR_SWZ(2, 2, 2, 2));
			o[0].src[1] = uir_imm1(1.0f / SGX_DEPTH_SCALE);
			depth_insn(&o[1], UIR_MAD, t0, 0x1, 3);
			o[1].src[0] = uir_swz(v, UIR_SWZ(1, 1, 1, 1));
			o[1].src[1] = uir_imm1(256.0f / SGX_DEPTH_SCALE);
			o[1].src[2] = uir_reg(UIR_REG_VIRT, t0);
			depth_insn(&o[2], UIR_MAD, t0, 0x1, 3);
			o[2].src[0] = uir_swz(v, UIR_SWZ_XXXX);
			o[2].src[1] = uir_imm1(65536.0f / SGX_DEPTH_SCALE);
			o[2].src[2] = uir_reg(UIR_REG_VIRT, t0);
			/* The whole depth is assembled in a register of its
			 * own and moved back over the texel, rather than
			 * permuting the texel where it lies: reading and
			 * writing one register under a swizzle is the
			 * write-after-read the backend has to break up. */
			depth_insn(&o[3], UIR_MOV, n.dst.index, 0x7, 1);
			o[3].src[0] = uir_swz(uir_reg(UIR_REG_VIRT, t0),
					      UIR_SWZ_XXXX);
			depth_insn(&o[4], UIR_MOV, n.dst.index, 0x8, 1);
			o[4].src[0] = uir_imm1(1.0f);
			if (out.cls != UIR_REG_VIRT) {
				depth_insn(&o[5], UIR_MOV, 0, 0xf, 1);
				o[5].dst = out;
				o[5].src[0] = v;
			}
		}
		s->insns[--w] = n;
	}
	free(outv);
	return 0;
}

/* The view's swizzle, applied to what the part fetched. Held while a program
 * is compiled, the same way the sRGB mask is. */
static uint16_t *sgx_swz_units_arr;
static unsigned sgx_swz_units_n;

void sgx_shader_swz_units(const uint16_t *swz, unsigned n)
{
	unsigned i;

	if (n > sgx_swz_units_n) {
		uint16_t *p = realloc(sgx_swz_units_arr, n * sizeof *p);

		if (!p)
			return;
		sgx_swz_units_arr = p;
	}
	sgx_swz_units_n = n;
	for (i = 0; i < n; i++)
		sgx_swz_units_arr[i] = swz ? swz[i] : SGX_SWZ_IDENTITY;
}

static int swz_any_nonidentity(void)
{
	unsigned i;

	for (i = 0; i < sgx_swz_units_n; i++)
		if (sgx_swz_units_arr[i] != SGX_SWZ_IDENTITY)
			return 1;
	return 0;
}

static unsigned swz_of_unit(const uint16_t *k, unsigned n, unsigned u)
{
	return u < n ? k[u] : (unsigned)SGX_SWZ_IDENTITY;
}

/* The texel class of each unit's view, held for the compile the same way. */
static unsigned char *sgx_cls_units_arr;
static unsigned sgx_cls_units_n;

void sgx_shader_cls_units(const unsigned char *cls, unsigned n)
{
	unsigned i;

	if (n > sgx_cls_units_n) {
		unsigned char *p = realloc(sgx_cls_units_arr, n);

		if (!p)
			return;
		sgx_cls_units_arr = p;
	}
	sgx_cls_units_n = n;
	for (i = 0; i < n; i++)
		sgx_cls_units_arr[i] = cls ? cls[i] : 0;
}

static unsigned cls_of_unit(const unsigned char *k, unsigned n, unsigned u)
{
	return u < n ? k[u] : 0u;
}

int sgx_shader_cls_differs(const struct sgx_shader *sh,
			   const unsigned char *cls, unsigned n)
{
	unsigned i;

	if (!sh || !sh->sampler_mask)
		return 0;
	for (i = 0; i < n || i < sh->ncls_key; i++) {
		if (i >= 32 || !((sh->sampler_mask >> i) & 1u))
			continue;
		if (cls_of_unit(cls, n, i) !=
		    cls_of_unit(sh->cls_key, sh->ncls_key, i))
			return 1;
	}
	return 0;
}

/* The units that wrap to a border colour, held for the compile the same way. */
static struct sgx_border_unit *sgx_border_arr;
static unsigned sgx_border_n;

void sgx_shader_border_units(const struct sgx_border_unit *b, unsigned n)
{
	if (n > sgx_border_n || !sgx_border_arr) {
		struct sgx_border_unit *p = n ?
			realloc(sgx_border_arr, n * sizeof *p) : NULL;

		if (n && !p)
			return;
		if (p)
			sgx_border_arr = p;
	}
	sgx_border_n = b ? n : 0;
	if (sgx_border_n)
		memcpy(sgx_border_arr, b, n * sizeof *b);
}

static const struct sgx_border_unit *border_of_unit(
	const struct sgx_border_unit *k, unsigned n, unsigned u)
{
	static const struct sgx_border_unit none;

	return u < n ? &k[u] : &none;
}

int sgx_shader_border_differs(const struct sgx_shader *sh,
			      const struct sgx_border_unit *b, unsigned n)
{
	unsigned i;

	if (!sh || !sh->sampler_mask)
		return 0;
	for (i = 0; i < n || i < sh->nborder_key; i++) {
		if (i >= 32 || !((sh->sampler_mask >> i) & 1u))
			continue;
		if (memcmp(border_of_unit(b, n, i),
			   border_of_unit(sh->border_key, sh->nborder_key, i),
			   sizeof *b))
			return 1;
	}
	return 0;
}

static void border_insn(struct uir_insn *o, enum uir_op op, uint32_t dst,
			unsigned mask, unsigned nsrc)
{
	memset(o, 0, sizeof *o);
	o->op = op;
	o->type = UIR_F32;
	o->dst = uir_reg(UIR_REG_VIRT, dst);
	o->writemask = (uint8_t)mask;
	o->nsrc = nsrc;
}

static const struct sgx_border_unit *border_site(const struct uir_insn *n,
						 const struct sgx_border_unit *b,
						 unsigned nb)
{
	unsigned j;

	/* Not a projected one: taken off the iterator it samples for itself,
	 * and a sampled set hands the program its coordinate pair only - the
	 * projector reads as zero. The iterator divides it on the way in. */
	if (n->op != UIR_TEX && n->op != UIR_TEXLOD && n->op != UIR_TEXBIAS)
		return NULL;
	for (j = 0; j < n->nsrc; j++)
		if (n->src[j].cls == UIR_REG_SAMPLER)
			return n->src[j].index < nb &&
			       b[n->src[j].index].axes ?
			       &b[n->src[j].index] : NULL;
	return NULL;
}

/* Native integers, SGX_INTEGERS=1 until they are measured: the part builds
 * them from 16-bit multiply-adds and bitwise ops, see work/int32. */
int sgx_integers(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("SGX_INTEGERS");

		on = e && *e && *e != '0';
	}
	return on;
}

/* The view sizes a texture size query is folded to, held for the compile the
 * same way: SGX_TXQ_DW floats a unit. */
static float *sgx_txq_arr;
static unsigned sgx_txq_n;

void sgx_shader_txq_sizes(const float *sz, unsigned n)
{
	if (n > sgx_txq_n || !sgx_txq_arr) {
		float *p = n ? realloc(sgx_txq_arr,
				       n * SGX_TXQ_DW * sizeof *p) : NULL;

		if (n && !p)
			return;
		if (p)
			sgx_txq_arr = p;
	}
	sgx_txq_n = sz ? n : 0;
	if (sgx_txq_n)
		memcpy(sgx_txq_arr, sz, n * SGX_TXQ_DW * sizeof *sz);
}

static const float *txq_of_unit(const float *k, unsigned n, unsigned u)
{
	static const float none[SGX_TXQ_DW];

	return u < n ? &k[u * SGX_TXQ_DW] : none;
}

int sgx_shader_txq_differs(const struct sgx_shader *sh, const float *sz,
			   unsigned n)
{
	unsigned i;

	if (!sh || !sh->txq_mask)
		return 0;
	for (i = 0; i < 32; i++)
		if (((sh->txq_mask >> i) & 1u) &&
		    memcmp(txq_of_unit(sz, n, i),
			   txq_of_unit(sh->txq_key, sh->ntxq_key, i),
			   SGX_TXQ_DW * sizeof *sz))
			return 1;
	return 0;
}

/* Each texture size query becomes a move of the queried unit's size at the
 * level asked for; the units go to *mask. Returns the queries folded, or -1
 * for a level that is not a constant. */
static int sgx_txq_fold(struct uir_shader *s, const float *sz, unsigned nsz,
			int ints, uint32_t *mask)
{
	size_t r;
	int sites = 0;

	*mask = 0;
	for (r = 0; s && r < s->ninsns; r++) {
		struct uir_insn *n = &s->insns[r];
		const float *k;
		unsigned j, u = 0, lod = 0, q;
		float v[SGX_TXQ_DW];

		if (n->op != UIR_TXQ)
			continue;
		for (j = 0; j < n->nsrc; j++)
			if (n->src[j].cls == UIR_REG_SAMPLER)
				u = n->src[j].index;
		if (n->src[0].cls != UIR_REG_IMM || u >= 32)
			return -1;
		/* the level is the channel the operand's swizzle selects */
		q = n->src[0].swizzle & 3u;
		lod = ints ? n->src[0].immu[q] : (unsigned)n->src[0].imm[q];
		k = txq_of_unit(sz, nsz, u);
		for (q = 0; q < 3; q++) {
			unsigned e = (unsigned)k[q] >> (lod < 32 ? lod : 31);

			v[q] = (float)(k[q] > 0.0f && !e ? 1u : e);
		}
		v[3] = k[3];
		if (getenv("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: txq: unit %u level %u folds "
				"to %g %g %g %g\n", u, lod, v[0], v[1], v[2],
				v[3]);
		*mask |= 1u << u;
		n->op = UIR_MOV;
		n->nsrc = 1;
		n->src[0] = uir_imm4(v[0], v[1], v[2], v[3]);
		if (ints) {
			for (q = 0; q < SGX_TXQ_DW; q++)
				n->src[0].immu[q] = (uint32_t)v[q];
			n->type = UIR_I32;
		} else {
			n->type = UIR_F32;
		}
		sites++;
	}
	return sites;
}

/* Instructions a border site adds: the coordinate, the clamp, the per-axis
 * weight and its product, and the mix after the sample. */
static unsigned border_cost(const struct uir_insn *n,
			    const struct sgx_border_unit *u)
{
	(void)n;
	return 2u +
	       (u->linear && u->clamp ? (u->rect ? 2u : 1u) : 0u) +
	       3u + 2u + 2u;
}

/* Each sample of a border unit is followed by texel * w + border * (1 - w),
 * w the share of the footprint inside the texture: per axis 0.5 + size *
 * min(u, 1 - u) clamped to [0, 1] when filtered - exact for bilinear at one
 * level, the corners included - and u in [0, 1) when not. Returns the sites
 * rewritten, or -1. */
static int sgx_border_wrap(struct uir_shader *s,
			   const struct sgx_border_unit *b, unsigned nb)
{
	size_t r, w, add = 0;
	int sites = 0;

	if (!nb || !s)
		return 0;
	for (r = 0; r < s->ninsns; r++) {
		const struct sgx_border_unit *u = border_site(&s->insns[r], b, nb);

		if (u) {
			add += border_cost(&s->insns[r], u);
			sites++;
		}
	}
	if (!add)
		return 0;
	w = s->ninsns;
	for (r = 0; r < add; r++)
		if (!uir_emit(s, UIR_MOV))
			return -1;
	r = w;
	w = s->ninsns;
	while (r > 0) {
		struct uir_insn n = s->insns[--r];
		const struct sgx_border_unit *u = border_site(&n, b, nb);
		unsigned cost, k = 0, axes, sm = 0;
		uint32_t t, v, ww, tt;
		struct uir_ref dst = n.dst, lim, scl;
		uint8_t mask = n.writemask, sat = n.saturate;
		struct uir_insn *o;

		if (!u) {
			s->insns[--w] = n;
			continue;
		}
		cost = border_cost(&n, u);
		t = uir_alloc_virt(s);
		v = uir_alloc_virt(s);
		ww = uir_alloc_virt(s);
		tt = uir_alloc_virt(s);
		axes = u->linear ? u->axes : (u->axes & ~u->clamp);
		/* The mix after the sample, which now writes a temporary. */
		w -= 2;
		o = &s->insns[w];
		border_insn(&o[0], UIR_ADD, v, 0xf, 2);
		o[0].src[0] = uir_reg(UIR_REG_VIRT, tt);
		o[0].src[1] = uir_imm4(-u->rgba[0], -u->rgba[1], -u->rgba[2],
				       -u->rgba[3]);
		border_insn(&o[1], UIR_MAD, 0, mask, 3);
		o[1].dst = dst;
		o[1].saturate = sat;
		o[1].src[0] = uir_reg(UIR_REG_VIRT, v);
		o[1].src[1] = uir_swz(uir_reg(UIR_REG_VIRT, ww), 0x00);

		o[1].src[2] = uir_imm4(u->rgba[0], u->rgba[1], u->rgba[2],
				       u->rgba[3]);
		n.dst = uir_reg(UIR_REG_VIRT, tt);
		n.writemask = 0xf;
		n.saturate = 0;
		s->insns[--w] = n;
		w -= cost - 2u;
		o = &s->insns[w];
		/* The coordinate as the sample reads it. */
		border_insn(&o[k], UIR_MOV, t, 0xf, 1);
		o[k++].src[0] = n.src[0];
		if (u->linear && u->clamp && u->rect) {
			border_insn(&o[k], UIR_MAX, t, u->clamp, 2);
			o[k].src[0] = uir_reg(UIR_REG_VIRT, t);
			o[k++].src[1] = uir_imm1(0.0f);
			border_insn(&o[k], UIR_MIN, t, u->clamp, 2);
			o[k].src[0] = uir_reg(UIR_REG_VIRT, t);
			o[k++].src[1] = uir_imm4(u->size[0], u->size[1],
						 u->size[2], 1.0f);
		} else if (u->linear && u->clamp) {
			border_insn(&o[k], UIR_MOV, t, u->clamp, 1);
			o[k].saturate = 1;
			o[k++].src[0] = uir_reg(UIR_REG_VIRT, t);
		}
		border_insn(&o[k], UIR_MOV, ww, 0xf, 1);
		o[k++].src[0] = uir_imm1(1.0f);
		sm = axes ? axes : 0x1;
		/* The coordinate's extent: one, or the size in texels for a
		 * rectangle, whose coordinates are unnormalised. */
		lim = u->rect ? uir_imm4(u->size[0], u->size[1], u->size[2],
					 1.0f) : uir_imm1(1.0f);
		scl = u->rect ? uir_imm1(1.0f) :
		      uir_imm4(u->size[0], u->size[1], u->size[2], 1.0f);
		if (u->linear) {
			border_insn(&o[k], UIR_MAD, v, sm, 3);
			o[k].src[0] = uir_reg(UIR_REG_VIRT, t);
			o[k].src[1] = uir_imm1(-1.0f);
			o[k++].src[2] = lim;
			border_insn(&o[k], UIR_MIN, v, sm, 2);
			o[k].src[0] = uir_reg(UIR_REG_VIRT, t);
			o[k++].src[1] = uir_reg(UIR_REG_VIRT, v);
			border_insn(&o[k], UIR_MAD, axes ? ww : v, sm, 3);
			o[k].saturate = 1;
			o[k].src[0] = uir_reg(UIR_REG_VIRT, v);
			o[k].src[1] = scl;
			o[k++].src[2] = uir_imm1(0.5f);
		} else {
			border_insn(&o[k], UIR_SGE, v, sm, 2);
			o[k].src[0] = uir_reg(UIR_REG_VIRT, t);
			o[k++].src[1] = uir_imm1(0.0f);
			border_insn(&o[k], UIR_SLT, t, sm, 2);
			o[k].src[0] = uir_reg(UIR_REG_VIRT, t);
			o[k++].src[1] = lim;
			border_insn(&o[k], UIR_MUL, axes ? ww : v, sm, 2);
			o[k].src[0] = uir_reg(UIR_REG_VIRT, v);
			o[k++].src[1] = uir_reg(UIR_REG_VIRT, t);
		}
		/* The product over the axes, into x. */
		border_insn(&o[k], UIR_MUL, ww, 0x1, 2);
		o[k].src[0] = uir_swz(uir_reg(UIR_REG_VIRT, ww), 0x00);
		o[k++].src[1] = uir_swz(uir_reg(UIR_REG_VIRT, ww), 0x55);
		border_insn(&o[k], UIR_MUL, ww, 0x1, 2);
		o[k].src[0] = uir_swz(uir_reg(UIR_REG_VIRT, ww), 0x00);
		o[k++].src[1] = uir_swz(uir_reg(UIR_REG_VIRT, ww), 0xaa);
		if (k != cost - 2u)
			return -1;
	}
	return sites;
}

/* Which state block a unit's sample reads first, and how many planes the
 * program was built to sample there. A unit past the ones the program names
 * - a bound view the program never reads - gets a block of its own behind
 * the last, so writing its descriptor lands nowhere the code reads from. */
static unsigned smp_unit_slot(const struct sgx_shader *sh, unsigned unit,
			      unsigned *nchunks)
{
	unsigned n = 1, slot;

	if (sh && sh->smp_slot && unit < sh->nsamp) {
		slot = sh->smp_slot[unit];
		n = (unit + 1u < sh->nsamp ? sh->smp_slot[unit + 1] :
					     sh->nsmp_slots) - slot;
		if (!n)
			n = 1;
	} else {
		slot = (sh ? sh->nsmp_slots : 0u) +
		       (unit - (sh ? sh->nsamp : 0u));
	}
	if (nchunks)
		*nchunks = n;
	return slot;
}

unsigned sgx_shader_smp_reg(const struct sgx_shader *sh, unsigned unit,
			    unsigned chunk, unsigned nu, unsigned *nchunks)
{
	static int no_base = -1;
	unsigned base;

	if (nchunks)
		*nchunks = 1;
	if (!sh)
		return 0;
	/* What the backend reported, which is where its SMP instructions
	 * actually read. Zero is a base - a program with no uniforms puts
	 * its first block at sa0 - so what says the backend reported a
	 * layout is that it laid slots down at all, not that the base is
	 * non-zero. Deriving it here instead got ioquake3's menu wrong both
	 * ways, and the float textures four registers wrong. A per-draw
	 * path, so the switch is read once. */
	if (no_base < 0)
		no_base = getenv("SGX_NO_SMP_BASE") != NULL;
	if (sh->nsmp_slots && !no_base)
		base = sh->smp_base;
	else if (sh->pool_base >= nu * 4u)
		base = sh->pool_base - nu * 4u;
	else
		base = sh->nuniform * 4u;
	return base + SGX_SMP_SLOT_REGS *
		      (smp_unit_slot(sh, unit, nchunks) + chunk);
}

int sgx_shader_cmp_differs(const struct sgx_shader *sh, const uint32_t *cmp,
			   unsigned n)
{
	unsigned i;

	if (!sh || !sh->src_nir)
		return 0;
	for (i = 0; i < n || i < sh->ncmp_key; i++) {
		uint32_t a = i < n ? cmp[i] : 0u;
		uint32_t b = i < sh->ncmp_key ? sh->cmp_key[i] : 0u;

		if (i >= 32 || !((sh->shadow_mask >> i) & 1u))
			continue;
		if (a != b)
			return 1;
	}
	return 0;
}

/* The sampler a texture instruction reads, and whether its view asks for
 * anything other than the four channels in order. */
static int swz_site(const struct uir_insn *n, const uint16_t *k, unsigned nk,
		    unsigned *key)
{
	unsigned j;

	if (n->op != UIR_TEX && n->op != UIR_TEXPROJ && n->op != UIR_TEXLOD &&
	    n->op != UIR_TEXBIAS)
		return 0;
	for (j = 0; j < n->nsrc; j++)
		if (n->src[j].cls == UIR_REG_SAMPLER) {
			*key = swz_of_unit(k, nk, n->src[j].index);
			return *key != SGX_SWZ_IDENTITY;
		}
	return 0;
}

/* Which destination channels come from the sample, which are constant, and
 * the swizzle that gathers the sampled ones. */
static void swz_masks(unsigned key, unsigned *tex, unsigned *zero,
		      unsigned *one, uint8_t *perm)
{
	unsigned i;

	*tex = *zero = *one = 0;
	*perm = 0;
	for (i = 0; i < 4; i++) {
		unsigned c = SGX_SWZ_CHAN(key, i);

		if (c == SGX_SWZ_ZERO) {
			*zero |= 1u << i;
		} else if (c == SGX_SWZ_ONE) {
			*one |= 1u << i;
		} else {
			*tex |= 1u << i;
			*perm |= (uint8_t)(c << (i * 2));
		}
	}
}

static void swz_insn(struct uir_insn *o, struct uir_ref dst, unsigned mask)
{
	memset(o, 0, sizeof *o);
	o->op = UIR_MOV;
	o->type = UIR_F32;
	o->dst = dst;
	o->writemask = (uint8_t)mask;
	o->nsrc = 1;
}

/* Returns 0, or -1 if a swizzled sample writes somewhere this cannot rewrite.
 *
 * The gather goes through a fresh register rather than permuting the sample
 * in place: reading and writing one register under a swizzle is the
 * write-after-read the backend has to break up, and there is no reason to
 * hand it that when a move costs the same. */
static int sgx_swz_apply(struct uir_shader *s, const uint16_t *k, unsigned nk)
{
	size_t r, w, add = 0;
	unsigned key;

	/* Rebuild but insert nothing, to tell the two apart when a swizzle
	 * makes something render wrongly. */
	if (!s || !k || !nk || getenv("SGX_SWZ_NOCODE"))
		return 0;
	for (r = 0; r < s->ninsns; r++)
		if (swz_site(&s->insns[r], k, nk, &key)) {
			unsigned tex, zero, one;
			uint8_t perm;

			swz_masks(key, &tex, &zero, &one, &perm);
			add += (tex ? 1u : 0u) + (zero ? 1u : 0u) +
			       (one ? 1u : 0u);
		}
	if (!add)
		return 0;

	/* Reserve the room through the shader's own growth, then fill from the
	 * back so nothing is overwritten before it has been moved. */
	w = s->ninsns;
	for (r = 0; r < add; r++)
		if (!uir_emit(s, UIR_MOV))
			return -1;
	r = w;
	w = s->ninsns;
	while (r > 0) {
		struct uir_insn n = s->insns[--r];

		if (swz_site(&n, k, nk, &key)) {
			unsigned tex, zero, one, cnt;
			struct uir_ref dst = n.dst, t;
			struct uir_insn *o;
			uint8_t perm;

			swz_masks(key, &tex, &zero, &one, &perm);
			cnt = (tex ? 1u : 0u) + (zero ? 1u : 0u) +
			      (one ? 1u : 0u);
			/* The sample is redirected into a register of its own
			 * and the moves write where it was going. That is what
			 * lets this rewrite a sample straight into the colour
			 * output - "gl_FragColor = texture2D(...)" - which is
			 * the commonest shape of all and cannot be permuted in
			 * place. */
			t = uir_reg(UIR_REG_VIRT, uir_alloc_virt(s));
			n.dst = t;
			n.writemask = 0xf;
			w -= cnt;
			o = &s->insns[w];
			if (tex) {
				swz_insn(&o[0], dst, tex);
				o[0].src[0] = uir_swz(t, perm);
				o++;
			}
			if (zero) {
				swz_insn(&o[0], dst, zero);
				o[0].src[0] = uir_imm1(0.0f);
				o++;
			}
			if (one) {
				swz_insn(&o[0], dst, one);
				o[0].src[0] = uir_imm1(1.0f);
			}
		}
		s->insns[--w] = n;
	}
	return 0;
}

int sgx_shader_swz_differs(const struct sgx_shader *sh, const uint16_t *swz,
			   unsigned n)
{
	unsigned i;

	if (!sh || !sh->sampler_mask)
		return 0;
	for (i = 0; i < n || i < sh->nswz_key; i++) {
		if (i >= 32 || !((sh->sampler_mask >> i) & 1u))
			continue;
		/* A shadow sampler's swizzle went into its comparison's
		 * lowering, ahead of this; here it reads as the identity. */
		if (i < sh->ncmp_key && sh->cmp_key[i])
			continue;
		if (swz_of_unit(swz, n, i) !=
		    swz_of_unit(sh->swz_key, sh->nswz_key, i))
			return 1;
	}
	return 0;
}

/* The record's colour slot goes out blue first.
 *
 * The frame's iterator packs the colour slot's four floats into one 8888
 * dword, first float into the low byte, and an A8R8G8B8 target reads that
 * byte as blue - so the draw module writes its record z,y,x,w
 * (sgx_pipe_vbuf.c, measured). A hardware vertex program writes the slot in
 * the order the shader computed it, which put red in the low byte instead
 * and swapped red and blue on every draw the part transformed. The fragment
 * stage reads one convention for both paths, so the swap belongs here.
 *
 * The colour output is renamed to a virtual register and a closing move
 * permutes it, rather than the writes being permuted in place: only a
 * component-wise operation can carry the permutation in its own operands,
 * and what writes the slot is not restricted to those. */
static int sgx_vs_colour_bgra(struct uir_shader *s, uint32_t out_index)
{
	size_t i, at, orig;
	unsigned mask = 0;
	uint32_t t;
	struct uir_insn *n;

	for (i = 0; i < s->ninsns; i++)
		if (s->insns[i].dst.cls == UIR_REG_OUT &&
		    s->insns[i].dst.index == out_index)
			mask |= s->insns[i].writemask;
	if (!mask)
		return 0;

	t = uir_alloc_virt(s);
	for (i = 0; i < s->ninsns; i++) {
		struct uir_insn *o = &s->insns[i];
		unsigned k;

		if (o->dst.cls == UIR_REG_OUT && o->dst.index == out_index) {
			o->dst.cls = UIR_REG_VIRT;
			o->dst.index = t;
		}
		for (k = 0; k < o->nsrc; k++)
			if (o->src[k].cls == UIR_REG_OUT &&
			    o->src[k].index == out_index) {
				o->src[k].cls = UIR_REG_VIRT;
				o->src[k].index = t;
			}
	}

	orig = s->ninsns;
	at = orig;
	while (at > 0 && s->insns[at - 1].op == UIR_EMIT)
		at--;
	if (!uir_emit(s, UIR_MOV))
		return -1;
	memmove(&s->insns[at + 1], &s->insns[at],
		(orig - at) * sizeof s->insns[0]);
	n = &s->insns[at];
	memset(n, 0, sizeof *n);
	n->op = UIR_MOV;
	n->type = UIR_F32;
	n->dst = uir_reg(UIR_REG_OUT, out_index);
	/* x and z trade places, so the channels written trade with them. */
	n->writemask = (uint8_t)((mask & 0xau) | ((mask & 1u) << 2) |
				 ((mask >> 2) & 1u));
	n->nsrc = 1;
	n->src[0] = uir_swz(uir_reg(UIR_REG_VIRT, t), UIR_SWZ(2, 1, 0, 3));
	return 0;
}

/* Whether temporary t, channel mask m, is read by a MUL whose result reaches
 * a TRUNC or FLR: an integer division the front end lowered to a*rcp(b). */
static int div_rcp_use(const struct tgsi_insn *in, unsigned n, unsigned from,
		       unsigned t, unsigned m)
{
	unsigned i, j, k, q;

	for (i = from; i < n; i++) {
		if (in[i].opcode != 7 || in[i].dst.file != TGSI_F_TEMPORARY)
			continue;
		for (j = 0; j < in[i].nsrc && j < 4; j++) {
			const struct tgsi_src *r = &in[i].src[j];
			int reads = 0;

			if (r->file != TGSI_F_TEMPORARY || r->index != t)
				continue;
			for (q = 0; q < 4; q++)
				if ((in[i].dst.writemask >> q) & 1)
					reads |= m >> ((r->swizzle >> (2 * q)) & 3) & 1;
			if (!reads)
				continue;
			for (k = i + 1; k < n; k++)
				if ((in[k].opcode == 86 || in[k].opcode == 26) &&
				    in[k].src[0].file == TGSI_F_TEMPORARY &&
				    in[k].src[0].index == in[i].dst.index)
					return 1;
		}
	}
	return 0;
}

/* An integer division without integers is trunc(a * rcp(b)), and a
 * reciprocal at or below 1/b truncates an exact quotient one short: 59/59
 * came out 0 (fs-op-div-ivec3). Such a reciprocal gets a Newton step and is
 * nudged up two ulps, so the product lands on or just above the quotient.
 * Returns a new array, or NULL when the program has no such division. */
static struct tgsi_insn *div_rcp_refine(const struct tgsi_insn *in, unsigned n,
					unsigned *nout)
{
	struct tgsi_insn *o;
	unsigned i, k = 0, hits = 0, scratch = 0;

	for (i = 0; i < n; i++) {
		unsigned j;

		if (in[i].dst.file == TGSI_F_TEMPORARY &&
		    in[i].dst.index >= scratch)
			scratch = in[i].dst.index + 1;
		for (j = 0; j < in[i].nsrc && j < 4; j++)
			if (in[i].src[j].file == TGSI_F_TEMPORARY &&
			    in[i].src[j].index >= scratch)
				scratch = in[i].src[j].index + 1;
	}
	for (i = 0; i < n; i++)
		if (in[i].opcode == 3 && in[i].dst.file == TGSI_F_TEMPORARY &&
		    !(i + 1 < n && in[i + 1].opcode == 16 &&
		      in[i + 1].dst.index == scratch) &&
		    div_rcp_use(in, n, i + 1, in[i].dst.index,
				in[i].dst.writemask))
			hits++;
	if (!hits || getenv("SGX_NO_DIV_RCP"))
		return NULL;
	o = calloc(n + 3u * 4u * hits, sizeof *o);
	if (!o)
		return NULL;
	for (i = 0; i < n; i++) {
		unsigned c;

		o[k++] = in[i];
		if (in[i].opcode != 3 || in[i].dst.file != TGSI_F_TEMPORARY ||
		    !div_rcp_use(in, n, i + 1, in[i].dst.index,
				 in[i].dst.writemask))
			continue;
		for (c = 0; c < 4; c++) {
			struct tgsi_insn m;
			unsigned char rep = (unsigned char)(c * 0x55u);

			if (!((in[i].dst.writemask >> c) & 1))
				continue;
			/* e = 1 - b*r */
			memset(&m, 0, sizeof m);
			m.opcode = 16;
			m.nsrc = 3;
			m.dst.file = TGSI_F_TEMPORARY;
			m.dst.index = scratch;
			m.dst.writemask = (unsigned char)(1u << c);
			m.src[0] = in[i].src[0];
			m.src[0].negate = !m.src[0].negate;
			m.src[1].file = TGSI_F_TEMPORARY;
			m.src[1].index = in[i].dst.index;
			m.src[1].swizzle = rep;
			m.src[2].file = TGSI_F_IMMEDIATE;
			m.src[2].swizzle = 0xe4;
			m.src[2].imm[0] = m.src[2].imm[1] = 1.0f;
			m.src[2].imm[2] = m.src[2].imm[3] = 1.0f;
			o[k++] = m;
			/* r = r + r*e */
			m.dst.index = in[i].dst.index;
			m.src[0] = m.src[1];
			m.src[1].index = scratch;
			m.src[2] = m.src[0];
			o[k++] = m;
			/* two ulps up */
			memset(&m.src[1], 0, sizeof m.src[1]);
			m.opcode = 7;
			m.nsrc = 2;
			m.src[1].file = TGSI_F_IMMEDIATE;
			m.src[1].swizzle = 0xe4;
			{
				uint32_t b = 0x3f800002u;
				float f;

				memcpy(&f, &b, sizeof f);
				m.src[1].imm[0] = m.src[1].imm[1] = f;
				m.src[1].imm[2] = m.src[1].imm[3] = f;
			}
			memset(&m.src[2], 0, sizeof m.src[2]);
			o[k++] = m;
		}
	}
	*nout = k;
	return o;
}

static enum sgx_shader_status
from_tgsi_io(struct sgx_shader *sh, int stage, const struct tgsi_insn *insns,
	     unsigned n, const struct uir_binding *bindings,
	     unsigned nbindings, const struct tgsi_io *io, char *err,
	     unsigned errn);

enum sgx_shader_status
sgx_shader_from_tgsi_io(struct sgx_shader *sh, int stage,
			const struct tgsi_insn *insns, unsigned n,
			const struct uir_binding *bindings, unsigned nbindings,
			const struct tgsi_io *io, char *err, unsigned errn)
{
	unsigned rn = 0;
	struct tgsi_insn *r = insns && n ? div_rcp_refine(insns, n, &rn) : NULL;
	enum sgx_shader_status st;

	st = from_tgsi_io(sh, stage, r ? r : insns, r ? rn : n, bindings,
			  nbindings, io, err, errn);
	free(r);
	return st;
}

static enum sgx_shader_status
from_tgsi_io(struct sgx_shader *sh, int stage, const struct tgsi_insn *insns,
	     unsigned n, const struct uir_binding *bindings,
	     unsigned nbindings, const struct tgsi_io *io, char *err,
	     unsigned errn)
{
	struct uir_shader *s;
	uint32_t tex_smp[16];
	/* As tex_smp, but only for a sampler whose coordinate is the input
	 * itself rather than something computed from it. */
	uint32_t tex_dsmp[16];
	unsigned char tex_direct[16];
	unsigned io_nin;
	int smp_and_read;
	struct uir_codegen_opts opts;
	struct uir_codegen_result res;
	char cgerr[256] = "";
	unsigned at = 0, i, d = 0, has_tex = 0, ntemp = 0;
	unsigned *temp_in;
	unsigned char *tex_class = NULL, *tex_chunks = NULL;
	int wide_texel = 0;
	int npot_sites = 0;
	int border_sites = 0;
	enum tgsi_xlat_status xs;
	int rc = -1, regrow = 1;

	if (!sh || !insns || !n)
		return SGX_SHADER_TRANSLATE_FAILED;
	/* Recompiling into the same object must not leak the last buffer, and
	 * must not drop the source it would be rebuilt from again. */
	{
		struct tgsi_insn *keep_insns = sh->src_insns;
		struct tgsi_io *keep_io = sh->src_io;
		unsigned keep_n = sh->src_n;
		uint16_t *keep_swz = sh->swz_key;
		unsigned keep_nswz = sh->nswz_key;
		unsigned char *keep_cls = sh->cls_key;
		unsigned keep_ncls = sh->ncls_key;
		struct sgx_border_unit *keep_border = sh->border_key;
		unsigned keep_nborder = sh->nborder_key;
		float *keep_txq = sh->txq_key;
		unsigned keep_ntxq = sh->ntxq_key;
		uint32_t *keep_cmp = sh->cmp_key;
		unsigned keep_ncmp = sh->ncmp_key;
		void *keep_nir = sh->src_nir;
		unsigned keep_shadow = sh->shadow_mask;
		unsigned keep_clamp = sh->clamp_key;

		sgx_shader_fini(sh);
		memset(sh, 0, sizeof(*sh));
		sh->src_insns = keep_insns;
		sh->src_io = keep_io;
		sh->src_n = keep_n;
		sh->swz_key = keep_swz;
		sh->nswz_key = keep_nswz;
		sh->cls_key = keep_cls;
		sh->ncls_key = keep_ncls;
		sh->border_key = keep_border;
		sh->nborder_key = keep_nborder;
		sh->txq_key = keep_txq;
		sh->ntxq_key = keep_ntxq;
		sh->cmp_key = keep_cmp;
		sh->ncmp_key = keep_ncmp;
		sh->src_nir = keep_nir;
		sh->shadow_mask = keep_shadow;
		sh->clamp_key = keep_clamp;
	}
	sh->srgb_key = sgx_srgb_mask;
	sh->depth_key = sgx_depth_mask;
	sh->npot_key = sgx_npot_mask;
	if (sgx_border_n > sh->nborder_key) {
		struct sgx_border_unit *p = realloc(sh->border_key,
						    sgx_border_n * sizeof *p);

		if (!p)
			return SGX_SHADER_TRANSLATE_FAILED;
		sh->border_key = p;
	}
	sh->nborder_key = sgx_border_n;
	if (sgx_border_n)
		memcpy(sh->border_key, sgx_border_arr,
		       sgx_border_n * sizeof *sgx_border_arr);
	if (sgx_txq_n > sh->ntxq_key) {
		float *p = realloc(sh->txq_key,
				   sgx_txq_n * SGX_TXQ_DW * sizeof *p);

		if (!p)
			return SGX_SHADER_TRANSLATE_FAILED;
		sh->txq_key = p;
	}
	sh->ntxq_key = sgx_txq_n;
	if (sgx_txq_n)
		memcpy(sh->txq_key, sgx_txq_arr,
		       sgx_txq_n * SGX_TXQ_DW * sizeof *sgx_txq_arr);
	/* And the texel classes, split into what the backend takes. */
	if (sgx_cls_units_n > sh->ncls_key) {
		unsigned char *p = realloc(sh->cls_key, sgx_cls_units_n);

		if (!p)
			return SGX_SHADER_TRANSLATE_FAILED;
		sh->cls_key = p;
	}
	sh->ncls_key = sgx_cls_units_n;
	if (sgx_cls_units_n) {
		memcpy(sh->cls_key, sgx_cls_units_arr, sgx_cls_units_n);
		tex_class = malloc(sgx_cls_units_n);
		tex_chunks = malloc(sgx_cls_units_n);
		if (!tex_class || !tex_chunks) {
			free(tex_class);
			free(tex_chunks);
			return SGX_SHADER_TRANSLATE_FAILED;
		}
		for (i = 0; i < sgx_cls_units_n; i++) {
			tex_class[i] = (unsigned char)
				SGX_TEXKEY_CLASS(sgx_cls_units_arr[i]);
			tex_chunks[i] = (unsigned char)
				SGX_TEXKEY_CHUNKS(sgx_cls_units_arr[i]);
			if (sgx_cls_units_arr[i])
				wide_texel = 1;
		}
	}
	/* Record the swizzles this form was built for, so a later change of
	 * view is noticed. */
	if (sgx_swz_units_n > sh->nswz_key) {
		uint16_t *p = realloc(sh->swz_key,
				      sgx_swz_units_n * sizeof *p);

		if (!p)
			return SGX_SHADER_TRANSLATE_FAILED;
		sh->swz_key = p;
	}
	if (sgx_swz_units_n) {
		memcpy(sh->swz_key, sgx_swz_units_arr,
		       sgx_swz_units_n * sizeof *sh->swz_key);
		sh->nswz_key = sgx_swz_units_n;
	} else {
		sh->nswz_key = 0;
	}
	sh->stage = stage;
	sh->coord_split_in = -1;
	sh->coord_split_set = -1;

	s = uir_shader_new((enum uir_stage)stage);
	if (!s)
		return SGX_SHADER_TRANSLATE_FAILED;

	xs = tgsi_to_uir(s, insns, n, &at);
	sh->face_in = -1;
	sh->face_key = (unsigned)sgx_face_swap;
	if (xs == TGSI_XLAT_OK && stage == UIR_STAGE_FRAGMENT && io) {
		unsigned q;

		for (q = 0; q < io->nin && q < 16; q++)
			if (io->in_semantic[q] == SGX_SEM_FACE) {
				if (sgx_face_apply(s, q, sgx_face_swap)) {
					uir_shader_free(s);
					return SGX_SHADER_TRANSLATE_FAILED;
				}
				sh->face_in = (int)q;
				break;
			}
	}
	if (xs == TGSI_XLAT_OK && stage == UIR_STAGE_VERTEX && io &&
	    sgx_vs_drop_outputs(s, io)) {
		uir_shader_free(s);
		return SGX_SHADER_TRANSLATE_FAILED;
	}
	/* Before the swizzle, which gathers channels: the depth is spread over
	 * three of them until this has put it back together, and a swizzle
	 * that names one would keep a single byte. */
	if (xs == TGSI_XLAT_OK && stage == UIR_STAGE_FRAGMENT &&
	    sgx_depth_mask && sgx_depth_expand(s, sgx_depth_mask)) {
		if (err)
			snprintf(err, errn, "a depth sample does not write a "
				 "register the expansion can rewrite");
		uir_shader_free(s);
		return SGX_SHADER_TRANSLATE_FAILED;
	}
	/* Before the sRGB conversion, so that decoding sees the channel the
	 * texture actually holds rather than a constant the swizzle put there. */
	/* SGX_FS_TRIVIAL, a cost probe: 1 writes a constant colour, 2 keeps
	 * only the first sample, read at an input, and writes it. */
	if (xs == TGSI_XLAT_OK && stage == UIR_STAGE_FRAGMENT &&
	    getenv("SGX_FS_TRIVIAL"))
		sgx_fs_trivial(s, atoi(getenv("SGX_FS_TRIVIAL")));
	if (xs == TGSI_XLAT_OK && stage == UIR_STAGE_FRAGMENT &&
	    sgx_swz_units_n &&
	    sgx_swz_apply(s, sgx_swz_units_arr, sgx_swz_units_n)) {
		if (err)
			snprintf(err, errn, "a swizzled sample does not write "
				 "a register the swizzle can rewrite");
		uir_shader_free(s);
		return SGX_SHADER_TRANSLATE_FAILED;
	}
	if (xs == TGSI_XLAT_OK && stage == UIR_STAGE_FRAGMENT &&
	    sgx_npot_mask) {
		npot_sites = sgx_npot_wrap(s, sgx_npot_mask);
		if (npot_sites < 0) {
			if (err)
				snprintf(err, errn, "a sample of a "
					 "non-power-of-two texture could not "
					 "be given its own wrap");
			uir_shader_free(s);
			return SGX_SHADER_TRANSLATE_FAILED;
		}
	}
	if (xs == TGSI_XLAT_OK && stage == UIR_STAGE_FRAGMENT &&
	    sgx_txq_fold(s, sgx_txq_arr, sgx_txq_n, sgx_integers(),
			 &sh->txq_mask) < 0) {
		if (err)
			snprintf(err, errn, "a texture size query at a level "
				 "that is not a constant");
		uir_shader_free(s);
		return SGX_SHADER_TRANSLATE_FAILED;
	}
	if (xs == TGSI_XLAT_OK && stage == UIR_STAGE_FRAGMENT &&
	    sgx_border_n) {
		border_sites = sgx_border_wrap(s, sgx_border_arr, sgx_border_n);
		if (border_sites < 0) {
			if (err)
				snprintf(err, errn, "a sample of a border "
					 "wrap could not be given its mix");
			uir_shader_free(s);
			return SGX_SHADER_TRANSLATE_FAILED;
		}
	}
	if (xs == TGSI_XLAT_OK && stage == UIR_STAGE_FRAGMENT &&
	    sgx_srgb_mask && sgx_srgb_decode(s, sgx_srgb_mask)) {
		if (err)
			snprintf(err, errn, "an sRGB sample does not write a "
				 "register the conversion can rewrite");
		uir_shader_free(s);
		return SGX_SHADER_TRANSLATE_FAILED;
	}
	if (xs != TGSI_XLAT_OK) {
		if (err)
			snprintf(err, errn, "instruction %u (opcode %u): %s", at,
				 at < n ? insns[at].opcode : 0u,
				 tgsi_xlat_status_name(xs));
		uir_shader_free(s);
		free(tex_class);
		free(tex_chunks);
		return SGX_SHADER_TRANSLATE_FAILED;
	}
	{
		size_t i, j;

		for (i = 0; i < s->ninsns; i++)
			for (j = 0; j < s->insns[i].nsrc; j++)
				if (s->insns[i].src[j].cls == UIR_REG_SAMPLER &&
				    s->insns[i].src[j].index < 32)
					sh->sampler_mask |= 1u <<
						s->insns[i].src[j].index;
	}

	for (i = 0; i < nbindings; i++)
		uir_add_binding(s, &bindings[i]);

	memset(&opts, 0, sizeof(opts));
	/* Unset. Zero is a legal texel base - see uir_codegen_opts. */
	opts.frag_tex_pa_base = -1;
	opts.tex_class = tex_class;
	opts.tex_chunks = tex_chunks;
	opts.ntex_units = sgx_cls_units_n;
	/* The frame delivers the interpolated colour as a packed 8888 dword in
	 * a primary attribute, and the pixel back end reads o0 as that same
	 * dword, so ending a fragment program is a move. Packing it as four
	 * floats produced a flat colour on hardware. */
	/* Note the coordinate operands before translation: after it the sample
	 * is a register read and the coordinate is gone.
	 *
	 * The coordinate is rarely the input itself. The state tracker emits
	 * MOV TEMP, IN[n].xyxw ahead of a TXP to build the projective
	 * coordinate, so a sample's own operands name a temporary and reading
	 * only those found no input at all: nothing was marked sampled, the
	 * frame iterated no coordinate set, and the sample read a register
	 * that was never written - the tiler then waited for a texel that
	 * never arrived. Follow the inputs forward into the temporaries they
	 * reach instead, and take the coordinate's own operand from that. */
	for (i = 0; i < n; i++) {
		unsigned k;

		if (insns[i].dst.file == TGSI_F_TEMPORARY &&
		    insns[i].dst.index + 1 > ntemp)
			ntemp = insns[i].dst.index + 1;
		for (k = 0; k < insns[i].nsrc; k++)
			if (insns[i].src[k].file == TGSI_F_TEMPORARY &&
			    insns[i].src[k].index + 1 > ntemp)
				ntemp = insns[i].src[k].index + 1;
	}
	/* Without it the walk below degrades to the sample's own operands,
	 * which is what the driver did before. */
	temp_in = ntemp ? calloc(ntemp, sizeof *temp_in) : NULL;

	/* Which samplers have already been seen reading each input. */
	memset(tex_smp, 0, sizeof tex_smp);
	memset(tex_dsmp, 0, sizeof tex_dsmp);
	memset(tex_direct, 0, sizeof tex_direct);
	for (i = 0; i < n; i++) {
		unsigned k, reach = 0;

		for (k = 0; k < insns[i].nsrc; k++)
			reach |= tgsi_src_inputs(&insns[i].src[k], temp_in,
						 ntemp);

		/* TEX, TXP and TXL, in Mesa's opcode numbering. */
		if (insns[i].opcode == 52 || insns[i].opcode == 54 ||
		    insns[i].opcode == 72) {
			has_tex = 1;
			for (k = 0; k < insns[i].nsrc; k++) {
				unsigned m = tgsi_src_inputs(&insns[i].src[k],
							     temp_in, ntemp);
				unsigned in = 0;

				if (!m)
					continue;
				while (!(m & (1u << in)))
					in++;
				sh->tex_inputs |= 1u << in;
				/* Two samplers may read one coordinate set,
				 * and each still needs its own issue and its
				 * own texel register, so this counts units
				 * rather than marking the input. */
				/* Distinct samplers, not sample sites: one
				 * sampler read from two branches is one unit,
				 * and counting it twice asked the frame for a
				 * fourth issue it cannot carry - which took
				 * alacritty's whole issue list with it. */
				if (in < 16) {
					unsigned q, smp = 32;

					for (q = 0; q < insns[i].nsrc; q++)
						if (insns[i].src[q].file ==
						    TGSI_F_SAMPLER) {
							smp = insns[i].src[q].
								index;
							break;
						}
					if (smp < 32) {
						if (!(tex_smp[in] &
						      (1u << smp)) &&
						    sh->tex_units[in] < 255) {
							tex_smp[in] |=
								1u << smp;
							sh->tex_units[in]++;
						}
					} else if (sh->tex_units[in] < 255)
						sh->tex_units[in]++;
					/* A coordinate the program computed
					 * takes no iterator of its own, so it
					 * does not make the input a coordinate
					 * two units share. */
					if (smp < 32 &&
					    insns[i].src[k].file ==
					    TGSI_F_INPUT &&
					    !(tex_dsmp[in] & (1u << smp)) &&
					    tex_direct[in] < 255) {
						tex_dsmp[in] |= 1u << smp;
						tex_direct[in]++;
					}
				}
				break;
			}
		}

		if (insns[i].dst.file == TGSI_F_TEMPORARY && temp_in &&
		    insns[i].dst.index < ntemp)
			temp_in[insns[i].dst.index] |= reach;
	}
	free(temp_in);
	temp_in = NULL;

	/* A vertex program's uniforms arrive as primary attributes, DMAed in
	 * by the vertex PDS just past the vertex record - there is no
	 * secondary PDS program on this stage to fill an sa bank. */
	/* Uniforms as immediates when the driver asks for it, otherwise in the
	 * primary attribute bank behind the vertex record. */
	if (sgx_hwtcl_limm_uniforms())
		opts.vtx_uniform_limm = 1;
	else
		opts.vtx_uniform_pa_base = (sgx_hwtcl_sa_uniforms() &&
					    !getenv("SGX_TA_PA_UNI")) ? 0 :
					   SGX_HWTCL_MAT_AO;
	/* The pixel pack has to match whichever record feeds it: the draw
	 * module's carries the colour blue first, a program the part runs
	 * writes it as the shader computed. Which one that is, is a per-frame
	 * decision - a context that falls back mid-run changes it - so it
	 * cannot be settled here, and keying it on the request rather than on
	 * the frame reversed every fragment a fallen-back context drew. The
	 * pack stays on the draw module's order until the fragment program can
	 * be selected per frame. */
	opts.vtx_no_literal_pool = 1;
	if (stage == UIR_STAGE_VERTEX && io && io->nout) {
		if (!sgx_vs_out_slots(io, opts.vtx_out_slot, io->nout)) {
			uir_shader_free(s);
			if (err && errn)
				snprintf(err, errn, "an output has no record "
					 "slot");
			return SGX_SHADER_TRANSLATE_FAILED;
		}
		opts.vtx_out_slots = 1;
		/* The record's width in quads, which is what the MTE emits per
		 * vertex: the backend fills every slot in it the program does
		 * not write. Rounded up, so a width that is not a whole number
		 * of quads still has its last, partly used slot covered. */
		opts.vtx_out_slots_emitted =
			(sgx_hwtcl_record_dwords(0) + 3u) / 4u;
		if (sgx_vtx_have_dw) {
			unsigned q;

			for (q = 0; q < io->nout && q < 16; q++)
				opts.vtx_out_dw[q] = sgx_vtx_dw_of(
					io->out_semantic[q], io->out_index[q],
					opts.vtx_out_slot[q]);
			opts.vtx_out_dwords = 1;
		}
		/* What the MTE emits is decided by the highest slot used, not
		 * by how many outputs there are: they land at o[4 * slot], and
		 * a program writing position and one generic leaves slot 1
		 * empty between them. Group 10 has to name that size or the
		 * fragment task waits for dwords the vertex stage never
		 * sends. */
		{
			unsigned i, top = 0;

			for (i = 0; i < io->nout && i < 16; i++)
				if (opts.vtx_out_slot[i] > top)
					top = opts.vtx_out_slot[i];
			sh->nvtxout = top + 1u;
		}
		/* Off by default. The mismatch it corrects is real and the two
		 * paths disagree in the tree, but no workload that reaches the
		 * part with an iterated colour could be run to confirm the
		 * corrected order on hardware - ioquake3 never takes the
		 * hardware path for a coloured draw. */
		if (getenv("SGX_VS_BGRA")) {
			unsigned i;

			for (i = 0; i < io->nout && i < 16; i++)
				if (opts.vtx_out_slot[i] == 1 &&
				    sgx_vs_colour_bgra(s, i)) {
					uir_shader_free(s);
					if (err && errn)
						snprintf(err, errn, "the "
							 "colour slot could "
							 "not be reordered");
					return SGX_SHADER_TRANSLATE_FAILED;
				}
		}
	}

	/* Only a program that samples gets its colour already packed: the
	 * texture unit hands the texel over as a primary attribute in that
	 * form, so moving it to the output is the whole program. One that
	 * computes its colour holds four floats instead and has to be packed
	 * properly, which is what a constant-coloured program does - and what
	 * it used to get wrong, writing the bit pattern of a float into the
	 * pixel. */
	/* Whether the output is already a packed 8888 dword, or four floats
	 * that still have to be packed.
	 *
	 * The frame's iterator hands the interpolated colour over as one
	 * packed dword in pa0, and the texture unit delivers a texel the same
	 * way. So a program that only moves one of those to its output is
	 * already packed - treating it as four floats reads the bit pattern of
	 * the dword as a float and saturates, which is what made lit geometry
	 * come out per-fragment black or fully saturated instead of shaded.
	 *
	 * A program that *computes* its colour - from a uniform, a constant,
	 * arithmetic - holds four real floats and must be packed properly.
	 * Claiming it was already packed sent the bit pattern of a float to
	 * the pixel back end, which is how a red uniform arrived as 0x80.
	 *
	 * So: packed if the program samples, or if it is a pass-through of an
	 * input to the output. Anything else packs. */
	/* Packed only when nothing computes: a program that samples into a
	 * temporary and then does arithmetic holds floats, and claiming those
	 * were already packed sends a float's bit pattern to the pixel. */
	/* A view swizzle is applied after the TGSI was read: its moves permute
	 * float channels, so the texel cannot go out as the dword it arrived in.
	 * Nor can a float or 16-bit texel, which is unpacked and packed again.
	 * The sRGB decode is the same case for the same reason - it is inserted
	 * after this, and it computes. */
	/* A border mix computes with the texel, after the TGSI was read. */
	opts.frag_out_packed = frag_is_passthrough(insns, n) &&
			       !border_sites &&
			       !frag_computes_with_tex(insns, n) &&
			       !swz_any_nonidentity() &&
			       !(sgx_srgb_mask & sh->sampler_mask) &&
			       !(sgx_depth_mask & sh->sampler_mask) &&
			       !(wide_texel && sh->sampler_mask);
	/* The same exclusions, for the same reason: anything inserted after
	 * the sample computes with its channels as floats. */
	sh->modulate = stage == UIR_STAGE_FRAGMENT &&
		       frag_is_modulate(insns, n, io, &sh->modulate_consts,
					&sh->modulate_colour);
	opts.frag_modulate = sh->modulate && sh->clamp_key &&
			     !opts.frag_out_packed && !border_sites &&
			     !(sgx_srgb_mask & sh->sampler_mask) &&
			     !(sgx_depth_mask & sh->sampler_mask) &&
			     !(wide_texel && sh->sampler_mask) &&
			     !getenv("SGX_NO_MODULATE");
	/* A half-float pass computes in floats and packs its own pair */
	if (stage == UIR_STAGE_FRAGMENT && sgx_f16_out) {
		opts.frag_out_f16 = sgx_f16_out;
		opts.frag_out_packed = 0;
		opts.frag_modulate = 0;
	}
	sh->f16_key = stage == UIR_STAGE_FRAGMENT ? (unsigned)sgx_f16_out : 0u;
	if (sh->modulate && getenv("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: modulate shape, clamp key %u -> %s\n",
			sh->clamp_key, opts.frag_modulate ? "on" : "off");

	/* Where the fragment stage's inputs land. A program that samples, or
	 * that does nothing but move an input to the output, reads the packed
	 * colour in pa0 and the texels behind it - the shape every capture
	 * has. Anything else holds real floats, and a packed dword read as
	 * four floats is what made a computed varying come out black, so its
	 * inputs are iterated into coordinate sets instead. */
	/* SGX_FORCE_SMP puts a program the iterator could have served onto the
	 * shader-issued path, so a case with a known-correct result can
	 * exercise it. */
	/* A program that samples with a varying and also reads that varying's
	 * other components cannot be served by the iterator: the unit's texel
	 * takes a register inside the set, so those components arrive as the
	 * texel. It samples for itself instead, where the set is an ordinary
	 * iterated one. Mesa packs alacritty's foreground colour into the
	 * texture coordinate's z and w, which is exactly this. */
	{
		unsigned q;

		io_nin = io ? io->nin : 0u;
		for (q = 0; q < io_nin && q < 16; q++)
			if (((sh->tex_inputs >> q) & 1) &&
			    sh->tex_units[q] <= 1 &&
			    (frag_in_outside(insns, n, q, 1) ||
			     frag_in_coord_read(insns, n, q)))
				break;
		smp_and_read = q < io_nin && q < 16;
		/* Two different pairs sampled from one varying, which is
		 * ioquake3's diffuse .xy and lightmap .zw: the iterated form
		 * serves both units from the set's first pair, and the
		 * lightmap atlas was read at the diffuse coordinate. */
		for (q = 0; !smp_and_read && q < io_nin && q < 16; q++) {
			unsigned char c0[2], c1[2];

			if (((sh->tex_inputs >> q) & 1) &&
			    frag_coord_pairs(insns, n, q, c0, c1) > 1)
				smp_and_read = 1;
		}
	}
	opts.vtx_pack_colour = stage == UIR_STAGE_VERTEX && sgx_vtx_pack_colour;
	/* A wrapped coordinate is computed, so the iterated form cannot serve
	 * it whatever anything else asks for - this comes first. */
	opts.frag_tex_preiterated = npot_sites || border_sites ? 0 :
				    getenv("SGX_NO_SMP") ? 1 :
				    getenv("SGX_FORCE_SMP") ? 0 :
				    smp_and_read ? 0 :
				    sgx_preiter_pref >= 0 ? sgx_preiter_pref :
				    frag_tex_is_iterated(insns, n);
	/* The caller asks for the iterated form first and falls back only
	 * when it fails, so a sample the iterator cannot serve has to fail
	 * it, not merely not prefer it. A volume or a cube is one: the
	 * iterator hands the unit two coordinates and a projection on this
	 * core - measured, the slice never arrived under TEXPROJ_T or RHW,
	 * and TEXPROJ_S is reserved here (sgxdefs.h:3695) - so the sample
	 * goes to the USE, which reads all three. Keyed on the sampler's
	 * target, never on how many components the coordinate has: a 2D
	 * TXP carries three and the iterator applies its divide. SGX_NO_SMP
	 * still forces the iterated form, for the reserved-code probe. */
	if (stage == UIR_STAGE_FRAGMENT && opts.frag_tex_preiterated &&
	    !getenv("SGX_NO_SMP") && frag_has_three_coord(insns, n)) {
		if (err && errn)
			snprintf(err, errn, "a volume or cube sample: the "
				 "iterator delivers two coordinates on this "
				 "core");
		uir_shader_free(s);
		return SGX_SHADER_TRANSLATE_FAILED;
	}
	/* One varying can carry two coordinate pairs - glamor's composite is
	 * source and mask, and mesa packs the two vec2s into one vec4. The
	 * varying is served as one ordinary set and both units sample with it.
	 *
	 * A sampled set is sampled with its first two floats, so one set can
	 * only offer one pair; the two units therefore both read pair .xy.
	 * That is exact whenever the two pairs hold the same coordinate, which
	 * is the composite every caller measured here builds, and it is what
	 * the remaining two shapes fail to do at all: a second set
	 * manufactured from the same varying, with the record moving each pair
	 * to its front, reads its mask as opaque at every pixel - texel (0,0),
	 * a unit that got no coordinate - and refusing the iterated form so
	 * the USE samples for itself does the same. Measured on "composite
	 * varyings", which passes this way and fails both others, with the
	 * isolated suite at 164 of 170 against 163 and nothing moving back.
	 *
	 * Two genuinely different pairs are still open: sgx_fs_set_coord()
	 * carries the per-set pair the record would need and the vertex
	 * buffer already honours it, but nothing yet computes anything but
	 * 0,1, because both paths that could use it are the two that fail. */

	if (stage == UIR_STAGE_FRAGMENT && io) {
		unsigned colour = 0, set_base[XPSB_NSET_MAX] = { 0 };
		unsigned tex_base[XPSB_MAX_TEX] = { 0 }, i, ntex = 0, nvary = 0;
		unsigned ncoord = 0;
		int v0_taken = 0;
		unsigned pass;
		/* The set a volume's sample must read its coordinate from,
		 * and the input it belongs to. That set is an ordinary
		 * iterated varying rather than the sampled one, so the
		 * mapping below cannot find it by set_varying - the sampled
		 * set names the same input and comes first. -1 for every
		 * program that is not a volume or a cube. */
		int vol_iter_set = -1, vol_iter_in = -1;
		/* SGX_NO_PACKED_COLOUR carries a pass-through colour as an
		 * ordinary coordinate set instead of the record's packed
		 * colour dword, which is the shape a shader-written varying
		 * takes and the one measured to run on the part. */
		/* And a fixed-function draw always does, which is
		 * FIX_HW_BRN_25211: the erratum is on SGX535 rev 1.2.1's list
		 * (hwdefs/sgxerrata.h:785) and the vendor's workaround takes
		 * the vertex colour off the MTE's base slot and delivers it
		 * through a texture coordinate set - EURASIA_MTE_BASE is not
		 * set and EURASIA_MTE_TEXDIM_UVST goes in the coordinate
		 * selects instead (opengles1/fftnlgles.c:900-975), the
		 * iterator names that set rather than USEISSUE_V0
		 * (opengles1/usegles.c:2077-2118), and the colour is clamped
		 * to [0,1] because that path does not clamp where the base
		 * colour's iterator did (codegen.c:1369-1446). The clamp is
		 * the fragment output's saturating U8 pack here, which is
		 * where this driver's colour ends up.
		 *
		 * This is the shape a fixed-function colour pass-through
		 * stopped the tiler in: nine frames in ten lost, no MMU
		 * fault, with the record's colour already four F32 as the MTE
		 * reads it.
		 *
		 * Opt-in, because routing it costs more than the stall it is
		 * meant to avoid: measured on the part, with the colour on a
		 * coordinate set the triangle and the five packed-colour cases
		 * all render the clear colour and the line strip draws nothing
		 * at all, where every one of them passes on the base slot.
		 * SGX_FF_COLOUR_SET=1 turns it on. */
		int ff_colour_set = getenv("SGX_FF_COLOUR_SET") &&
				    !sh->tex_inputs;
		int in_packed = !getenv("SGX_NO_PACKED_COLOUR") &&
				!ff_colour_set &&
				frag_in_is_packed_colour(insns, n);
		/* A varying the program computes with can come over packed as
		 * well, and be unpacked at entry. Iterating one as a
		 * coordinate set instead is what the frame spends its time on:
		 * the same scene renders in 5 ms delivered packed and 106
		 * iterated. Only a varying nothing samples - a coordinate has
		 * to be a set, that is how the unit reads it. */
		/* Off by default: the packed form is four bytes, so a varying
		 * carrying anything but a colour in [0,1] loses range and
		 * precision to it, and which varyings those are is not
		 * something the program says. A pass-through is safe because
		 * the value was already an 8888 colour on its way to the
		 * output, which is what in_packed covers. */
		/* And on when the sets would not otherwise go round. The
		 * frame carries XPSB_NSET_MAX coordinate sets and a sampled
		 * varying has to have one - only a coordinate set reaches a
		 * texture unit - so when a program has more varyings than
		 * that, the ones nothing samples come over packed instead.
		 * That is the shape the captured two-unit frame has: its
		 * iterated colour rides on useissue 10, the packed colour,
		 * while both coordinate sets go to the two units. Numbering
		 * a colour into a third set instead asks the frame for a
		 * set index no capture exercises, and nothing is delivered -
		 * ioquake3's lit surfaces came out black for it. */
		int nvarying = (int)(io->nin < 16 ? io->nin : 16);
		/* A varying that shares the program with a sampled one is
		 * packed too, not only one past the sets. Measured on
		 * ioquake3's menu: its text is a glyph coordinate and a
		 * colour, the colour took a set of its own and never arrived -
		 * 180 lit pixels where the packed path gives 13279 and the
		 * menu reads correctly. SGX_NO_SMP_PACK puts it back. */
		/* Only when it is the one varying nothing samples: there is a
		 * single colour register, and packing the first of two took it
		 * from the one that had no set left to go in.
		 *
		 * And only a colour. The packed path is an 8888 dword clamped
		 * to zero..one, which is what a colour is and what a
		 * coordinate is not: packing ioquake3's animated logo
		 * coordinate quantised it and the flame came out scaled over
		 * the whole screen instead of its banner. */
		int has_sampled = sh->tex_inputs != 0;
		int nunsampled = 0, ncolour = 0, last_sampled = -1, uq;
		int nface = 0;

		for (uq = 0; uq < nvarying; uq++)
			if (io->in_semantic[uq] == SGX_SEM_FACE) {
				nface++;
			} else if (!((sh->tex_inputs >> uq) & 1)) {
				nunsampled++;
				if (io->in_semantic[uq] == SGX_SEM_COLOR)
					ncolour++;
			} else {
				last_sampled = uq;
			}
		/* A colour beside a sampled input.
		 *
		 * Restricted to one the sampled inputs are declared before,
		 * and that restriction is a refusal rather than a rule: it
		 * says where the packed colour is known to work, not where it
		 * ought to. Dropping it renders ioquake3's world at about
		 * 4500 colours a frame against 50000, stable, from a clean
		 * boot with no recoveries - so the remaining defect is real
		 * and is not the declaration order, which every step below
		 * now settles by semantic. SGX_NO_SMP_PACK turns the packing
		 * off entirely. */
		int beside = has_sampled && nunsampled == 1 && ncolour == 1 &&
			     last_sampled >= 0 && last_sampled < nvarying - 1 &&
			     !getenv("SGX_NO_SMP_PACK");
		/* A program the 8-bit combine can run may read its colour as
		 * the packed dword it multiplies with. SGX_U8_COLOUR only:
		 * ioquake3 renders garbage in some 2x2 quads with it, a
		 * nondeterministic hazard not understood yet. */
		int u8_colour = sh->modulate && getenv("SGX_U8_COLOUR");
		int unpack_in = !in_packed &&
				(getenv("SGX_IN_UNPACK") != NULL || u8_colour ||
				 ((nvarying - nface > XPSB_NSET_MAX || beside) &&
				  !getenv("SGX_NO_AUTO_UNPACK")));

		{
			unsigned q;

			sh->nin = io->nin < 16 ? io->nin : 16;
			for (q = 0; q < sh->nin; q++) {
				sh->in_sem[q] = io->in_semantic[q];
				sh->in_sem_idx[q] = io->in_index[q];
				sh->in_interp[q] = io->in_interp[q];
			}
		}
		memset(&sh->attribs, 0, sizeof sh->attribs);
		sh->colour_passthrough = in_packed;
		sh->packed_in = -1;
		sh->fragcoord_set = -1;
		sh->coord_split_in = -1;
		sh->coord_split_set = -1;
		if (getenv("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: fs inputs: %u, tex_inputs 0x%x, "
				"packed colour %d\n", io->nin,
				(unsigned)sh->tex_inputs, in_packed);
		/* One set per input, in declaration order: a sampled
		 * coordinate and an iterated colour are different quantities
		 * and cannot share a set, which counting them separately made
		 * them do. */
		/* Sampled inputs first, so that the coordinate sets take the
		 * low set numbers. The set index is the texissue, and the
		 * captured two-unit frame samples sets 0 and 1; a coordinate
		 * that an iterated colour pushed to set 2 asked the unit for
		 * a coordinate set no capture has, and came back black. */
		for (pass = 0; pass < 2; pass++)
		for (i = 0; i < io->nin && i < 16; i++) {
			if (!((sh->tex_inputs >> i) & 1) != !!pass)
				continue;
			/* gl_FrontFacing is computed, not iterated. */
			if (io->in_semantic[i] == SGX_SEM_FACE)
				continue;
			/* By register number, which is what the loop counts
			 * and what tex_inputs and tex_units are keyed by.
			 * in_index[] is indexed by register but holds the
			 * *semantic* index, so shifting by it tested the
			 * wrong bit for every program whose sampled varying
			 * is not its first: "IN[0] COLOR, IN[1] TEXCOORD[0]"
			 * marked neither input sampled, and the draw came out
			 * untextured. */
			int sampled = (sh->tex_inputs >> i) & 1;
			/* Only the iterator's own fetch makes the set a
			 * texture unit's. A program that samples for itself
			 * needs the coordinate iterated and nothing else:
			 * marking the set sampled issued the unit as well, so
			 * the register the program read held the texel the
			 * frame had fetched and the sample used its bit
			 * pattern as a coordinate. */
			int issue = sampled && opts.frag_tex_preiterated;
			/* Two units reading one set need an issue each, but a
			 * program that samples for itself reads that set's
			 * registers as its own values, and a second unit
			 * marked sampled writes its texel over them. They get
			 * their issues as units instead. */
			int smp_multi = !opts.frag_tex_preiterated &&
					tex_direct[i] > 1;
			unsigned set = nvary;
			/* Past the coordinate sets a varying rides the V0
			 * colour iterator: not a coordinate set, and carried
			 * in the record's colour quad as four whole floats.
			 * The packed colour register cannot hold one - it is
			 * an 8888 dword clamped to zero..one, which is what a
			 * colour is and what a position is not. glmark2's
			 * terrain packs five varyings into four slots and the
			 * fourth holds a view-space position, hundreds of
			 * units that saturated to one and left every surface
			 * lit by ambient alone. */
			int on_v0 = !sampled && ncoord >= XPSB_NCOORD_MAX &&
				    !v0_taken && nvary < XPSB_NSET_MAX &&
				    !getenv("SGX_NO_V0_VARY");

			if (!sampled && in_packed) {
				/* Recorded here too, or the record's colour
				 * slot is chosen by a different rule than the
				 * one the program was compiled against. */
				/* And the backend told, as the branch below
				 * tells it. packed_in alone makes the vertex
				 * program pack the colour into the record's
				 * one colour dword while the fragment program
				 * is still compiled to read four iterated
				 * ones, so the fragment task waited on three
				 * the frame never issued: under the part's
				 * transform every frame of a fixed-function
				 * draw was lost, tiling engine stopped and no
				 * MMU fault. Both halves say packed now. */
				opts.frag_in_packed |= 1u << i;
				if (sh->packed_in < 0)
					sh->packed_in = (int)i;
				continue;	/* it is the packed colour */
			}
			/* Packed and unpacked at entry, so it costs the
			 * colour register rather than a set. */
			/* Only the varying that does not fit. There is one
			 * colour register, so packing every unsampled input
			 * gave them all the same base and they read each
			 * other's value; the ones that fit keep sets of their
			 * own. SGX_IN_UNPACK still packs every one, which is
			 * the speed experiment this began as. */
			/* By the sets already spoken for, not by the input's
			 * own number. Sampled inputs are numbered first, so
			 * by the time an iterated one is reached every
			 * coordinate has its set - and a program whose
			 * coordinates come after its colour was refused for
			 * "3 varyings" when three is exactly what the frame
			 * carries. ioquake3's lit surfaces are that shape.
			 * Only one can be packed: there is one colour
			 * register. */
			if (!sampled && unpack_in && sh->packed_in < 0 &&
			    (getenv("SGX_IN_UNPACK") ||
			     (u8_colour &&
			      io->in_semantic[i] == SGX_SEM_COLOR) ||
			     (beside && io->in_semantic[i] == SGX_SEM_COLOR &&
			      (int)i > last_sampled) ||
			     (!on_v0 && ncoord >= XPSB_NCOORD_MAX &&
			      io->in_semantic[i] == SGX_SEM_COLOR))) {
				opts.frag_in_packed |= 1u << i;
				if (sh->packed_in < 0)
					sh->packed_in = (int)i;
				continue;
			}
			/* The frame describes two coordinate sets. A third
			 * varying used to be given set 0's base and read the
			 * wrong register, which is a shader that renders
			 * wrongly with nothing said - so it is refused. */
			if (set >= XPSB_NSET_MAX ||
			    (!on_v0 && ncoord >= XPSB_NCOORD_MAX)) {
				if (err && errn)
					snprintf(err, errn, "%u varyings, and "
						 "the frame carries %u "
						 "coordinate sets and one "
						 "packed colour", io->nin,
						 (unsigned)XPSB_NSET_MAX);
				uir_shader_free(s);
				return SGX_SHADER_TRANSLATE_FAILED;
			}
			nvary++;
			if (on_v0) {
				sh->attribs.set[set].on_colour = 1;
				v0_taken = 1;
			} else
				ncoord++;
			/* Three registers is the texture unit's own coordinate
			 * form. A varying the program samples with itself is
			 * an ordinary four-component one - a projective
			 * sample divides by its w, and iterating only three
			 * left that read off the end of the set. */
			{
			unsigned char c0 = 0, c1 = 1;
			/* Off by default: it is not right yet. Built, and the
			 * encoding it produces is correct - g14 names a
			 * three-float projected set and a four-float one - but
			 * the texel never reaches the program. Sweeping
			 * SGX_TEX_PA over the whole bank with the iterated set
			 * first finds the varying at 0..2 and nothing at 3..5;
			 * with the sampled set first nothing renders at all.
			 * Where the primary emitter puts a texel for a sampled
			 * set that shares a frame with an iterated one is not
			 * established, and xpsb_attrib_bases() models it as if
			 * it followed in issue order, which these two sweeps
			 * say it does not. SGX_COORD_SPLIT=1 to carry it on. */
			/* Off: the frame cannot express it. A varying the unit
			 * samples and the program reads needs a coordinate, a
			 * divisor and a value out of one set. The unit wants a
			 * three-component coordinate - texdim 2 stalls the
			 * render - so the third float is the divisor, and a
			 * set four wide delivers only three registers to the
			 * program, so the fourth never arrives. Two sets do
			 * not work either: with the iterated one first the
			 * texel appears nowhere in the bank, with the sampled
			 * one first nothing renders. Each of those was built
			 * and measured; SGX_COORD_SPLIT=1 to take it up. */
			int split = issue && frag_input_used(insns, n, i) &&
				    getenv("SGX_COORD_SPLIT") &&
				    frag_coord_comps(insns, n, i, &c0, &c1);

			/* A varying the unit samples and the program also
			 * reads cannot be one set: a sampled set is three
			 * floats projected, so its third component is the
			 * divisor, and a scalar Mesa packed in there would be
			 * divided into the coordinate. It gets two - an
			 * iterated one carrying the varying as it stands,
			 * which the program's reads are based on, and a
			 * sampled one behind it that the record fills with the
			 * coordinate and a divisor of one.
			 *
			 * The iterated one comes first because that is the
			 * order the primary emitter lays the bank out in: the
			 * iterated values, then the texels. */
			if (split) {
				/* One set, four floats, both sampled and
				 * iterated: the unit takes the coordinate off
				 * the front and the program is handed the same
				 * four registers, so the component it reads
				 * arrives with them. Three floats cannot do
				 * this - that set is projected, and the
				 * divisor has the third. */
				sh->coord_split_in = (int)i;
				sh->coord_split_set = (int)set;
				sh->attribs.set[set].width = 4;
				sh->attribs.set[set].sampled = sh->tex_units[i];
				sh->attribs.set[set].iterated = 1;
			} else {
				/* SGX_SET_ALIGN4 declares every set four floats
				 * wide, to tell a record packed by width apart
				 * from one on fixed four-dword slots. Measured on
				 * ioquake3: it does not align them, it shifts the
				 * iterated colour a second register - the world
				 * goes from blue-dominant to green-only, the same
				 * picture SGX_ITER_PROJ produces. A recorded
				 * negative; the sets are packed by width. */
				/* Two floats for a set the unit iterates:
				 * the coordinate and nothing else. The third
				 * was only ever the TEXPROJ_T divisor, and
				 * the issue asks for TEXPROJ_RHW now, so the
				 * projection comes off the position's own
				 * reciprocal-w plane. It is also the third
				 * float the hardware-transform path never
				 * filled - there the vertex program writes
				 * the varying's own z there, not a one.
				 * SGX_SET_W3 keeps the three-float form. */
				sh->attribs.set[set].width =
					(issue && !getenv("SGX_SET_ALIGN4")) ?
					(getenv("SGX_SET_W3") ? 3 : 2) : 4;
				/* A four-float iterated set renders the same
				 * geometry eighteen times slower than a frame
				 * that also carries a three-float one, so how
				 * wide the set is declared is worth sweeping
				 * against the clock. */
				{
					const char *we = getenv("SGX_SET_W");

					if (we && *we && !issue) {
						unsigned wv = (unsigned)
							strtoul(we, NULL, 0);

						if (wv >= 2 && wv <= 4)
							sh->attribs.set[set].width =
								(uint8_t)wv;
					}
				}
				if (issue)
					sh->attribs.set[set].sampled =
						sh->tex_units[i];
				/* A set the program samples for itself still
				 * carries a texture coordinate, and the unit
				 * is what delivers one: SMP reads the
				 * coordinate the iterator produced, so a set
				 * issued only as a varying leaves the sampler
				 * at its default and every pixel comes back
				 * the same texel. The old switch for this
				 * marked set 0 whichever set the program
				 * actually sampled, which for a program with a
				 * colour varying ahead of its coordinate is
				 * the wrong one. */
				/* But not when the program reads the set's
				 * other components as values. The unit's
				 * texel takes a register inside the set, so
				 * what the program reads past the coordinate
				 * is the texel and not its varying: alacritty
				 * keeps its foreground colour in the
				 * coordinate's z and w, and its glyphs came
				 * out magenta for it. A program that samples
				 * for itself needs no unit anyway. */
				/* And only when one sampler reads the set. Two
				 * units on one coordinate need an issue each,
				 * and taking those away stalls the render -
				 * "composite varyings" and "a8 mask, two
				 * varyings" went black for it. On the
				 * shader-issued path the issue is a unit, not
				 * a sampled set: see smp_multi. */
				else if (sampled && !smp_multi &&
					 !getenv("SGX_NO_SMP_TCSET") &&
					 (tex_direct[i] > 1 ||
					  getenv("SGX_NO_VALUE_GATE") ||
					  !frag_in_outside(insns, n, i,
							   sampled)))
					sh->attribs.set[set].sampled =
						sh->tex_units[i];
				if (tex_direct[i] <= 1 &&
				    !getenv("SGX_NO_VALUE_GATE") &&
				    frag_in_outside(insns, n, i, sampled))
					sh->attribs.set[set].values = 1;
				/* The units still need their issues even when
				 * the set is not described as sampled. Kept
				 * apart from `sampled`, which is what takes a
				 * float out of the set and narrows the record:
				 * a program that computes its own coordinate
				 * reads the set's other components as values
				 * and must keep them, but every unit reading
				 * it wants the texture state its DOUTT
				 * writes. Without this a program with four
				 * such units stalled the core - no MMU fault,
				 * nothing issued for three of them. */
				if (!sh->attribs.set[set].sampled)
					sh->attribs.set[set].units =
						sh->tex_units[i];
				if (getenv("SGX_DEBUG"))
					fprintf(sgx_log(), "sgx: set %u in %u:"
						" issue %d sampled %d units %u/%u"
						" outside %d -> sampled %u"
						" values %u\n", set, i,
						issue ? 1 : 0, sampled ? 1 : 0,
						sh->tex_units[i],
						tex_direct[i],
						frag_in_outside(insns, n, i,
								sampled),
						sh->attribs.set[set].sampled,
						sh->attribs.set[set].values);
				/* A program that reads past the coordinate
				 * needs those registers in the set, so it
				 * keeps the floats it had. */
				if (sh->attribs.set[set].values &&
				    sh->attribs.set[set].width < 3)
					sh->attribs.set[set].width = 3;
				sh->attribs.set[set].iterated |=
					(uint8_t)!issue;
				/* Which set carries the vertex colour under
				 * the FIX_HW_BRN_25211 routing: the iterator
				 * flat-shades from that set, since the MTE's
				 * shade model only selects a base colour and
				 * this colour is not on it. */
				if (ff_colour_set && !issue &&
				    !sh->attribs.colour_set &&
				    io->in_semantic[i] == SGX_SEM_COLOR)
					sh->attribs.colour_set = set + 1u;
				/* The record carries the coordinate and then
				 * the divisor the iterator applies, so it is
				 * four floats wide however the set is read. */
				/* Off by default. Mesa's fixed-function shader
				 * attaches a projector to every sample, so
				 * every ioquake3 draw is a TXP - but its
				 * projector is 1.0, and sgx_vbuf_sampled_-
				 * divisor() already skips a divide by one. All
				 * the marking did was widen the set to four
				 * floats, and with that the texel never
				 * reached the program: the whole level drew
				 * untextured. Off, it is textured and the
				 * frame is 12 fps where it was 1.
				 * SGX_ITER_PROJ puts it back for a caller with
				 * a genuinely projective coordinate. */
				if (frag_input_projected(insns, n, i) &&
				    getenv("SGX_ITER_PROJ")) {
					sh->attribs.set[set].projected = 1;
					sh->attribs.set[set].width = 4;
				}
				/* A volume's coordinate is three floats and
				 * all three are the coordinate, so the set
				 * is declared four wide - UVST - and the
				 * program reads the first three registers.
				 *
				 * Not three: measured on the booklet
				 * (work/feat-texunit/hw4), a sampled set
				 * declared three floats delivered the
				 * coordinate pair to the USE and not the
				 * third component. u and v arrived, the
				 * slice never did, and every draw sampled
				 * one slice - though the record carried 33
				 * distinct third floats and the issue asked
				 * for USEDIM_3D. A fourth float puts the
				 * slice where the iterator has no reason to
				 * drop it, whether or not it takes a sampled
				 * set's last component as the projector it
				 * would be in a UVT set. SGX_3D_SETW=3 is
				 * the three-float form. */
				if (frag_input_volume(insns, n, i) &&
				    !sh->attribs.set[set].projected) {
					const char *sw = getenv("SGX_3D_SETW");

					sh->attribs.set[set].width =
						(sw && *sw == '3') ? 3 : 4;
					sh->attribs.set[set].volume = 1;
				}
				/* And the coordinate the program will read.
				 *
				 * Three shapes of sampled set have now been
				 * measured on the part and none of them
				 * delivers a third component to the USE:
				 * three floats as UVS, four as UVST, and the
				 * three-float form as a control - all three
				 * gave u and v and one constant slice
				 * (work/feat-texunit/hw, hw2, hw3, hw4).
				 * Since the four- and three-float forms are
				 * indistinguishable in the result, the
				 * iterator is not truncating at a declared
				 * width: a sampled set carries the TAG's
				 * coordinate pair and nothing more.
				 *
				 * The one construction on this part measured
				 * to deliver more than two components is an
				 * ordinary iterated varying - glmark2's
				 * untextured scenes iterate four apiece - so
				 * the coordinate takes a set of its own,
				 * iterated and not sampled, fed from the same
				 * varying. It gets its own DOUTI issue with
				 * texissue NONE, and the sample reads its
				 * registers. The sampled set stays, and stays
				 * first, so the texture issue still leads the
				 * primary program the way every capture has
				 * it. SGX_3D_COORD=samp goes back to reading
				 * the sampled set's registers. */
				if (sh->attribs.set[set].volume && issue &&
				    set + 1u < XPSB_NSET_MAX &&
				    !getenv("SGX_NO_3D_ITERSET")) {
					const char *cs = getenv("SGX_3D_COORD");

					set++;
					nvary++;
					sh->attribs.set[set] =
						sh->attribs.set[set - 1];
					sh->attribs.set[set].sampled = 0;
					sh->attribs.set[set].iterated = 1;
					sh->set_varying[set] = (uint8_t)i;
					sh->set_c0[set] = 0;
					sh->set_c1[set] = 1;
					sh->attribs.nset = set + 1;
					if (!(cs && !strcmp(cs, "samp"))) {
						vol_iter_set = (int)set;
						vol_iter_in = (int)i;
					}
				}
			}
			}
			/* gl_FragCoord: an input with the position semantic,
			 * which no vertex program writes as a varying. The
			 * record already carries the window position the
			 * epilogue computed, so the set is fed from that. */
			if (io->in_semantic[i] == SGX_SEM_POSITION)
				sh->fragcoord_set = (int)set;
			if (set < XPSB_NSET_MAX) {
				sh->set_varying[set] = (uint8_t)i;
				sh->set_c0[set] = 0;
				sh->set_c1[set] = 1;
			}
			sh->attribs.nset = set + 1;
			/* Two samplers reading one varying at different
			 * components - a source at .xy and a mask at .zw,
			 * which is what Mesa's packing makes of every glyph
			 * composite. One set cannot serve both: a set is what
			 * a unit samples with. So the second coordinate takes
			 * a set of its own, fed from the same varying, and
			 * the record moves its components to the front.
			 *
			 * Without this the second sample kept a computed
			 * coordinate, the iterated path refused the program
			 * for it, and the shader-issued path refuses two
			 * units - so the composite did not build at all and
			 * the X server drew its text in software. */
			/* One varying carrying two coordinate pairs is served
			 * as one set, sampled by both units. A sampled set is
			 * sampled with its first two floats, so both read the
			 * .xy pair - exact while the two pairs carry the same
			 * coordinate, which every composite measured here
			 * does. A second set manufactured from the same
			 * varying was tried instead and reads its mask as
			 * opaque everywhere - texel (0,0), a unit that got no
			 * coordinate - and so did sending the sample to the
			 * USE. Measured on "composite varyings", which passes
			 * this way and fails both others; isolated suite 164
			 * of 170 against 163. */
			(void)ntex;
		}
		/* A program that samples for itself gets no DOUTT under the
		 * rule recovered from the vendor - its descriptor array is
		 * left empty. Whether the texture unit still has to be issued
		 * for the sample to complete was inferred from a capture
		 * rather than measured, so this keeps the issue while that is
		 * settled on hardware. */
		if (!opts.frag_tex_preiterated && getenv("SGX_SMP_DOUTT")) {
			unsigned k, ns = 0;

			for (k = 0; k < n; k++)
				if ((insns[k].opcode == 52 ||
				     insns[k].opcode == 54 ||
				     insns[k].opcode == 72) &&
				    insns[k].nsrc > 1 &&
				    insns[k].src[1].file == TGSI_F_SAMPLER &&
				    insns[k].src[1].index + 1 > ns)
					ns = insns[k].src[1].index + 1;
			if (ns && sh->attribs.nset)
				sh->attribs.set[0].sampled = (uint8_t)ns;
		}
		/* Every captured frame issues its texture first. A frame whose
		 * iterated varying comes ahead of its coordinate puts the
		 * DOUTT on the second issue, and that is the one arrangement
		 * left untested for why such a frame samples nothing. */
		if (getenv("SGX_SET_TEX_FIRST") && sh->attribs.nset == 2 &&
		    sh->attribs.set[1].sampled && !sh->attribs.set[0].sampled) {
			struct xpsb_attribs sw = sh->attribs;

			sh->attribs.set[0] = sw.set[1];
			sh->attribs.set[1] = sw.set[0];
			sh->sets_swapped = 1;
		}
	/* A pass-through whose colour arrives packed is unpacked at entry -
	 * every packed input is, because a computing program needs the four
	 * bytes as floats - so the register the tail would forward holds a
	 * float, not the dword the pixel back end reads. Two changes that are
	 * each right alone: the packed tail is c01da8b (26 Aug), the entry
	 * unpack 0cd2838 (28 Aug), and they have contradicted each other
	 * since. Let such a program pack its result like any other; the pack
	 * path is the one every rendering program already uses.
	 *
	 * Forwarding the packed dword instead reaches the back end in the
	 * iterator's byte order, which is a red/blue swap - measured on
	 * tricol, which wants ff0000 and read 0012ed. */
	if (opts.frag_in_packed && opts.frag_out_packed) {
		opts.frag_out_packed = 0;
		/* And reversed, because the record's colour reaches the entry
		 * unpack in the opposite byte order to the one the pack path
		 * writes for the target. A program that computes is unaffected:
		 * it never forwarded the record's dword, and solid colours,
		 * which come from a uniform rather than the record, are
		 * already right. */
		opts.frag_out_reverse = 1;
	}
		/* Half-float delivery for the sets that can take it. The
		 * iterator's USEFORMAT field says F16 and the set arrives in
		 * half as many primary attribute registers - four components
		 * in two - which is what the pixel data-master word sizes a
		 * task from, so it is the same lever the packed colour is
		 * without the packed colour's eight bits a channel.
		 *
		 * Only a set nothing samples. A sampled set's coordinate goes
		 * to the TAG, whose own format is the texture descriptor's,
		 * and the register a texture issue puts its texel in sits
		 * inside the set - so narrowing the set would move it. An
		 * iterated set has no such passenger.
		 *
		 * Off by default: the encoding is the DDK's and the register
		 * accounting follows it, but neither has run on the part, and
		 * a varying that arrives at the wrong width is a wrong picture
		 * with nothing said. SGX_F16_VARY=1 turns it on. */
		if (getenv("SGX_F16_VARY")) {
			unsigned q;

			for (q = 0; q < sh->attribs.nset &&
				    q < XPSB_NSET_MAX; q++) {
				unsigned in = sh->set_varying[q];

				if (sh->attribs.set[q].sampled ||
				    !sh->attribs.set[q].iterated)
					continue;
				if (in >= 16 ||
				    (opts.frag_in_packed & (1u << in)))
					continue;
				sh->attribs.set[q].f16 = 1;
				opts.frag_in_f16 |= 1u << in;
			}
		}
		sh->attribs.colour = in_packed || opts.frag_in_packed ? 1u : 0u;
		xpsb_attrib_bases(&sh->attribs, &colour, set_base, tex_base);
		/* Which sampler each texture issue serves: the issues follow
		 * the sets, each as many as the units reading it, and a set's
		 * samplers go in ascending order. Sampler n was taken to be
		 * issue n, which is only so while the program samples units
		 * 0..n-1 in set order - ioquake3's r_lightmap samples only
		 * unit 1, and its one issue was given unit 0's texture while
		 * unit 1's address ran into the program's code. */
		{
			unsigned q, s, t = 0;

			memset(opts.frag_tex_slot, 0, sizeof opts.frag_tex_slot);
			for (q = 0; q < sh->attribs.nset && q < XPSB_NSET_MAX; q++) {
				unsigned in = sh->set_varying[q];
				unsigned nt = sh->attribs.set[q].sampled >
					      sh->attribs.set[q].units ?
					      sh->attribs.set[q].sampled :
					      sh->attribs.set[q].units;

				for (s = 0; s < 32 && nt && in < 16 &&
					    t < XPSB_MAX_TEX; s++) {
					if (!((tex_smp[in] >> s) & 1))
						continue;
					sh->attribs.issue_unit[t] = (uint8_t)s;
					opts.frag_tex_slot[s] = (unsigned char)t;
					t++;
					nt--;
				}
				/* samplers the program did not name keep the
				 * slot of their own number */
				for (; nt && t < XPSB_MAX_TEX; nt--, t++)
					sh->attribs.issue_unit[t] = (uint8_t)t;
			}
			sh->attribs.issue_unit_set = 1;
			opts.frag_tex_slot_set = 1;
		}
		if (getenv("SGX_DEBUG")) {
			unsigned q;

			fprintf(sgx_log(), "sgx: bases: nin %u texin 0x%x "
				"packed 0x%x f16 0x%x colour %u", io->nin,
				(unsigned)sh->tex_inputs,
				opts.frag_in_packed, opts.frag_in_f16, colour);
			for (q = 0; q < sh->attribs.nset &&
				    q < XPSB_NSET_MAX; q++)
				fprintf(sgx_log(), ", set %u at %u (w %u samp %u "
					"iter %u) tex at %u", q, set_base[q],
					sh->attribs.set[q].width,
					sh->attribs.set[q].sampled,
					sh->attribs.set[q].iterated,
					tex_base[q]);
			fprintf(sgx_log(), "\n");
		}
		ntex = nvary = 0;
		for (i = 0; i < io->nin && i < 16; i++) {
			int sampled = (sh->tex_inputs >> i) & 1;

			if (!sampled && (in_packed ||
					 (opts.frag_in_packed & (1u << i)))) {
				opts.frag_in_base[i] = (unsigned char)colour;
				continue;
			}
			/* A sampled input's own register holds the coordinate
			 * the set iterates; what the program reads for the
			 * sample is the texel, which sits behind it. */
			/* By the set this input was actually given, not by
			 * the order the inputs are declared in. Sampled sets
			 * are numbered first, so the two are no longer the
			 * same, and reading set_base by declaration order
			 * handed a program its coordinate's registers where
			 * it asked for its colour. */
			{
				unsigned q, st = nvary;

				for (q = 0; q < sh->attribs.nset &&
					    q < XPSB_NSET_MAX; q++)
					if (sh->set_varying[q] == (uint8_t)i) {
						st = q;
						break;
					}
				if (sh->sets_swapped)
					st ^= 1u;
				/* A volume's coordinate is the iterated set,
				 * not the sampled one that names the same
				 * varying and comes first. */
				if (vol_iter_in == (int)i && vol_iter_set >= 0)
					st = (unsigned)vol_iter_set;
				opts.frag_in_base[i] = (unsigned char)
					set_base[st < XPSB_NSET_MAX ? st : 0];
			}
			if (sampled && ntex < XPSB_NSET_MAX)
				ntex++;
			if (nvary < XPSB_NSET_MAX)
				nvary++;
		}
		opts.frag_in_bases = 1;
		opts.frag_tex_pa_base = (int)tex_base[0];
	}
	/* The register allocator's budget, not the hardware's. Sixty-four was
	 * enough while a program had to fit eight instructions; a real one
	 * needs more, and what the hardware can be told about is a separate
	 * question - see sgx_temp_field(). */
	opts.max_temps = SGX_SHADER_MAX_TEMPS;
	/* The allocator spends registers it does not have to: a three
	 * instruction texture shader comes out with ten temporaries, and temps
	 * per thread is what bounds how many pixel threads the part runs at
	 * once. Squeezing the budget does not buy that back, though - it is
	 * not a lever. Every value low enough to change the allocation (12 and
	 * below, for glmark2's cube) gets the client killed rather than a
	 * failed link, so the render times it appears to produce are dying
	 * runs, not faster ones. The kill is worth a look on its own: the
	 * codegen grow loop is bounded at SGX_SHADER_MAX_CODE, so it is the
	 * register allocator that runs away when it cannot fit. */
	{
		const char *e = getenv("SGX_MAX_TEMPS");

		if (e && *e) {
			unsigned m = (unsigned)strtoul(e, NULL, 0);

			if (m && m < opts.max_temps)
				opts.max_temps = m;
		}
	}
	/* And the texel is delivered the same way: this frame's texture unit
	 * samples per fragment and hands the result over as a primary
	 * attribute, so a sample is a read rather than an SMP. */
	/* The texture unit samples a whole iterated coordinate set and hands
	 * the texel over as a primary attribute. That only works when the
	 * coordinate *is* an iterated set: the vendor's own rule, recovered
	 * from its compiler, is a direct input read with an identity swizzle,
	 * no modifier and a plain TEX. Anything else - a computed coordinate,
	 * or one Mesa packed into a corner of another varying - has to be
	 * sampled by the program itself.
	 *
	 * Refusing it outright is what this did, and it is why every glmark2
	 * scene that samples was refused: Mesa packs two varyings into one
	 * input, so the coordinate reads IN[0].yzxx and the swizzle alone
	 * disqualifies it. */
	/* Pre-iterated wherever the coordinate is iterated, which is the fast
	 * path - glmark2's texture scene runs at 56 frames a second on it and
	 * 2 on the shader-issued one. The shader-issued sample is only for a
	 * program the fast path cannot express, which was refused outright
	 * before: glmark2's texture scenes all failed for it. The heap
	 * corruption that forced this off has not reappeared since the frame's
	 * draw records and fixed addresses were fixed. SGX_NO_SMP puts the
	 * refusal back. */
	{
		const char *e = getenv("SGX_TEX_PA");

		if (e && *e)
			opts.frag_tex_pa_base = atoi(e);
	}
	/* The shader as the backend receives it, written where usse-cg can be
	 * pointed at it. A refusal here is a compiler problem, and reproducing
	 * one from a running X server is otherwise a whole-machine exercise;
	 * the text round-trips through uir_parse, so the offline run compiles
	 * exactly what failed. */
	if (getenv("SGX_DUMP_UIR")) {
		static unsigned seq;
		const char *dir = getenv("SGX_DUMP_UIR");
		char path[512];
		int len = uir_print(s, NULL, 0);
		char *text = len > 0 ? malloc((size_t)len + 1) : NULL;
		FILE *f;

		if (text && uir_print(s, text, (size_t)len + 1) > 0) {
			snprintf(path, sizeof path, "%s/%s-%u.uir", dir,
				 stage == UIR_STAGE_FRAGMENT ? "fs" : "vs",
				 seq++);
			f = fopen(path, "w");
			if (f) {
				fputs(text, f);
				fclose(f);
				fprintf(sgx_log(), "sgx: shader dumped to %s\n",
					path);
			} else {
				fprintf(sgx_log(), "sgx: cannot write %s: %s\n",
					path, strerror(errno));
			}
		}
		free(text);
	}
	/* Grown rather than fixed: a program that did not fit the buffer was
	 * refused, and how long a shader may be is not something the caller
	 * can be expected to know. Each attempt is a fresh codegen because the
	 * backend writes as it goes and cannot be resumed. */
	/* Punch-through with the vendor's visibility feedback: the list gains
	 * the plane-coefficient iteration, which has to land past at least
	 * one other primary attribute - PCOEFF reads the register before it.
	 * SGX_NO_PT keeps the single-phase form, whose discard reaches no
	 * depth: a punch-through object then never holds its depth. */
	opts.frag_pt = 0;
	if (stage == UIR_STAGE_FRAGMENT && !getenv("SGX_NO_PT")) {
		unsigned p;

		sh->attribs.pt_coeff = 1;
		p = xpsb_attrib_pt_base(&sh->attribs);
		if (p >= 1u) {
			opts.frag_pt = 1;
			opts.frag_pt_pa = p;
		} else {
			sh->attribs.pt_coeff = 0;
		}
	}
	memset(&res, 0, sizeof res);
	for (;;) {
		unsigned cap = !sh->code_cap ? SGX_SHADER_CODE_INITIAL :
			       regrow ? sh->code_cap * 2u : sh->code_cap;
		uint64_t *code;

		if (cap > SGX_SHADER_MAX_CODE)
			break;
		code = realloc(sh->code, (size_t)cap * sizeof *sh->code);
		if (!code) {
			uir_shader_free(s);
			uir_codegen_result_fini(&res);
			return SGX_SHADER_TOO_BIG;
		}
		sh->code = code;
		sh->code_cap = cap;

		uir_codegen_result_fini(&res);
		memset(&res, 0, sizeof(res));
		cgerr[0] = 0;
		/* uir_codegen() returns the instruction count; negative is
		 * failure. */
		rc = uir_codegen(s, &opts, sh->code, cap, &res, cgerr,
				 sizeof cgerr);
		regrow = 1;
		/* The backend takes the modulate form only where the operands
		 * came out as texel and colour; otherwise build it as before. */
		if (rc < 0 && opts.frag_modulate) {
			if (getenv("SGX_DEBUG"))
				fprintf(sgx_log(), "sgx: modulate refused: "
					"%s\n", cgerr);
			opts.frag_modulate = 0;
			regrow = 0;
			continue;
		}
		/* Filling the buffer exactly is indistinguishable from running
		 * out of it, so that is grown into as well. */
		if (rc >= 0 && res.ninsns < cap)
			break;
	}
	uir_shader_free(s);
	free(tex_class);
	free(tex_chunks);
	if (rc < 0) {
		if (err)
			snprintf(err, errn, "%s", cgerr);
		uir_codegen_result_fini(&res);
		return SGX_SHADER_CODEGEN_FAILED;
	}
	sh->colour_u8 = opts.frag_modulate && sh->packed_in >= 0;
	/* SGX_USSE_PATCH=n:i=word,...: replace words of an n-instruction
	 * program, to test what the part does with a hand-edited form */
	if (getenv("SGX_USSE_PATCH") && res.ninsns <= sh->code_cap) {
		const char *p = getenv("SGX_USSE_PATCH");
		char *e;

		if (strtoul(p, &e, 0) == res.ninsns && *e == ':')
			for (p = e + 1; *p; p = *e ? e + 1 : e) {
				unsigned long i = strtoul(p, &e, 0);

				if (*e != '=')
					break;
				if (i < res.ninsns)
					sh->code[i] = strtoull(e + 1, &e, 16);
				else
					strtoull(e + 1, &e, 16);
			}
	}
	if (getenv("SGX_DEBUG")) {
		unsigned k;

		for (k = 0; k < res.ninsns && k < 512; k++) {
			struct usse_insn in;
			char text[256];

			in.w0 = (uint32_t)(sh->code[k] & 0xffffffffu);
			in.w1 = (uint32_t)(sh->code[k] >> 32);
			text[0] = 0;
			usse_disasm(&in, text, sizeof text);
			fprintf(sgx_log(), "sgx:   %2u  %016llx  %s\n", k,
				(unsigned long long)sh->code[k], text);
		}
	}
	if (res.ninsns > sh->code_cap) {
		uir_codegen_result_fini(&res);
		return SGX_SHADER_TOO_BIG;
	}

	sh->ninsns = res.ninsns;
	sh->ntemps = res.ntemps;
	sh->src1_reg = res.src1_reg;
	sh->has_src1 = res.has_src1 ? 1 : 0;
	sh->nprimattr = res.nprimattr;
	/* For the pixel data-master word: a task holding more temporaries
	 * holds fewer pixels. Set here rather than beside the other attribs
	 * fields above, because the count is not known until codegen has
	 * run - reading it earlier is reading an uninitialised result. */
	sh->attribs.ntemps = res.ntemps;
	/* Coordinate sets stay on the coordinate iterators. The part has ten
	 * of them - EURASIA_PDS_DOUTI_USEISSUE_TC0..TC9, sgxdefs.h:3709-3718 -
	 * while V0 and V1 are the two *colour* iterators (:3719-3720), and a
	 * general varying carried on one does not arrive whole: glmark2's
	 * refract read MapCoord.x and vertex_position.z as exactly zero and
	 * drew half its bunny in ImageMap's clamped edge texel.
	 *
	 * The leading sets used to migrate onto V0 to satisfy "at most one
	 * coordinate set precedes the last", the rule recorded in
	 * work/iterated-component-limit. That rule was the sixteen-dword
	 * record truncation of the vertex copy program, fixed since, and with
	 * it gone three coordinate sets draw: refract renders 110601 colours
	 * where it had 23910, and jellyfish - the scene the migration was
	 * kept for - gains detail at 124461 against 112082. */
	sh->attribs.uses_kill = res.uses_kill;
	sh->nsecattr = res.nsecattr;

	/* Flatten the pool into the dword order the driver uploads. The
	 * secondary PDS program DMAs this block into the sa bank; see
	 * work/uniform-abi/. */
	/* Truncating here would hand the hardware a program whose constants
	 * are partly whatever was in the bank, which renders wrongly rather
	 * than failing - so a pool that does not fit is an error. */
	if (res.npool > UIR_MAX_POOL) {
		uir_codegen_result_fini(&res);
		return SGX_SHADER_TOO_BIG;
	}
	for (i = 0; i < res.npool; i++) {
		memcpy(&sh->pool[d], res.pool[i].bits, 4 * sizeof(uint32_t));
		d += 4;
	}
	sh->pool_dwords = d;
	sh->pool_base = res.pool_base;
	sh->smp_base = res.smp_base;
	free(sh->smp_slot);
	sh->smp_slot = NULL;
	sh->nsamp = res.nsamp;
	sh->nsmp_slots = res.nsmp_slots;
	if (res.nsamp && res.smp_slot) {
		sh->smp_slot = malloc(res.nsamp);
		if (!sh->smp_slot) {
			uir_codegen_result_fini(&res);
			return SGX_SHADER_TOO_BIG;
		}
		memcpy(sh->smp_slot, res.smp_slot, res.nsamp);
	}
	sh->nuniform = res.nuniform;
	/* Only without the one-quad secondary program ctx_sec_pds() gives */
	sh->attribs.no_dummy = getenv("SGX_NO_MIN_SEC") &&
			       stage == UIR_STAGE_FRAGMENT &&
			       sh->attribs.nset && !sh->pool_dwords &&
			       !sh->nuniform && !sh->pool_base;
	free(sh->uni_base);
	free(sh->uni_width);
	sh->uni_base = NULL;
	sh->uni_width = NULL;
	if (res.nuniform) {
		sh->uni_base = malloc(res.nuniform);
		sh->uni_width = malloc(res.nuniform);
		if (!sh->uni_base || !sh->uni_width) {
			uir_codegen_result_fini(&res);
			return SGX_SHADER_TOO_BIG;
		}
		memcpy(sh->uni_base, res.uni_base, res.nuniform);
		memcpy(sh->uni_width, res.uni_width, res.nuniform);
	}
	sh->uses_kill = res.uses_kill;
	sh->pt_phase1 = res.pt_phase1;
	sh->pt_pool_dw = res.pt_pool_dw;
	sh->end_fold = res.end_fold;
	sh->end_fold_reg = res.end_fold_reg;
	sh->end_fold_word = res.end_fold_word;
	/* Only a program that discards took the form; and PCOEFF's reads are
	 * raw words the backend's count does not see. */
	if (!sh->pt_phase1)
		sh->attribs.pt_coeff = 0;
	else if (sh->nprimattr < opts.frag_pt_pa + 3u)
		sh->nprimattr = opts.frag_pt_pa + 3u;
	sh->coord_f16 = res.coord_f16;
	if (res.coord_f16)
		fprintf(sgx_log(), "sgx: a sample packs its coordinate to f16 "
			"in a temporary, which is SGX_SMP_F16_COORD's doing - "
			"the unit ignores that operand and stays at texel "
			"(0,0), so this program's textured draws come back one "
			"flat colour. Unset it and the coordinate goes as f32 "
			"registers, which the unit reads\n");
	uir_codegen_result_fini(&res);
	sh->tex_preiterated = (unsigned)opts.frag_tex_preiterated;

	if (!ends(sh->code, sh->ninsns)) {
		if (err)
			snprintf(err, errn,
				 "last instruction lacks .end; it would run on");
		return SGX_SHADER_NO_END;
	}

	if (res.nlimm > UIR_MAX_LIMM)
		return SGX_SHADER_TOO_BIG;
	memcpy(sh->limm, res.limm, res.nlimm * sizeof sh->limm[0]);
	sh->nlimm = res.nlimm;
	sh->compiled = 1;
	{
		static unsigned gen;

		sh->gen = __atomic_add_fetch(&gen, 1u, __ATOMIC_RELAXED);
	}
	return SGX_SHADER_OK;
}

void sgx_shader_fini(struct sgx_shader *sh)
{
	if (!sh)
		return;
	free(sh->code);
	free(sh->uni_base);
	free(sh->uni_width);
	free(sh->smp_slot);
	sh->code = NULL;
	sh->uni_base = NULL;
	sh->uni_width = NULL;
	sh->smp_slot = NULL;
	sh->nsamp = sh->nsmp_slots = 0;
	sh->nuniform = 0;
	sh->code_cap = 0;
	sh->ninsns = 0;
	sh->compiled = 0;
}
