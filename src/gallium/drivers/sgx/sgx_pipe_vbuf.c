/* The vertex path: the draw module's output, turned into hardware vertices.
 *
 * The hardware's vertex program is still the captured frame's pass-through, so
 * a caller's vertex shader cannot run on the part. It runs in Mesa's draw
 * module instead - the same arrangement i915 uses - and what arrives here is
 * already transformed, clipped and viewport-mapped. That is exactly what the
 * frame wants: screen-space positions, a colour and a coordinate set, eleven
 * floats a vertex.
 *
 * So this file is short by design. It describes that eleven-float vertex to
 * the draw module, takes the vertices back, and hands them to sgx_draw().
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include "pipe/p_context.h"
#include "pipe/p_state.h"
#include "draw/draw_context.h"
#include "draw/draw_vbuf.h"
#include "draw/draw_vertex.h"
#include "util/u_memory.h"

#include "sgx_pipe_vbuf.h"
#include "sgx_context.h"

#include <stdio.h>
#include <stdlib.h>

/* getenv() is a linear scan of the environment and glibc's does a strncmp per
 * entry; these knobs sit in per-draw paths, and asking per draw measured at
 * nearly two fifths of ioquake3's CPU. The answer cannot change during a run,
 * so each site remembers it. */
#define SGX_ENVS(name) __extension__({					\
	static const char *sgx_envs_cached_;				\
	static int sgx_envs_got_;					\
	if (!sgx_envs_got_) {						\
		sgx_envs_cached_ = getenv(name);			\
		sgx_envs_got_ = 1;					\
	}								\
	sgx_envs_cached_;						\
})


static int sgx_vbuf_debug(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = SGX_ENVS("SGX_DEBUG");

		on = e && *e && *e != '0';
	}
	return on;
}

#define sgx_dbg(...) do { if (sgx_vbuf_debug()) fprintf(sgx_log(), "sgx: " __VA_ARGS__); } while (0)

/* getenv() walks the whole environment. The knobs below sit in per-draw and
 * per-vertex paths, so each is read once into a caller-owned cache; the test
 * stays "is it set at all", which is what these were. */
static int sgx_vbuf_env_set(const char *name, signed char *cache)
{
	if (*cache < 0)
		*cache = getenv(name) != NULL;
	return *cache;
}

static int sgx_vbuf_canary(void)
{
	static signed char on = -1;

	return sgx_vbuf_env_set("SGX_VBUF_CANARY", &on);
}

/* SGX_HUD_TRACE=1 reports every draw whose first vertex lands within
 * SGX_HUD_EDGE pixels of the top or the bottom of the framebuffer, which is
 * where a 2D overlay sits whichever way the viewport puts y. */
static int sgx_vbuf_hud_trace(void)
{
	static signed char on = -1;

	return sgx_vbuf_env_set("SGX_HUD_TRACE", &on);
}

static float sgx_vbuf_env_f(const char *name, float def)
{
	const char *e = getenv(name);

	return e && *e ? (float)atof(e) : def;
}

/* Fragment inputs the record can feed, the same sixteen the fragment side
 * counts to. */
#define SGX_VBUF_MAX_VARY	16u

struct sgx_vbuf {
	struct vbuf_render base;
	struct sgx_context *ctx;
	struct draw_context *draw;

	struct vertex_info vinfo;
	int have_color, have_tex;
	/* The fragment program vinfo was laid out for, and its compile: a
	 * program freed and another built at the same address is not it */
	const void *layout_fs;
	unsigned layout_gen;

	void *verts;			/* what the draw module fills */
	size_t verts_size;
	unsigned vertex_size;		/* bytes; 44 without a coordinate set, 48 with */

	enum mesa_prim prim;
	float *gather;			/* indexed draws, expanded */
	size_t gather_size;		/* bytes, not vertices */
	float *clip;			/* scissor-clipped triangles */
	unsigned clip_cap;		/* in vertices */
	unsigned clip_stride;		/* bytes per vertex it was sized for */
	size_t verts_used;
	const struct xpsb_attribs *attribs;	/* the sets the program reads */
	/* The varying feeding each set, by fragment input number. Sixteen is
	 * the bound the fragment side counts inputs to throughout. */
	int found[SGX_VBUF_MAX_VARY];
	int nfound;
	float *line;			/* line segments widened to quads */
	unsigned line_cap;		/* in vertices */
	unsigned line_stride;		/* bytes per vertex it was sized for */
	/* The clipper's two scratch polygons. Sized for the record actually
	 * in use rather than for a fixed width: a three-set record is twenty
	 * floats, and a fixed sixteen made the clipper drop every triangle
	 * it was handed. */
	float *clip_a, *clip_b;
	unsigned clip_ab_floats;	/* floats per vertex they hold */
	/* The index order a strip, fan or quad expands into. Kept on the
	 * struct and grown on demand rather than allocated per draw: it was a
	 * MALLOC and a FREE on every draw_elements() and draw_arrays(). */
	unsigned *order;
	size_t order_cap;		/* in indices */
	/* An indexed draw's indices onto the vertices it uploads, and the
	 * ones the next sgx_draw() takes (NULL: sequential) */
	uint16_t *ib;
	size_t ib_cap;			/* in indices */
	const uint16_t *draw_idx;
	unsigned draw_nidx;
	/* Which dword of the record carries gl_PointSize, or -1. The widening
	 * reads it per vertex; the ISP reads it for a native point. */
	int psize_dw;
	/* Whether that dword is the vertex program's own output. It is not
	 * when a native point carries the rasterizer's constant instead, and
	 * reading a placeholder as a size drew a one pixel point sixteen
	 * wide once already. */
	int psize_from_vs;
	/* Whether the frame prepends the ISP's own coordinate set - the UV a
	 * sprite object produces, which sgx_context.c puts ahead of the
	 * program's sets. The record's sets begin behind it, so the element
	 * list has to start there too. */
	int sprite_set;
	/* Point sprites, from the rasterizer state: the TEXCOORD indices
	 * GL_COORD_REPLACE rewrites and whether t runs from the top. */
	unsigned sprite_enable;
	int sprite_upper_left;
	/* The size comes from the record's gl_PointSize; otherwise the
	 * rasterizer's constant, whatever the program wrote. */
	int psize_per_vertex;
};

static int sgx_vbuf_env_native_prim(void);
static int sgx_vbuf_scissoring(const struct sgx_vbuf *v);

/* Which way up the sprite's own coordinate runs. The widening path honours
 * GL's origin (sgx_vbuf_set_sprite's upper_left) and the native one did not,
 * which is the whole of why the sprite-coordinate case failed with native
 * points on. The part has an object type per direction and the vendor picks
 * between them the same way, swapping to SPRITE10UV when the target is
 * flipped (opengles2/validate.c:2633-2637). */
static unsigned sgx_point_objtype(const struct sgx_vbuf *v)
{
	const char *e = SGX_ENVS("SGX_POINT_OBJTYPE");

	if (e && *e)
		return (unsigned)strtoul(e, NULL, 0);
	return (v && v->sprite_upper_left) ? SGX_ISP_OBJ_SPRITEUV :
					     SGX_ISP_OBJ_SPRITE10UV;
}
static int sgx_vbuf_is_line(const struct sgx_vbuf *v);

static int sgx_vbuf_in_band(const struct sgx_vbuf *v, const void *data,
			    unsigned count)
{
	float edge = sgx_vbuf_env_f("SGX_HUD_EDGE", 60.0f);
	float h = (float)v->ctx->fb.height, y;

	if (!count || !data || !v->vertex_size)
		return 0;
	y = ((const float *)data)[1];
	return y <= edge || y >= h - edge;
}

/* Three attributes, always, whether the shader produces them or not: the
 * vertex is a fixed record on this part, so a missing colour is a colour the
 * hardware still reads. Emitting them unconditionally keeps the record's
 * offsets constant, and the elements below simply omit the ones that have no
 * source, which leaves sgx_draw()'s defaults in place. */
/* Where the layout put an emitted attribute, in bytes into the draw module's
 * vertex. The record's own offsets were literals - 16 for the colour, eight
 * floats for the first set - which are only right while the emit order below
 * never changes. Asking the layout is the same answer and cannot drift from
 * it. */
static unsigned sgx_vbuf_emit_off(const struct sgx_vbuf *v, unsigned k)
{
	static const unsigned char sz[] = {
		[EMIT_1F] = 4, [EMIT_2F] = 8, [EMIT_3F] = 12, [EMIT_4F] = 16,
	};
	unsigned i, off = 0;

	for (i = 0; i < k && i < v->vinfo.num_attribs; i++) {
		unsigned e = v->vinfo.attrib[i].emit;

		off += e < sizeof sz / sizeof sz[0] && sz[e] ? sz[e] : 16u;
	}
	return off;
}

/* The fragment input coordinate set s is fed from: not s itself, since
 * sampled sets are numbered first and an input with no set (gl_FrontFacing)
 * takes no number. */
static unsigned sgx_vbuf_set_input(const struct sgx_vbuf *v, unsigned s,
				   unsigned nset)
{
	int fv = sgx_fs_set_varying(v->ctx, s);

	if (fv >= 0)
		return (unsigned)fv;
	return sgx_fs_sets_swapped(v->ctx) && nset == 2 ? (s ^ 1u) : s;
}

