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

static int sgx_vbuf_debug(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("SGX_DEBUG");

		on = e && *e && *e != '0';
	}
	return on;
}

#define sgx_dbg(...) do { if (sgx_vbuf_debug()) fprintf(stderr, "sgx: " __VA_ARGS__); } while (0)

struct sgx_vbuf {
	struct vbuf_render base;
	struct sgx_context *ctx;
	struct draw_context *draw;

	struct vertex_info vinfo;
	int have_color, have_tex;

	void *verts;			/* what the draw module fills */
	size_t verts_size;
	unsigned vertex_size;		/* bytes, always 44 - see below */

	enum mesa_prim prim;
	float *gather;			/* indexed draws, expanded */
	unsigned gather_cap;
};

/* Three attributes, always, whether the shader produces them or not: the
 * vertex is a fixed record on this part, so a missing colour is a colour the
 * hardware still reads. Emitting them unconditionally keeps the record's
 * offsets constant, and the elements below simply omit the ones that have no
 * source, which leaves sgx_draw()'s defaults in place. */
static void sgx_vbuf_layout(struct sgx_vbuf *v)
{
	static const struct { unsigned semantic; unsigned index; } order[] = {
		{ TGSI_SEMANTIC_COLOR, 0 },
		{ TGSI_SEMANTIC_GENERIC, 0 },
		{ TGSI_SEMANTIC_TEXCOORD, 0 },
		{ TGSI_SEMANTIC_GENERIC, 1 },
		{ TGSI_SEMANTIC_TEXCOORD, 1 },
	};
	struct vertex_info *vi = &v->vinfo;
	unsigned tex_mask = sgx_fs_tex_inputs(v->ctx);
	int found[5], nfound = 0, colour = -1, tex = -1;
	int pos, i;

	pos = draw_find_shader_output(v->draw, TGSI_SEMANTIC_POSITION, 0);

	/* The varyings the vertex shader writes, in the order a fragment
	 * program's inputs are declared, so that the n-th of them is the
	 * program's input n. */
	for (i = 0; i < (int)(sizeof(order) / sizeof(order[0])); i++) {
		int at = draw_find_shader_output(v->draw, order[i].semantic,
						 order[i].index);

		if (at >= 0)
			found[nfound++] = at;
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

	v->have_color = colour >= 0;
	v->have_tex = tex >= 0;
	sgx_dbg("layout: %d varying(s), tex mask 0x%x -> colour %d, coord %d\n",
		nfound, tex_mask, colour, tex);

	vi->num_attribs = 0;
	draw_emit_vertex_attr(vi, EMIT_4F, pos < 0 ? 0 : pos);
	draw_emit_vertex_attr(vi, EMIT_4F, colour < 0 ? 0 : colour);
	draw_emit_vertex_attr(vi, EMIT_3F, tex < 0 ? 0 : tex);
	draw_compute_vertex_size(vi);
	v->vertex_size = vi->size * 4;
}

static const struct vertex_info *sgx_vbuf_get_vertex_info(struct vbuf_render *r)
{
	struct sgx_vbuf *v = (struct sgx_vbuf *)r;

	sgx_vbuf_layout(v);
	return &v->vinfo;
}

static bool sgx_vbuf_allocate_vertices(struct vbuf_render *r,
				       uint16_t vertex_size, uint16_t nr)
{
	struct sgx_vbuf *v = (struct sgx_vbuf *)r;
	size_t want = (size_t)vertex_size * nr;

	if (want > v->verts_size) {
		FREE(v->verts);
		v->verts = MALLOC(want);
		v->verts_size = v->verts ? want : 0;
	}
	v->vertex_size = vertex_size;
	return v->verts != NULL;
}

static void *sgx_vbuf_map_vertices(struct vbuf_render *r)
{
	return ((struct sgx_vbuf *)r)->verts;
}

static void sgx_vbuf_unmap_vertices(struct vbuf_render *r, uint16_t min,
				    uint16_t max)
{
	(void)r; (void)min; (void)max;
}

static void sgx_vbuf_set_primitive(struct vbuf_render *r, enum mesa_prim prim)
{
	((struct sgx_vbuf *)r)->prim = prim;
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
	FREE(v);
}

/* Point the context at a run of hardware vertices and draw them. The elements
 * name where each piece sits in the record the draw module just wrote; the
 * ones with no source are left out, so the record's defaults stand. */
static void sgx_vbuf_emit(struct sgx_vbuf *v, const void *data, unsigned count)
{
	struct sgx_vertex_element ve[6];
	struct sgx_vertex_buffer vb;
	unsigned n = 0;

	if (sgx_vbuf_debug() && count) {
		const float *f = data;
		unsigned k;

		fprintf(stderr, "sgx: verts %u x %u bytes:", count,
			v->vertex_size);
		for (k = 0; k < count && k < 3; k++) {
			const float *p = f + k * v->vertex_size / 4;

			fprintf(stderr, "  pos(%.2f %.2f %.5f %.5f)",
				p[0], p[1], p[2], p[3]);
			if (v->have_color)
				fprintf(stderr, " col(%.3f %.3f %.3f %.3f)",
					p[4], p[5], p[6], p[7]);
		}
		fputc('\n', stderr);
	}
	vb.data = data;
	vb.offset = 0;
	vb.stride = v->vertex_size;
	vb.size = (uint64_t)v->vertex_size * count;

	/* Three components, not four. The draw module has already done the
	 * perspective divide, so what it leaves in the fourth is 1/w - and the
	 * hardware record wants 1.0 there, which is what sgxtri's own gears
	 * write (tools/baremetal/gears.c:96,161) after dividing on the CPU the
	 * same way. Copying 1/w in made the part divide a second time: at w
	 * near 1 nothing showed, but under a perspective projection it
	 * collapsed every triangle to a sliver, which is why the gears came
	 * out as scattered pixels tracing their own silhouette.
	 * ctx_upload_vertices() defaults the slot to 1.0f, so leaving it out
	 * is what puts the right value there. */
	ve[n].src_offset = 0;  ve[n].vb_index = 0; ve[n].ncomp = 3;
	ve[n].stride = v->vertex_size; ve[n].slot = 0; n++;
	if (v->have_color) {
		/* Blue first. The frame's iterator packs the record's colour
		 * floats into one 8888 dword and the first of them becomes the
		 * low byte, which an A8R8G8B8 target reads as blue - so handing
		 * it R,G,B,A put every gear's red into the blue channel.
		 * Measured: 0.758 arrived as 0xc1 in byte 0, the right value in
		 * the wrong place. Four single-component elements rather than
		 * one of four, because the order is what is being changed. */
		static const unsigned char src[4] = { 24, 20, 16, 28 };
		unsigned c;

		for (c = 0; c < 4; c++) {
			ve[n].src_offset = src[c]; ve[n].vb_index = 0;
			ve[n].ncomp = 1; ve[n].stride = v->vertex_size;
			ve[n].slot = 4 + c; n++;
		}
	}
	if (v->have_tex) {
		/* Two components, not three: the record's third coordinate
		 * float is the 1.0 xpsb_gen_quad_n() writes, and a
		 * two-component varying's third channel is zero. Writing that
		 * zero over it made every fragment sample the same texel. */
		ve[n].src_offset = 32; ve[n].vb_index = 0; ve[n].ncomp = 2;
		ve[n].stride = v->vertex_size; ve[n].slot = 8; n++;
	}
	if (sgx_set_vertex_buffers(v->ctx, &vb, 1) ||
	    sgx_set_vertex_elements(v->ctx, ve, n)) {
		sgx_dbg("draw: the vertex layout was refused\n");
		return;
	}
	{
		int ret = sgx_draw(v->ctx, count);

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
	unsigned i, n = 0;

	switch (v->prim) {
	case MESA_PRIM_TRIANGLES:
		for (i = 0; i + 2 < nr; i += 3) {
			out[n++] = i; out[n++] = i + 1; out[n++] = i + 2;
		}
		break;
	case MESA_PRIM_TRIANGLE_STRIP:
		for (i = 0; i + 2 < nr; i++) {
			if (i & 1) {
				out[n++] = i + 1; out[n++] = i; out[n++] = i + 2;
			} else {
				out[n++] = i; out[n++] = i + 1; out[n++] = i + 2;
			}
		}
		break;
	case MESA_PRIM_TRIANGLE_FAN:
	case MESA_PRIM_POLYGON:
		for (i = 1; i + 1 < nr; i++) {
			out[n++] = 0; out[n++] = i; out[n++] = i + 1;
		}
		break;
	/* Quads reach here whole: the draw module hands the backend the
	 * caller's own mode when no pipeline stage runs, and dropping them
	 * lost every gear tooth in glxgears. */
	case MESA_PRIM_QUADS:
		for (i = 0; i + 3 < nr; i += 4) {
			out[n++] = i;     out[n++] = i + 1; out[n++] = i + 2;
			out[n++] = i;     out[n++] = i + 2; out[n++] = i + 3;
		}
		break;
	case MESA_PRIM_QUAD_STRIP:
		for (i = 0; i + 3 < nr; i += 2) {
			out[n++] = i;     out[n++] = i + 1; out[n++] = i + 3;
			out[n++] = i;     out[n++] = i + 3; out[n++] = i + 2;
		}
		break;
	default:
		sgx_dbg("draw: primitive %u has no path and was dropped\n",
			v->prim);
		break;
	}
	return n;
}

static float *sgx_vbuf_gather_room(struct sgx_vbuf *v, unsigned verts)
{
	if (verts > v->gather_cap) {
		FREE(v->gather);
		v->gather = MALLOC((size_t)verts * 44);
		v->gather_cap = v->gather ? verts : 0;
	}
	return v->gather;
}

static void sgx_vbuf_draw_elements(struct vbuf_render *r,
				   const uint16_t *indices, unsigned nr)
{
	struct sgx_vbuf *v = (struct sgx_vbuf *)r;
	unsigned *order, n, i;
	float *g;

	order = MALLOC(sizeof(*order) * (nr * 3 + 3));
	if (!order)
		return;
	n = sgx_vbuf_tris(v, nr, order);
	g = n ? sgx_vbuf_gather_room(v, n) : NULL;
	if (g) {
		for (i = 0; i < n; i++)
			memcpy((char *)g + (size_t)i * v->vertex_size,
			       (const char *)v->verts +
			       (size_t)indices[order[i]] * v->vertex_size,
			       v->vertex_size);
		sgx_vbuf_emit(v, g, n);
	}
	FREE(order);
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
	order = MALLOC(sizeof(*order) * (nr * 3 + 3));
	if (!order)
		return;
	n = sgx_vbuf_tris(v, nr, order);
	g = n ? sgx_vbuf_gather_room(v, n) : NULL;
	if (g) {
		for (i = 0; i < n; i++)
			memcpy((char *)g + (size_t)i * v->vertex_size,
			       base + (size_t)order[i] * v->vertex_size,
			       v->vertex_size);
		sgx_vbuf_emit(v, g, n);
	}
	FREE(order);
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
