/* The draw module's rasterisation backend for this driver.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SGX_PIPE_VBUF_H_
#define _SGX_PIPE_VBUF_H_

struct sgx_context;
struct draw_context;
struct vbuf_render;
struct draw_stage;

struct vbuf_render *sgx_vbuf_create(struct sgx_context *ctx,
				    struct draw_context *draw);

/* Point sprites: which TEXCOORD indices GL_COORD_REPLACE rewrites, and the
 * origin (PIPE_SPRITE_COORD_UPPER_LEFT or not). gl_PointCoord is always
 * written. The vbuf widens points itself, so it writes the coordinates. */
void sgx_vbuf_set_sprite(struct vbuf_render *r, unsigned coord_enable,
			 int upper_left);
/* Whether a point takes its size from the vertex program's gl_PointSize or
 * from the rasterizer's constant (pipe_rasterizer_state::point_size_per_vertex;
 * GL_VERTEX_PROGRAM_POINT_SIZE, always on under ES2). */
void sgx_vbuf_set_psize_per_vertex(struct vbuf_render *r, int on);
/* Makes the draw module ask for the vertex layout again when the fragment
 * program it was laid out for is no longer the bound one. */
void sgx_vbuf_revalidate(struct vbuf_render *r, struct draw_stage *stage);

#endif