static void sgx_vbuf_layout(struct sgx_vbuf *v)
{
	struct vertex_info *vi = &v->vinfo;
	unsigned tex_mask = sgx_fs_tex_inputs(v->ctx);
	const struct xpsb_attribs *at = sgx_fs_attribs(v->ctx);
	int found[SGX_VBUF_MAX_VARY], nfound = 0, colour = -1, tex = -1;
	unsigned si;
	int fcset = sgx_fs_fragcoord_set(v->ctx);
	int pos, i, sprite_uv;

	v->ctx->point_size_in_record = 0;
	v->psize_dw = -1;
	v->psize_from_vs = 0;
	v->sprite_set = 0;
	pos = draw_find_shader_output(v->draw, TGSI_SEMANTIC_POSITION, 0);

	/* The vertex output each fragment input reads, looked up by the
	 * semantic that input carries.
	 *
	 * This walked the semantics instead - colour, then generic, then
	 * texcoord, by semantic index - and called the result "the order a
	 * fragment program's inputs are declared". Nothing requires the two to
	 * agree: a program declaring a coordinate before a colour is numbered
	 * the other way round by that walk, and every later step indexes this
	 * by the input number, so the record carried one input's data where
	 * another's was read. Asking for each input's own semantic is the same
	 * answer wherever they do agree and the right one where they do not. */
	{
		const unsigned char *fsem = NULL, *fidx = NULL;
		unsigned nin = sgx_fs_inputs(v->ctx, &fsem, &fidx);

		for (i = 0; i < (int)nin && nfound < (int)SGX_VBUF_MAX_VARY;
		     i++) {
			int at = draw_find_shader_output(v->draw, fsem[i],
							 fidx[i]);

			/* A program writing only the back colour: the draw
			 * module's two-sided stage has nothing to copy it to */
			if (at < 0 && fsem[i] == TGSI_SEMANTIC_COLOR)
				at = draw_find_shader_output(v->draw,
							     TGSI_SEMANTIC_BCOLOR,
							     fidx[i]);

			/* A fragment input the vertex program does not write
			 * still takes its place, so input n stays found[n]. */
			found[nfound++] = at;
		}
	}

	/* One of them is the colour the fragment program reads from pa0 and
	 * one is the coordinate the texture unit iterates. The program says
	 * which: a varying it samples with is a coordinate, and anything else
	 * is the colour. Getting this the wrong way round leaves the colour at
	 * its default and samples the texture at whatever the colour was. */
	for (i = 0; i < nfound; i++) {
		if (tex_mask & (1u << i)) {
			if (tex < 0)
				tex = found[i];
		} else if (colour < 0) {
			colour = found[i];
		}
	}
	if (colour < 0 && tex < 0 && nfound)
		colour = found[0];
	/* The colour slot carries the input the fragment program was compiled
	 * to unpack, not simply the first one nothing samples. Mesa packs four
	 * of alacritty's varyings into three, and taking the first left the
	 * third never emitted at all: the record carried the second twice and
	 * the background colour lost the half that says how opaque it is. */
	{
		int pi = sgx_fs_packed_in(v->ctx);

		if (pi >= 0 && pi < nfound)
			colour = found[pi];
	}

	/* Both are off on the attribs path: a varying handed over as floats in
	 * a coordinate set must not also be emitted as the packed colour. It
	 * was, so the record carried the same value twice, the frame's
	 * iterator issued the packed dword into the first primary attribute,
	 * and a program compiled to read floats there got an 8888 dword
	 * reinterpreted as IEEE-754 - denormals near 1e-43, which write as
	 * zero. glmark2's gouraud rendered its whole canvas black for it. */
	/* A program with coordinate sets can still take one varying as the
	 * packed colour, and then the record's colour slot has to be written.
	 * Left at ctx_upload_vertices()' defaults it is four 1.0f, which the
	 * iterator packs to ffffffff - alacritty's background pass read that
	 * as an opaque blue and painted a rectangle behind every run of text
	 * where it should have discarded. */
	v->have_color = colour >= 0 && (!at || at->colour);
	v->have_tex = tex >= 0 && !at;
	v->attribs = at;
	v->nfound = nfound;
	if (sgx_vbuf_debug()) {
		unsigned q;

		fprintf(sgx_log(), "sgx: vbuf: pos %d nfound %d colour %d tex %d "
			"attribs %d have_color %d have_tex %d fs %p\n", pos,
			nfound, colour, tex, at ? (int)at->nset : -1,
			v->have_color, v->have_tex,
			(const void *)sgx_ctx_fs(v->ctx));
		for (q = 0; at && q < at->nset; q++)
			fprintf(sgx_log(), "sgx: vbuf: set %u width %u sampled %u"
				" found %d\n", q, at->set[q].width,
				at->set[q].sampled,
				sgx_vbuf_set_input(v, q, at->nset) <
				(unsigned)nfound ?
				found[sgx_vbuf_set_input(v, q, at->nset)] : -1);
	}
	memcpy(v->found, found, sizeof found);
	sgx_dbg("layout: %d varying(s), tex mask 0x%x -> colour %d, coord %d\n",
		nfound, tex_mask, colour, tex);

	vi->num_attribs = 0;
	draw_emit_vertex_attr(vi, EMIT_4F, pos < 0 ? 0 : pos);
	/* A program that computes with a varying is handed it as floats in a
	 * coordinate set rather than as the packed colour, because a packed
	 * dword read as four floats saturates to nonsense. The record then
	 * carries it at its own width in the third slot, and the colour slot
	 * keeps whatever the shader put there. */
	draw_emit_vertex_attr(vi, EMIT_4F, colour < 0 ? 0 : colour);
	/* SGX_POINT_SIZE_FIRST puts the size ahead of the coordinate sets
	 * instead of after them. The DDK's offsets ascend past the texcoords
	 * before reaching the size, so after is the reading; this is here to
	 * try the other one rather than argue about it. */
	if (sgx_vbuf_env_native_prim() && SGX_ENVS("SGX_POINT_SIZE_FIRST") &&
	    draw_find_shader_output(v->draw, TGSI_SEMANTIC_PSIZE, 0) >= 0) {
		/* psize_dw as well as the attribute: the emit copies the size
		 * into the record by that index, and without it the probe
		 * moved a dword nothing filled - which is how the offset
		 * sweeps came to answer nothing at all. */
		v->psize_dw = (int)(sgx_vbuf_emit_off(v, vi->num_attribs) / 4u);
		v->psize_from_vs = 1;
		draw_emit_vertex_attr(vi, EMIT_1F,
			draw_find_shader_output(v->draw,
						TGSI_SEMANTIC_PSIZE, 0));
		v->ctx->point_size_in_record = 1;
	}
	sprite_uv = sgx_sprite_uv_set(v->ctx);
	v->sprite_set = sprite_uv;
	if (sprite_uv)
		draw_emit_vertex_attr(vi, EMIT_2F, pos < 0 ? 0 : pos);
	if (at) {
		/* One coordinate set per fragment input, in declaration order,
		 * each at the width the program's issue list claims. A shader
		 * that samples and shades needs both - the texel's coordinate
		 * and the iterated colour are different quantities and cannot
		 * share a set. */
		unsigned s;

		for (s = 0; s < at->nset; s++) {
			/* Indexed by the set's width, so it has to cover
			 * every value the mask below can produce - it had
			 * five entries and was read with a three-bit index,
			 * which walked off the end for a width of five or
			 * more. */
			static const unsigned emit[8] = {
				EMIT_3F, EMIT_3F, EMIT_2F, EMIT_3F, EMIT_4F,
				EMIT_4F, EMIT_4F, EMIT_4F
			};
			/* The varying this set was given, which is not the
			 * set's own position: sampled sets are numbered
			 * first so their index is a texissue the frame can
			 * hand a texture unit. */
			unsigned fs = sgx_vbuf_set_input(v, s, at->nset);
			int src = (int)fs < nfound ? found[fs] : -1;

			/* gl_FragCoord is fed from the position the epilogue
			 * already put in the record: interpolated across the
			 * triangle it is the window coordinate, which is what
			 * the fragment program is asking for. */
			if ((int)s == fcset)
				src = pos;
			if ((at->set[s].width & 7u) < 2u ||
			    (at->set[s].width & 7u) > 4u)
				fprintf(sgx_log(), "sgx: BAD ATTRIBS: set %u "
					"width %u is not 2..4; the record and "
					"the iterator will disagree about the "
					"vertex\n", s, at->set[s].width);
			draw_emit_vertex_attr(vi, emit[at->set[s].width & 7u],
					      src < 0 ? 0 : src);
		}
	} else if (!sprite_uv) {
		draw_emit_vertex_attr(vi, EMIT_3F, tex < 0 ? 0 : tex);
	}
	/* A native point takes its size from the record. The ISP has no point
	 * width - the field at [31:28] sizes lines, and a sprite rasterises
	 * nothing whatever it is set to - so the size is a vertex output the
	 * MTE reads, the way the vendor emits FFGEN_OUTPUT_POINTSIZE. The
	 * offsets in the DDK put it after the coordinate sets and before the
	 * fog, so it goes on the end here, and bit 8 of the output selects
	 * tells the MTE to look for it.
	 *
	 * Only for a native point: a widened one is already the size it should
	 * be, and the extra dword would leave the record disagreeing with what
	 * the frame declares.
	 *
	 * The primitive is not known here - the draw module asks for the
	 * layout before it says what it is drawing - so this follows the
	 * vertex program instead: a program that writes a size gets a dword
	 * for it. A triangle ignores the size it is handed, and the record
	 * still says how wide it is, so carrying it costs one dword. */
	/* Only when the state says the program's size is the one to use: the
	 * draw module runs the whole program either way, so the output holds
	 * what the shader wrote whether or not GL_VERTEX_PROGRAM_POINT_SIZE is
	 * on, and reading it regardless drew glPointSize(3) nine wide.
	 *
	 * A native point needs the dword whether or not the program writes
	 * one: without it the frame cannot set the MTE's size bit and the
	 * sprite rasterises nothing at all. Where the program has no size the
	 * dword is a placeholder the emit fills with the rasterizer's
	 * constant, and psize_from_vs says which of the two it is. */
	if (!SGX_ENVS("SGX_POINT_SIZE_FIRST") &&
	    (v->psize_per_vertex || sprite_uv)) {
		/* SGX_NO_PT_PER_VERTEX asks for the rasterizer's constant
		 * rather than the program's output, which is a source for the
		 * dword and not a reason to leave it out: without the dword a
		 * native point has no size bit and draws nothing at all. */
		int psz = (v->psize_per_vertex &&
			   !SGX_ENVS("SGX_NO_PT_PER_VERTEX")) ?
			  draw_find_shader_output(v->draw,
						  TGSI_SEMANTIC_PSIZE, 0) : -1;

		sgx_dbg("layout: point size output %d\n", psz);
		if (psz >= 0 || sprite_uv) {
			/* SGX_PT_SIZE_DW pads the record so the size lands at
			 * a chosen dword. The MTE reads it from somewhere the
			 * record has to match, and with a sprite that now
			 * rasterises the offset can be searched for rather
			 * than argued about. */
			const char *at_dw = SGX_ENVS("SGX_PT_SIZE_DW");
			unsigned want = at_dw && *at_dw ?
					(unsigned)strtoul(at_dw, NULL, 0) : 0u;

			while (want &&
			       sgx_vbuf_emit_off(v, vi->num_attribs) / 4u <
			       want)
				draw_emit_vertex_attr(vi, EMIT_1F,
						      pos < 0 ? 0 : pos);
			v->psize_dw = (int)(sgx_vbuf_emit_off(v,
						vi->num_attribs) / 4u);
			v->psize_from_vs = psz >= 0;
			draw_emit_vertex_attr(vi, EMIT_1F,
					      psz >= 0 ? psz :
					      (pos < 0 ? 0 : pos));
			v->ctx->point_size_in_record = 1;
		}
	}
	draw_compute_vertex_size(vi);
	v->vertex_size = vi->size * 4;
	v->layout_fs = v->ctx->fs;
	v->layout_gen = v->ctx->fs ? v->ctx->fs->gen : 0u;
	/* What the module is asked to emit, and from which shader output.
	 * The JIT and the interpreter each build the post-vertex vertex
	 * from this, so a position read as -nan under one and not the
	 * other is answered here. */
	if (SGX_ENVS("SGX_DUMP_VINFO")) {
		unsigned q;

		fprintf(sgx_log(), "sgx: vinfo: %u attrib(s), size %u:",
			vi->num_attribs, vi->size);
		for (q = 0; q < vi->num_attribs; q++)
			fprintf(sgx_log(), " [emit %u src %u]",
				(unsigned)vi->attrib[q].emit,
				(unsigned)vi->attrib[q].src_index);
		fprintf(sgx_log(), "\n");
	}
}

static const struct vertex_info *sgx_vbuf_get_vertex_info(struct vbuf_render *r)
{
	struct sgx_vbuf *v = (struct sgx_vbuf *)r;

	sgx_vbuf_layout(v);
	return &v->vinfo;
}

void sgx_vbuf_revalidate(struct vbuf_render *r, struct draw_stage *stage)
{
	struct sgx_vbuf *v = (struct sgx_vbuf *)r;

	/* the draw module re-lays out only on its own state changes, and a
	 * program change can move the colour between a set and the packed slot */
	if (v->layout_fs != v->ctx->fs ||
	    (v->ctx->fs && v->layout_gen != v->ctx->fs->gen))
		draw_set_rasterize_stage(v->draw, stage);
}

static bool sgx_vbuf_allocate_vertices(struct vbuf_render *r,
				       uint16_t vertex_size, uint16_t nr)
{
	struct sgx_vbuf *v = (struct sgx_vbuf *)r;
	size_t want = (size_t)vertex_size * nr;

	if (want > v->verts_size) {
		FREE(v->verts);
		/* A guard past the end while SGX_VBUF_CANARY is set, so an
		 * overrun of this buffer is caught here rather than as the
		 * caller's heap failing an allocation much later. */
		v->verts = MALLOC(want + 64u);
		v->verts_size = v->verts ? want : 0;
	}
	if (v->verts && sgx_vbuf_canary())
		memset((char *)v->verts + want, 0xa5, 64u);
	v->vertex_size = vertex_size;
	v->verts_used = want;
	return v->verts != NULL;
}

static void *sgx_vbuf_map_vertices(struct vbuf_render *r)
{
	return ((struct sgx_vbuf *)r)->verts;
}

/* The coordinate the texture unit samples, in the set of its own it was given.
 *
 * The draw module emits a whole vertex output into a slot starting at its x,
 * so a coordinate Mesa packed behind another varying arrives behind it here
 * too. The sampled set is three floats projected - the third is the divisor -
 * so that set is filled with the two components the coordinate is actually in
 * and a divisor of one. The set behind it holds the same varying untouched,
 * which is what the program's own reads are based on. */
