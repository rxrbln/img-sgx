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
	struct vertex_info *vi = &v->vinfo;
	int pos, color, tex;

	pos = draw_find_shader_output(v->draw, TGSI_SEMANTIC_POSITION, 0);

	/* The hardware record's second slot is the colour the fragment program
	 * reads from its first primary attribute, so whatever the caller's
	 * first varying is goes there - a GLSL varying is GENERIC, not COLOR,
	 * and putting it in the coordinate slot instead leaves the colour at
	 * its default and every fragment white. */
	color = draw_find_shader_output(v->draw, TGSI_SEMANTIC_COLOR, 0);
	if (color >= 0) {
		tex = draw_find_shader_output(v->draw, TGSI_SEMANTIC_TEXCOORD, 0);
		if (tex < 0)
			tex = draw_find_shader_output(v->draw,
						      TGSI_SEMANTIC_GENERIC, 0);
	} else {
		color = draw_find_shader_output(v->draw, TGSI_SEMANTIC_GENERIC, 0);
		if (color < 0)
			color = draw_find_shader_output(v->draw,
							TGSI_SEMANTIC_TEXCOORD, 0);
		tex = draw_find_shader_output(v->draw, TGSI_SEMANTIC_GENERIC, 1);
	}

	v->have_color = color >= 0;
	v->have_tex = tex >= 0;

	vi->num_attribs = 0;
	draw_emit_vertex_attr(vi, EMIT_4F, pos < 0 ? 0 : pos);
	draw_emit_vertex_attr(vi, EMIT_4F, color < 0 ? 0 : color);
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
	struct sgx_vertex_element ve[3];
	struct sgx_vertex_buffer vb;
	unsigned n = 0;

	vb.data = data;
	vb.offset = 0;
	vb.stride = v->vertex_size;
	vb.size = (uint64_t)v->vertex_size * count;

	ve[n].src_offset = 0;  ve[n].vb_index = 0; ve[n].ncomp = 4;
	ve[n].stride = v->vertex_size; ve[n].slot = 0; n++;
	if (v->have_color) {
		ve[n].src_offset = 16; ve[n].vb_index = 0; ve[n].ncomp = 4;
		ve[n].stride = v->vertex_size; ve[n].slot = 4; n++;
	}
	if (v->have_tex) {
		ve[n].src_offset = 32; ve[n].vb_index = 0; ve[n].ncomp = 3;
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
	}
}

/* The frame draws one triangle list, so a strip or a fan is expanded here.
 * Points and lines have no path on this part yet and are dropped rather than
 * drawn as something else. */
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
		for (i = 1; i + 1 < nr; i++) {
			out[n++] = 0; out[n++] = i; out[n++] = i + 1;
		}
		break;
	default:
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