/* Every sampled set's divisor.
 *
 * A set the texture unit samples is three floats and the unit divides by the
 * third - attrib_issues() asks for texdim 3, and asking for two stalls the
 * render. A two-component texture coordinate only writes x and y, so that
 * third float is whatever the vertex output register happened to hold: the
 * coordinate came out divided by rubbish and the unit read past the end of the
 * texture, which is an MMU fault with the cache as the requestor. A plain
 * sample has no projection of its own - a projected one is TXP, which the
 * iterated path refuses - so the divisor is one. */
/* SGX_3D_S_BIAS, in slices: subtracted from every volume coordinate's
 * slice component, scaled to the volume's depth. Zero unless set. It exists
 * for one measurement - if the unit's slice centres turn out to sit at
 * integers rather than at half-slices, 0.5 here is the correction - and it
 * is the tex3dsweep case that says whether it is needed. */
static float sgx_vbuf_s_bias(void)
{
	static int have = -1;
	static float bias;

	if (have < 0) {
		const char *e = SGX_ENVS("SGX_3D_S_BIAS");

		bias = e && *e ? strtof(e, NULL) : 0.0f;
		have = 1;
	}
	return bias;
}

static void sgx_vbuf_sampled_divisor(struct sgx_vbuf *v, uint16_t min,
				     uint16_t max)
{
	const struct xpsb_attribs *at = sgx_fs_attribs(v->ctx);
	const struct sgx_shader *fs = sgx_ctx_fs(v->ctx);
	int preiter = !fs || fs->tex_preiterated;
	unsigned off = 8, s, i;

	static signed char nodiv = -1;

	if (!at || !v->verts || !v->vertex_size ||
	    sgx_vbuf_env_set("SGX_NO_DIVISOR", &nodiv))
		return;
	for (s = 0; s < at->nset; s++) {
		unsigned w = at->set[s].width & 7u;
		/* The third float, which is where a three-float sampled set's
		 * divisor belongs and where every set that renders correctly
		 * has had it.
		 *
		 * xpsb_attrib_proj_float() says T is the set's *last* float,
		 * so a four-float UVST set should divide by the fourth - and
		 * the record was moved there once. It is not that: a set
		 * divided by its fourth float would sample along a wrong but
		 * varying line, and both composite cases measure a mask that
		 * is the same at every pixel (work/fix-twosets/fixes2). The
		 * TAG is not dividing by that float at all, so the record
		 * keeps the placement every passing case uses until a probe
		 * says which float it really reads. SGX_PROJ_LAST follows the
		 * declared dimension, which is the experiment. */
		int pf = SGX_ENVS("SGX_PROJ_LAST") ?
			 xpsb_attrib_proj_float(at, s) : -1;
		unsigned dv = pf >= 0 ? (unsigned)pf : 2u;

		if (at->set[s].projected && w >= 4 &&
		    off + 4u <= v->vertex_size / 4u) {
			/* A projected sample divided here rather than by the
			 * iterator: the coordinate reaches the texture unit
			 * already divided, so the set is an ordinary four
			 * float one and the sample is a plain one. The
			 * iterator interpolates perspective-correctly, so
			 * this is exact wherever the divisor is constant
			 * across the primitive - which is every coordinate
			 * GL defaults q to one for. */
			for (i = min; i <= max; i++) {
				float *o = (float *)((char *)v->verts +
						     (size_t)i *
						     v->vertex_size) + off;
				float q = o[3];

				if (q != 0.0f && q != 1.0f) {
					o[0] /= q;
					o[1] /= q;
				}
				o[dv] = 1.0f;
			}
		} else if (at->set[s].volume && w >= 3 &&
			   off + 3u <= v->vertex_size / 4u) {
			/* The third float is the slice and stays the
			 * caller's, apart from the measurement bias. The
			 * fourth, where the set is four wide, is the 1.0 a
			 * projector would divide by - the record must carry
			 * a defined float there either way. */
			float bias = sgx_vbuf_s_bias();
			unsigned depth = sgx_fs_set_depth(v->ctx, s);
			int four = w >= 4 && off + 4u <= v->vertex_size / 4u;

			for (i = min; i <= max; i++) {
				float *o = (float *)((char *)v->verts +
						     (size_t)i *
						     v->vertex_size) + off;

				if (bias != 0.0f && depth)
					o[2] -= bias / (float)depth;
				if (four)
					o[3] = 1.0f;
			}
		} else if (at->set[s].sampled && w >= 3 && preiter &&
			   off + dv + 1u <= v->vertex_size / 4u) {
			/* Only when the texture unit iterates the coordinate:
			 * it divides by the set's T and waits for it, so it
			 * is given one. A program that samples for itself
			 * takes the coordinate from the register, and a four
			 * wide set then carries two of them - Mesa packs two
			 * vec2 varyings into one vec4 - so writing a divisor
			 * over one of them would destroy the second
			 * coordinate. That is what left every two coordinate
			 * composite black on that path. */
			for (i = min; i <= max; i++)
				*((float *)((char *)v->verts +
					    (size_t)i * v->vertex_size) +
				  off + dv) = 1.0f;
		}
		off += w;
	}
}

/* Move each set's coordinate to the front of the set. A set is sampled with
 * its first two floats, and a coordinate Mesa packed behind another arrives
 * at .zw - so the two sets that share one varying would otherwise sample with
 * the same pair. */
static void sgx_vbuf_pair_coords(struct sgx_vbuf *v, uint16_t min,
				 uint16_t max)
{
	const struct xpsb_attribs *at = sgx_fs_attribs(v->ctx);
	unsigned off = 8, s, i;

	if (!at || !v->verts || !v->vertex_size)
		return;
	for (s = 0; s < at->nset; s++) {
		unsigned w = at->set[s].width & 7u;
		unsigned char c0 = 0, c1 = 1;

		if (sgx_vbuf_debug())
			fprintf(sgx_log(), "sgx: pair: set %u w %u coord %u,%u "
				"(rc %d) off %u of %u\n", s, w, c0, c1,
				sgx_fs_set_coord(v->ctx, s, &c0, &c1), off,
				v->vertex_size / 4u);
		if (sgx_fs_set_coord(v->ctx, s, &c0, &c1) ||
		    (c0 == 0 && c1 == 1) || w < 4 ||
		    off + w > v->vertex_size / 4u) {
			off += w;
			continue;
		}
		/* The coordinate only. sgx_vbuf_sampled_divisor() places the
		 * divisor, and it runs after this, which it has to: for the
		 * second set the divisor's float is one of the two this
		 * reads. */
		for (i = min; i <= max; i++) {
			float *o = (float *)((char *)v->verts +
					     (size_t)i * v->vertex_size) + off;
			float a = o[c0], b = o[c1];

			o[0] = a;
			o[1] = b;
		}
		off += w;
	}
}

static void sgx_vbuf_split_coord(struct sgx_vbuf *v, uint16_t min,
				 uint16_t max)
{
	unsigned char c[3];
	const struct xpsb_attribs *at = sgx_fs_attribs(v->ctx);
	unsigned off = 8, s, i, w;
	int split_set = -1;
	int in = sgx_fs_coord_split(v->ctx, &split_set, c);

	if (in < 0 || split_set < 0 || !at || !v->verts || !v->vertex_size)
		return;
	if ((unsigned)split_set >= at->nset)
		return;
	for (s = 0; (int)s < split_set; s++)
		off += at->set[s].width & 7u;
	w = at->set[split_set].width & 7u;
	if (w < 4 || off + w > v->vertex_size / 4u)
		return;
	for (i = min; i <= max; i++) {
		float *o = (float *)((char *)v->verts +
				     (size_t)i * v->vertex_size) + off;
		float a = o[c[0]], b = o[c[1]], k = o[c[2]];

		o[0] = a;
		o[1] = b;
		o[2] = k;
		o[3] = 1.0f;
	}
}

static void sgx_vbuf_unmap_vertices(struct vbuf_render *r, uint16_t min,
				    uint16_t max)
{
	/* The coordinate first. A set's divisor is written into its third
	 * float, which is one of the two a packed coordinate is read from -
	 * so moving the coordinate afterwards read a divisor of one where the
	 * coordinate's first component should have been, and the unit sampled
	 * one place for every pixel. */
	/* The module's own vertex, before anything here rewrites it: a
	 * position that is already -nan at this point came out of the
	 * vertex shader that way, and one that is not was made so here. */
	if (SGX_ENVS("SGX_DUMP_DRAWVTX")) {
		struct sgx_vbuf *dv = (struct sgx_vbuf *)r;

		unsigned vi;

		/* SGX_DUMP_DRAWVTX=all prints every vertex of the range. */
		for (vi = min; dv->verts && dv->vertex_size >= 16u &&
			       vi <= max; vi++) {
			const float *f = (const float *)
				((const char *)dv->verts +
				 (size_t)vi * dv->vertex_size);
			unsigned q, nf = dv->vertex_size / 4u;

			fprintf(sgx_log(), "sgx: drawvtx %u (stride %u):",
				vi, dv->vertex_size);
			for (q = 0; q < nf && q < 12u; q++)
				fprintf(sgx_log(), " %g", f[q]);
			fprintf(sgx_log(), "\n");
			if (strcmp(SGX_ENVS("SGX_DUMP_DRAWVTX"), "all"))
				break;
		}
	}
	sgx_vbuf_pair_coords((struct sgx_vbuf *)r, min, max);
	sgx_vbuf_sampled_divisor((struct sgx_vbuf *)r, min, max);
	sgx_vbuf_split_coord((struct sgx_vbuf *)r, min, max);
	{
		struct sgx_vbuf *cv = (struct sgx_vbuf *)r;

		if (cv->verts && sgx_vbuf_canary()) {
			const unsigned char *g =
				(const unsigned char *)cv->verts + cv->verts_used;
			unsigned i;

			for (i = 0; i < 64u; i++)
				if (g[i] != 0xa5) {
					fprintf(sgx_log(), "sgx: VERTEX BUFFER "
						"OVERRUN at +%u (size %zu, "
						"stride %u)\n", i,
						cv->verts_used,
						cv->vertex_size);
					break;
				}
		}
	}
	(void)r; (void)min; (void)max;
}

static void sgx_vbuf_set_primitive(struct vbuf_render *r, enum mesa_prim prim)
{
	struct sgx_vbuf *v = (struct sgx_vbuf *)r;
	unsigned want;

	v->prim = prim;

	/* One frame rasterises one kind of object: the type and the width
	 * live in the ISP word the state block carries, so a change of
	 * primitive is a state change and the frame has to end. Points become
	 * sprites, which is the vendor's own mapping and what a later
	 * gl_PointCoord will need. */
	/* SGX_POINT_OBJTYPE varies which of the part's point shapes a point
	 * is sent as. The vendor's table says SPRITEUV, and a sprite may want
	 * a coordinate hole this record has no room for, so the two triangle
	 * forms - LINETRI and POINTTRI - are worth asking about too. */
	/* Points, yes; lines, not yet. A native line of any width costs a core
	 * recovery - `lineband` logs one with native primitives on and none
	 * with them off, and it reported a pass either way, so the recovery is
	 * what says it rather than the picture. Points cost none and fix three
	 * cases, so the two are separated rather than held together.
	 * SGX_NATIVE_LINE=1 hands lines to the ISP. */
	want = prim == MESA_PRIM_POINTS ? sgx_point_objtype(v) :
	       (sgx_vbuf_is_line(v) &&
		SGX_ENVS("SGX_NATIVE_LINE")) ? SGX_ISP_OBJ_LINE :
					       SGX_ISP_OBJ_TRI;
	/* Widened on the CPU instead, and the object type has to say so here:
	 * the widening produces triangles, and a frame whose ISP word still
	 * named a sprite would rasterise each of the six corners as one. The
	 * scissor belongs with it - the clipper only cuts triangles, so a
	 * scissored point or line cannot go over as itself, and the test that
	 * refused it in the emit came too late to keep the object type
	 * honest. */
	if (!sgx_vbuf_env_native_prim() || sgx_vbuf_scissoring(v))
		want = SGX_ISP_OBJ_TRI;
	/* One frame rasterises one shape, so taking the part's own point or
	 * line into a frame that already holds triangles ends the frame - and
	 * a submit is a tiler pass and a render that loads every tile back,
	 * which costs more than widening the handful of points that usually
	 * follow a triangle. So the native object is taken only where the
	 * frame is empty or already rasterising that shape; anywhere else the
	 * point or line is widened as it always was, and no frame ends that
	 * would not have ended anyway. A triangle cannot be widened into
	 * anything, so it still ends the frame.
	 *
	 * SGX_PRIM_SPLIT takes the native object whatever it costs, which is
	 * how the two are compared. */
	if (want != SGX_ISP_OBJ_TRI && v->ctx->draws &&
	    v->ctx->prim_objtype == SGX_ISP_OBJ_TRI &&
	    !SGX_ENVS("SGX_PRIM_SPLIT"))
		want = SGX_ISP_OBJ_TRI;
	if (want != v->ctx->prim_objtype) {
		sgx_perf_note("primitive type");
		/* A record carries its own ISP object type and its own VDM
		 * command, so a frame can hold both shapes and the change
		 * only has to open another record. Ending the frame for it
		 * cost the X server two hundred submits painting one screen
		 * of text, where it alternates glyph points with fills. */
		if (v->ctx->draws && !sgx_mix_prim() && !sgx_flush(v->ctx))
			sgx_set_clear_enable(v->ctx, 0);
		v->ctx->prim_objtype = want;
	}
}

static void sgx_vbuf_release_vertices(struct vbuf_render *r)
{
	(void)r;
}

static void sgx_vbuf_destroy(struct vbuf_render *r)
{
	struct sgx_vbuf *v = (struct sgx_vbuf *)r;

	FREE(v->verts);
	FREE(v->gather);
	FREE(v->order);
	free(v->ib);
	free(v->clip);
	free(v->clip_a);
	free(v->clip_b);
	free(v->line);
	FREE(v);
}


/* Clip a triangle list to the scissor rectangle.
 *
 * Nothing in the reverse-engineered register set is a scissor, so it is done
 * to the geometry instead: each triangle is cut against the four edges by
 * Sutherland-Hodgman and the polygon that comes out is fanned back into
 * triangles. The vertices reaching this backend are already in screen space -
 * the draw module has transformed, divided and viewport-mapped them - so the
 * rectangle is in the same units and clipping is a straight interpolation of
 * every float in the record.
 *
 * Returns the number of vertices written to `out`, which the caller sizes at
 * six triangles per input triangle: each of the four edges can add at most one
 * vertex, so a triangle becomes at most a heptagon, which fans into five.
 */
#define SGX_CLIP_MAX_VERTS	8

static void clip_lerp(float *d, const float *a, const float *b, float t,
		      unsigned floats)
{
	unsigned i;

	for (i = 0; i < floats; i++)
		d[i] = a[i] + (b[i] - a[i]) * t;
}

/* Inside test and parameter for one edge. axis 0 is x, 1 is y; `keep_ge` says
 * the inside is the side above the limit. */
static float clip_dist(const float *v, int axis, float lim, int keep_ge)
{
	return keep_ge ? v[axis] - lim : lim - v[axis];
}

static unsigned clip_poly_edge(const float *in, unsigned n, float *out,
			       unsigned floats, int axis, float lim,
			       int keep_ge)
{
	unsigned i, m = 0;

	for (i = 0; i < n; i++) {
		const float *a = in + (size_t)i * floats;
		const float *b = in + (size_t)((i + 1) % n) * floats;
		float da = clip_dist(a, axis, lim, keep_ge);
		float db = clip_dist(b, axis, lim, keep_ge);

		if (da >= 0.0f) {
			memcpy(out + (size_t)m * floats, a, floats * 4);
			m++;
		}
		if ((da >= 0.0f) != (db >= 0.0f)) {
			float t = da / (da - db);

			clip_lerp(out + (size_t)m * floats, a, b, t, floats);
			m++;
		}
		if (m + 2 > SGX_CLIP_MAX_VERTS)
			break;
	}
	return m;
}

static unsigned sgx_vbuf_scissor_tris(struct sgx_vbuf *v, const float *in,
				      unsigned nverts, float *out)
{
	unsigned floats = v->vertex_size / 4;
	const float sx0 = v->ctx->scissor_x0, sx1 = v->ctx->scissor_x1;
	const float sy0 = v->ctx->scissor_y0, sy1 = v->ctx->scissor_y1;
	float *a, *b;
	unsigned t, n, k, m = 0;

	if (!floats)
		return 0;
	/* Grown to the record in use. It was a pair of fixed sixteen-float
	 * arrays with a bail above them, so a record wider than that - which
	 * is what a third coordinate set makes - had every one of its
	 * triangles dropped here, silently: ioquake3's world was clipped away
	 * in full, 1892 draws of a seventy-second run, and rendered flat. */
	if (floats > v->clip_ab_floats || !v->clip_a || !v->clip_b) {
		float *na = realloc(v->clip_a, (size_t)SGX_CLIP_MAX_VERTS *
					       floats * sizeof *na);
		float *nb = realloc(v->clip_b, (size_t)SGX_CLIP_MAX_VERTS *
					       floats * sizeof *nb);

		if (na)
			v->clip_a = na;
		if (nb)
			v->clip_b = nb;
		if (!na || !nb) {
			fprintf(sgx_log(), "sgx: the clipper cannot size itself "
				"for a %u float record; the draw is dropped\n",
				floats);
			return 0;
		}
		v->clip_ab_floats = floats;
	}
	a = v->clip_a;
	b = v->clip_b;
	for (t = 0; t + 2 < nverts; t += 3) {
		const float *p0 = in + (size_t)t * floats;
		const float *p1 = p0 + floats;
		const float *p2 = p1 + floats;
		float lo_x, hi_x, lo_y, hi_y;

		/* Trivially accepted: every vertex inside all four edges, by
		 * the clipper's own test (inside is clip_dist() >= 0) on the
		 * same floats and the same window space - x is [0], y is [1],
		 * whatever the winding. Each pass would then copy the polygon
		 * through untouched and the fan below would emit these three
		 * vertices in this order, so the memcpy is the same bytes.
		 * Read per vertex rather than off a box: a box built with
		 * min/max ignores a NaN coordinate, and this must not. Any
		 * comparison against NaN is false, so such a triangle falls
		 * through to the full clipper, which is where it was. */
		if (p0[0] >= sx0 && p0[0] <= sx1 &&
		    p0[1] >= sy0 && p0[1] <= sy1 &&
		    p1[0] >= sx0 && p1[0] <= sx1 &&
		    p1[1] >= sy0 && p1[1] <= sy1 &&
		    p2[0] >= sx0 && p2[0] <= sx1 &&
		    p2[1] >= sy0 && p2[1] <= sy1) {
			memcpy(out + (size_t)m * floats, p0, floats * 4 * 3);
			m += 3;
			continue;
		}
		/* Trivially rejected: the triangle's box wholly beyond one
		 * edge. That pass then finds no vertex inside and no crossing
		 * and returns nothing; every later pass only shrinks the
		 * polygon back into the box, so the box answers for all four.
		 * A NaN vertex is outside every edge here too, so leaving it
		 * out of the box is the same answer. */
		lo_x = hi_x = p0[0];
		if (p1[0] < lo_x) lo_x = p1[0];
		if (p1[0] > hi_x) hi_x = p1[0];
		if (p2[0] < lo_x) lo_x = p2[0];
		if (p2[0] > hi_x) hi_x = p2[0];
		lo_y = hi_y = p0[1];
		if (p1[1] < lo_y) lo_y = p1[1];
		if (p1[1] > hi_y) hi_y = p1[1];
		if (p2[1] < lo_y) lo_y = p2[1];
		if (p2[1] > hi_y) hi_y = p2[1];
		if (hi_x < sx0 || lo_x > sx1 || hi_y < sy0 || lo_y > sy1)
			continue;
		memcpy(a, p0, floats * 4 * 3);
		n = 3;
		n = clip_poly_edge(a, n, b, floats, 0, sx0, 1);
		if (!n) continue;
		n = clip_poly_edge(b, n, a, floats, 0, sx1, 0);
		if (!n) continue;
		n = clip_poly_edge(a, n, b, floats, 1, sy0, 1);
		if (!n) continue;
		n = clip_poly_edge(b, n, a, floats, 1, sy1, 0);
		if (n < 3) continue;
		/* Fan the polygon back into triangles. */
		for (k = 1; k + 1 < n; k++) {
			memcpy(out + (size_t)m * floats, a, floats * 4);
			m++;
			memcpy(out + (size_t)m * floats,
			       a + (size_t)k * floats, floats * 4);
			m++;
			memcpy(out + (size_t)m * floats,
			       a + (size_t)(k + 1) * floats, floats * 4);
			m++;
		}
	}
	return m;
}

static int sgx_vbuf_scissoring(const struct sgx_vbuf *v)
{
	/* Only a box that removes something. Clipping every triangle against
	 * the whole surface is work for no fragment - ioquake3 ran 4550 of
	 * them a frame. */
	return sgx_scissor_clips(v->ctx);
}

/* Point the context at a run of hardware vertices and draw them. The elements
 * name where each piece sits in the record the draw module just wrote; the
 * ones with no source are left out, so the record's defaults stand. */
static void sgx_vbuf_emit_raw(struct sgx_vbuf *v, const void *data,
			      unsigned count);

/* Widen line segments into triangles.
 *
 * The draw module leaves width-one lines alone - draw_pipe_validate.c tests
 * line_width != 1.0f - because it expects the part to rasterise them, and this
 * one has no line rasteriser. Every point and line X draws is width one, so
 * without this each one reached the backend as a primitive with no path and
 * was dropped: PolyLine, PolySegment, PolyRectangle and the text cursor all
 * disappeared.
 *
 * in holds 2 vertices per segment. Each becomes two triangles around the
 * segment's own normal, the attributes taken from the endpoint each corner
 * belongs to so anything interpolated along the line still is. */
/* Where an axis-aligned line's band lies, in whole pixels: the first row (or
 * column) the centre falls in, and one past the last.
 *
 * Extruded by half the width either side, a one-pixel line through y = 32.0
 * has its long edges at 31.5 and 32.5 - which is exactly where the rasteriser
 * samples, so whether a row is covered is settled by the fill rule and by
 * rounding rather than by the geometry. sgx_vbuf_widen_points() snaps a
 * square for the same reason and records what leaving it unsnapped cost. A
 * diagonal has no whole-pixel band and keeps the extrusion. */
static void sgx_vbuf_line_band(float c, float hw, float *lo, float *hi)
{
	float w = hw * 2.0f < 1.0f ? 1.0f : floorf(hw * 2.0f + 0.5f);

	*lo = floorf(c - hw + 0.5f);
	*hi = *lo + w;
}

static unsigned sgx_vbuf_widen_lines(struct sgx_vbuf *v, const float *in,
				     unsigned nverts, float **out)
{
	unsigned floats = v->vertex_size / 4;
	unsigned seg = nverts / 2, s, m = 0;
	float hw = v->ctx->line_width * 0.5f;
	/* SGX_NO_LINE_SNAP restores the unsnapped extrusion, to compare. */
	static signed char nosnap = -1;
	int snap = !sgx_vbuf_env_set("SGX_NO_LINE_SNAP", &nosnap);

	if (!seg)
		return 0;
	if (seg * 6u > v->line_cap || v->vertex_size > v->line_stride) {
		float *p = realloc(v->line, (size_t)seg * 6u * v->vertex_size);

		if (!p)
			return 0;
		v->line = p;
		v->line_cap = seg * 6u;
		v->line_stride = v->vertex_size;
	}
	if (hw < 0.5f)
		hw = 0.5f;
	for (s = 0; s < seg; s++) {
		const float *a = in + (size_t)(2 * s) * floats;
		const float *b = in + (size_t)(2 * s + 1) * floats;
		float dx = b[0] - a[0], dy = b[1] - a[1];
		float len = sqrtf(dx * dx + dy * dy);
		float nx, ny, lox, loy, hix, hiy;
		unsigned k;
		/* corner c takes its attributes from endpoint src[c] */
		static const unsigned char src[6] = { 0, 0, 1, 0, 1, 1 };
		static const signed char sgn[6] = { 1, -1, -1, 1, -1, 1 };

		if (len < 1e-6f) {
			nx = hw; ny = 0.0f;
		} else {
			nx = -dy / len * hw; ny = dx / len * hw;
		}
		lox = -nx; loy = -ny; hix = nx; hiy = ny;
		/* Both endpoints share the coordinate the band is built on -
		 * a[1] for a flat segment, a[0] for an upright one - so one
		 * snap covers the whole quad. */
		if (snap && dy == 0.0f && dx != 0.0f) {
			float lo, hi;

			sgx_vbuf_line_band(a[1], hw, &lo, &hi);
			lox = hix = 0.0f;
			loy = lo - a[1];
			hiy = hi - a[1];
		} else if (snap && dx == 0.0f && dy != 0.0f) {
			float lo, hi;

			sgx_vbuf_line_band(a[0], hw, &lo, &hi);
			loy = hiy = 0.0f;
			lox = lo - a[0];
			hix = hi - a[0];
		}
		for (k = 0; k < 6; k++) {
			const float *e = src[k] ? b : a;
			float *o = v->line + (size_t)m * floats;

			memcpy(o, e, v->vertex_size);
			o[0] = e[0] + (sgn[k] > 0 ? hix : lox);
			o[1] = e[1] + (sgn[k] > 0 ? hiy : loy);
			m++;
		}
	}
	*out = v->line;
	return m;
}

/* Whether coordinate set s is a point sprite's: gl_PointCoord's, or a
 * TEXCOORD GL_COORD_REPLACE names. Found by the fragment input the set feeds,
 * the same way sgx_vbuf_layout() laid the record out. */
static int sgx_vbuf_set_is_sprite(const struct sgx_vbuf *v, unsigned s)
{
	const unsigned char *fsem = NULL, *fidx = NULL;
	unsigned nin = sgx_fs_inputs(v->ctx, &fsem, &fidx);
	int fv = sgx_fs_set_varying(v->ctx, s);

	if (fv < 0 || (unsigned)fv >= nin)
		return 0;
	return fsem[fv] == TGSI_SEMANTIC_PCOORD ||
	       (fsem[fv] == TGSI_SEMANTIC_TEXCOORD && fidx[fv] < 32 &&
		((v->sprite_enable >> fidx[fv]) & 1u));
}

/* The coordinate sets a point sprite writes, each with its offset in floats -
 * the sets' widths summed behind the eight fixed dwords - and how many floats
 * of it to write. Returns how many sets. */
static unsigned sgx_vbuf_sprite_sets(const struct sgx_vbuf *v,
				     unsigned *off, unsigned char *wide)
{
	const struct xpsb_attribs *at = sgx_fs_attribs(v->ctx);
	unsigned s, o = 8, n = 0;

	if (!at)
		return 0;
	for (s = 0; s < at->nset && s < XPSB_NSET_MAX; s++) {
		unsigned w = at->set[s].width & 7u;

		if (sgx_vbuf_set_is_sprite(v, s) &&
		    o + w <= v->vertex_size / 4u) {
			off[n] = o;
			/* A sampled set's third float is its divisor and is
			 * left alone; an iterated four-float one takes GL's
			 * (s, t, 0, 1). */
			wide[n] = (unsigned char)(at->set[s].sampled ? 2u : w);
			n++;
		}
		o += w;
	}
	return n;
}

/* SGX_PT_MIN raises a point's half-width, to tell a point that is too small
 * for the tiler from one the tiler simply will not take. It is the knob that
 * answers "does this path draw with points" of anything on screen - at six,
 * a core-font glyph comes back as a block - so it has to mean the same thing
 * whether the square is built here or the ISP rasterises the sprite. Read and
 * converted once: this runs for every batch of points. */
static float sgx_vbuf_pt_min(void)
{
	static float mn = -1.0f;

	if (mn < 0.0f) {
		const char *e = SGX_ENVS("SGX_PT_MIN");

		mn = e && *e ? (float)atof(e) : 0.0f;
		if (mn < 0.0f)
			mn = 0.0f;
	}
	return mn;
}

/* Widen points into triangles, the way lines are widened just above and for
 * the same reason: the part has no point rasteriser, and the position has
 * already been through the viewport, so the square is built here in window
 * coordinates. One vertex in, six out.
 *
 * A sprite's coordinate is written per corner: s left to right, t top to
 * bottom in window space under PIPE_SPRITE_COORD_UPPER_LEFT and the other
 * way under LOWER_LEFT - the mapping draw_pipe_wide_point.c set_texcoords()
 * uses, in the same post-viewport space. Mesa's state tracker has already
 * folded the framebuffer's orientation into the mode
 * (st_atom_rasterizer.c). */
static unsigned sgx_vbuf_widen_points(struct sgx_vbuf *v, const float *in,
				      unsigned nverts, float **out)
{
	unsigned floats = v->vertex_size / 4;
	unsigned pt, m = 0;
	unsigned soff[XPSB_NSET_MAX], nspr, q;
	unsigned char swide[XPSB_NSET_MAX];
	/* The size the shader gave this point, if it gave one. gl_PointSize is
	 * per vertex and the rasterizer's constant is only the fallback: the
	 * draw module's own wide-point stage is refused here because it sizes
	 * against a viewport this driver's epilogue has already applied, so
	 * the per-vertex size has to be read out of the record instead. */
	float hw = v->ctx->point_size * 0.5f;
	float mn = sgx_vbuf_pt_min();

	if (!nverts)
		return 0;
	if (mn > hw)
		hw = mn;
	if (nverts * 6u > v->line_cap || v->vertex_size > v->line_stride) {
		float *p = realloc(v->line,
				   (size_t)nverts * 6u * v->vertex_size);

		if (!p)
			return 0;
		v->line = p;
		v->line_cap = nverts * 6u;
		v->line_stride = v->vertex_size;
	}
	if (hw < 0.5f)
		hw = 0.5f;
	nspr = sgx_vbuf_sprite_sets(v, soff, swide);
	for (pt = 0; pt < nverts; pt++) {
		const float *a = in + (size_t)pt * floats;
		/* The rasterizer's constant, not the record's dword. A
		 * per-vertex gl_PointSize is not available here: the draw
		 * module only computes that output when point_size_per_vertex
		 * is set, and setting it puts its own wide-point stage in the
		 * pipeline, which sizes against a viewport this driver's
		 * epilogue has already applied. Reading the slot regardless
		 * read whatever was left in it - the position, which drew a
		 * one pixel point sixteen wide. */
		float phw = hw;

		/* Unless the draw module computed one, in which case the slot
		 * holds the size the shader wrote. */
		if (v->psize_from_vs && v->psize_dw >= 0 &&
		    (unsigned)v->psize_dw < floats) {
			phw = a[v->psize_dw] * 0.5f;
			if (mn > phw)
				phw = mn;
			if (phw < 0.5f)
				phw = 0.5f;
		}
		/* two triangles over the square's corners */
		static const unsigned char cx[6] = { 0, 1, 1, 0, 1, 0 };
		static const unsigned char cy[6] = { 0, 0, 1, 0, 1, 1 };
		/* Snapped to the edges of the pixel the point falls in, so the
		 * square covers exactly that pixel and its corners are whole
		 * numbers. Built around the centre instead, every corner
		 * landed on a half coordinate - and the tiler stalled on it,
		 * which is what made a point never draw and left the X
		 * server's core-font text as filled blocks. */
		float x0 = floorf(a[0] - phw + 0.5f);
		float y0 = floorf(a[1] - phw + 0.5f);
		float w = phw * 2.0f < 1.0f ? 1.0f :
			  floorf(phw * 2.0f + 0.5f);
		unsigned k;

		for (k = 0; k < 6; k++) {
			float *o = v->line + (size_t)m * floats;
			float t = v->sprite_upper_left ? (float)cy[k] :
				  1.0f - (float)cy[k];

			memcpy(o, a, v->vertex_size);
			o[0] = x0 + w * (float)cx[k];
			o[1] = y0 + w * (float)cy[k];
			for (q = 0; q < nspr; q++) {
				o[soff[q]] = (float)cx[k];
				o[soff[q] + 1] = t;
				if (swide[q] >= 3)
					o[soff[q] + 2] = 0.0f;
				if (swide[q] >= 4)
					o[soff[q] + 3] = 1.0f;
			}
			m++;
		}
	}
	*out = v->line;
	return m;
}

/* Write the size a native point is to be drawn at into each vertex.
 *
 * The MTE reads the size out of the record, so the record has to hold one.
 * The vertex program supplies it wherever it writes gl_PointSize and the
 * layout emitted that output; where it does not, the dword is a placeholder
 * and the size is the rasterizer's constant, which is what desktop GL and
 * every core-font glyph the X server draws use. SGX_PT_MIN raises it here as
 * it raises the widened square, so the knob means one thing on both paths.
 *
 * Returns the vertices to draw, which is the caller's own array when nothing
 * had to be written, or 0 if the scratch could not be grown.
 */
/* SGX_PT_CENTRE=1 leaves the vertex at the point's centre, which is what the
 * driver did before the corner was measured - the way back for a comparison. */
static int sgx_vbuf_pt_corner_is_centre(void)
{
	static signed char on = -1;

	if (on < 0)
		on = SGX_ENVS("SGX_PT_CENTRE") ? 1 : 0;
	return on;
}

static unsigned sgx_vbuf_point_sizes(struct sgx_vbuf *v, const float *in,
				     unsigned nverts, float **out)
{
	unsigned floats = v->vertex_size / 4;
	float mn = sgx_vbuf_pt_min() * 2.0f;
	float sz = v->ctx->point_size;
	unsigned k;

	*out = NULL;
	if (!nverts || v->psize_dw < 0 || (unsigned)v->psize_dw >= floats)
		return nverts;
	/* A size the vertex program wrote needs no clamp, but the vertex still
	 * has to be moved to the sprite's corner, so this no longer returns
	 * with the caller's own data - that early exit is what made the corner
	 * fix look like it did nothing. */
	if (v->psize_from_vs && !(mn > 0.0f) && sgx_vbuf_pt_corner_is_centre())
		return nverts;			/* the record already holds it */
	if (sz < mn)
		sz = mn;
	if (sz < 1.0f)
		sz = 1.0f;
	if (nverts > v->line_cap || v->vertex_size > v->line_stride) {
		float *p = realloc(v->line, (size_t)nverts * v->vertex_size);

		if (!p)
			return 0;
		v->line = p;
		v->line_cap = nverts;
		v->line_stride = v->vertex_size;
	}
	memcpy(v->line, in, (size_t)nverts * v->vertex_size);
	for (k = 0; k < nverts; k++) {
		float *o = v->line + (size_t)k * floats;

		if (v->psize_from_vs) {
			if (o[v->psize_dw] < mn)
				o[v->psize_dw] = mn;
		} else {
			o[v->psize_dw] = sz;
		}
		/* The part puts the sprite's own corner where the vertex is,
		 * not its centre: a point of size 8 at 16.5 lit 16..23 where
		 * 13..20 belongs, a constant three pixels on both axes and
		 * over three runs. So the vertex carries the corner, by the
		 * same expression the widening path already snaps to - which
		 * is what makes the two paths agree pixel for pixel rather
		 * than merely both being plausible. */
		if (!sgx_vbuf_pt_corner_is_centre()) {
			float phw = o[v->psize_dw] * 0.5f;

			o[0] = o[0] - phw + 0.5f;
			o[1] = o[1] - phw + 0.5f;
		}
	}
	*out = v->line;
	return nverts;
}

void sgx_vbuf_set_sprite(struct vbuf_render *r, unsigned coord_enable,
			 int upper_left)
{
	struct sgx_vbuf *v = (struct sgx_vbuf *)r;

	v->sprite_enable = coord_enable;
	v->sprite_upper_left = upper_left;
}

void sgx_vbuf_set_psize_per_vertex(struct vbuf_render *r, int on)
{
	((struct sgx_vbuf *)r)->psize_per_vertex = on;
}

/* Emit, clipping to the scissor rectangle first when one is in force. The
 * clip can turn one triangle into five, so the scratch is sized for that. */
static int sgx_vbuf_is_line(const struct sgx_vbuf *v)
{
	return v->prim == MESA_PRIM_LINES || v->prim == MESA_PRIM_LINE_STRIP ||
	       v->prim == MESA_PRIM_LINE_LOOP;
}

/* Whether a point or a line goes to the ISP as itself.
 *
 * Points become SPRITEUV, lines LINE - the mapping the vendor's own primitive
 * table uses (opengles2/validate.c:59-66). Strips and loops are already
 * expanded to lists before here, which is required anyway: the line-strip VDM
 * type is a later core's (sgxdefs.h:975, inside #if defined(SGX545)).
 *
 * On by default. It was behind the knob while a native point rasterised
 * nothing, which was the record carrying no size for the MTE to read; with
 * the size in the record a point draws at the size it was asked for. The part
 * has no erratum against either object on this core - the two the DDK carries
 * for them, BRN 29546 for points and BRN 31728 for lines, are both inside the
 * SGX545 block of sgxerrata.h (:2592, :2650) and absent from the SGX535 one -
 * and the vendor draws every point and line this way, with no software
 * fallback anywhere in its stack.
 *
 * SGX_NATIVE_PRIM=0 widens every point and line into triangles on the CPU
 * again, which is the whole of the way back. */
static int sgx_vbuf_env_native_prim(void)
{
	static signed char on = -1;

	if (on < 0) {
		const char *e = SGX_ENVS("SGX_NATIVE_PRIM");

		on = !(e && *e == '0');
	}
	return on;
}

/* Settled in sgx_vbuf_set_primitive(), which is where the object type the
 * frame carries is chosen: the two have to agree, or the ISP rasterises one
 * shape from geometry built as another. */
static int sgx_vbuf_native_prim(const struct sgx_vbuf *v)
{
	return v->ctx->prim_objtype != SGX_ISP_OBJ_TRI;
}

/* SGX_PIXEL_WHO=x,y[:x,y...]: every triangle whose area holds one of those
 * pixel centres, or a small one reaching its quad, with its program and
 * records, to tell which draw wrote a pixel */
static void sgx_vbuf_pixel_who(struct sgx_vbuf *v, const float *d,
			       unsigned count)
{
	static int np = -1, pts[32][2];
	unsigned t, nf = v->vertex_size / 4u, q, e;
	int k;

	if (np < 0) {
		const char *s = getenv("SGX_PIXEL_WHO");

		np = 0;
		while (s && np < 32 && sscanf(s, "%d,%d", &pts[np][0],
					      &pts[np][1]) == 2) {
			np++;
			s = strchr(s, ':');
			s = s ? s + 1 : NULL;
		}
	}
	if (!np || !d || !nf)
		return;
	for (t = 0; t + 2 < count; t += 3)
		for (k = 0; k < np; k++) {
			const float *a = d + (size_t)t * nf, *b = a + nf,
				    *c = b + nf;
			float x = (float)pts[k][0] + 0.5f;
			float y = (float)pts[k][1] + 0.5f;
			float e0 = (b[0] - a[0]) * (y - a[1]) -
				   (b[1] - a[1]) * (x - a[0]);
			float e1 = (c[0] - b[0]) * (y - b[1]) -
				   (c[1] - b[1]) * (x - b[0]);
			float e2 = (a[0] - c[0]) * (y - c[1]) -
				   (a[1] - c[1]) * (x - c[0]);
			float area = 0.5f * ((b[0] - a[0]) * (c[1] - a[1]) -
					     (c[0] - a[0]) * (b[1] - a[1]));
			int in = (e0 >= 0 && e1 >= 0 && e2 >= 0) ||
				 (e0 <= 0 && e1 <= 0 && e2 <= 0);
			int near = fabsf(area) < 64.0f &&
				   fminf(a[0], fminf(b[0], c[0])) < x + 2.0f &&
				   fmaxf(a[0], fmaxf(b[0], c[0])) > x - 2.0f &&
				   fminf(a[1], fminf(b[1], c[1])) < y + 2.0f &&
				   fmaxf(a[1], fmaxf(b[1], c[1])) > y - 2.0f;

			if (area == 0.0f || (!in && !near))
				continue;
			fprintf(sgx_log(), "sgx: who %d,%d: %s tri %u of %u, "
				"area %g, fs %p u8 %d packed %d draws %u "
				"blend %d %u/%u %u/%u mask %x\n",
				pts[k][0], pts[k][1], in ? "in" : "near",
				t / 3, count / 3, (double)area,
				(const void *)sgx_ctx_fs(v->ctx),
				sgx_fs_colour_u8(v->ctx),
				sgx_fs_packed_in(v->ctx), v->ctx->draws,
				v->ctx->blend_desc.enable,
				v->ctx->blend_desc.rgb_src,
				v->ctx->blend_desc.rgb_dst,
				v->ctx->blend_desc.alpha_src,
				v->ctx->blend_desc.alpha_dst,
				v->ctx->blend_desc.mask);
			for (q = 0; q < 3; q++) {
				fprintf(sgx_log(), "sgx: who   v%u:", q);
				for (e = 0; e < nf; e++)
					fprintf(sgx_log(), " %g",
						(double)a[q * nf + e]);
				fprintf(sgx_log(), "\n");
			}
		}
}

static void sgx_vbuf_emit(struct sgx_vbuf *v, const void *data, unsigned count)
{
	static signed char dump = -1;
	unsigned n;

	sgx_vbuf_pixel_who(v, data, count);

	if (sgx_vbuf_debug()) {
		const struct xpsb_attribs *dat = sgx_fs_attribs(v->ctx);

		fprintf(sgx_log(), "sgx: vbuf: emit %u vert(s), prim %u, fs %p, "
			"%d set(s)\n", count, (unsigned)v->prim,
			(const void *)sgx_ctx_fs(v->ctx),
			dat ? (int)dat->nset : -1);
	}
	/* The record as the iterator will read it. A coordinate that never
	 * varies, or one that is not a number, is a texture fetch at an
	 * address nothing maps. */
	if (sgx_vbuf_env_set("SGX_DUMP_VERTS", &dump) && data && v->vertex_size) {
		unsigned q, e, nf = v->vertex_size / 4u;

		for (q = 0; q < count && q < 3; q++) {
			const float *f = (const float *)((const char *)data +
					 (size_t)q * v->vertex_size);

			fprintf(sgx_log(), "sgx: vert %u:", q);
			for (e = 0; e < nf; e++)
				fprintf(sgx_log(), " %g", f[e]);
			fprintf(sgx_log(), "\n");
		}
	}

	if (sgx_vbuf_hud_trace() && sgx_vbuf_in_band(v, data, count))
		fprintf(sgx_log(), "sgx: hud: emit %u vtx at %.1f,%.1f prim %u "
			"scissor %d %g,%g..%g,%g\n", count,
			((const float *)data)[0], ((const float *)data)[1],
			(unsigned)v->prim, sgx_vbuf_scissoring(v),
			v->ctx->scissor_x0, v->ctx->scissor_y0,
			v->ctx->scissor_x1, v->ctx->scissor_y1);

	/* Widened into triangles unless the ISP is rasterising the primitive
	 * itself, in which case the vertices go over as they are and the VDM
	 * takes one or two indices at a time. The scissor clipper below only
	 * knows about triangles, so a native point or line is emitted raw and
	 * the frame keeps a scissor it cannot apply - which is why the native
	 * path is refused while one is in force, in sgx_vbuf_native_prim(). */
	if (sgx_vbuf_native_prim(v)) {
		/* A native point's size lives in the record, and the vertex
		 * program does not always write one. */
		if (v->prim == MESA_PRIM_POINTS && count) {
			float *sized = NULL;

			if (!sgx_vbuf_point_sizes(v, data, count, &sized)) {
				sgx_dbg("draw: no room to size %u native "
					"point(s), so the draw is lost\n",
					count);
				return;
			}
			if (sized)
				data = sized;
		}
		sgx_vbuf_emit_raw(v, data, count);
		return;
	}
	if (sgx_vbuf_is_line(v) && count) {
		float *wide = NULL;

		count = sgx_vbuf_widen_lines(v, data, count, &wide);
		if (!count)
			return;
		if (wide)
			data = wide;
	} else if (v->prim == MESA_PRIM_POINTS && count) {
		float *wide = NULL;

		count = sgx_vbuf_widen_points(v, data, count, &wide);
		if (!count)
			return;
		data = wide;
	}
	if (!sgx_vbuf_scissoring(v) || !count) {
		sgx_vbuf_emit_raw(v, data, count);
		return;
	}
	/* The stride as well as the count: a record is as wide as the bound
	 * program needs - eleven floats, or twelve with an iterated varying,
	 * or more - so a buffer big enough in vertices can still be too small
	 * in bytes. Growing on the count alone let a wider record write past
	 * the end of it, which corrupted the caller's heap and aborted the
	 * process a few scenes into glmark2. */
	if (count / 3u > v->clip_cap / 15u || v->vertex_size > v->clip_stride) {
		unsigned want = (count / 3u + 1u) * 15u;
		float *p;

		if (want < v->clip_cap)
			want = v->clip_cap;
		p = realloc(v->clip, (size_t)want * v->vertex_size);
		if (!p) {
			sgx_vbuf_emit_raw(v, data, count);
			return;
		}
		v->clip = p;
		v->clip_cap = want;
		v->clip_stride = v->vertex_size;
	}
	n = sgx_vbuf_scissor_tris(v, data, count, v->clip);
	sgx_dbg("scissor: %u vertices in, %u out\n", count, n);
	if (n)
		sgx_vbuf_emit_raw(v, v->clip, n);
}

/* sgx_draw() of count records, through the indices an indexed emit set */
static int sgx_vbuf_draw(struct sgx_vbuf *v, unsigned count)
{
	int ret;

	v->ctx->draw_idx = v->draw_idx;
	v->ctx->draw_nidx = v->draw_nidx;
	ret = sgx_draw(v->ctx, count);
	v->ctx->draw_idx = NULL;
	v->ctx->draw_nidx = 0;
	return ret;
}

static void sgx_vbuf_emit_raw(struct sgx_vbuf *v, const void *data,
			      unsigned count)
{
	/* Sized by what the context accepts, not by what the record used to
	 * need: position, four colour components and one coordinate set was
	 * exactly six, and a second iterated set made it seven - which this
	 * wrote past the end of, corrupting the stack. */
	struct sgx_vertex_element ve[SGX_MAX_VERTEX_ELEMENTS];
	struct sgx_vertex_buffer vb;
	unsigned n = 0;

	/* every field of every element, rhw included: they are set per use */
	memset(ve, 0, sizeof ve);

	if (sgx_vbuf_debug() && count) {
		const float *f = data;
		unsigned k;

		fprintf(sgx_log(), "sgx: verts %u x %u bytes (psize dw %d):",
			count, v->vertex_size, v->psize_dw);
		{
			unsigned d;

			fprintf(sgx_log(), " raw[");
			for (d = 0; d < v->vertex_size / 4u; d++)
				fprintf(sgx_log(), "%s%.3f", d ? " " : "",
					f[d]);
			fprintf(sgx_log(), "]");
		}
		for (k = 0; k < count && k < 3; k++) {
			const float *p = f + k * v->vertex_size / 4;

			fprintf(sgx_log(), "  pos(%.2f %.2f %.5f %.5f)",
				p[0], p[1], p[2], p[3]);
			if (v->have_color)
				fprintf(sgx_log(), " col(%.3f %.3f %.3f %.3f)",
					p[4], p[5], p[6], p[7]);
			/* Every coordinate set as the record carries it, so a
			 * sampler that reads one texel can be told apart from
			 * a record that carries one coordinate. */
			{
				const struct xpsb_attribs *at =
					sgx_fs_attribs(v->ctx);
				unsigned q, off = 8;

				for (q = 0; at && q < at->nset; q++) {
					unsigned w = at->set[q].width & 7u;

					if (off + w > v->vertex_size / 4u)
						break;
					fprintf(sgx_log(), " set%u[%s%u](", q,
						at->set[q].sampled ? "s" : "",
						w);
					for (unsigned e = 0; e < w; e++)
						fprintf(sgx_log(), "%s%.3f",
							e ? " " : "",
							p[off + e]);
					fputc(')', stderr);
					off += w;
				}
			}
		}
		fputc('\n', stderr);
	}
	vb.data = data;
	vb.offset = 0;
	vb.stride = v->vertex_size;
	vb.size = (uint64_t)v->vertex_size * count;

	/* Three components copied, and the fourth handled by the rhw flag: the
	 * draw module leaves 1/w there, which is exactly the RHW plane the
	 * record's fourth float is - the value every iteration is perspective
	 * corrected against. The upload copies it through when it is sane and
	 * leaves the affine 1.0 otherwise. The old note here recorded 1/w as
	 * collapsing triangles to slivers; that measurement did not
	 * reproduce - with the same frame state the quad stays where it is
	 * and only the iteration changes, which is the DDK's account of the
	 * field (WPRESENT in the output selects). sgxtri's gears write 1.0
	 * because they are affine by construction. */
	ve[n].src_offset = 0;  ve[n].vb_index = 0; ve[n].ncomp = 3;
	ve[n].stride = v->vertex_size; ve[n].slot = 0;
	ve[n].rhw = 1; n++;
	if (v->have_color) {
		/* Blue first. The frame's iterator packs the record's colour
		 * floats into one 8888 dword and the first of them becomes the
		 * low byte, which an A8R8G8B8 target reads as blue - so handing
		 * it R,G,B,A put every gear's red into the blue channel.
		 * Measured: 0.758 arrived as 0xc1 in byte 0, the right value in
		 * the wrong place. Four single-component elements rather than
		 * one of four, because the order is what is being changed. */
		/* The colour's own bytes, found in the layout rather than
		 * written out: these were the literal offsets of the second
		 * emitted attribute, which is only where the colour is while
		 * nothing changes the order it is emitted in. ord[] is the
		 * permutation, z y x w, and the base is where the layout put
		 * it. */
		static const unsigned char ord[4] = { 8, 4, 0, 12 };
		/* The 8-bit form multiplies the dword with texels, so it
		 * wants their order, red in byte 2: red first */
		static const unsigned char ord_u8[4] = { 0, 4, 8, 12 };
		const unsigned char *o = sgx_fs_colour_u8(v->ctx) ? ord_u8 : ord;
		unsigned base = sgx_vbuf_emit_off(v, 1);
		unsigned c;

		for (c = 0; c < 4; c++) {
			ve[n].src_offset = base + o[c]; ve[n].vb_index = 0;
			ve[n].ncomp = 1; ve[n].stride = v->vertex_size;
			ve[n].slot = 4 + c; n++;
		}
	}
	if (v->attribs) {
		/* Each set at its own width, laid out behind the colour in
		 * declaration order. A sampled set keeps the old rule that
		 * only two of its three floats are written, because the third
		 * is the 1.0 the record already holds. */
		/* Behind the ISP's own coordinate set when the frame carries
		 * one: sgx_context.c puts the sprite's UV ahead of the
		 * program's sets, and the record has to be read the same way
		 * or every set lands two dwords early. */
		unsigned s, off = v->sprite_set ? 10u : 8u;
		/* The draw module lays its vertex out in the record's own
		 * unrouted shape, so a set is read where it would have been
		 * and written where the frame now expects it: behind both
		 * colour quads when one of them carries a set. */
		unsigned src = off;

		if (!v->sprite_set)
			off = xpsb_attrib_set_base(v->attribs);

		for (s = 0; s < v->attribs->nset && n < SGX_MAX_VERTEX_ELEMENTS;
		     s++) {
			unsigned w = v->attribs->set[s].width;

			/* A sprite's set has no vertex output behind it;
			 * the widening wrote it and it has to go over. */
			unsigned fi = sgx_vbuf_set_input(v, s,
							 v->attribs->nset);

			if (((int)fi < v->nfound && v->found[fi] >= 0) ||
			    (int)s == sgx_fs_fragcoord_set(v->ctx) ||
			    (v->prim == MESA_PRIM_POINTS &&
			     sgx_vbuf_set_is_sprite(v, s))) {
				unsigned at = v->attribs->set[s].on_colour ?
					     (v->attribs->set[s].on_colour == 2u ?
					      8u : 4u) : off;

				/* A set carried on a colour iterator goes into
				 * a colour quad, and the iterator packs that
				 * quad z y x w - the same permutation the
				 * packed colour above is written in. Four
				 * single-component elements, because the order
				 * is what is being changed; the components a
				 * narrower set does not have land in registers
				 * it never reads. */
				if (v->attribs->set[s].on_colour) {
					static const unsigned char ord[4] = {
						8, 4, 0, 12
					};
					unsigned c;

					for (c = 0; c < 4 &&
					     n < SGX_MAX_VERTEX_ELEMENTS; c++) {
						ve[n].src_offset =
							src * 4 + ord[c];
						ve[n].vb_index = 0;
						ve[n].ncomp = 1;
						ve[n].stride = v->vertex_size;
						ve[n].slot =
							(unsigned char)(at + c);
						n++;
					}
					src += w;
					continue;
				}
				ve[n].src_offset = src * 4;
				ve[n].vb_index = 0;
				/* A sampled set's third float is the 1.0 the
				 * record already holds - but a volume's
				 * coordinate set is iterated, not sampled,
				 * and every float of it is coordinate. */
				ve[n].ncomp = (unsigned char)
					(v->attribs->set[s].sampled &&
					 !v->attribs->set[s].volume ? 2 : w);
				ve[n].stride = v->vertex_size;
				ve[n].slot = (unsigned char)at;
				n++;
			}
			src += w;
			if (!v->attribs->set[s].on_colour)
				off += w;
		}
	}
	/* The point size, which nothing here used to copy. The layout appends
	 * the dword and the frame declares it - group 10's size bit and the
	 * record's width both follow it - but no element named it, so
	 * ctx_upload_vertices() left the slot at the 1.0f it initialises the
	 * record with and every gl_PointSize drew one pixel. Its record dword
	 * is behind the sets, which is where the layout emitted it. */
	if (v->psize_dw >= 0 && v->ctx->point_size_in_record &&
	    n < SGX_MAX_VERTEX_ELEMENTS) {
		/* Source dword and record dword are the same one: the layout
		 * above builds the draw module's vertex in the record's own
		 * shape, which is what lets the sets be copied at their own
		 * offsets. A record too narrow for it is refused by
		 * sgx_set_vertex_elements() rather than written short. */
		ve[n].src_offset = (unsigned)v->psize_dw * 4u;
		ve[n].vb_index = 0;
		ve[n].ncomp = 1;
		ve[n].stride = v->vertex_size;
		ve[n].slot = (unsigned char)v->psize_dw;
		n++;
	}
	if (v->have_tex) {
		/* Two components, not three: the record's third coordinate
		 * float is the 1.0 xpsb_gen_quad_n() writes, and a
		 * two-component varying's third channel is zero. Writing that
		 * zero over it made every fragment sample the same texel. */
		ve[n].src_offset = 32; ve[n].vb_index = 0; ve[n].ncomp = 2;
		ve[n].stride = v->vertex_size; ve[n].slot = 8; n++;
	}
	/* The record has to be as wide as the elements just laid out. It is
	 * sized when a program is bound, but the layout is built here from the
	 * same attributes, and anything rebound in between left it at the
	 * eleven floats of a program with no varyings - so a second coordinate
	 * set ran off the end and the whole draw was refused. That is every
	 * masked composite the X server makes. */
	sgx_update_vtx_floats(v->ctx);
	{
		int rb = sgx_set_vertex_buffers(v->ctx, &vb, 1);
		int re = rb ? 0 : sgx_set_vertex_elements(v->ctx, ve, n);

		if (SGX_ENVS("SGX_DUMP_ELEMENTS")) {
			unsigned q;

			for (q = 0; q < n; q++)
				fprintf(sgx_log(), "sgx: element %u: slot %u "
					"ncomp %u offset %u\n", q,
					(unsigned)ve[q].slot,
					(unsigned)ve[q].ncomp,
					(unsigned)ve[q].src_offset);
		}

		if (rb || re) {
			unsigned q;

			if (sgx_vbuf_hud_trace())
				fprintf(sgx_log(), "sgx: hud: the vertex layout "
					"was refused: buffers %d, elements %d, "
					"%u element(s), record %u float(s)\n",
					rb, re, n, v->ctx->vtx_floats);
			sgx_dbg("draw: the vertex layout was refused: "
				"buffers %d, elements %d, %u element(s), "
				"record %u float(s)\n", rb, re, n,
				v->ctx->vtx_floats);
			for (q = 0; q < n; q++)
				sgx_dbg("draw:   element %u: slot %u ncomp %u "
					"offset %u\n", q,
					(unsigned)ve[q].slot,
					(unsigned)ve[q].ncomp,
					(unsigned)ve[q].src_offset);
			return;
		}
	}
	{
		int ret = sgx_vbuf_draw(v, count);
		const float *p0 = (const float *)data;

		if (sgx_vbuf_hud_trace() && sgx_vbuf_in_band(v, data, count)) {
			unsigned q, fl = v->vertex_size / 4u;

			fprintf(sgx_log(), "sgx: hud: draw %u vtx at %.1f,%.1f "
				"vsz %u nset %d colour %d hc %d ret %d "
				"records %u vtx_floats %u | v0",
				count, p0[0], p0[1], v->vertex_size,
				v->attribs ? (int)v->attribs->nset : -1,
				v->attribs ? (int)v->attribs->colour : -1,
				v->have_color, ret, v->ctx->nrange,
				v->ctx->vtx_floats);
			for (q = 0; q < fl; q++)
				fprintf(sgx_log(), " %g", p0[q]);
			fputc('\n', stderr);
		}

		/* One frame holds a bounded number of vertices, and a model
		 * that outgrows it used to lose every draw past the boundary.
		 * Submit what has accumulated and carry on into the same
		 * target instead: the continuation loads each tile back rather
		 * than clearing, so the earlier draws survive it. */
		if (ret == -ENOSPC && !v->ctx->draws)
			sgx_dbg("draw: no room and nothing to flush, so the "
				"draw is lost\n");
		if (ret == -ENOSPC && v->ctx->draws) {
			int fr = sgx_flush(v->ctx);

			if (fr)
				sgx_dbg("draw: the flush that would make room "
					"failed with %d; the draw is lost\n",
					fr);
			if (!fr) {
				sgx_set_clear_enable(v->ctx, 0);
				/* The flush sized the record for the frame it
				 * just submitted, which is the program that
				 * was bound then rather than the one this
				 * draw is waiting to use. Size it again for
				 * the bound program, or the elements below
				 * are refused for naming floats past the end
				 * of a record that is no longer this wide -
				 * and then the draw is never retried at all,
				 * ret keeps the -ENOSPC it came in with, and
				 * the whole frame is marked invalid. */
				sgx_update_vtx_floats(v->ctx);
				if (!sgx_set_vertex_buffers(v->ctx, &vb, 1) &&
				    !sgx_set_vertex_elements(v->ctx, ve, n))
					ret = sgx_vbuf_draw(v, count);
				sgx_dbg("draw: split the frame, %d\n", ret);
			}
		}
		sgx_dbg("draw: %u vertices, %u element(s), %d%s%s%s\n", count, n,
			ret, v->ctx->vs ? "" : " (no vertex program)",
			v->ctx->fs ? "" : " (no fragment program)",
			v->ctx->cookie_valid ? "" : " (no framebuffer)");
		/* A refused draw used to be reported to the debug log and
		 * nowhere else, so the frame went to the hardware missing the
		 * geometry it was told about. Mark the frame instead: the
		 * flush refuses it rather than submitting something that does
		 * not describe what was drawn. */
		if (ret)
			v->ctx->frame_invalid = 1;
	}
}

/* The frame draws one triangle list, so a strip, a fan or a quad is expanded
 * here. Points and lines have no path on this part yet and are dropped rather
 * than drawn as something else. */
static unsigned sgx_vbuf_tris(struct sgx_vbuf *v, unsigned nr, unsigned *out)
{
	/* The MTE's flat-shade field names the corner the colour is taken
	 * from - the last, or the first under flatshade_first - so GL's
	 * provoking vertex has to sit at that corner; see sgx_hwtcl_corner()
	 * for the same rule on the part's transform path. */
	unsigned first = v->ctx->rast.flatshade_first;
	unsigned flat = v->ctx->rast.flatshade;
	unsigned i, n = 0;

	switch (v->prim) {
	case MESA_PRIM_TRIANGLES:
		for (i = 0; i + 2 < nr; i += 3) {
			out[n++] = i; out[n++] = i + 1; out[n++] = i + 2;
		}
		break;
	case MESA_PRIM_TRIANGLE_STRIP:
		for (i = 0; i + 2 < nr; i++) {
			if (!(i & 1)) {
				out[n++] = i; out[n++] = i + 1; out[n++] = i + 2;
			} else if (first) {
				out[n++] = i; out[n++] = i + 2; out[n++] = i + 1;
			} else {
				out[n++] = i + 1; out[n++] = i; out[n++] = i + 2;
			}
		}
		break;
	case MESA_PRIM_TRIANGLE_FAN:
		for (i = 1; i + 1 < nr; i++) {
			if (first) {
				out[n++] = i; out[n++] = i + 1; out[n++] = 0;
			} else {
				out[n++] = 0; out[n++] = i; out[n++] = i + 1;
			}
		}
		break;
	/* A polygon's provoking vertex is its first under either convention. */
	case MESA_PRIM_POLYGON:
		for (i = 1; i + 1 < nr; i++) {
			if (first) {
				out[n++] = 0; out[n++] = i; out[n++] = i + 1;
			} else {
				out[n++] = i; out[n++] = i + 1; out[n++] = 0;
			}
		}
		break;
	/* Quads reach here whole: the draw module hands the backend the
	 * caller's own mode when no pipeline stage runs, and dropping them
	 * lost every gear tooth in glxgears. A quad's provoking vertex is
	 * its fourth, which only the other diagonal puts in both triangles -
	 * taken for a flat-shaded draw alone. */
	case MESA_PRIM_QUADS:
		for (i = 0; i + 3 < nr; i += 4) {
			if (flat && !first) {
				out[n++] = i;     out[n++] = i + 1; out[n++] = i + 3;
				out[n++] = i + 1; out[n++] = i + 2; out[n++] = i + 3;
			} else {
				out[n++] = i;     out[n++] = i + 1; out[n++] = i + 2;
				out[n++] = i;     out[n++] = i + 2; out[n++] = i + 3;
			}
		}
		break;
	case MESA_PRIM_QUAD_STRIP:
		for (i = 0; i + 3 < nr; i += 2) {
			out[n++] = i;     out[n++] = i + 1; out[n++] = i + 3;
			if (first) {
				out[n++] = i;     out[n++] = i + 3; out[n++] = i + 2;
			} else {
				out[n++] = i + 2; out[n++] = i;     out[n++] = i + 3;
			}
		}
		break;
	/* One index per point; sgx_vbuf_emit() widens it to two triangles. */
	case MESA_PRIM_POINTS:
		for (i = 0; i < nr; i++)
			out[n++] = i;
		break;
	/* Two indices per segment; sgx_vbuf_emit() widens them to triangles. */
	case MESA_PRIM_LINES:
		for (i = 0; i + 1 < nr; i += 2) {
			out[n++] = i; out[n++] = i + 1;
		}
		break;
	case MESA_PRIM_LINE_STRIP:
		for (i = 0; i + 1 < nr; i++) {
			out[n++] = i; out[n++] = i + 1;
		}
		break;
	case MESA_PRIM_LINE_LOOP:
		for (i = 0; i + 1 < nr; i++) {
			out[n++] = i; out[n++] = i + 1;
		}
		if (nr > 2) { out[n++] = nr - 1; out[n++] = 0; }
		break;
	default:
		/* Counted, not only logged: the flush reported "0 dropped"
		 * while discarding every point and line glamor asked for. */
		v->ctx->prim_dropped++;
		sgx_dbg("draw: primitive %u has no path and was dropped\n",
			v->prim);
		break;
	}
	return n;
}

/* Sized from the record the draw module actually hands over, not from a fixed
 * width. It was a hard-coded 44 bytes a vertex, which is what an untextured
 * record measures; a program handed a varying as a coordinate set gets 48, and
 * the gather then wrote four bytes past the buffer for every vertex it
 * expanded. That was the heap corruption glmark2's texture scene aborted on. */
static float *sgx_vbuf_gather_room(struct sgx_vbuf *v, unsigned verts)
{
	size_t want = (size_t)verts * v->vertex_size;

	if (want > v->gather_size) {
		FREE(v->gather);
		v->gather = MALLOC(want);
		v->gather_size = v->gather ? want : 0;
	}
	return v->gather;
}

/* The same grown-on-demand pattern for the expanded index order. It was a
 * MALLOC and a FREE per draw, which is per primitive batch and shows up in a
 * profile of anything that draws strips. */
static unsigned *sgx_vbuf_order_room(struct sgx_vbuf *v, unsigned nr)
{
	size_t want = (size_t)nr * 3u + 3u;

	if (want > v->order_cap) {
		FREE(v->order);
		v->order = MALLOC(want * sizeof *v->order);
		v->order_cap = v->order ? want : 0;
	}
	return v->order;
}

/* Whether a triangle draw can go out as the module's own vertices and an
 * index array, rather than a record per corner: nothing on the way to the
 * frame rewrites it per triangle (SGX_NO_VBUF_INDEX turns it off) */
static int sgx_vbuf_indexed_ok(const struct sgx_vbuf *v)
{
	static int off = -1;

	if (off < 0)
		off = getenv("SGX_NO_VBUF_INDEX") || getenv("SGX_PIXEL_WHO") ||
		      getenv("SGX_DUMP_VERTS");
	return !off && !sgx_vbuf_native_prim(v) && !sgx_vbuf_is_line(v) &&
	       v->prim != MESA_PRIM_POINTS && !sgx_vbuf_scissoring(v) &&
	       !sgx_vbuf_debug() && !sgx_vbuf_hud_trace();
}

/* The draw's indices, through order when there is one, rebased onto the
 * lowest vertex they name; the vertices they span go out once each */
static void sgx_vbuf_emit_indexed(struct sgx_vbuf *v, const uint16_t *indices,
				  const unsigned *order, unsigned n)
{
	unsigned i, lo = 0xffffu, hi = 0;

	if (n > v->ib_cap) {
		uint16_t *p = realloc(v->ib, (size_t)n * sizeof *p);

		if (!p) {
			v->ctx->frame_invalid = 1;
			return;
		}
		v->ib = p;
		v->ib_cap = n;
	}
	for (i = 0; i < n; i++) {
		unsigned x = indices[order ? order[i] : i];

		v->ib[i] = (uint16_t)x;
		if (x < lo)
			lo = x;
		if (x > hi)
			hi = x;
	}
	if ((size_t)(hi + 1u) * v->vertex_size > v->verts_size) {
		v->ctx->frame_invalid = 1;
		return;
	}
	for (i = 0; i < n; i++)
		v->ib[i] = (uint16_t)(v->ib[i] - lo);
	v->draw_idx = v->ib;
	v->draw_nidx = n;
	sgx_vbuf_emit_raw(v, (const char *)v->verts +
			  (size_t)lo * v->vertex_size, hi - lo + 1u);
	v->draw_idx = NULL;
	v->draw_nidx = 0;
}

static void sgx_vbuf_draw_elements(struct vbuf_render *r,
				   const uint16_t *indices, unsigned nr)
{
	struct sgx_vbuf *v = (struct sgx_vbuf *)r;
	unsigned *order, n, i;
	float *g;

	if (sgx_vbuf_indexed_ok(v)) {
		order = NULL;
		if (v->prim == MESA_PRIM_TRIANGLES) {
			n = nr - nr % 3;
		} else {
			order = sgx_vbuf_order_room(v, nr);
			if (!order)
				return;
			n = sgx_vbuf_tris(v, nr, order);
		}
		if (n)
			sgx_vbuf_emit_indexed(v, indices, order, n);
		return;
	}

	/* A triangle list expands into the identity, so the order pass and the
	 * indirection through it are both skipped: the gather reads the
	 * caller's indices straight, which is what draw_arrays() already does
	 * for the same primitive. */
	if (v->prim == MESA_PRIM_TRIANGLES) {
		order = NULL;
		n = nr - nr % 3;
	} else {
		order = sgx_vbuf_order_room(v, nr);
		if (!order)
			return;
		n = sgx_vbuf_tris(v, nr, order);
	}
	g = n ? sgx_vbuf_gather_room(v, n) : NULL;
	if (g) {
		const char *src = (const char *)v->verts;
		unsigned stride = v->vertex_size;

		if (order)
			for (i = 0; i < n; i++)
				memcpy((char *)g + (size_t)i * stride,
				       src + (size_t)indices[order[i]] * stride,
				       stride);
		else
			for (i = 0; i < n; i++)
				memcpy((char *)g + (size_t)i * stride,
				       src + (size_t)indices[i] * stride,
				       stride);
		sgx_vbuf_emit(v, g, n);
	}
}

static void sgx_vbuf_draw_arrays(struct vbuf_render *r, unsigned start,
				 unsigned nr)
{
	struct sgx_vbuf *v = (struct sgx_vbuf *)r;
	const char *base = (const char *)v->verts +
			   (size_t)start * v->vertex_size;
	unsigned *order, n, i;
	float *g;

	if (v->prim == MESA_PRIM_TRIANGLES) {
		sgx_vbuf_emit(v, base, nr - nr % 3);
		return;
	}
	order = sgx_vbuf_order_room(v, nr);
	if (!order)
		return;
	n = sgx_vbuf_tris(v, nr, order);
	g = n ? sgx_vbuf_gather_room(v, n) : NULL;
	if (g) {
		unsigned stride = v->vertex_size;

		for (i = 0; i < n; i++)
			memcpy((char *)g + (size_t)i * stride,
			       base + (size_t)order[i] * stride, stride);
		sgx_vbuf_emit(v, g, n);
	}
}

struct vbuf_render *sgx_vbuf_create(struct sgx_context *ctx,
				    struct draw_context *draw)
{
	struct sgx_vbuf *v = CALLOC_STRUCT(sgx_vbuf);

	if (!v)
		return NULL;
	v->ctx = ctx;
	v->draw = draw;
	v->prim = MESA_PRIM_TRIANGLES;
	v->sprite_upper_left = 1;
	v->psize_per_vertex = 1;
	/* The vertex buffer holds one frame's worth; the frame's own limit is
	 * what actually bounds a draw, and sgx_draw() reports going past it. */
	v->base.max_indices = 16384;
	v->base.max_vertex_buffer_bytes = 1024 * 1024;
	v->base.get_vertex_info = sgx_vbuf_get_vertex_info;
	v->base.allocate_vertices = sgx_vbuf_allocate_vertices;
	v->base.map_vertices = sgx_vbuf_map_vertices;
	v->base.unmap_vertices = sgx_vbuf_unmap_vertices;
	v->base.set_primitive = sgx_vbuf_set_primitive;
	v->base.draw_elements = sgx_vbuf_draw_elements;
	v->base.draw_arrays = sgx_vbuf_draw_arrays;
	v->base.release_vertices = sgx_vbuf_release_vertices;
	v->base.destroy = sgx_vbuf_destroy;
	return &v->base;
}
