/* The Gallium entry points: pipe_screen and pipe_context.
 *
 * Everything this calls into was written and tested without Mesa - the state
 * translation, the screen's limits, shader compilation, sampler views,
 * resources, and the context that binds them. This file is the adapter: it
 * fills in Mesa's vtables and converts between Mesa's enumerations and the
 * hardware's.
 *
 * It is deliberately thin. A bug here is a wrong assignment; a bug in what it
 * calls is a wrong frame. Keeping the two apart is why the layer below does
 * not include a single Mesa header, and why it can be tested on a machine with
 * no Mesa tree at all.
 *
 * This file does need Mesa, so it is built only when MESA_INCLUDE points at a
 * tree. See the note in the Makefile.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include "pipe/p_screen.h"
#include "pipe/p_context.h"
#include "pipe/p_state.h"
#include "pipe/p_defines.h"
#include "util/format/u_formats.h"
#include "util/format/u_format.h"
#include "util/half_float.h"
#include "util/u_screen.h"
#include "util/u_memory.h"
#include "util/u_inlines.h"
#include "frontend/winsys_handle.h"

#include <xf86drm.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <limits.h>
#include "util/u_math.h"
#include "util/u_prim.h"
#include "draw/draw_context.h"
#include "nir/nir_to_tgsi.h"
#include "compiler/nir/nir.h"
#include "tgsi/tgsi_dump.h"
#include "tgsi/tgsi_from_mesa.h"
#include "util/u_upload_mgr.h"
#include "util/u_threaded_context.h"
#include "util/slab.h"
#include "util/u_transfer.h"
#include "util/u_framebuffer.h"
#include "util/u_helpers.h"
#include "draw/draw_vbuf.h"

#include "sgx_pipe_vbuf.h"
#include "util/u_blitter.h"
#include "util/u_surface.h"
#include "util/u_dump.h"
#include "sgx_hwtcl.h"
#include "sgx_twod.h"
#include "sgx_drm.h"

#include "sgx_context.h"
#include "sgx_screen.h"
#include "sgx_resource.h"
#include "xpsb_frame.h"
#include "sgx_sampler.h"
#include "sgx_killspec.h"

struct sgx_context;
struct sgx_shader;
static void sgx_fs_drop_cspec(struct sgx_context *ctx, struct sgx_shader *sh);
static void sgx_fs_drop_nokill(struct sgx_context *ctx, struct sgx_shader *sh);
static void sgx_fs_drop_f16(struct sgx_context *ctx, struct sgx_shader *sh);
static void sgx_fs_drop_white(struct sgx_context *ctx, struct sgx_shader *sh);
#include "tgsi_parse.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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


struct sgx_transfer {
	/* threaded_transfer for the same reason the resource is a
	 * threaded_resource: pipe_transfer is its first member. */
	struct threaded_transfer b;
	unsigned face;
	void *level_base;
	uint32_t level_stride, level_rows;
};

struct sgx_pipe_screen {
	struct pipe_screen base;
	int fd;
	struct sgx_winsys *ws;
	/* The threaded context allocates every transfer from this, so it is
	 * sized for the driver's own transfer and not for pipe_transfer. */
	struct slab_parent_pool transfer_pool;
	/* Its contexts, so a resource being destroyed can be taken out of
	 * whatever still names it. Single-threaded, as this driver is. */
	struct sgx_pipe_context *ctxs;
	/* Which of the ISP's eight visibility counters are spoken for. The
	 * kernel's running totals are per open file and the screen is what
	 * holds the file, so the pool has to be here rather than per context:
	 * two contexts on one screen counting into the same register would
	 * each read the other's draws. */
	unsigned vis_used;
	/* Resources destroyed while a frame still names them or the part
	 * may still read them: freed once neither holds */
	struct sgx_pipe_resource *zombies;
};

struct sgx_pipe_velems;

/* Where one vertex element's data is, for the length of a draw. None of it
 * can change within one, so the fetch below resolves it once rather than for
 * every corner of every triangle. */
struct sgx_hwtcl_elem {
	const char *base;
	size_t off;			/* to the element's first vertex */
	unsigned stride;
	unsigned ncomp;
	unsigned char half;		/* components are half floats */
	unsigned char u8n;		/* components are normalised bytes */
	unsigned char bgra;		/* ... and in B, G, R, A order */
	size_t limit;			/* 0 when the buffer carries no size */
};

struct sgx_pipe_context {
	/* First: every pipe_context pointer the state tracker hands back is
	 * cast straight to this. */
	struct pipe_context base;
	struct sgx_context ctx;
	struct sgx_pipe_screen *screen;
	struct sgx_pipe_context *next;
	/* The loss generation this context has already reported. */
	unsigned reset_gen;

	/* The vertex stage: the caller's vertex shader runs here, and what
	 * comes out is what the hardware's pass-through program expects. */
	struct draw_context *draw;
	struct vbuf_render *vbuf;
	struct draw_stage *vbuf_stage;
	/* The staging record sgx_hwtcl_draw() builds, kept across draws.
	 * It was calloc'd and freed per draw - 1.2 MB for a seven thousand
	 * triangle model - so every draw took fresh pages from the kernel and
	 * paid the fault and the kernel's zeroing for them. */
	float *hwrec;
	size_t hwrec_floats;
	/* An indexed transform draw's index array, and the most corners one
	 * may name: past that the record block is chunked and an indexed
	 * chunk would still reach vertices outside it, so the per-corner form
	 * is taken instead. */
	uint16_t *hwidx;
	unsigned hwidx_n;
	unsigned hwidx_max_n;
	/* The de-duplication's two halves: the open-addressed table, and the
	 * caller's vertex behind each record it produced. */
	unsigned *hwmap, *hwsrc;
	unsigned hwmap_n, hwsrc_n;
	/* Each vertex element of the current draw, resolved once. Grown with
	 * the element count rather than fixed, so a draw is never silently
	 * truncated to a compile-time maximum. */
	struct sgx_hwtcl_elem *hwel;
	unsigned hwel_n;

	struct pipe_framebuffer_state fb;
	/* Samples a pixel in the bound framebuffer, 1 or 4, and the last mask
	 * the state tracker set. sgx_sample_mask_blocks() is the decision taken
	 * from the two - see sgx_pipe_set_sample_mask(). */
	unsigned fb_samples;
	unsigned sample_mask;
	struct pipe_viewport_state viewport;
	/* Which sampler units carry an sRGB view. The conversion GL requires
	 * on such a sample is compiled into the fragment program, so a change
	 * here means the program is built again. */
	unsigned srgb_mask;
	/* And which carry a depth view, whose texel the program reassembles. */
	unsigned depth_mask;
	/* And what each unit's view makes of the channels it fetched, for the
	 * same reason - grown to the highest unit the context has bound. */
	uint16_t *swz;
	unsigned nswz;
	/* And what each unit's fetch returns (SGX_TEXKEY), and the shadow
	 * comparison bound on it (SGX_CMPKEY) - both baked into the
	 * program as well, the comparison ahead of the TGSI. */
	unsigned char *cls;
	unsigned ncls;
	uint32_t *cmp;
	unsigned ncmp;
	void *vs;			/* struct sgx_pipe_vs * */
	int hwtcl_ok;			/* both programs suit the part */

	struct pipe_vertex_buffer vb[PIPE_MAX_ATTRIBS];
	unsigned nvb;
	struct sgx_pipe_velems *velems;

	/* Hardware transform. Off unless the caller's vertex shader compiled
	 * and its uniforms fit the primary attribute bank; see sgx_hwtcl.h. */
	int hwtcl;
	/* Frames that opened on the part and then met a draw it could not
	 * take, so the frame had to be sent early. A caller whose frames keep
	 * doing that pays a submit for a transform it barely uses, and is
	 * better off staying on the draw module. */
	unsigned hwtcl_fallbacks;
	int hwtcl_unprofitable;
	/* What the caller asked for, kept apart from `hwtcl` above: a draw the
	 * part cannot take turns the transform off for the rest of the frame,
	 * and this is what turns it back on for the next one. */
	int hwtcl_want, hwtcl_rearm;
	/* whether the scissor clipped when the transform was last settled */
	int hwtcl_scissor;
	unsigned split_every, draws_seen;
	float vs_const[SGX_HWTCL_MAX_UNI_LIMM];
	unsigned vs_const_n;
	/* The caller's buffer was longer than vs_const_n; the hardware path
	 * would render with values it never received. */
	int vs_const_trunc;

	/* What a frame can hold one of. A frame is a whole render with one
	 * fragment program, one texture and one blend, so a draw that needs a
	 * different one of any of them starts a new frame; these are what the
	 * pending frame was begun with. */
	void *cur_fs, *cur_blend, *frame_fs, *frame_blend;
	/* The ISP words are the record's own, so a change of depth/stencil
	 * state, rasterizer state or stencil reference opens a new one. */
	void *frame_dsa, *frame_rast;
	struct pipe_stencil_ref frame_sref;
	/* Bumped whenever the fragment constant buffer is set, so a draw can
	 * tell that the uniforms it will render with are not the ones the
	 * open record was built for. */
	unsigned fs_const_serial, frame_fs_const_serial;
	/* glBlendColor, packed, and the same for it: the constant is in the
	 * blend's instructions, so a record carries one. */
	uint32_t blend_const;
	unsigned blend_const_serial, frame_blend_const_serial;
	struct pipe_resource *cur_tex, *frame_tex;

	/* A copy between two surfaces is a draw on this part, not a memcpy -
	 * the CPU cannot read the write-combining mapping at any speed - so
	 * the blitter runs one. It binds its own state and expects the driver
	 * to put the caller's back, which means the driver has to know what
	 * the caller had: these are the Gallium objects as bound, kept for no
	 * other purpose. */
	struct blitter_context *blitter;
	/* The fragment program as the caller bound it, above the stipple
	 * stage's wrapper, which is what the blitter binds back. */
	void *pipe_fs;
	void (*stage_bind_fs)(struct pipe_context *, void *);
	void (*stage_delete_fs)(struct pipe_context *, void *);
	void *cur_dsa, *cur_rast;
	void *cur_samplers[SGX_MAX_TEX_UNITS];
	unsigned ncur_samplers;
	/* A border-mode sampler bound to a unit whose texture has no border
	 * map is bound to the context as clamp-to-edge instead; this is which
	 * units hold that substitute, so a texture that does have one gets
	 * the real state back. */
	unsigned char border_sub[SGX_MAX_TEX_UNITS];
	struct pipe_sampler_view *cur_views[SGX_MAX_TEX_UNITS];
	/* What the open record was built with, per unit: a draw that changes
	 * any unit's texture or sampler cannot join it */
	struct pipe_sampler_view *frame_views[SGX_MAX_TEX_UNITS];
	void *frame_samplers[SGX_MAX_TEX_UNITS];
	/* The buffer address each unit's descriptor was built from. A
	 * resource that is displaced from the depth or target slot moves, and
	 * the descriptor still names where it used to be. */
	uint64_t view_base[SGX_MAX_TEX_UNITS];
	/* The vertex stage's own, which the draw module samples on the CPU:
	 * the part has no vertex texture unit, so a vertex fetch is the
	 * module's to do. Kept apart from the fragment stage's above. */
	struct pipe_sampler_view *vtx_views[SGX_MAX_VTX_SAMPLERS];
	void *vtx_samplers[SGX_MAX_VTX_SAMPLERS];
	/* The same, as the draw module takes them */
	struct pipe_sampler_state *vtx_pipe_samplers[SGX_MAX_VTX_SAMPLERS];
	unsigned nvtx_views;
	unsigned nvtx_samplers;
	unsigned ncur_views;
	struct pipe_scissor_state scissor_state;
	struct pipe_stencil_ref stencil_ref;
	/* The fragment constants as the caller set them. The blitter binds its
	 * own and restores from here; without it every draw after a copy read
	 * the blitter's uniforms, which is why shaders that touch no texture
	 * at all came back the wrong colour. */
	struct pipe_constant_buffer cur_fs_cb;
	int in_blit;			/* no recursion back into the blitter */
	/* The sampler unit the draw module's stipple stage puts its pattern
	 * on, from the last variant it had built, or -1. The stage restores
	 * the caller's sampler state by count and so never unbinds the unit;
	 * sgx_pipe_draw_vbo() does, from what was bound before the draw. */
	int stipple_unit;

	/* The occlusion query whose draws are being counted, and whether the
	 * state tracker has paused counting (::set_active_query_state, which a
	 * blit and the mipmap generator turn off around their own draws). One
	 * at a time: ISP word B names a single counter per object, so two
	 * queries cannot both have the same draw. */
	struct sgx_pipe_query *vis_active;
	int query_paused;
};

/* One occlusion query.
 *
 * The counter it is given is a hardware register index, held from
 * ::begin_query until the result has been collected - the count is the
 * difference between the kernel's running total then and now, so nothing else
 * may use the register in between. Eight of them, so eight queries may be in
 * flight; see sgx_pipe_begin_query() for what a ninth is told. */
struct sgx_pipe_query {
	/* First, and zeroed: the threaded context keeps its own state for
	 * every query and reads it from the front of the driver's. */
	struct threaded_query tq;
	unsigned type;			/* PIPE_QUERY_OCCLUSION_* */
	int reg;			/* -1 until begin_query takes one */
	uint64_t base;			/* the running total when it began */
	uint64_t result;
	int ended, have_result;
};

/* Which transfer path a workload takes. Counted rather than traced: the
 * interesting number is how many times per operation, and a line per call
 * buries it. SGX_XFER_STATS prints them at every flush. */
static unsigned sgx_xfer_texmap, sgx_xfer_bufmap, sgx_xfer_texsub;
static unsigned sgx_xfer_bufsub, sgx_xfer_copy, sgx_xfer_flushres;

/* Why a copy did not reach the engine. Silence is not an answer: a run where
 * the 2D path is enabled and never once used looks exactly like a run where
 * it is used and gets the pixels wrong, and telling those apart took a
 * hardware round trip that this makes unnecessary. */
enum sgx_twod_why {
	SGX_TWOD_TOOK, SGX_TWOD_OFF, SGX_TWOD_FORMAT, SGX_TWOD_SURF,
	SGX_TWOD_BOUNDS, SGX_TWOD_SMALL, SGX_TWOD_REFUSED, SGX_TWOD_WHY_N
};
static const char * const sgx_twod_why_name[SGX_TWOD_WHY_N] = {
	"took", "off", "format", "surface", "bounds", "small", "refused"
};
static unsigned sgx_twod_why[SGX_TWOD_WHY_N];

static int sgx_twod_no(enum sgx_twod_why why)
{
	sgx_twod_why[why]++;
	return 0;
}

/* A resource is a Gallium object in front of one of ours. The layout - and in
 * particular the stride, which the hardware derives from the width rather than
 * being told - is entirely the layer below's business. */
struct sgx_pipe_resource {
	/* threaded_resource, not pipe_resource: the threaded context requires
	 * a buffer to carry its own bookkeeping, and pipe_resource is its
	 * first member so every cast through this stays what it was. */
	struct threaded_resource b;
	struct sgx_resource r;
	struct sgx_winsys *ws;
	/* The caller's format has no alpha while the one it is stored in
	 * does - X8R8G8B8 kept in an A8R8G8B8 surface, because the part has
	 * no format code without alpha. GL says such a texture samples alpha
	 * as one, and the byte behind it is whatever the upload left, so it
	 * is filled in on the way past. */
	unsigned no_alpha;
	/* Write mappings open on this buffer. Mesa's upload manager takes one
	 * and keeps it, writing through it for draw after draw without ever
	 * unmapping, so a copy taken once is stale from the next write on. */
	unsigned write_mapped;
	/* Shared with another process, imported or exported: its contents
	 * can be read where this driver does not see it */
	unsigned external;
	struct sgx_pipe_resource *zombie_next;
	/* A depth resource's own format, for the CPU's view of it. The
	 * surface holds what the ISP stores - SGX_DEPTH_SURF_FMT - whatever
	 * the caller named, and a map converts through this staging copy:
	 * OES_depth_texture data arrives as Z24 or Z16 and glReadPixels wants
	 * it back that way. zrow is the row of floats the two meet in. */
	enum pipe_format zfmt;
	void *zstage;
	unsigned zstage_size;
	float *zrow;
	uint8_t *srow;
	unsigned zrow_n;
	struct pipe_box zbox;
	unsigned zlevel;
};

/* The kernel's submit does not return until the render has ended, so by the
 * time anything can hold a fence the work behind it is done. There is one
 * fence object, shared and never signalled late, rather than a per-submit one
 * that would only ever be asked a question it already knows the answer to. */
/* SGX_DEBUG=1 reports what the adapter did with each call it could not
 * otherwise report on: a shader that did not compile and a draw that was
 * refused are both silent from above, and both show as an empty frame. */
static int sgx_aniso_enabled(void);
static int sgx_linear_mips(void);

static int sgx_debug(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = SGX_ENVS("SGX_DEBUG");

		on = e && *e && *e != '0';
	}
	return on;
}

/* SGX_HUD_TRACE=1 reports the draws that make up a 2D overlay: the ones the
 * draw module hands over inside a band of the window, and every draw the
 * hardware path could not place. */
static int sgx_hud_trace(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = SGX_ENVS("SGX_HUD_TRACE");

		on = e && *e && *e != '0';
	}
	return on;
}

/* Arguments are evaluated only when debugging is on, so nothing that has to
 * happen may be written as one. That is not a style note: a call passed to
 * this as an argument stops happening the moment SGX_DEBUG is unset, and this
 * driver has lost a framebuffer bind and a sampler view to exactly that, each
 * time appearing as a feature that worked under debugging and not otherwise. */
#define sgx_dbg(...) do { if (sgx_debug()) fprintf(sgx_log(), "sgx: " __VA_ARGS__); } while (0)

struct sgx_pipe_rast {
	struct pipe_rasterizer_state pipe;
	struct sgx_rasterizer_state hw;
	int scissor;		/* pipe_rasterizer_state::scissor */
	/* The sprite state the draw module is not shown: the vbuf widens
	 * points and writes the coordinates itself. */
	unsigned sprite_enable;
	int sprite_upper_left;
};

/* Whether a program reading gl_FrontFacing has to invert the ISP's bit: the
 * bit is set for a clockwise device-space triangle, and which winding is front
 * there is front_ccw XOR the target's flip - the same three booleans the cull
 * word is built from (sgx_raster_word()). */
static unsigned sgx_face_swap_of(const struct sgx_rasterizer_state *r)
{
	/* Measured: the unflipped sense drew ccw red and cw green under
	 * both winding conventions, so the part's bit reads the other way. */
	return (r->front_ccw ^ r->target_y_flipped) & 1u;
}

struct sgx_pipe_velems {
	struct pipe_vertex_element el[PIPE_MAX_ATTRIBS];
	unsigned n;
};

/* A vertex shader is two things at once: the draw module's, which runs it on
 * the CPU, and a compiled USSE program, which runs it on the part. Both are
 * built at create time because which one a draw uses is not known until the
 * draw - a shader whose uniforms do not fit the primary attribute bank has to
 * go back to the draw module. */
/* What a vertex program variant is compiled for, compared whole */
struct sgx_vs_vkey {
	uint32_t tex_inputs;
	int packed_in;
	unsigned nset;
	uint8_t set_varying[XPSB_NSET_MAX];
};

struct sgx_pipe_vs {
	void *draw_vs;
	struct sgx_shader *hw;
	/* The same program with its colour output packed into one dword, for
	 * a fragment program that takes a packed colour. The transform cannot
	 * write both forms, and which is wanted belongs to the pair, so both
	 * are compiled and the bind picks one. */
	struct sgx_shader *hw_packed;
	/* And the same program numbered for the frame a particular fragment
	 * program builds: the frame numbers sampled sets first, so which slot
	 * a varying belongs in is a property of the pair and is not known when
	 * the vertex shader is created. Compiled when the two are first bound
	 * together and kept while the pairing holds. src is the shader as it
	 * arrived, to compile from again - only a cloned NIR, because the
	 * caller's tokens are freed once create returns. */
	struct pipe_shader_state src;
	int have_src;
	/* reads a vertex or instance number, so equal attributes are not an
	 * equal vertex */
	int reads_id;
	/* Kept rather than replaced: a frame already submitted can still be
	 * reading the one a new pairing would displace, and freeing it under
	 * the X server is a use-after-free that took it down. Grown as the
	 * client cycles through pairings - a fixed four meant ioquake3 ran out
	 * and fell back to a form compiled for another layout, which fetched
	 * the record at a stride nothing had written and faulted the MMU. */
	struct sgx_shader **hw_var;
	struct sgx_vs_vkey *var_key;
	unsigned nvar, avar;
	/* Every colour the program writes is clamped to [0,1], as the state
	 * tracker's clamp lowering leaves them. */
	int colour_sat;
	int colour_out, colour_hw_clamped;
	/* The input the primary colour output copies unchanged, or -1 */
	int colour_in;
	/* Output components that copy a vertex input's, by TGSI semantic */
	struct sgx_vs_pass *pass;
	unsigned npass;
};

/* One varying's copies: input and component per component, -1 for one that
 * is computed */
struct sgx_vs_pass {
	unsigned sem_name, sem_index;
	int in[4];
	unsigned char comp[4];
};

struct sgx_pipe_fence {
	struct pipe_reference reference;
	unsigned seq;		/* the submit it waits for */
};

/* Mesa's format enumeration onto the hardware's. Only the formats the
 * hardware has a code for appear; everything else is PIPE_FORMAT_NONE's
 * counterpart, SGX_FMT_NONE, and is refused rather than approximated. */
static enum sgx_format sgx_format_of(enum pipe_format f)
{
	switch (f) {
	case PIPE_FORMAT_A8_UNORM:		return SGX_FMT_A8;
	/* One 8-bit channel, which gl-re/textures.md has serving a8, l8 and
	 * i8 alike - so the same code answers for red. The X server wants a
	 * depth-eight pixmap it can render into for its glyph atlas, and a
	 * GLES 2 context takes a red one as a colour attachment where it
	 * refuses an alpha one. */
	case PIPE_FORMAT_R8_UNORM:		return SGX_FMT_A8;
	/* The same byte again for luminance and intensity: the fetch hands
	 * it back in alpha and sgx_set_unit_swizzle() points every channel
	 * the view names at that byte. Without these rows mesa/st stored a
	 * GL_LUMINANCE texture as B8G8R8X8, four times the memory. */
	case PIPE_FORMAT_L8_UNORM:		return SGX_FMT_A8;
	case PIPE_FORMAT_I8_UNORM:		return SGX_FMT_A8;
	case PIPE_FORMAT_R8G8_UNORM:		return SGX_FMT_AL88;
	case PIPE_FORMAT_B4G4R4A4_UNORM:	return SGX_FMT_A4R4G4B4;
	case PIPE_FORMAT_B5G5R5A1_UNORM:	return SGX_FMT_A1R5G5B5;
	case PIPE_FORMAT_B5G6R5_UNORM:		return SGX_FMT_R5G6B5;
	case PIPE_FORMAT_B8G8R8A8_UNORM:	return SGX_FMT_A8R8G8B8;
	case PIPE_FORMAT_B8G8R8X8_UNORM:	return SGX_FMT_A8R8G8B8;
	case PIPE_FORMAT_R8G8B8A8_UNORM:	return SGX_FMT_A8B8G8R8;
	/* The part has no sRGB code: the bytes are stored and fetched as
	 * plain 8888, and the view's GAMMA bit has the unit decode them
	 * (sgx_srgb_hw()); the fragment program's own decode (sgx_shader.c)
	 * is the fallback. */
	case PIPE_FORMAT_B8G8R8A8_SRGB:		return SGX_FMT_A8R8G8B8;
	case PIPE_FORMAT_R8G8B8A8_SRGB:		return SGX_FMT_A8B8G8R8;
	case PIPE_FORMAT_YUYV:			return SGX_FMT_YUY2;
	case PIPE_FORMAT_UYVY:			return SGX_FMT_UYVY;
	/* The float and 16-bit family, sampled only. Each is the code of
	 * one plane; sgx_format_chunks() says how many planes a texel is
	 * spread over, as sgx535pixfmts.h lays them out. The one-channel
	 * ones come back in red, the view swizzle mesa/st composes for
	 * luminance, alpha and intensity does the rest. */
	case PIPE_FORMAT_R32_FLOAT:
	case PIPE_FORMAT_L32_FLOAT:
	case PIPE_FORMAT_A32_FLOAT:
	case PIPE_FORMAT_I32_FLOAT:
	case PIPE_FORMAT_R32G32_FLOAT:
	case PIPE_FORMAT_R32G32B32A32_FLOAT:	return SGX_FMT_F32;
	case PIPE_FORMAT_R16_FLOAT:
	case PIPE_FORMAT_L16_FLOAT:
	case PIPE_FORMAT_A16_FLOAT:
	case PIPE_FORMAT_I16_FLOAT:		return SGX_FMT_F16;
	case PIPE_FORMAT_R16G16_FLOAT:
	case PIPE_FORMAT_R16G16B16A16_FLOAT:	return SGX_FMT_F1616;
	case PIPE_FORMAT_R16_UNORM:
	case PIPE_FORMAT_L16_UNORM:
	case PIPE_FORMAT_A16_UNORM:
	case PIPE_FORMAT_I16_UNORM:		return SGX_FMT_U16;
	case PIPE_FORMAT_R16_SNORM:		return SGX_FMT_S16;
	case PIPE_FORMAT_R16G16_UNORM:
	case PIPE_FORMAT_R16G16B16A16_UNORM:	return SGX_FMT_U1616;
	case PIPE_FORMAT_R16G16_SNORM:
	case PIPE_FORMAT_R16G16B16A16_SNORM:	return SGX_FMT_S1616;
	/* ETC1: the TAG decodes it to a packed 8888 texel. */
	case PIPE_FORMAT_ETC1_RGB8:		return SGX_FMT_ETC1;
	default:				return SGX_FMT_NONE;
	}
}

/* How many planes a texel of this format is stored in, each a texture of
 * sgx_format_of()'s code: the vendor's ui32NumChunks. */
static unsigned sgx_format_chunks(enum pipe_format f)
{
	switch (f) {
	case PIPE_FORMAT_R32G32_FLOAT:
	case PIPE_FORMAT_R16G16B16A16_FLOAT:
	case PIPE_FORMAT_R16G16B16A16_UNORM:
	case PIPE_FORMAT_R16G16B16A16_SNORM:	return 2;
	case PIPE_FORMAT_R32G32B32A32_FLOAT:	return 4;
	default:				return 1;
	}
}

/* The code a sampler view of the format is described with. A depth resource
 * has no code of its own - the frame owns the surface - and the texture unit
 * has no depth format at any width: EURASIA_PDS_DOUTT1_TEXFORMAT_* runs from
 * U8 to F32 with no depth row, and the two that would serve one, X8U24 (21)
 * and U8U24 (22), are behind SGX545/543/544/554 (sgxdefs.h:4607-4619).
 *
 * What the surface holds is not a float either. The ISP's store format is
 * I24ZI8S - ZLSCTL [19:18] = 1, the 0x00450000 the raster stream carries
 * (xpsb_frame.c:2887) - a 24-bit integer depth with the stencil byte above
 * it, measured at a window depth of 0.25 as the 0x00400000 recorded in
 * xpsb_frame.c:3129-3140. Read as F32 that is a denormal, which is why every
 * depth sample came back as zero.
 *
 * So it is described as the 32-bit BGRA it is, which is the vendor's own row
 * for D24X8 and D24S8 (sgx535pixfmts.h:758, 774), and the fragment program
 * puts the three bytes back together - sgx_depth_expand() in sgx_shader.c. */
static enum sgx_format sgx_view_format_of(enum pipe_format f)
{
	if (util_format_is_depth_or_stencil(f))
		return SGX_FMT_A8R8G8B8;
	return sgx_format_of(f);
}

/* What a depth surface holds, for the CPU: the ISP's I24ZI8S store format is
 * a little-endian dword with the depth in [23:0] and the stencil above it,
 * which is exactly this. The texture unit is given the BGRA code instead -
 * it has no depth format - but every conversion the CPU does goes through
 * this one. */
#define SGX_DEPTH_SURF_FMT	PIPE_FORMAT_Z24_UNORM_S8_UINT

/* Whether a view is sampled through that reassembly, which is every depth
 * one: the program carries it, so a change of which units hold one rebuilds
 * the program the way an sRGB view does. */
static int sgx_depth_in_shader(const struct pipe_sampler_view *pv)
{
	return pv && util_format_is_depth_or_stencil(pv->format);
}

static unsigned sgx_bind_of(unsigned pipe_bind)
{
	unsigned b = 0;

	if (pipe_bind & PIPE_BIND_SAMPLER_VIEW)
		b |= SGX_BIND_SAMPLER_VIEW;
	if (pipe_bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET |
			 PIPE_BIND_SCANOUT))
		b |= SGX_BIND_RENDER_TARGET;
	if (pipe_bind & PIPE_BIND_VERTEX_BUFFER)
		b |= SGX_BIND_VERTEX_BUFFER;
	if (pipe_bind & PIPE_BIND_INDEX_BUFFER)
		b |= SGX_BIND_INDEX_BUFFER;
	return b;
}

/* Gallium's comparison functions are in the same order as the hardware's,
 * which is worth asserting rather than relying on: they are separate
 * enumerations that happen to agree today. */
static enum sgx_func sgx_func_of(unsigned pipe_func)
{
	switch (pipe_func) {
	case PIPE_FUNC_NEVER:		return SGX_FUNC_NEVER;
	case PIPE_FUNC_LESS:		return SGX_FUNC_LESS;
	case PIPE_FUNC_EQUAL:		return SGX_FUNC_EQUAL;
	case PIPE_FUNC_LEQUAL:		return SGX_FUNC_LEQUAL;
	case PIPE_FUNC_GREATER:		return SGX_FUNC_GREATER;
	case PIPE_FUNC_NOTEQUAL:	return SGX_FUNC_NOTEQUAL;
	case PIPE_FUNC_GEQUAL:		return SGX_FUNC_GEQUAL;
	case PIPE_FUNC_ALWAYS:
	default:			return SGX_FUNC_ALWAYS;
	}
}

static enum sgx_stencil_op sgx_stencil_op_of(unsigned op)
{
	switch (op) {
	case PIPE_STENCIL_OP_KEEP:	return SGX_STENCIL_KEEP;
	case PIPE_STENCIL_OP_ZERO:	return SGX_STENCIL_ZERO;
	case PIPE_STENCIL_OP_REPLACE:	return SGX_STENCIL_REPLACE;
	case PIPE_STENCIL_OP_INCR:	return SGX_STENCIL_INCR;
	case PIPE_STENCIL_OP_DECR:	return SGX_STENCIL_DECR;
	case PIPE_STENCIL_OP_INCR_WRAP:	return SGX_STENCIL_INCR_WRAP;
	case PIPE_STENCIL_OP_DECR_WRAP:	return SGX_STENCIL_DECR_WRAP;
	case PIPE_STENCIL_OP_INVERT:
	default:			return SGX_STENCIL_INVERT;
	}
}

static unsigned sgx_pipe_float_comps_fmt(unsigned f, int *half);

static bool sgx_pipe_format_answer(struct pipe_screen *ps,
					 enum pipe_format format,
					 enum pipe_texture_target target,
					 unsigned sample_count,
					 unsigned storage_sample_count,
					 unsigned bind)
{
	enum sgx_format f = sgx_format_of(format);
	unsigned need = 0;

	(void)ps;
	/* Multisampling: one sample a pixel, or the part's 2x2 - and nothing
	 * between them. The vendor's SGXAddRenderTarget() accepts 1x1, 2x1,
	 * 1x2 and 2x2 (sgxrender_targets.c:738-753), but the two two-sample
	 * forms are behind SGX_FEATURE_MSAA_2X_IN_X and _IN_Y and the SGX535
	 * block of sgxfeaturedefs.h (189-232) defines neither. So two samples
	 * a pixel is refused here rather than rounded up: mesa/st probes
	 * downwards from its own maximum and takes the first count that is
	 * accepted, so refusing two is what makes it settle on four.
	 *
	 * Storage is either the same count or one: the part holds the samples
	 * in the tile buffer and the pixel back end downscales them on store,
	 * so a multisampled colour surface is single-sampled memory. That is
	 * what pipe_caps.surface_sample_count describes, and it is why
	 * EXT_multisampled_render_to_texture is the natural interface to this
	 * hardware rather than a resolve blit. */
	if (sample_count > 1) {
		if (!xpsb_msaa_axis(sample_count))
			return false;
		if (storage_sample_count > 1 &&
		    storage_sample_count != sample_count)
			return false;
		/* Only a render target or a depth attachment is ever
		 * multisampled here: nothing samples a multisample texture,
		 * because the descriptor has no per-sample form. */
		if (bind & ~(unsigned)(PIPE_BIND_RENDER_TARGET |
				       PIPE_BIND_DEPTH_STENCIL))
			return false;
	} else if (storage_sample_count > 1) {
		return false;
	}
	/* A cube and a volume are texture types of their own in the
	 * descriptor, so they are described rather than refused. A 1D
	 * texture is a 2D one a row high - the unit has no 1D type, and the
	 * sample is lowered to a 2D one in sgx_pipe_create_shader(). */
	/* An array texture has no descriptor on this part and cannot be given
	 * one. TEXTYPE, DOUTT1 [31:29], holds 2D, 3D, CEM, STRIDE and TILED
	 * on this core and nothing else (sgxdefs.h:4558-4567; the ARB_* codes
	 * at :4549-4556 are arbitrary sizes, not arrays, and are behind
	 * SGX_FEATURE_TAG_NPOT_TWIDDLE, which 535 does not have). No SGX core
	 * in the DDK defines an array type at all - the one ARRAY name in
	 * hwdefs is SGX_FEATURE_RENDER_TARGET_ARRAYS, 545's layered render
	 * targets (sgxfeaturedefs.h:509). There is no layer operand either:
	 * SMP's coordinate count stops at CDIM_UVS and the fourth encoding is
	 * reserved (sgxdefs.h:6332-6337), and this core has three texture
	 * control words, not the four that carry a linear DEPTH elsewhere
	 * (EURASIA_TAG_TEXTURE_STATE_SIZE 3, sgxdefs.h:5047-5053).
	 *
	 * A volume is not a substitute. Its depth is log2 only (SSIZE,
	 * sgxdefs.h:4730-4744) and there is one filter for all three axes -
	 * MINFILTER/MAGFILTER/MIPFILTER, sgxdefs.h:4391-4405 - so a linear
	 * filter blends slices, and the only way to stop that also gives up
	 * bilinear inside the layer.
	 *
	 * The vendor's own answer, in its D3D compiler and never in GL, is to
	 * emulate: the shader computes TEX_BASE = ARRAY_BASE + ARRAY_INDEX *
	 * ELEMENT_SIZE and writes it into the descriptor's address word
	 * before issuing the sample (usc2/icvt_core.c:3826-3844), which
	 * forces the sample dependent (regpack.c:5666-5675), turns on
	 * per-instance mode (icvt_core.c:5771-5777) and cannot be
	 * predicated. That is a compiler feature, not a descriptor one, and
	 * it is out of reach of a driver whose descriptors are built by the
	 * PDS primary program. So this is refused, not approximated. */
	if (target != PIPE_TEXTURE_2D && target != PIPE_TEXTURE_RECT &&
	    target != PIPE_BUFFER && target != PIPE_TEXTURE_CUBE &&
	    target != PIPE_TEXTURE_1D && target != PIPE_TEXTURE_3D)
		return false;
	/* A volume is sampled and nothing else: every 3D encoding is a
	 * twiddled one, which the raster pass cannot write, and the packed
	 * YUV pair has no twiddled form at all. */
	if (target == PIPE_TEXTURE_3D &&
	    ((bind & ~(unsigned)PIPE_BIND_SAMPLER_VIEW) ||
	     f == SGX_FMT_YUY2 || f == SGX_FMT_UYVY))
		return false;
	/* The depth buffer is the frame's own, four bytes a pixel and never
	 * described by a surface descriptor, so it has no code in the format
	 * table - it is answered for here rather than being refused as an
	 * unknown format. */
	/* NOT refused for sampling, though GL says a texture with no alpha
	 * channel samples alpha as one and this part stores such a format in
	 * one that has alpha, so the stored byte comes back instead. Refusing
	 * it here - to make the state tracker pick an alpha format - breaks
	 * the X server outright: glamor samples the BGRX pixmaps it composites
	 * every window from, and they all came out as noise. Forcing the one
	 * in the fragment program instead costs a rebuild whenever a view
	 * changes, which for X is constantly: 2.4 fps and fifty stalls.
	 *
	 * So the contract is knowingly unmet for now, as it was before. It
	 * shows up as ioquake3's intro cinematic blending to nothing (an RGB8
	 * video sampled for its alpha). The fix belongs at upload - filling
	 * the unused byte with 0xff when the caller's format has no alpha -
	 * which costs nothing at draw time; the path Mesa actually uploads
	 * these through has yet to be found (not texture_subdata, not
	 * texture_unmap). */
	if (util_format_is_depth_or_stencil(format))
		return (bind & ~(PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW)) == 0 &&
		       (format == PIPE_FORMAT_Z24X8_UNORM ||
			format == PIPE_FORMAT_Z24_UNORM_S8_UINT ||
			format == PIPE_FORMAT_Z16_UNORM);
	/* Vertex and index data, which nothing here used to answer for: every
	 * bind reaching this point without a sampler or render bit fell out
	 * with need == 0 and a flat false. That is not "the part cannot read
	 * it" but "nobody was asked" - u_vbuf_get_caps() takes a false here
	 * as "translate this array before every draw", and one false is
	 * enough to set fallback_always, so the driver was paying a CPU
	 * rewrite of every vertex array in every frame including the plain
	 * float ones. The formats named are the ones the vertex path decodes:
	 * one to four floats at 32 or 16 bits. SGX_NO_VTX_FORMATS restores
	 * the blanket refusal. */
	if (bind & (PIPE_BIND_VERTEX_BUFFER | PIPE_BIND_INDEX_BUFFER)) {
		if (bind & ~(unsigned)(PIPE_BIND_VERTEX_BUFFER |
				       PIPE_BIND_INDEX_BUFFER))
			return false;
		if (SGX_ENVS("SGX_NO_VTX_FORMATS"))
			return false;
		if (bind & PIPE_BIND_INDEX_BUFFER)
			/* One, two and four bytes, which is what both the
			 * draw module and sgx_hwtcl_index() already read. */
			return format == PIPE_FORMAT_R8_UINT ||
			       format == PIPE_FORMAT_R16_UINT ||
			       format == PIPE_FORMAT_R32_UINT;
		if (sgx_pipe_float_comps_fmt((unsigned)format, NULL))
			return 1;
		/* The draw module fetches these itself. Refusing them made
		 * u_vbuf translate every vertex of every draw on the CPU
		 * instead - unpacking each component to float, and scanning
		 * the index buffer for its range to know what to translate.
		 * ioquake3 keeps its normals and tangents as normalised
		 * shorts, so that was four per cent of the process. The
		 * part's own fetch reads none of them, which is why
		 * sgx_hwtcl_can() asks the narrower question. */
		return format == PIPE_FORMAT_R16_UNORM ||
		       format == PIPE_FORMAT_R16G16_UNORM ||
		       format == PIPE_FORMAT_R16G16B16_UNORM ||
		       format == PIPE_FORMAT_R16G16B16A16_UNORM ||
		       format == PIPE_FORMAT_R16_SNORM ||
		       format == PIPE_FORMAT_R16G16_SNORM ||
		       format == PIPE_FORMAT_R16G16B16_SNORM ||
		       format == PIPE_FORMAT_R16G16B16A16_SNORM ||
		       format == PIPE_FORMAT_R8G8B8A8_UNORM ||
		       format == PIPE_FORMAT_B8G8R8A8_UNORM ||
		       format == PIPE_FORMAT_R8G8B8A8_SNORM ||
		       format == PIPE_FORMAT_R8_UNORM ||
		       format == PIPE_FORMAT_R8G8_UNORM;
	}
	if (f == SGX_FMT_NONE)
		return false;

	if (bind & PIPE_BIND_SAMPLER_VIEW)
		need |= SGX_FMT_BIND_SAMPLER;
	if (bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET |
		    PIPE_BIND_SCANOUT)) {
		/* The frame programs the target's pixel-format field now, so
		 * the depth the caller asks for is the depth that comes out.
		 * The other channel order is still withheld: offering it makes
		 * mesa/st choose it and every red pixel comes out blue, which
		 * is a separate thing from the depth.
		 *
		 */
		if (format != PIPE_FORMAT_B8G8R8A8_UNORM &&
		    format != PIPE_FORMAT_B8G8R8X8_UNORM &&
		    format != PIPE_FORMAT_R16G16B16A16_FLOAT &&
		    format != PIPE_FORMAT_B5G6R5_UNORM &&
		    format != PIPE_FORMAT_B5G5R5A1_UNORM &&
		    format != PIPE_FORMAT_R8_UNORM &&
		    format != PIPE_FORMAT_R8G8_UNORM)
			return false;
		/* Drawn 565 and 5551 lose their red (fbo-clear-formats,
		 * -blending-formats): only a window keeps them, an object
		 * takes 8888 instead */
		if ((format == PIPE_FORMAT_B5G6R5_UNORM ||
		     format == PIPE_FORMAT_B5G5R5A1_UNORM) &&
		    !(bind & (PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT)) &&
		    !SGX_ENVS("SGX_RT16"))
			return false;
		need |= SGX_FMT_BIND_RENDER;
	}
	if (!need)
		return false;
	return sgx_format_supported(f, need) != 0;
}

/* pipe_screen::is_format_supported. Mesa asserts on a texture format it was
 * told is unsupported rather than falling back, so a refusal here is a crash
 * later; SGX_FMT_TRACE names the one that was refused. */
static bool sgx_pipe_is_format_supported(struct pipe_screen *ps,
					 enum pipe_format format,
					 enum pipe_texture_target target,
					 unsigned sample_count,
					 unsigned storage_sample_count,
					 unsigned bind)
{
	bool ok = sgx_pipe_format_answer(ps, format, target, sample_count,
					 storage_sample_count, bind);

	if (!ok && SGX_ENVS("SGX_FMT_TRACE"))
		fprintf(sgx_log(), "sgx: format %s refused for target %d, "
			"%u sample(s), %u storage, bind 0x%x\n",
			util_format_short_name(format), (int)target,
			sample_count, storage_sample_count, bind);
	return ok;
}

static const char *sgx_pipe_get_name(struct pipe_screen *ps)
{
	(void)ps;
	return "SGX535";
}

static const char *sgx_pipe_get_vendor(struct pipe_screen *ps)
{
	(void)ps;
	return "Imagination Technologies";
}

static const char *sgx_pipe_get_device_vendor(struct pipe_screen *ps)
{
	(void)ps;
	return "Intel";
}

/* Map the caps that have a measured answer. Mesa's default for anything not
 * set here is zero, which is the honest answer for a capability this driver
 * does not have. */
/* What the hardware can do, in Gallium's terms.
 *
 * The vertex stage runs in the draw module - the hardware's vertex program is
 * still the frame's pass-through, so a caller's vertex shader is executed on
 * the CPU and what reaches the tiler is already in screen space. That is why
 * the vertex shader caps come from draw_init_shader_caps() rather than from
 * anything measured here: they describe draw's interpreter, which is what will
 * actually run the program.
 *
 * The fragment caps are the hardware's, and every one of them carries where it
 * came from in sgx_screen.c.
 */

static void sgx_pipe_init_shader_caps(struct pipe_screen *ps)
{
	struct pipe_shader_caps *c =
		(struct pipe_shader_caps *)&ps->shader_caps[MESA_SHADER_VERTEX];

	draw_init_shader_caps(c);
	c->supported_irs = (1 << PIPE_SHADER_IR_NIR) | (1 << PIPE_SHADER_IR_TGSI);
	/* mesa/st insists the two stages agree */
	c->integers = sgx_integers();
	c->int16 = false;
	c->fp16 = false;
	c->fp16_derivatives = false;
	c->fp16_const_buffers = false;
	c->glsl_16bit_load_dst = false;
	c->indirect_temp_addr = false;
	/* Vertex texture fetch, which the draw module does on the CPU -
	 * the part has no vertex texture unit. Reported as zero before,
	 * which is what made glmark2's terrain refuse to run at all:
	 * it wants GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS above zero and
	 * says "Unsupported" without it. */
	c->max_texture_samplers = getenv("SGX_NO_VTF") ? 0u :
				     SGX_MAX_VTX_SAMPLERS;
	c->max_sampler_views = c->max_texture_samplers;
	c->max_shader_buffers = 0;
	c->max_shader_images = 0;

	c = (struct pipe_shader_caps *)&ps->shader_caps[MESA_SHADER_FRAGMENT];
	c->supported_irs = (1 << PIPE_SHADER_IR_NIR) | (1 << PIPE_SHADER_IR_TGSI);
	c->integers = sgx_integers();
	c->max_instructions = 512;
	c->max_alu_instructions = 512;
	c->max_tex_instructions = 512;
	c->max_tex_indirections = 8;
	c->max_control_flow_depth = 8;
	c->max_inputs = 8;
	/* Two: the colour, and a dual source blend's second colour. The second
	 * is a temporary the blend reads and never a pixel, but the program
	 * declares it as an output and the count has to say so. */
	c->max_outputs = 2;
	/* What a task can name, less what a blend appended to the program
	 * needs to stage: the constant, a pre-scaled destination and a masked
	 * result, plus the temporary the closing move is redirected into.
	 * Thirty-two was the old five-bit field's limit and outlived it - the
	 * count rides in two DOUTU words now and sgx_fs_fits() has been
	 * letting programs through at ninety-six all along. */
	c->max_temps = sgx_temp_max() - SGX_BLEND_TEMP_HEADROOM;
	/* The fragment stage's constants are not the vertex stage's, and this
	 * used to be given the vertex figure: eighteen dwords, which is 72
	 * components, less than half what GL asks for.
	 *
	 * The bank is the limit, not the compiler's literal pool. A fragment
	 * program's constants are DMAed into the secondary attribute bank, so
	 * a caller allowed 64 vec4 could ask for 256 registers of a bank that
	 * holds 128 - and did: glamor's composite arrives with 46 uniform
	 * quads and overflows in codegen rather than being told a limit.
	 * Thirty-two vec4 is what the bank holds and is twice what GL 2.1 and
	 * GLES2 require. Samplers and literals come out of the same bank, so
	 * a program combining the full allowance with either is still refused
	 * - by sgx_fs_fits(), which says so. */
	c->max_const_buffer0_size = sgx_sa_max() * sizeof(float);
	c->max_const_buffers = 1;
	/* The part's eight, which is what the vendor's own compiler serves.
	 * SGX_SAMPLERS_SERVED reports only what the frame can issue instead -
	 * fewer, while the primary PDS data segment carries three - which is
	 * honest but stops ioquake3's opengl2 renderer dead: lightall_fp.glsl
	 * declares seven samplers, the link fails, and the client exits before
	 * it draws anything. A unit the frame cannot issue reports itself and
	 * samples black, so the shortfall is visible rather than silent. */
	{
		unsigned nu = (unsigned)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_UNITS);

		if (SGX_ENVS("SGX_SAMPLERS_SERVED") && nu > SGX_MAX_TEX_UNITS)
			nu = SGX_MAX_TEX_UNITS;
		if (nu > SGX_MAX_SAMPLERS)
			nu = SGX_MAX_SAMPLERS;
		c->max_texture_samplers = nu;
		c->max_sampler_views = nu;
	}
	/* The parser refuses indirect addressing and the compiler has no form
	 * for it, so claiming it leaves the indirection in the TGSI, the
	 * shader is refused, and every draw using it is silently skipped -
	 * which is why a uniform array renders nothing while the same shader
	 * with named uniforms is correct. Declining it makes the state tracker
	 * lower the indexing into something this driver can compile. */
	c->indirect_const_addr = false;
	c->tgsi_any_inout_decl_range = true;
}

/* The fragment stage takes NIR and hands it to nir_to_tgsi, so the NIR it can
 * accept is whatever that pass can lower; the vertex stage runs in the draw
 * module's interpreter and takes what that can. Both sets are the ones i915
 * uses, which is the driver in the tree that is in the same position: no
 * integers, TGSI underneath, and the vertex stage in software.
 */
static const nir_shader_compiler_options sgx_fs_nir_options = {
   .fdot_replicates = true,
   .float_mul_add32 = nir_float_muladd_support_has_fmad | nir_float_muladd_support_fuse,
   .lower_bitops = true, /* nir_to_tgsi needs it without integers */
   .lower_extract_byte = true,
   .lower_extract_word = true,
   .lower_fdiv = true,
   .lower_fdph = true,
   .lower_flrp32 = true,
   .lower_fmod = true,
   /* SIN and COS go to the backend's series: NIR's parabola was a
    * thousandth off and folded constants with it (glsl-fs-tan-2) */
   .lower_sincos = false,
   .lower_uniforms_to_ubo = true,
   .force_indirect_unrolling = nir_var_all,
   .force_indirect_unrolling_sampler = true,
   .max_unroll_iterations = 32,
   .no_integers = true,
   .has_fused_comp_and_csel = true,
};

static const struct nir_shader_compiler_options sgx_vs_nir_options = {
   .lower_bitops = true, /* nir_to_tgsi needs it without integers */
   .lower_scmp = true,
   .lower_flrp32 = true,
   .lower_flrp64 = true,
   .lower_fsat = true,
   .lower_bitfield_insert = true,
   .lower_bitfield_extract = true,
   .lower_fdph = true,
   .lower_fmod = true,
   .lower_hadd = true,
   .lower_uadd_sat = true,
   .lower_usub_sat = true,
   .lower_iadd_sat = true,
   .lower_pack_snorm_2x16 = true,
   .lower_pack_snorm_4x8 = true,
   .lower_pack_unorm_2x16 = true,
   .lower_pack_unorm_4x8 = true,
   .lower_pack_half_2x16 = true,
   .lower_pack_split = true,
   .lower_unpack_snorm_2x16 = true,
   .lower_unpack_snorm_4x8 = true,
   .lower_unpack_unorm_2x16 = true,
   .lower_unpack_unorm_4x8 = true,
   .lower_unpack_half_2x16 = true,
   .lower_extract_byte = true,
   .lower_extract_word = true,
   .lower_uadd_carry = true,
   .lower_usub_borrow = true,
   .lower_mul_2x32_64 = true,
   .lower_ifind_msb = true,
   .max_unroll_iterations = 32,
   .lower_cs_local_index_to_id = true,
   .lower_uniforms_to_ubo = true,
   .lower_device_index_to_zero = true,
   /* .support_16bit_alu = true, */
   .support_indirect_inputs = (uint8_t)BITFIELD_MASK(MESA_SHADER_STAGES),
   .support_indirect_outputs = (uint8_t)BITFIELD_MASK(MESA_SHADER_STAGES),
   .no_integers = true,
   .has_fused_comp_and_csel = true,
};

/* The same options with integers kept, and what has no instruction lowered */
static void sgx_nir_options_int(nir_shader_compiler_options *o)
{
	o->no_integers = false;
	o->lower_bitops = false;
	o->lower_bitfield_insert = true;
	o->lower_bitfield_extract = true;
	o->lower_bitfield_reverse = true;
	o->lower_bit_count = true;
	o->lower_find_lsb = true;
	o->lower_ifind_msb = true;
	o->lower_ufind_msb = true;
	o->lower_uadd_carry = true;
	o->lower_usub_borrow = true;
	o->lower_mul_high = true;
	o->lower_hadd = true;
	o->lower_uadd_sat = true;
	o->lower_iadd_sat = true;
	o->lower_usub_sat = true;
	o->lower_insert_byte = true;
	o->lower_insert_word = true;
	o->lower_extract_byte = true;
	o->lower_extract_word = true;
}

static void sgx_pipe_init_caps(struct pipe_screen *ps)
{
	/* pipe_screen::caps is const to callers; a driver fills it in at
	 * creation, which is what the cast is for and the only place it is
	 * legitimate. */
	struct pipe_caps *c = (struct pipe_caps *)(uintptr_t)&ps->caps;

	u_init_pipe_screen_caps(ps, 1);

	c->max_render_targets = sgx_screen_cap(SGX_CAP_MAX_RENDER_TARGETS);
	/* One, which is GL_ARB_blend_func_extended (st_extensions.c:1530).
	 * The part has no fixed-function blend unit to lack the feature:
	 * blending is SOP instructions at the end of the fragment program, so
	 * the second colour is a register that program wrote and the blend
	 * reads it as SOP3's src0. That slot also carries the blend constant,
	 * so a state wanting both is refused - sgx_blend_build(). */
	c->max_dual_source_render_targets =
		SGX_ENVS("SGX_NO_DUAL_SRC") ? 0 : 1;
	/* Sampling what an earlier draw wrote, without a copy in between.
	 * sgx_pipe_texture_barrier() ends the frame, which is what makes the
	 * writes visible here; the X server uses it to copy inside one pixmap
	 * without allocating a temporary to bounce through
	 * (glamor_copy_needs_temp). */
	c->texture_barrier = !SGX_ENVS("SGX_NO_TEX_BARRIER");
	/* With the barrier, glamor scrolls inside one pixmap instead of
	 * bouncing every scroll through a temporary: sgx_pipe_order_bounce(). */
	c->tile_raster_order = c->texture_barrier &&
			       !SGX_ENVS("SGX_NO_TILE_ORDER");
	c->npot_textures = sgx_screen_cap(SGX_CAP_NPOT_TEXTURES) != 0;
	/* The texture unit takes normalised coordinates only: Mesa scales a
	 * rectangle's by a size query, which the driver folds to constants. */
	c->texrect = false;
	/* The part counts: eight ISP visibility registers, armed per object
	 * through ISP word B (sgxdefs.h:1435-1438), read back by the kernel
	 * when the render ends. PIPE_QUERY_OCCLUSION_COUNTER is that count and
	 * both predicate forms are it tested against zero; every other query
	 * type is refused by name in sgx_pipe_create_query(). This one cap
	 * governs both GL_SAMPLES_PASSED and GL_ANY_SAMPLES_PASSED
	 * (st_extensions.c:1061 gates ARB_occlusion_query2 on it). */
	c->occlusion_query = sgx_screen_cap(SGX_CAP_OCCLUSION_QUERY) != 0;
	/* The part has DSX and DSY - group 0x04, corroborated by Imagination's
	 * own compiler emitting fdsx for dFdx - and the backend emits them
	 * now, so the extension that lets a GLES2 shader ask for them is
	 * advertised. Desktop GLSL has dFdx in core and reached them either
	 * way. */
	c->fragment_shader_derivatives = true;
	/* Nothing here reads pipe_depth_stencil_alpha_state's alpha fields, so
	 * claiming the test drew the fragments it should have discarded.
	 * Declining it makes the state tracker lower the test into the shader
	 * as a discard, which this driver does implement. */
	c->alpha_test = false;
	/* Without this the state tracker never installs GetGraphicsResetStatus
	 * and sgx_pipe_get_device_reset_status() is never called, so a lost
	 * render stays invisible to the application. */
	c->device_reset_status_query = true;
	/* The view's swizzle is already carried in the fragment program -
	 * sgx_set_unit_swizzle() and sgx_shader_retarget_swz() - because the
	 * one-byte formats need it. A GL_TEXTURE_SWIZZLE_* is composed into
	 * the same view swizzle by mesa/st, so it costs nothing new except a
	 * program variant per distinct swizzle. */
	c->texture_swizzle = true;
	/* Without this Mesa never calls the driver's own reduction and falls
	 * back to rendering into each level, which a twiddled surface cannot
	 * be a render target for. */
	c->generate_mipmap = true;
	c->max_texture_2d_size =
		(unsigned)sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE);
	/* The unit describes a cube face, and every axis of a volume, by log2
	 * of one side, four bits, so each may be 4096 - the same ceiling a 2D
	 * texture has. The levels count is that log2 plus one.
	 *
	 * This and sgx_pipe_is_format_supported() have to agree: a non-zero
	 * count with the format refused has mesa/st advertise GL_TEXTURE_3D
	 * and then assert in st_texture_create() on the refusal it was just
	 * given. Both say yes now. The slice reaches the unit through the USE
	 * rather than the iterator - sgx_shader.c refuses the iterated form
	 * for a volume or cube sample, because the iterator hands this core
	 * two coordinates and a projection and the slice never arrived under
	 * TEXPROJ_T or RHW. */
	c->max_texture_3d_levels =
		util_logbase2(sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE)) + 1;
	c->max_texture_cube_levels =
		util_logbase2(sgx_screen_cap(SGX_CAP_MAX_TEXTURE_SIZE)) + 1;
	/* Zero, and said rather than left to the struct: the descriptor has no
	 * array texture type at all - see sgx_pipe_is_format_supported() -
	 * and this cap is what EXT_texture_array is gated on
	 * (st_extensions.c:1123) as well as GL_MAX_ARRAY_TEXTURE_LAYERS. */
	c->max_texture_array_layers = 0;
	c->vertex_color_unclamped = true;
	c->mixed_colorbuffer_formats = false;

	/* GLSL 1.20 is what a driver without integers can honestly claim, and
	 * it is what ES 2.0 needs. */
	c->glsl_feature_level = sgx_integers() ? 130 : 120;
	c->glsl_feature_level_compatibility = c->glsl_feature_level;

	/* All from the draw module, which is what runs the vertex stage. */
	/* Not while the threaded context is in circuit: a user buffer is a
	 * pointer into the caller's memory, and the caller is free to write
	 * over it as soon as the call returns - which under a deferred driver
	 * thread is long before the draw is executed. Mesa uploads them for
	 * us instead. */
	c->user_vertex_buffers = !SGX_ENVS("SGX_THREAD");
	c->vertex_element_instance_divisor = true;
	c->primitive_restart = true;
	c->primitive_restart_fixed_index = true;
	c->vs_instanceid = true;
	c->vertex_color_clamped = true;
	c->shareable_shaders = false;	/* they hold draw's per-context state */

	/* The samples live in the tile buffer and the pixel back end
	 * downscales them on store, so a multisampled render writes a
	 * single-sampled surface and there is no resolve for the driver to
	 * do. That is exactly what this cap declares, and it is what gives
	 * ES 2 GL_EXT_multisampled_render_to_texture on this part. */
	c->surface_sample_count = true;
	c->mixed_framebuffer_sizes = true;
	c->mixed_color_depth_bits = true;
	c->blend_equation_separate = true;
	c->tgsi_texcoord = true;
	c->max_varyings = 8;
	c->max_vertex_attrib_stride = 2048;
	c->max_viewports = 1;
	c->constant_buffer_offset_alignment = 16;
	/* Constants in a real buffer rather than a pointer into the state
	 * tracker's parameter list. The draw module's JIT bounds-checks every
	 * constant read against the size it was given and returns zero past
	 * it, and on the user-buffer path that size is the parameter list's
	 * own byte count - short of what the shader reads, so a projection
	 * matrix came back as zeros, w as zero, and every vertex through the
	 * module as -nan. llvmpipe, which drives the same JIT, sets this and
	 * asserts a user buffer never reaches it. */
	c->prefer_real_buffer_in_constbuf0 = true;
	c->min_map_buffer_alignment = 64;
	c->fs_coord_origin_upper_left = true;
	c->fs_coord_pixel_center_half_integer = true;
	c->endianness = PIPE_ENDIAN_LITTLE;
	c->uma = true;
	c->vendor_id = 0x8086;
	c->device_id = 0x8108;

	c->min_line_width = 1;
	c->min_line_width_aa = 1;
	c->min_point_size = 1;
	c->min_point_size_aa = 1;
	c->line_width_granularity = 0.1f;
	c->point_size_granularity = 0.1f;
	/* What the hardware rasterises, when it is doing the rasterising: the
	 * ISP's width field is four bits as width - 1, so sixteen pixels, and
	 * a point may be up to EURASIA_MAX_POINT_SIZE. The CPU widening path
	 * has no such limit, but claiming more than the part can draw would
	 * be a promise the native path cannot keep. Antialiased points and
	 * lines are not supported at all - the vendor reports 1.0 for both -
	 * so the _aa caps say so rather than repeating the aliased figure. */
	c->max_line_width = (float)SGX_ISP_PLWIDTH_MAX;
	c->max_line_width_aa = 1.0f;
	c->max_point_size = 511.0f;
	c->max_point_size_aa = 1.0f;
	/* The unit's ratio field reaches 16x, but only claim it where the
	 * driver will actually program it - see sgx_aniso_enabled(). The
	 * ratio alone does not expose the extension: Mesa gates that on the
	 * boolean beside it, so both have to move together. */
	c->anisotropic_filter = sgx_aniso_enabled();
	c->max_texture_anisotropy = sgx_aniso_enabled() ?
				    SGX_MAX_ANISOTROPY : 1.0f;
	/* The two clamp modes Mesa will not reach without being told. Left
	 * unset it refuses GL_MIRROR_CLAMP_TO_EDGE before a sampler state is
	 * ever built, so the translation below would be unreachable. */
	c->texture_mirror_clamp = true;
	c->texture_mirror_clamp_to_edge = true;
	/* Not a claim that the unit has GL_CLAMP's own mode - it has one and
	 * it does not work, see sgx_wrap_of(). Left unset, Mesa emulates
	 * GL_CLAMP by rewriting the fragment shader, and that variant renders
	 * nothing here; claiming the cap keeps the draw on the ordinary clamp,
	 * which is correct wherever no border colour is involved. */
	c->gl_clamp = true;
	/* What the unit's adjust field actually reaches, not a round number:
	 * it is six bits of signed 3.3 fixed point, so +4.0 is the largest
	 * bias it can express (XPSB_LOD_BIAS_MAX). Reporting sixteen promised
	 * a range three quarters of which silently clamped. */
	c->max_texture_lod_bias = XPSB_LOD_BIAS_MAX;
}

static const void *sgx_pipe_resource_cpu(struct pipe_context *pc,
					 struct pipe_resource *pres);
/* Mark a buffer's cached copy out of date; see sgx_pipe_resource_cpu_cached(). */
static void sgx_pipe_shadow_dirty(struct pipe_resource *pres);

/* --- resources ---------------------------------------------------------- */

static unsigned sgx_bind_of_pipe(unsigned bind)
{
	unsigned out = 0;

	if (bind & PIPE_BIND_SAMPLER_VIEW)
		out |= SGX_BIND_SAMPLER_VIEW;
	if (bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET |
		    PIPE_BIND_SCANOUT | PIPE_BIND_SHARED))
		out |= SGX_BIND_RENDER_TARGET;
	if (bind & (PIPE_BIND_SCANOUT | PIPE_BIND_DISPLAY_TARGET |
		    PIPE_BIND_SHARED))
		out |= SGX_BIND_SCANOUT;
	if (bind & PIPE_BIND_VERTEX_BUFFER)
		out |= SGX_BIND_VERTEX_BUFFER;
	if (bind & PIPE_BIND_INDEX_BUFFER)
		out |= SGX_BIND_INDEX_BUFFER;
	return out;
}

static struct pipe_resource *
sgx_pipe_resource_create(struct pipe_screen *ps,
			 const struct pipe_resource *templ)
{
	struct sgx_pipe_screen *s = (struct sgx_pipe_screen *)ps;
	struct sgx_pipe_resource *r = CALLOC_STRUCT(sgx_pipe_resource);
	enum sgx_format fmt;
	uint32_t w, h;
	unsigned bind;

	if (!r)
		return NULL;
	/* An array target has no descriptor on this part and the screen
	 * refuses every format for one. Refused here too rather than falling
	 * through to the 2D path, which would drop array_size and hand the
	 * caller one layer of the texture it asked for. */
	if (templ->target == PIPE_TEXTURE_1D_ARRAY ||
	    templ->target == PIPE_TEXTURE_2D_ARRAY ||
	    templ->target == PIPE_TEXTURE_CUBE_ARRAY) {
		sgx_dbg("resource: an array texture has no descriptor on this "
			"part\n");
		FREE(r);
		return NULL;
	}
	r->b.b = *templ;
	r->b.b.screen = ps;
	r->ws = s->ws;
	pipe_reference_init(&r->b.b.reference, 1);
	/* Buffers only: the threaded context tracks a buffer's valid range and
	 * its reallocations, and a texture carries none of that. No CPU
	 * storage - a buffer here is already a mapping the caller writes
	 * through, so a second copy would only be another thing to keep. */
	if (templ->target == PIPE_BUFFER)
		threaded_resource_init(&r->b.b, false);

	if (templ->target == PIPE_BUFFER) {
		fmt = SGX_FMT_NONE;
		w = templ->width0;
		h = 1;
		bind = sgx_bind_of_pipe(templ->bind);
		/* A buffer is bytes. Sampling one or rendering into one needs
		 * a surface descriptor and this driver builds none for a
		 * buffer, so those binds cannot be served - but they are also
		 * not what the caller is asking for when it wants sixteen
		 * bytes of scratch. Refusing the whole create failed the
		 * allocation instead, which is the X server's "Failed to
		 * allocate 16 bytes PBO due to GL_OUT_OF_MEMORY": glamor asks
		 * for 16x1 with render target and sampler view set. Drop the
		 * binds a buffer cannot have and give it memory. */
		bind &= ~(unsigned)(SGX_BIND_SAMPLER_VIEW |
				    SGX_BIND_RENDER_TARGET);
		/* A bind this driver does not name mapped to no window, the
		 * create failed, and the caller was handed a resource with no
		 * buffer behind it - every map on which failed for its whole
		 * life, silently. A plain CPU-side buffer gets a window. */
		if (!bind)
			bind = SGX_BIND_VERTEX_BUFFER;
	} else if (util_format_is_depth_or_stencil(templ->format)) {
		fmt = SGX_FMT_NONE;
		w = templ->width0;
		h = templ->height0;
		bind = SGX_BIND_DEPTH_STENCIL;
	} else {
		fmt = sgx_format_of(templ->format);
		w = templ->width0;
		h = templ->height0;
		bind = sgx_bind_of_pipe(templ->bind);
		if (fmt == SGX_FMT_NONE || !bind) {
			FREE(r);
			return NULL;
		}
	}
	{
		uint32_t nl = templ->last_level + 1u;
		int tw = 0;

		/* A power-of-two chain is twiddled, which is the only layout the
		 * vendor gives a mipmapped texture on this core - opengles2/
		 * texmgmt.c:1823-1827 selects the USIZE/VSIZE encoding for any
		 * MIPMAP texture, and the level offsets are GetMipMapOffset's.
		 * SGX_TWIDDLE_MIPS=0 keeps the linear chain, on purpose and only
		 * to compare: a ten-level twiddled 512x512 was measured to stall
		 * the render in glmark2's texture-filter=mipmap scene, and the
		 * vendor's layout is byte for byte the one this driver had, so
		 * the stall is not the layout and is still open - see
		 * work/feat-mipmap/README.md. A linear chain is only described
		 * to the unit under SGX_LINEAR_MIPS, sgx_pipe_set_sampler_views(). */
		if (nl > 1 && templ->target != PIPE_BUFFER &&
		    fmt != SGX_FMT_NONE && sgx_resource_can_twiddle(w, h)) {
			const char *e = SGX_ENVS("SGX_TWIDDLE_MIPS");

			tw = !(e && *e && strtoul(e, NULL, 0) == 0);
		}
		/* A single level was never twiddled either, so every sample of
		 * an ordinary texture reads a linear surface - which is the
		 * layout this part is worst at. The chain case stalls for a
		 * reason of its own; one level has no chain to get wrong. */
		if (nl == 1 && templ->target != PIPE_BUFFER &&
		    fmt != SGX_FMT_NONE &&
		    sgx_resource_can_twiddle(w, h) && SGX_ENVS("SGX_TWIDDLE_1")) {
			tw = 1;
			if (SGX_ENVS("SGX_DEBUG"))
				fprintf(sgx_log(), "sgx: twiddling %ux%u level "
					"texture, bind 0x%x\n", w, h,
					templ->bind);
		}
		/* A texture fewer than three texels wide was twiddled here,
		 * against a defect that turned out not to exist: the narrowtex
		 * and luminance cases were uploading packed rows without
		 * setting GL_UNPACK_ALIGNMENT, so GL read the second row four
		 * bytes in and the driver returned exactly what was asked for.
		 * Twiddling made no difference to any of them, measured, and
		 * FIX_HW_BRN_23054 is on revision 112 rather than this part's
		 * 121. */
		if (SGX_ENVS("SGX_NO_TWIDDLE"))
			tw = 0;
		/* A cube is six faces in one object at the stride the texture
		 * unit assumes, so it has an allocator of its own rather than
		 * six resources or a taller chain. */
		if (templ->target == PIPE_TEXTURE_CUBE) {
			if (sgx_resource_create_cube_planes(&r->r, s->ws, fmt,
					w, bind, nl,
					sgx_format_chunks(templ->format)) !=
			    SGX_RESOURCE_OK) {
				FREE(r);
				return NULL;
			}
		} else if (templ->target == PIPE_TEXTURE_3D) {
			/* Every axis a log2: a volume that is not a power of
			 * two in all three has no descriptor, and is refused
			 * here as GL_OUT_OF_MEMORY rather than described at
			 * the next size up, which would scale its
			 * coordinates. */
			enum sgx_resource_status st =
				sgx_resource_create_3d_planes(&r->r, s->ws,
					fmt, w, h, templ->depth0, bind, nl,
					sgx_format_chunks(templ->format));

			if (st != SGX_RESOURCE_OK) {
				sgx_dbg("resource: %ux%ux%u volume refused: "
					"%s\n", w, h, templ->depth0,
					sgx_resource_status_name(st));
				FREE(r);
				return NULL;
			}
		} else if (nl > 1 && (bind & SGX_BIND_DEPTH_STENCIL) &&
			   templ->nr_samples <= 1) {
			/* A depth chain: a padded surface a level, which a
			 * frame renders into at the level's offset */
			enum sgx_resource_status st =
				sgx_resource_create_depth_levels(&r->r, s->ws,
					w, h, bind, nl);

			if (st != SGX_RESOURCE_OK) {
				sgx_dbg("resource: %ux%u depth in %u level(s) "
					"refused: %s\n", w, h, nl,
					sgx_resource_status_name(st));
				FREE(r);
				return NULL;
			}
		} else if (nl > 1 || tw ||
			   sgx_format_chunks(templ->format) > 1 ||
			   sgx_format_block(fmt, NULL, NULL, NULL)) {
			/* A texel in planes, or a block format - which has
			 * only the twiddled form, so it is refused when it
			 * is not a power of two rather than laid out in a
			 * way the unit cannot read. */
			enum sgx_resource_status st =
				sgx_resource_create_planes(&r->r, s->ws, fmt,
					w, h, bind, nl, tw,
					sgx_format_chunks(templ->format));

			if (st != SGX_RESOURCE_OK) {
				sgx_dbg("resource: %ux%u fmt %d in %u "
					"plane(s) refused: %s\n", w, h,
					(int)fmt,
					sgx_format_chunks(templ->format),
					sgx_resource_status_name(st));
				FREE(r);
				return NULL;
			}
		} else {
			/* The sample count too: a multisampled depth surface
			 * holds a value per sample, so one allocated for a
			 * single sample would be written past. Colour does not
			 * grow - the pixel back end downscales it on store -
			 * so this changes nothing for a colour target. */
			enum sgx_resource_status st =
				sgx_resource_create_ms(&r->r, s->ws, fmt, w, h,
						       bind,
						       templ->nr_samples > 1 ?
						       templ->nr_samples : 1u);

			if (st != SGX_RESOURCE_OK) {
				sgx_dbg("resource: %ux%u fmt %d pipe bind "
					"0x%x -> 0x%x refused: %s\n", w, h,
					(int)fmt, templ->bind, bind,
					sgx_resource_status_name(st));
				FREE(r);
				return NULL;
			}
		}
	}
	/* Alpha is not in the caller's format, so it must not come out of the
	 * surface: an RGB texture sampled with a zero alpha byte disappears
	 * wherever it is blended by source alpha, which is how ioquake3 draws
	 * its cinematics - the video played as a black rectangle. */
	r->no_alpha = !util_format_has_alpha(templ->format);
	r->zfmt = util_format_is_depth_or_stencil(templ->format) ?
		  templ->format : PIPE_FORMAT_NONE;
	if (SGX_ENVS("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: resource: pipe format %u (%s), alpha %d, "
			"%ux%u bind 0x%x\n", templ->format,
			util_format_short_name(templ->format),
			!r->no_alpha, templ->width0, templ->height0,
			templ->bind);
	return &r->b.b;
}

/* Exporting a resource is what lets anything outside this driver see it: gbm
 * hands the handle to drmModeAddFB for scanout, and EGL hands the file
 * descriptor to another process. Without it a display server gets a null
 * pointer where the stride should be, which is where glamor used to stop. */
static bool sgx_pipe_resource_get_handle(struct pipe_screen *ps,
					 struct pipe_context *pc,
					 struct pipe_resource *pres,
					 struct winsys_handle *whandle,
					 unsigned usage)
{
	struct sgx_pipe_screen *s = (struct sgx_pipe_screen *)ps;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	int fd;

	(void)pc; (void)usage;
	if (r)
		r->external = 1;
	if (!r || !r->r.bo.handle)
		return false;
	/* The buffer is about to be named outside this driver, where nothing
	 * of ours will flush the job that still owes it pixels. */
	sgx_twod_flush(s->ws);
	/* One plane, one layer. A request for anything else is not something
	 * this driver can answer, and answering it with plane zero would be
	 * worse than refusing. */
	if (whandle->plane || whandle->layer)
		return false;
	/* The buffer is about to be someone else's - a compositor's texture,
	 * a scanout - and what is in it has to be the frame that was drawn,
	 * not the one before. */
	sgx_wait_idle(s->ws);

	whandle->stride = r->r.stride;
	whandle->offset = 0;
	whandle->modifier = DRM_FORMAT_MOD_LINEAR;

	switch (whandle->type) {
	case WINSYS_HANDLE_TYPE_KMS:
	case WINSYS_HANDLE_TYPE_SHARED:
		whandle->handle = r->r.bo.handle;
		return true;
	case WINSYS_HANDLE_TYPE_FD:
		fd = sgx_winsys_fd(s->ws);
		if (fd < 0)
			return false;
		if (drmPrimeHandleToFD(fd, r->r.bo.handle, DRM_CLOEXEC,
				       (int *)&whandle->handle))
			return false;
		return true;
	default:
		return false;
	}
}

/* The other half of resource_get_handle: taking an object somebody else
 * allocated and giving it a pipe_resource. A display server hands its scanout
 * buffer to GL this way - gbm allocates it, EGL imports it, and glamor draws
 * into the result. Without this the import fails, glamor gets no texture for
 * the screen, and nothing it draws ever reaches the display. */
static struct pipe_resource *
sgx_pipe_resource_from_handle(struct pipe_screen *ps,
			      const struct pipe_resource *templ,
			      struct winsys_handle *whandle,
			      unsigned usage)
{
	struct sgx_pipe_screen *s = (struct sgx_pipe_screen *)ps;
	struct sgx_pipe_resource *r;
	enum sgx_format fmt;
	uint32_t gem = 0, want;
	unsigned bpp;
	int fd, own = 0;

	(void)usage;
	if (!templ || !whandle || templ->target == PIPE_BUFFER)
		return NULL;
	fmt = sgx_format_of(templ->format);
	if (fmt == SGX_FMT_NONE)
		return NULL;
	bpp = xpsb_format_bpp((uint32_t)fmt);
	if (!bpp)
		return NULL;
	/* There is no pitch field in the descriptor, so an imported surface
	 * whose rows are not where the hardware will look for them cannot be
	 * accepted - it would be sampled and rendered shifted. */
	want = bpp * ((templ->width0 + 31u) & ~31u);
	if (whandle->stride != want) {
		sgx_dbg("import: stride %u is not the %u this hardware "
			"reads\n", whandle->stride, want);
		return NULL;
	}

	fd = sgx_winsys_fd(s->ws);
	switch (whandle->type) {
	case WINSYS_HANDLE_TYPE_KMS:
	case WINSYS_HANDLE_TYPE_SHARED:
		gem = whandle->handle;
		break;
	case WINSYS_HANDLE_TYPE_FD:
		if (fd < 0 ||
		    drmPrimeFDToHandle(fd, (int)whandle->handle, &gem))
			return NULL;
		own = 1;
		break;
	default:
		return NULL;
	}

	r = CALLOC_STRUCT(sgx_pipe_resource);
	if (!r)
		return NULL;
	r->b.b = *templ;
	r->b.b.screen = ps;
	r->ws = s->ws;
	pipe_reference_init(&r->b.b.reference, 1);
	if (templ->target == PIPE_BUFFER)
		threaded_resource_init(&r->b.b, false);
	r->external = 1;
	r->r.format = fmt;
	r->r.width = templ->width0;
	r->r.height = templ->height0;
	r->r.stride = whandle->stride;
	r->r.bind = sgx_bind_of_pipe(templ->bind) | SGX_BIND_RENDER_TARGET;
	/* The raster pass writes past the last row, as it does for a target
	 * this driver allocated itself. */
	r->r.size = (uint32_t)(((uint64_t)whandle->stride *
				(templ->height0 + 32u) + 0xfffu) & ~0xfffull);
	r->r.bo.handle = gem;
	r->r.bo.size = r->r.size;
	/* A handle that arrived by name rather than by descriptor belongs to
	 * its maker; closing it here would pull it out from under them. */
	r->r.foreign = !own;
	if (sgx_bo_bind(s->ws, &r->r.bo,
			(uint32_t)sgx_resource_window(r->r.bind))) {
		sgx_dbg("import: %ux%u would not bind\n", r->r.width,
			r->r.height);
		FREE(r);
		return NULL;
	}
	r->r.bound = 1;
	sgx_dbg("import: %ux%u stride %u handle %u -> 0x%08x\n", r->r.width,
		r->r.height, r->r.stride, gem, (uint32_t)r->r.bo.gpu_va);
	return &r->b.b;
}

/* Give dst src's storage and take src's away. The threaded context queues
 * buffer invalidations, so it allocates a fresh buffer, replays the writes
 * into it and then asks for the two to be swapped - which is why a mapping
 * taken before the swap must not be written through afterwards.
 *
 * Nothing is rebound. A binding holds the pipe_resource, and that object is
 * unchanged here; only the storage behind it moves, and every path in this
 * driver reads sgx_resource out of the resource at the point it uses it. */
static void sgx_pipe_replace_buffer_storage(struct pipe_context *pc,
					    struct pipe_resource *dst,
					    struct pipe_resource *src,
					    unsigned num_rebinds,
					    uint32_t rebind_mask,
					    uint32_t delete_buffer_id)
{
	struct sgx_pipe_resource *d = (struct sgx_pipe_resource *)dst;
	struct sgx_pipe_resource *o = (struct sgx_pipe_resource *)src;
	struct sgx_resource tmp;

	(void)pc; (void)num_rebinds; (void)rebind_mask; (void)delete_buffer_id;
	if (!d || !o)
		return;
	/* The part may still be reading what dst names. */
	sgx_wait_idle(d->ws);
	tmp = d->r;
	d->r = o->r;
	o->r = tmp;
	d->write_mapped = 0;
	o->write_mapped = 0;
}

static void sgx_pipe_resource_free(struct pipe_screen *ps,
				   struct pipe_resource *pres)
{
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;

	if (pres->target == PIPE_BUFFER)
		threaded_resource_deinit(pres);
	/* Before anything is unbound or freed: the render on the core names
	 * this buffer by address, and taking the address away underneath it
	 * faults rather than skips. Only a buffer the part can still be
	 * reading waits; a reaped zombie never does. */
	if (sgx_bo_needs_wait(r->ws, &r->r.bo))
		sgx_wait_idle(r->ws);
	/* A resource still bound somewhere must be taken out of it first. A
	 * pixmap glamor drops while it is the frame's texture left the unit's
	 * fixed address unmapped, and the frame samples that address whatever
	 * the program does - so every later render faulted there and X could
	 * no longer repaint. Measured after a GL client exits: the screen kept
	 * its last frame and xsetroot changed nothing. */
	{
		struct sgx_pipe_screen *s = (struct sgx_pipe_screen *)ps;
		struct sgx_pipe_context *c;

		for (c = s ? s->ctxs : NULL; c; c = c->next) {
			unsigned u;

			/* Send the frame first if one of its records names
			 * this buffer: the record carries the address, not a
			 * reference, so the buffer cannot go until the frame
			 * that names it has. */
			if (sgx_context_frame_uses(&c->ctx, &r->r.bo)) {
				unsigned nd_destroy = c->ctx.draws;

				sgx_dbg("resource destroy: the frame still "
					"names this texture, sending it\n");
				sgx_perf_note("buffer still named");
				sgx_flush(&c->ctx);
				if (nd_destroy)
					sgx_set_clear_enable(&c->ctx, 0);
			}
			for (u = 0; u < 2; u++)
				if (c->ctx.tex_bo[u] == &r->r.bo)
					sgx_release_texture(&c->ctx, u);
			sgx_frame_drop_tex(&c->ctx, &r->r.bo);
			if (c->ctx.target_bo == &r->r.bo) {
				c->ctx.target_bo = NULL;
				c->ctx.target_prev_va = 0;
				c->ctx.cookie_valid = 0;
			}
			if (c->cur_tex == pres)
				c->cur_tex = NULL;
			if (c->frame_tex == pres)
				c->frame_tex = NULL;
		}
	}
	sgx_resource_destroy(&r->r, r->ws);
	free(r->zstage);
	free(r->zrow);
	free(r->srow);
	FREE(r);
}

/* Whether a destroyed resource must outlive the call: a frame not yet sent
 * names it by address, or the part may still be reading it */
static int sgx_pipe_resource_held(struct sgx_pipe_screen *s,
				  struct sgx_pipe_resource *r)
{
	struct sgx_pipe_context *c;

	for (c = s ? s->ctxs : NULL; c; c = c->next)
		if (sgx_context_frame_uses(&c->ctx, &r->r.bo))
			return 1;
	return sgx_bo_needs_wait(r->ws, &r->r.bo);
}

static void sgx_pipe_reap(struct sgx_pipe_screen *s)
{
	struct sgx_pipe_resource **pp;

	if (!s)
		return;
	for (pp = &s->zombies; *pp;) {
		struct sgx_pipe_resource *r = *pp;

		if (sgx_pipe_resource_held(s, r)) {
			pp = &r->zombie_next;
			continue;
		}
		*pp = r->zombie_next;
		sgx_pipe_resource_free(&s->base, &r->b.b);
	}
}

/* A display server frees a temporary pixmap per operation. Sending the frame
 * that names it and waiting for the part to go idle, for each, cost GTK's
 * menus a scene and a stall per pixmap; the buffer waits here instead.
 * SGX_NO_DEFER_FREE frees at once, as before. */
static void sgx_pipe_resource_destroy(struct pipe_screen *ps,
				      struct pipe_resource *pres)
{
	struct sgx_pipe_screen *s = (struct sgx_pipe_screen *)ps;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;

	if (!r)
		return;
	sgx_pipe_reap(s);
	if (s && !SGX_ENVS("SGX_NO_DEFER_FREE") &&
	    sgx_pipe_resource_held(s, r)) {
		r->zombie_next = s->zombies;
		s->zombies = r;
		return;
	}
	sgx_pipe_resource_free(ps, pres);
}

/* --- fences ------------------------------------------------------------- */

static void sgx_pipe_fence_reference(struct pipe_screen *ps,
				     struct pipe_fence_handle **dst,
				     struct pipe_fence_handle *src)
{
	struct sgx_pipe_fence *d = (struct sgx_pipe_fence *)*dst;
	struct sgx_pipe_fence *n = (struct sgx_pipe_fence *)src;

	(void)ps;
	if (pipe_reference(d ? &d->reference : NULL, n ? &n->reference : NULL))
		FREE(d);
	*dst = src;
}

static bool sgx_pipe_fence_finish(struct pipe_screen *ps,
				  struct pipe_context *pc,
				  struct pipe_fence_handle *fence,
				  uint64_t timeout)
{
	struct sgx_pipe_screen *s = (struct sgx_pipe_screen *)ps;
	struct sgx_pipe_fence *f = (struct sgx_pipe_fence *)fence;

	(void)pc; (void)timeout;
	/* A fence stands for the work submitted up to the moment it was made,
	 * not for everything since. The frontend throttles on the previous
	 * frame's fence to keep one frame in flight; waiting for idle instead
	 * collapsed that to none, so the CPU built each frame only after the
	 * GPU had finished the last. */
	/* The result matters: returning true after a failed wait tells the
	 * frontend the frame arrived, and a locked core then looks like a
	 * healthy one that is merely slow. */
	if (!s)
		return true;
	if (f ? sgx_wait_seq(s->ws, f->seq) : sgx_wait_idle(s->ws))
		return false;
	return true;
}

/* GL asks this after a wait fails, and it is how an application learns its
 * context lost work rather than guessing from a frozen picture. */
/* Once per loss, which is what GL asks for: glGetGraphicsResetStatus reports
 * the reset and then returns NO_ERROR again. Reporting the sticky flag would
 * answer "reset" for the life of the context after one bad frame - and this
 * driver recovers the core, so a stalled frame is not a device that has gone
 * away. A context that has never seen a loss starts level with the winsys. */
static enum pipe_reset_status sgx_pipe_get_device_reset_status(
	struct pipe_context *pc)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned gen;

	if (!c || !c->ctx.ws)
		return PIPE_NO_RESET;
	gen = sgx_winsys_lost_gen(c->ctx.ws);
	if (gen == c->reset_gen)
		return PIPE_NO_RESET;
	c->reset_gen = gen;
	return PIPE_UNKNOWN_CONTEXT_RESET;
}

static int sgx_pipe_get_screen_fd(struct pipe_screen *ps)
{
	return ((struct sgx_pipe_screen *)ps)->fd;
}

struct pipe_screen *sgx_screen_create(int fd);
struct pipe_screen *sgx_screen_create_ws(struct sgx_winsys *ws);
struct pipe_context *sgx_context_create(struct pipe_screen *screen,
					void *priv, unsigned flags);

/* pipe_context::destroy. Mesa calls this unconditionally when a context goes
 * away - it is not optional, and leaving it NULL is a crash on teardown rather
 * than a missing feature. */
static void sgx_pipe_context_destroy(struct pipe_context *pc)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	if (!c)
		return;
	if (c->screen) {
		struct sgx_pipe_context **pp = &c->screen->ctxs;

		while (*pp && *pp != c)
			pp = &(*pp)->next;
		if (*pp)
			*pp = c->next;
	}
	/* Nothing the context owns may go while the core is still reading it,
	 * and everything a frame is built from is the context's. */
	sgx_wait_idle(c->ctx.ws);
	free(c->hwidx);
	free(c->hwmap);
	free(c->hwsrc);
	if (c->base.stream_uploader)
		u_upload_destroy(c->base.stream_uploader);
	if (c->draw)
		draw_destroy(c->draw);
	/* c->vbuf is not released here: draw_set_render() hands it to the draw
	 * module, and draw_destroy() above destroys it. Freeing it again is a
	 * double free that aborts every glmark2-drm run at teardown. */
	if (c->blitter) {
		util_blitter_destroy(c->blitter);
		c->blitter = NULL;
	}
	util_unreference_framebuffer_state(&c->fb);
	free(c->hwrec);
	c->hwrec = NULL;
	c->hwrec_floats = 0;
	c->hwidx = NULL;
	c->hwidx_n = 0;
	c->hwmap = NULL;
	c->hwsrc = NULL;
	c->hwmap_n = 0;
	c->hwsrc_n = 0;
	/* Comfortably more than a draw this driver sees - ioquake3's are a few
	 * hundred corners - and small enough that the block always fits. */
	c->hwidx_max_n = 0;
	free(c->hwel);
	c->hwel = NULL;
	c->hwel_n = 0;
	free(c->swz);
	c->swz = NULL;
	c->nswz = 0;
	sgx_dbg("context destroy\n");
	/* releases the objects the context owns */
	sgx_context_fini(&c->ctx);
	free(c);
}

/* pipe_screen::destroy, likewise. The screen owns the winsys it created from
 * the file descriptor, so it closes it. */
static void sgx_pipe_screen_destroy(struct pipe_screen *ps)
{
	struct sgx_pipe_screen *s = (struct sgx_pipe_screen *)ps;

	if (!s)
		return;
	while (s->zombies) {
		struct sgx_pipe_resource *r = s->zombies;

		s->zombies = r->zombie_next;
		sgx_wait_idle(s->ws);
		sgx_pipe_resource_free(ps, &r->b.b);
	}
	slab_destroy_parent(&s->transfer_pool);
	if (s->ws)
		sgx_winsys_destroy(s->ws);
	free(s);
}

/* Acquiring the device and building the screen are separate, because they fail
 * for different reasons and because a test needs the second without the first.
 * sgx_winsys_create_drm() checks the device really is one of ours - it reads
 * the address windows back through GET_PARAM - so an fd for something else
 * fails here rather than at the first submit. */
struct pipe_screen *sgx_screen_create(int fd)
{
	struct sgx_winsys *ws = NULL;
	struct pipe_screen *ps;

	if (fd >= 0) {
		ws = sgx_winsys_create_drm(fd);
		if (!ws) {
			sgx_dbg("screen: no winsys for fd %d\n", fd);
			return NULL;
		}
	}
	ps = sgx_screen_create_ws(ws);
	/* What binary this is. Four fixes were once measured as having no
	 * effect at all, and the logs of the two runs turned out identical
	 * but for heap addresses - the driver under test had not been
	 * replaced. A log that names its own build cannot hide that, and
	 * the target carries more than one copy of this library
	 * (/root/sgxmesa/lib against /usr/lib). */
	sgx_dbg("screen: fd %d -> %s (build " __DATE__ " " __TIME__ ")\n",
		fd, ps ? "created" : "NULL");
	return ps;
}

struct pipe_screen *sgx_screen_create_ws(struct sgx_winsys *ws)
{
	struct sgx_pipe_screen *s = calloc(1, sizeof(*s));

	if (!s)
		return NULL;
	s->fd = ws ? sgx_winsys_fd(ws) : -1;
	s->ws = ws;
	slab_create_parent(&s->transfer_pool, sizeof(struct sgx_transfer), 16);
	s->base.destroy = sgx_pipe_screen_destroy;
	s->base.get_name = sgx_pipe_get_name;
	s->base.get_vendor = sgx_pipe_get_vendor;
	s->base.get_device_vendor = sgx_pipe_get_device_vendor;
	s->base.is_format_supported = sgx_pipe_is_format_supported;
	s->base.context_create = sgx_context_create;
	s->base.resource_create = sgx_pipe_resource_create;
	s->base.resource_get_handle = sgx_pipe_resource_get_handle;
	s->base.resource_from_handle = sgx_pipe_resource_from_handle;
	s->base.resource_destroy = sgx_pipe_resource_destroy;
	s->base.fence_reference = sgx_pipe_fence_reference;
	s->base.fence_finish = sgx_pipe_fence_finish;
	s->base.get_screen_fd = sgx_pipe_get_screen_fd;
	s->base.nir_options[MESA_SHADER_VERTEX] = &sgx_vs_nir_options;
	s->base.nir_options[MESA_SHADER_FRAGMENT] = &sgx_fs_nir_options;
	if (sgx_integers()) {
		static nir_shader_compiler_options vs_int, fs_int;

		vs_int = sgx_vs_nir_options;
		fs_int = sgx_fs_nir_options;
		sgx_nir_options_int(&vs_int);
		sgx_nir_options_int(&fs_int);
		s->base.nir_options[MESA_SHADER_VERTEX] = &vs_int;
		s->base.nir_options[MESA_SHADER_FRAGMENT] = &fs_int;
	}
	sgx_pipe_init_caps(&s->base);
	sgx_pipe_init_shader_caps(&s->base);
	return &s->base;
}

/* --- pipe_context ------------------------------------------------------
 *
 * State objects are created, bound and deleted separately in Gallium, and the
 * translation belongs at *create* rather than at bind: Gallium creates a state
 * object once and binds it many times, so converting on every bind would
 * repeat work the API is shaped to avoid.
 */

static void *sgx_pipe_create_dsa(struct pipe_context *pc,
				 const struct pipe_depth_stencil_alpha_state *in)
{
	struct sgx_dsa_state *d = calloc(1, sizeof(*d));
	unsigned i;

	(void)pc;
	if (!d)
		return NULL;
	/* A knob to take the depth test out of the picture while a rendering
	 * defect is being narrowed down; not a supported mode. */
	d->depth_enabled = SGX_ENVS("SGX_NO_DEPTH") ? 0 : in->depth_enabled;
	d->depth_writemask = in->depth_writemask;
	d->depth_func = sgx_func_of(in->depth_func);
	for (i = 0; i < 2; i++) {
		d->stencil[i].enabled = in->stencil[i].enabled;
		d->stencil[i].func = sgx_func_of(in->stencil[i].func);
		d->stencil[i].fail_op = sgx_stencil_op_of(in->stencil[i].fail_op);
		d->stencil[i].zfail_op = sgx_stencil_op_of(in->stencil[i].zfail_op);
		d->stencil[i].zpass_op = sgx_stencil_op_of(in->stencil[i].zpass_op);
		d->stencil[i].valuemask = in->stencil[i].valuemask;
		d->stencil[i].writemask = in->stencil[i].writemask;
	}
	return d;
}

/* The bound state with the reference values folded in. Gallium sets the
 * references through set_stencil_ref rather than in the state object, and
 * the ISP takes them from word A bits [7:0] - so a state bound with the
 * object's own zero compared every fragment against a reference of 0. */
static void sgx_pipe_apply_dsa(struct sgx_pipe_context *c)
{
	struct sgx_dsa_state d;

	if (!c->cur_dsa)
		return;
	d = *(const struct sgx_dsa_state *)c->cur_dsa;
	d.stencil_ref = c->stencil_ref.ref_value[0];
	d.stencil_ref_back = c->stencil_ref.ref_value[1];
	sgx_bind_dsa(&c->ctx, &d);
}

static void sgx_pipe_bind_dsa(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	c->cur_dsa = state;
	sgx_pipe_apply_dsa(c);
}

static void sgx_pipe_delete_state(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned i;

	/* Forget it first. These are tracked only so the blitter can put the
	 * caller's state back, and the blitter binds what it is handed: an
	 * entry left pointing at a deleted object is bound after it has been
	 * freed, which aborted the server inside malloc rather than anywhere
	 * near here. */
	if (c) {
		if (c->cur_dsa == state)
			c->cur_dsa = NULL;
		if (c->cur_rast == state)
			c->cur_rast = NULL;
		if (c->cur_blend == state)
			c->cur_blend = NULL;
		for (i = 0; i < SGX_MAX_TEX_UNITS; i++) {
			if (c->cur_samplers[i] == state)
				c->cur_samplers[i] = NULL;
			if (c->frame_samplers[i] == state)
				c->frame_samplers[i] = NULL;
		}
		for (i = 0; i < SGX_MAX_VTX_SAMPLERS; i++)
			if (c->vtx_samplers[i] == state) {
				c->vtx_samplers[i] = NULL;
				c->vtx_pipe_samplers[i] = NULL;
			}
	}
	free(state);
}

/* Fragment shaders need more than a free(): the context, the frame and every
 * draw record that has been opened this frame hold raw pointers to the object,
 * and the upload path reads ->compiled, ->ninsns and ->code[] out of whatever
 * they point at. Freeing one while a record still names it uploads freed
 * memory to the USSE, and a program without .end runs on. The record pointers
 * are compared as addresses too, so a re-used allocation would compare equal
 * and suppress the split that gives a record its own state. */
static void sgx_pipe_delete_fs(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	if (!state)
		return;
	if (c->cur_fs == state)
		c->cur_fs = NULL;
	if (c->frame_fs == state)
		c->frame_fs = NULL;
	sgx_fs_drop_cspec(&c->ctx, state);
	sgx_fs_drop_nokill(&c->ctx, state);
	sgx_fs_drop_white(&c->ctx, state);
	sgx_fs_drop_f16(&c->ctx, state);
	sgx_forget_fs(&c->ctx, state);
	sgx_shader_fini((struct sgx_shader *)state);
	/* Kept past the compiled form so the program could be built again;
	 * sgx_shader_fini() carries it, so it is released here. */
	free(((struct sgx_shader *)state)->src_insns);
	free(((struct sgx_shader *)state)->src_io);
	free(((struct sgx_shader *)state)->swz_key);
	free(((struct sgx_shader *)state)->cls_key);
	free(((struct sgx_shader *)state)->border_key);
	free(((struct sgx_shader *)state)->txq_key);
	free(((struct sgx_shader *)state)->cmp_key);
	ralloc_free(((struct sgx_shader *)state)->src_nir);
	free(state);
}

static void *sgx_pipe_create_rast(struct pipe_context *pc,
				  const struct pipe_rasterizer_state *in)
{
	struct sgx_pipe_rast *r = calloc(1, sizeof(*r));

	(void)pc;
	if (!r)
		return NULL;
	/* Gallium's copy is kept as well as the translation: the draw module
	 * is handed the state it was given, not the hardware's view of it. */
	r->pipe = *in;
	/* Except this: the wide-point stage reads the fragment shader out of
	 * the draw module to find a sprite coordinate, and this driver never
	 * registers one, so it asserted. Sprites are handled where points are
	 * widened, in sgx_vbuf_widen_points(): the vbuf is told which
	 * coordinates to write and the draw module is shown none, so its own
	 * stage - which would take every point away from the vbuf - stays
	 * out of the pipeline (draw_pipe_validate.c: sprite_coord_enable and
	 * point_quad_rasterization both put it in). */
	r->sprite_enable = in->sprite_coord_enable;
	r->sprite_upper_left =
		in->sprite_coord_mode == PIPE_SPRITE_COORD_UPPER_LEFT;
	r->pipe.point_quad_rasterization = 0;
	r->pipe.sprite_coord_enable = 0;
	/* And this: a per-vertex size puts the draw module's wide-point stage
	 * in the pipeline whatever the threshold says, and that stage sizes
	 * its quad against the viewport - which this driver's epilogue has
	 * already applied, so a one-pixel point came out twenty-three wide.
	 * Points are widened in sgx_vbuf_widen_points() instead, at the size
	 * below, in the window coordinates the vertex is already in. */
	/* The draw module is the only thing that computes gl_PointSize, and
	 * with this clear that output is never written - so clearing it threw
	 * every per-vertex point size away and drew them all at the
	 * rasterizer's constant. It was cleared because the module's own
	 * wide-point stage sizes against a viewport the vertex epilogue has
	 * already applied; that stage does not run here, and the size is read
	 * out of the record by sgx_vbuf_widen_points() instead.
	 * SGX_NO_PT_PER_VERTEX goes back to the constant. */
	r->pipe.point_size_per_vertex = SGX_ENVS("SGX_NO_PT_PER_VERTEX") ? 0 :
					in->point_size_per_vertex;
	/* Gallium's cull_face is a bitmask of faces; the hardware has one
	 * three-valued field, so culling both is not expressible and is
	 * reported as culling the back rather than silently culling one. */
	r->hw.cull_face = (in->cull_face == PIPE_FACE_FRONT) ? 1u :
			  (in->cull_face == PIPE_FACE_NONE) ? 0u : 2u;
	r->hw.front_ccw = in->front_ccw;
	r->hw.flatshade = in->flatshade;
	r->hw.flatshade_first = in->flatshade_first;
	/* The ISP's depth bias, applied only under the part's transform: on
	 * the draw module's path the module adds it to the vertices itself. */
	r->hw.offset_tri = in->offset_tri;
	r->hw.offset_units = in->offset_units;
	r->hw.offset_scale = in->offset_scale;
	r->scissor = in->scissor;
	/* The flip predicate, which decides which device-space winding the
	 * part throws away. gl-re/state-model.md:852 ties it to whether the
	 * viewport transform flips y, and this frame's always does - but with
	 * it clear, culling removed every triangle rather than half of them,
	 * so the sense is being established on hardware rather than assumed. */
	r->hw.target_y_flipped = SGX_ENVS("SGX_YFLIP") ? 1 : 0;
	/* Set when the draw actually runs on the part; the rasterizer state is
	 * bound before that is known, so the context corrects it per draw. */
	r->hw.hw_transform = 0;
	return r;
}

/* The corner a flat-shaded colour comes from, for the iterator that carries
 * it. The MTE's shade model is not enough on its own: the vendor writes the
 * iterator's own DOUTI FLATSHADE field from the same model, on whichever
 * issue delivers a colour, and gouraud there is a written value rather than
 * the reset one (opengles1/usegles.c:2240-2252). That holds for the base
 * colour on USEISSUE_V0 as much as for a colour routed through a coordinate
 * set under FIX_HW_BRN_25211 - the vendor's test is on whether the issue
 * samples, not on which slot the colour arrived in - so both shapes settle
 * here. The decomposition already puts GL's provoking vertex at the corner
 * sgx_raster_word() names, so every unit names the same one. */
/* Whether input i takes the provoking vertex's value: a flat qualifier, or a
 * colour under the flat shade model. A generic varying never does. */
static int sgx_fs_in_flat(const struct sgx_pipe_context *c,
			  const struct sgx_shader *sh, int i)
{
	if (i < 0 || (unsigned)i >= sh->nin)
		return 0;
	if (sh->in_interp[i] == TGSI_PARSE_INTERP_CONSTANT)
		return 1;
	return c->ctx.rast.flatshade &&
	       (sh->in_interp[i] == TGSI_PARSE_INTERP_COLOR ||
		(!sh->in_interp[i] && sh->in_sem[i] == SGX_SEM_COLOR));
}

static void sgx_fs_settle_flat(struct sgx_pipe_context *c,
			       struct sgx_shader *sh)
{
	unsigned s, packed_flat = 0;

	if (!sh)
		return;
	sh->attribs.flat_sets = 0;
	for (s = 0; s < sh->attribs.nset && s < XPSB_NSET_MAX; s++)
		if (sgx_fs_in_flat(c, sh, sh->set_varying[s]))
			sh->attribs.flat_sets |= 1u << s;
	if (sh->attribs.colour)
		packed_flat = (unsigned)sgx_fs_in_flat(c, sh, sh->packed_in);
	sh->attribs.colour_smooth = sh->attribs.colour && !packed_flat;
	sh->attribs.flatshade = sh->attribs.flat_sets || packed_flat ||
				(c->ctx.rast.flatshade &&
				 sh->attribs.colour_set) ?
		(c->ctx.rast.flatshade_first ? 1u : 3u) : 0u;
}

static void sgx_pipe_settle_flatshade(struct sgx_pipe_context *c)
{
	sgx_fs_settle_flat(c, (struct sgx_shader *)c->cur_fs);
}

static void sgx_pipe_bind_rast(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_rast *r = state;

	c->cur_rast = state;

	/* Before the driver's own, as the draw module's note asks: it binds
	 * its own rasterizer state and would undo this. */
	c->ctx.line_width = r ? r->pipe.line_width : 1.0f;
	c->ctx.point_size = r ? r->pipe.point_size : 1.0f;
	sgx_vbuf_set_sprite(c->vbuf, r ? r->sprite_enable : 0u,
			    r ? r->sprite_upper_left : 1);
	sgx_vbuf_set_psize_per_vertex(c->vbuf,
				      r ? r->pipe.point_size_per_vertex : 1);
	draw_set_rasterizer_state(c->draw, r ? &r->pipe : NULL, state);
	/* Both, or neither. Mesa unbinds by binding NULL - cso_unbind_context()
	 * does it for every state object when a context is destroyed - so the
	 * scissor line running unconditionally dereferenced NULL and took
	 * glmark2 down on teardown. */
	if (r) {
		sgx_bind_rasterizer(&c->ctx, &r->hw);
		c->ctx.scissor_enable = r->scissor;
	} else {
		c->ctx.scissor_enable = 0;
	}
	/* The shade model reaches the iterator as well as the MTE once a
	 * colour rides in a coordinate set, so this bind has to reach the
	 * fragment program's attributes. */
	sgx_pipe_settle_flatshade(c);
}

static void sgx_pipe_set_framebuffer(struct pipe_context *pc,
				     const struct pipe_framebuffer_state *fb)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_framebuffer f;
	unsigned cb;

	/* Anything about to be rendered into cannot keep a staging copy taken
	 * before the render: the part writes the surface and the copy would
	 * still hold what was there. */
	for (cb = 0; fb && cb < fb->nr_cbufs; cb++)
		if (fb->cbufs[cb].texture)
			((struct sgx_pipe_resource *)
			 fb->cbufs[cb].texture)->r.stage_valid = 0;
	if (fb && fb->zsbuf.texture)
		((struct sgx_pipe_resource *)fb->zsbuf.texture)->r.stage_valid = 0;

	/* A frame renders into one target. Draws already accumulated belong to
	 * the old one, so they have to go before the new one takes its place -
	 * otherwise they land in whatever is bound when the frame is finally
	 * submitted. A display server hits this the moment it fills a pixmap
	 * and copies it to a window. */
	if (c->ctx.draws || sgx_clear_pending(&c->ctx)) {
		unsigned n = c->ctx.draws;
		sgx_perf_note("render target");
		int ret = sgx_flush(&c->ctx);

		sgx_dbg("framebuffer: flushed %u draw(s) for the old target: "
			"%d\n", n, ret);
		/* This flush is the context's, not the pipe's, so the dump in
		 * sgx_pipe_flush() never sees these frames - which is every
		 * frame a display server renders into a pixmap. */
		{
			const char *path = SGX_ENVS("SGX_DUMP_RT");
			const char *wo = SGX_ENVS("SGX_DUMP_RT_W");

			if (path && wo && *wo && !ret &&
			    c->ctx.fb.width &&
			    c->ctx.fb.width <= (unsigned)atoi(wo)) {
				static unsigned seq;
				char nm[256];

				snprintf(nm, sizeof nm, "%s-sw%u.ppm", path,
					 seq++);
				sgx_dump_target(&c->ctx, nm);
			}
			if (path && wo)
				sgx_dbg("framebuffer: at switch the target is "
					"%ux%u\n", c->ctx.fb.width,
					c->ctx.fb.height);
		}
	}
	memset(&f, 0, sizeof(f));
	f.cbuf_format = SGX_CBUF_FMT_NONE;
	f.width = fb->width;
	f.height = fb->height;
	f.has_zsbuf = fb->zsbuf.texture != NULL;
	if (fb->nr_cbufs) {
		f.cbuf_format =
			(uint32_t)sgx_format_of(fb->cbufs[0].format);
		f.cbuf_no_alpha = !util_format_has_alpha(fb->cbufs[0].format);
		/* the one byte an 8-bit target keeps: red, but alpha for A8 */
		f.byte_sel = fb->cbufs[0].format != PIPE_FORMAT_A8_UNORM;
		/* Two F16 planes: each pass writes its plane's pair raw */
		if (fb->cbufs[0].format == PIPE_FORMAT_R16G16B16A16_FLOAT &&
		    fb->cbufs[0].texture) {
			const struct sgx_pipe_resource *pr =
				(const struct sgx_pipe_resource *)
				fb->cbufs[0].texture;

			f.cbuf_format = XPSB_FMT_8888;
			f.planes = pr->r.nchunks;
			f.plane_size = pr->r.chunk_size;
		}
		/* a level or face other than the first, rendered in place */
		if (fb->cbufs[0].texture) {
			const struct sgx_pipe_resource *pr =
				(const struct sgx_pipe_resource *)
				fb->cbufs[0].texture;
			unsigned l = fb->cbufs[0].level;

			if (pr->r.nlevels > 1 && l < pr->r.nlevels)
				f.target_off = pr->r.level[l].offset -
					       pr->r.level[0].offset;
			if (pr->r.nfaces)
				f.target_off += fb->cbufs[0].first_layer *
						pr->r.face_stride;
		}
	}
	/* The sample count the frame is built at. util_framebuffer_get_num_
	 * samples() is the same rule mesa/st uses to decide whether the sample
	 * mask is live: a pipe_surface's own nr_samples when it has one - the
	 * EXT_multisampled_render_to_texture case, a multisampled render into
	 * single-sampled memory, which is what this part actually does - and
	 * the resource's otherwise.
	 *
	 * A count the part cannot reach is not silently rounded: it is left
	 * at one and said, because a frame drawn at a sample count the scene
	 * was not built for is a picture with no explanation. */
	f.samples = util_framebuffer_get_num_samples(fb);
	if (!xpsb_msaa_axis(f.samples)) {
		fprintf(sgx_log(), "sgx: %u samples a pixel is not a mode this "
			"part has (one or 2x2); the framebuffer is built "
			"single sampled\n", f.samples);
		f.samples = 1;
	}
	c->fb_samples = f.samples;

	util_copy_framebuffer_state(&c->fb, fb);
	/* The draw module's polygon offset stage scales glPolygonOffset's
	 * units by the depth format's minimum resolvable difference, which
	 * it takes from here - and starts at zero, so without this every
	 * offset it applied was nothing. */
	if (fb->zsbuf.texture)
		draw_set_zs_format(c->draw, fb->zsbuf.format);
	/* The hardware renders into the caller's colour buffer, so the object
	 * behind it takes the target's address before the frame around it is
	 * built. */
	if (fb->nr_cbufs && fb->cbufs[0].texture) {
		struct sgx_pipe_resource *r =
			(struct sgx_pipe_resource *)fb->cbufs[0].texture;
		int ret;

		/* Settled here rather than at creation: Mesa gives every
		 * colour-renderable texture the render-target bind whether or
		 * not the caller ever attaches it, so a mipmapped texture and
		 * an FBO attachment are indistinguishable until this. The
		 * raster pass writes a linear surface, so one that is really
		 * attached cannot stay twiddled. */
		if (r->r.twiddled) {
			enum sgx_resource_status rs =
				sgx_resource_make_linear(&r->r, c->ctx.ws);

			sgx_dbg("framebuffer: %ux%u relaid out linearly to be "
				"rendered into: %s\n", r->r.width, r->r.height,
				sgx_resource_status_name(rs));
			r->r.stage_valid = 0;
		}
		ret = sgx_use_target(&c->ctx, &r->r.bo);

		if (ret) {
			sgx_dbg("framebuffer: the colour buffer would not take "
				"the target address: %d\n", ret);
			return;
		}
	} else {
		/* No colour attachment: the caller's last colour buffer must
		 * not stay the target. The part writes colour whatever the
		 * framebuffer declares, and a depth-only pass is routinely
		 * larger than the window that preceded it - glmark2's shadow
		 * map is 2048x1151 over a 1280x720 window - so the pixel back
		 * end wrote past the end of it and faulted. Released here, the
		 * frame is given one of the context's own at the size it
		 * renders. */
		/* Only for a framebuffer that will be set up. Gallium also
		 * unbinds by setting a 0x0 one, and sgx_set_framebuffer()
		 * refuses that before it reallocates - so releasing there left
		 * the target address mapped by nothing and the next render
		 * faulted at 0x80000000. */
		if (fb->width && fb->height)
			sgx_release_target(&c->ctx);
	}
	/* And the depth attachment, for the same reason: rendering into a
	 * depth texture is what a shadow map is, and the frame writes the
	 * object whose address sits in the depth slot. The size the raster
	 * pass writes is the padded one - the stride rounded to 32 and 32
	 * rows past the height, four bytes a pixel - which is what
	 * sgx_resource_create() gives a depth resource, so a matching
	 * attachment fits exactly. One that does not is left alone and the
	 * frame keeps its own buffer; the caller then samples an unwritten
	 * texture, so it is said rather than left to the picture. */
	if (fb->zsbuf.texture) {
		struct sgx_pipe_resource *z =
			(struct sgx_pipe_resource *)fb->zsbuf.texture;
		/* At the sample resolution: depth is held per sample and the
		 * frame stores it that way, so an attachment sized for one
		 * sample does not hold a 2x2 frame's. */
		uint64_t need = sgx_resource_depth_bytes(fb->width, fb->height,
							 f.samples);
		int ret = z->r.bo.handle ?
			  sgx_use_depth(&c->ctx, &z->r.bo, need) : -EINVAL;
		unsigned zl = fb->zsbuf.level;

		/* The frame stores the level it renders, at its offset */
		if (!ret && c->ctx.depth_bo == &z->r.bo)
			c->ctx.bo[SGX_CTX_BO_DEPTH].gpu_va = z->r.bo.gpu_va +
				(z->r.nlevels > 1 && zl < z->r.nlevels ?
				 z->r.level[zl].offset : 0u);

		if (ret) {
			fprintf(sgx_log(), "sgx: the depth attachment (%ux%u, "
				"%llu byte(s), needs %llu) will not hold the "
				"frame's depth: %d - it is rendered into the "
				"context's own buffer and reads unwritten\n",
				z->r.width, z->r.height,
				(unsigned long long)z->r.bo.size,
				(unsigned long long)need, ret);
			sgx_release_depth(&c->ctx);
		}
	} else {
		sgx_release_depth(&c->ctx);
	}
	{
		int ret = sgx_set_framebuffer(&c->ctx, &f);

		sgx_dbg("framebuffer: target bo %u gpu_va 0x%llx\n",
			c->ctx.bo[SGX_CTX_BO_TARGET].handle,
			(unsigned long long)
			c->ctx.bo[SGX_CTX_BO_TARGET].gpu_va);
		sgx_dbg("framebuffer: %ux%u, %u colour buffer(s), depth %d: %d\n",
			f.width, f.height, fb->nr_cbufs, f.has_zsbuf, ret);
		if (fb->nr_cbufs && fb->cbufs[0].texture)
			sgx_dbg("  target format %u, hw code %d\n",
				(unsigned)fb->cbufs[0].format,
				(int)sgx_format_of(fb->cbufs[0].format));
	}
}

/* State the driver cannot honour.
 *
 * Unconditional: the consequence is a wrong picture, and behind SGX_DEBUG that
 * was invisible - a caller saw unblended or unmasked output with nothing to
 * say why. Reported once per site, keyed on the literal, because these sit on
 * the state-change path and would otherwise repeat per draw. */
static void sgx_unsupported(const char *what)
{
	static const char *said[16];
	static unsigned n;
	unsigned i;

	for (i = 0; i < n; i++)
		if (said[i] == what)
			return;
	if (n < sizeof said / sizeof said[0])
		said[n++] = what;
	fprintf(sgx_log(), "sgx: %s - what is drawn will not match what was "
		"asked for\n", what);
}

/* pipe_context::clear. The frame clears as it begins - the clearing draws are
 * part of it - so this is the colour they write rather than a separate pass.
 * Depth and stencil are cleared by the same frame whenever depth is on, which
 * is why only the colour is taken here. */
static void sgx_blitter_save(struct sgx_pipe_context *c);
static void sgx_pipe_settle_hwtcl(struct sgx_pipe_context *c);
static void sgx_pipe_submit_pending_why(struct sgx_pipe_context *c,
					const char *why);

/* The part is about to write the bound targets. Their staging copies are
 * stale from here, and not only from the bind: a target kept bound across
 * frames and read back between them - ioquake3's HDR scene, copied to the
 * window every frame - otherwise hands back the first frame read for ever. */
static void sgx_pipe_fb_written(struct sgx_pipe_context *c)
{
	unsigned cb;

	for (cb = 0; cb < c->fb.nr_cbufs; cb++)
		if (c->fb.cbufs[cb].texture)
			((struct sgx_pipe_resource *)
			 c->fb.cbufs[cb].texture)->r.stage_valid = 0;
	if (c->fb.zsbuf.texture)
		((struct sgx_pipe_resource *)
		 c->fb.zsbuf.texture)->r.stage_valid = 0;
}

static void sgx_pipe_clear(struct pipe_context *pc, unsigned buffers,
			   uint32_t color_mask, uint8_t stencil_mask,
			   const struct pipe_scissor_state *scissor,
			   const union pipe_color_union *color,
			   double depth, unsigned stencil)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	uint32_t packed;

	(void)scissor;
	sgx_pipe_fb_written(c);
	/* color_mask is a per-channel write mask, so all four channels is 0xf;
	 * stencil_mask is the bits of the stencil buffer to clear. Neither is
	 * honoured here - the frame clears as it begins, with one colour and
	 * no mask - so say so where the caller asked for either. */
	if ((buffers & PIPE_CLEAR_COLOR) && (color_mask & 0xfu) != 0xfu)
		sgx_unsupported("a colour clear with a write mask clears "
				"every channel");
	sgx_dbg("clear: buffers 0x%x, colour %s, depth %g, stencil %u\n",
		buffers, color ? "given" : "none", depth, stencil);
	/* After draws the frame's own clear would land beneath them, as it
	 * starts the frame: they go out first, and the clear opens the next.
	 * A clearing object instead runs through the depth range and fails
	 * on a multisampled surface. A stencil-only clear keeps its own. */
	if (c->ctx.draws && (buffers & (PIPE_CLEAR_COLOR | PIPE_CLEAR_DEPTH)) &&
	    !SGX_ENVS("SGX_NO_CLEAR_SPLIT"))
		sgx_pipe_submit_pending_why(c, "a clear after draws");
	/* Depth is its own request: the two used to share one flag, so a
	 * glClear(GL_DEPTH_BUFFER_BIT) with no colour returned here and the
	 * depth buffer kept the previous frame's values. */
	if (buffers & PIPE_CLEAR_DEPTH) {
		sgx_set_clear_depth(&c->ctx, (float)depth);
		sgx_set_zclear_enable(&c->ctx, 1);
	}
	/* The stencil shares the depth surface and is cleared with it: a
	 * frame that does not load its depth starts every tile from the
	 * background object, whose stencil this sets. Clearing the stencil
	 * while keeping the depth is a clearing object, as the vendor draws
	 * it (opengles1/clear.c:884-895): a full-target quad that writes no
	 * colour and no depth, with SREF and a word C of ALWAYS/REPLACE.
	 * The blitter's stencil-only clear binds exactly that state - a
	 * zero colour mask, which is TAGWRITEDIS here, and a keep-depth,
	 * write-stencil DSA - so the clear is a draw through the ordinary
	 * path. When a clear is already pending and nothing has been drawn
	 * since, the background object does it and only the value is set. */
	if (buffers & PIPE_CLEAR_STENCIL) {
		if ((stencil_mask & 0xffu) != 0xffu)
			sgx_unsupported("a stencil clear with a write mask "
					"clears every bit");
		if ((buffers & PIPE_CLEAR_DEPTH) ||
		    (c->ctx.clear_pending && !c->ctx.draws)) {
			sgx_set_clear_stencil(&c->ctx, stencil);
		} else if (c->blitter && c->fb.zsbuf.texture) {
			sgx_dbg("clear: stencil %u by a clearing object, the "
				"depth kept\n", stencil);
			sgx_blitter_save(c);
			util_blitter_clear(c->blitter, c->fb.width,
					   c->fb.height, 1, PIPE_CLEAR_STENCIL,
					   NULL, 0.0, stencil, false);
			/* every tile is stored, so the buffer is whole */
			c->ctx.clear_object = 1;
			buffers &= ~PIPE_CLEAR_STENCIL;
		} else {
			sgx_unsupported("a stencil clear that keeps the depth "
					"is not performed without a blitter");
		}
	}
	if (!(buffers & PIPE_CLEAR_COLOR) || !color) {
		if (buffers & PIPE_CLEAR_DEPTH)
			sgx_request_clear(&c->ctx);
		return;
	}
	/* Red high, blue low - the same order the fragment path packs in.
	 *
	 * This was the other way round for a while, on the strength of a blue
	 * clear looking red on the panel. That observation came through the
	 * framebuffer blit, which has a channel order of its own; read back
	 * through glReadPixels, which is defined by GL rather than by how a
	 * tool happens to interpret the bytes, the reversed order put red and
	 * blue in each other's channels. Two observers with different
	 * conventions is what made this take three attempts. */
	packed = (uint32_t)(CLAMP(color->f[3], 0.0f, 1.0f) * 255.0f + 0.5f) << 24 |
		 (uint32_t)(CLAMP(color->f[0], 0.0f, 1.0f) * 255.0f + 0.5f) << 16 |
		 (uint32_t)(CLAMP(color->f[1], 0.0f, 1.0f) * 255.0f + 0.5f) << 8 |
		 (uint32_t)(CLAMP(color->f[2], 0.0f, 1.0f) * 255.0f + 0.5f);
	/* A one-byte target keeps the low byte of this, which is blue - so a
	 * red clear of an eight-bit surface stored nothing and read back as
	 * zero. The single channel such a surface carries is the red one for
	 * r8 and the alpha one for a8, and both of them are replicated here
	 * so whichever byte the back end takes is the right value. The X
	 * server's glyph atlas is a depth-eight pixmap, and it is cleared
	 * before anything is drawn into it. */
	if (c->fb.nr_cbufs && c->fb.cbufs[0].texture) {
		enum pipe_format cf = c->fb.cbufs[0].format;

		if (cf == PIPE_FORMAT_A8_UNORM || cf == PIPE_FORMAT_R8_UNORM) {
			unsigned v = cf == PIPE_FORMAT_A8_UNORM ?
				(unsigned)(CLAMP(color->f[3], 0.0f, 1.0f) *
					   255.0f + 0.5f) :
				(unsigned)(CLAMP(color->f[0], 0.0f, 1.0f) *
					   255.0f + 0.5f);

			packed = v | v << 8 | v << 16 | v << 24;
		}
	}
	/* The draws already in the frame were moved into its damage rectangle,
	 * and a clearing frame renders the whole surface - so they go out
	 * first rather than being drawn at the origin. */
	if (c->ctx.dmg_on > 0 && c->ctx.draws)
		sgx_pipe_submit_pending_why(c, "a clear over a damaged frame");
	if (c->fb.nr_cbufs &&
	    c->fb.cbufs[0].format == PIPE_FORMAT_R16G16B16A16_FLOAT) {
		uint32_t pl[2];

		pl[0] = _mesa_float_to_half(color->f[0]) |
			(uint32_t)_mesa_float_to_half(color->f[1]) << 16;
		pl[1] = _mesa_float_to_half(color->f[2]) |
			(uint32_t)_mesa_float_to_half(color->f[3]) << 16;
		sgx_set_clear_planes(&c->ctx, pl);
		packed = pl[0];
	}
	sgx_set_clear_enable(&c->ctx, 1);
	sgx_set_clear_color(&c->ctx, packed);
	sgx_request_clear(&c->ctx);
}

static void sgx_pipe_set_viewport_states(struct pipe_context *pc,
					 unsigned start, unsigned n,
					 const struct pipe_viewport_state *vp)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	if (!n || !vp)
		return;
	/* One frame carries one viewport: ctx_set_mte_viewport() writes it
	 * into the frame's own state at flush, so whichever is bound last
	 * would win for every draw already in it. ioquake3's main menu renders
	 * its logo model into a 640x120 band at the top and its text over the
	 * whole 640x480, and the logo came out stretched four times down the
	 * screen - 480 over 120 - when the two shared a frame. */
	/* Off by default since 2026-08-31. This split cost five of the ten
	 * submits a displayed frame took, each one a tiler pass and a render
	 * that loads back and stores every tile. It was kept because removing
	 * it used to take the lightmaps with it - the walls of q3dm1 came out
	 * flat and untextured - which said the split was holding the frame's
	 * texture state together rather than its viewport.
	 *
	 * Per-record texture state settled that, and the measurement has
	 * inverted: with the split q3dm1's walls are flat olive blocks and a
	 * frame holds ten thousand colours, without it they are stone masonry
	 * and it holds sixty thousand, at 12.8 fps against 16.0. The split is
	 * now the thing corrupting the frame. SGX_VP_SPLIT puts it back. */
	if (c->ctx.draws && memcmp(&c->viewport, &vp[0], sizeof vp[0]) &&
	    SGX_ENVS("SGX_VP_SPLIT")) {
		sgx_dbg("viewport changed with %u draw(s) in the frame; it "
			"ends here\n", c->ctx.draws);
		sgx_perf_note("viewport");
		sgx_flush(&c->ctx);
		sgx_set_clear_enable(&c->ctx, 0);
	}
	c->viewport = vp[0];
	/* SGX_SNAP_DX/DY shift the window position by n/256 pixel. The part
	 * snaps vertices to 1/16 (the vendor's GLES1_MAX_SUBPIXEL_BITS) and
	 * hands a pixel on an edge over at +8/256 where softpipe does at 0
	 * (driver/test/sgx_egl_edgesnap.c); shifting moves the sampling too,
	 * and on ioquake3 that measured worse, so it is off. */
	{
		static int dx = -1000, dy;
		struct pipe_viewport_state v = vp[0];

		if (dx == -1000) {
			const char *e = SGX_ENVS("SGX_SNAP_DX");

			dx = e && *e ? atoi(e) : 0;
			e = SGX_ENVS("SGX_SNAP_DY");
			dy = e && *e ? atoi(e) : 0;
		}
		v.translate[0] += dx / 256.0f;
		v.translate[1] += dy / 256.0f;
		c->viewport = v;
		sgx_set_viewport(&c->ctx, v.scale, v.translate);
		draw_set_viewport_states(c->draw, start, 1, &v);
	}
}

/* State the hardware has no path for yet. Accepting it and doing nothing is
 * wrong in a way that shows on screen; refusing it is wrong in a way that
 * stops the driver being usable at all. These are the second kind: they are
 * accepted, and what they would have changed is listed in the driver's
 * README rather than left to be discovered. */
/* Gallium's factors onto the Render operators the hardware's compositing
 * shader can carry out. Only the combinations that are one of those operators
 * exactly are taken; anything else would have to be approximated, and a
 * compositor drawing with the wrong blend is worse off than one told it cannot
 * have the blend it asked for. */
static enum sgx_blend_op sgx_blend_op_of(const struct pipe_blend_state *b)
{
	const struct pipe_rt_blend_state *rt = &b->rt[0];

	if (!rt->blend_enable)
		return SGX_BLEND_NONE;
	if (rt->rgb_func != PIPE_BLEND_ADD || rt->alpha_func != PIPE_BLEND_ADD)
		return SGX_BLEND_NONE;

	/* Premultiplied over: what every compositor and every Qt scene graph
	 * asks for. */
	if (rt->rgb_src_factor == PIPE_BLENDFACTOR_ONE &&
	    rt->rgb_dst_factor == PIPE_BLENDFACTOR_INV_SRC_ALPHA)
		return SGX_BLEND_OVER;
	if (rt->rgb_src_factor == PIPE_BLENDFACTOR_ONE &&
	    rt->rgb_dst_factor == PIPE_BLENDFACTOR_ONE)
		return SGX_BLEND_ADD;
	if (rt->rgb_src_factor == PIPE_BLENDFACTOR_ONE &&
	    rt->rgb_dst_factor == PIPE_BLENDFACTOR_ZERO)
		return SGX_BLEND_SRC;
	if (rt->rgb_src_factor == PIPE_BLENDFACTOR_ZERO &&
	    rt->rgb_dst_factor == PIPE_BLENDFACTOR_ONE)
		return SGX_BLEND_DST;
	if (rt->rgb_src_factor == PIPE_BLENDFACTOR_ZERO &&
	    rt->rgb_dst_factor == PIPE_BLENDFACTOR_ZERO)
		return SGX_BLEND_CLEAR;
	return SGX_BLEND_NONE;
}

/* A GL logic op, as far as the blend unit reaches. The unit computes
 * src * A + dst * B with A and B selected from {0, src, dst, src.a, dst.a}
 * and optionally inverted, so the three operations whose result is a
 * constant, the source or the destination fall out of it exactly. The other
 * thirteen are bitwise functions of the two operands, compiled into the
 * program's tail by the frame as the vendor does (sgx_logicop_insn(),
 * gl-re/state-model.md section 8); for those this returns SGX_BLEND_NONE
 * and clears *ok. */
static enum sgx_blend_op sgx_logicop_op(unsigned func, int *ok)
{
	*ok = 1;
	switch (func) {
	case PIPE_LOGICOP_CLEAR:	return SGX_BLEND_CLEAR;
	case PIPE_LOGICOP_COPY:		return SGX_BLEND_SRC;
	case PIPE_LOGICOP_NOOP:		return SGX_BLEND_DST;
	default:			*ok = 0; return SGX_BLEND_NONE;
	}
}

/* Whether the descriptor builds, with placeholder registers: the words are
 * made again with the real ones when the program is assembled. */
static int sgx_blend_probe(const struct sgx_blend_state *s)
{
	uint64_t insn[SGX_BLEND_MAX_INSNS];
	unsigned n = 0, used = 0;

	/* A placeholder second colour too: whether a dual source state builds
	 * does not depend on which register holds it, only on there being
	 * one. The program's own is used when the words are made for real. */
	return sgx_blend_build(&s->desc, 0, 0, 1, 2, SGX_BLEND_MAX_INSNS,
			       SGX_ENVS("SGX_BLEND_SPLIT") ? SGX_BLEND_F_SPLIT : 0,
			       insn, SGX_BLEND_MAX_INSNS, &n, &used);
}

static void *sgx_pipe_create_blend(struct pipe_context *pc,
				   const struct pipe_blend_state *b)
{
	struct sgx_blend_state *s = CALLOC_STRUCT(sgx_blend_state);

	(void)pc;
	if (!s)
		return NULL;
	if (SGX_ENVS("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: create blend: logicop %u func %u, "
			"blend_enable %u, mask 0x%x\n", b->logicop_enable,
			b->logicop_func, b->rt[0].blend_enable,
			b->rt[0].colormask);
	s->op = sgx_blend_op_of(b);
	s->colormask = b->rt[0].colormask & 0xfu;
	/* A logic op replaces the blend equation rather than joining it, and
	 * is read from a field of its own that this driver used to ignore
	 * entirely - every one of the sixteen drew as a plain copy, which is
	 * right for exactly one of them. */
	if (b->logicop_enable) {
		unsigned src_f = 0, dst_f = 0;
		int ok = 1;

		s->logicop = 1;
		s->logicop_func = b->logicop_func;
		/* As blend factors, which is what the unit takes: the result
		 * is a sum of the source and the destination scaled by one or
		 * zero, and that expresses exactly the three operations that
		 * are not bitwise. */
		switch (b->logicop_func) {
		case PIPE_LOGICOP_CLEAR:	/* 0 */
			src_f = PIPE_BLENDFACTOR_ZERO;
			dst_f = PIPE_BLENDFACTOR_ZERO;
			break;
		case PIPE_LOGICOP_NOOP:		/* dst */
			src_f = PIPE_BLENDFACTOR_ZERO;
			dst_f = PIPE_BLENDFACTOR_ONE;
			break;
		case PIPE_LOGICOP_COPY:		/* src: no blend at all */
			s->op = SGX_BLEND_SRC;
			s->logicop_ok = 1;
			return s;
		default:
			ok = 0;
			break;
		}
		s->logicop_ok = ok;
		s->desc.rgb_src = s->desc.alpha_src = (unsigned char)src_f;
		s->desc.rgb_dst = s->desc.alpha_dst = (unsigned char)dst_f;
		s->desc.rgb_func = s->desc.alpha_func = PIPE_BLEND_ADD;
		s->desc.mask = 0xf;
		s->desc.enable = 1;
		if (ok && !sgx_blend_probe(s)) {
			s->have_insn = 1;
			s->op = sgx_logicop_op(b->logicop_func, &ok);
		} else {
			/* The bitwise ones: the frame compiles them into the
			 * program's tail (sgx_logicop_insn()), off logicop
			 * and logicop_func above. */
			s->op = SGX_BLEND_NONE;
			s->have_insn = 0;
		}
		return s;
	}
	/* Built from the factors rather than matched against a named operator;
	 * the named ones stay as the fallback for a state the builder refuses.
	 *
	 * No channel at all is no pixel: the ISP word gets TAGWRITEDIS and
	 * the program never runs, the vendor's rule for a colour mask of
	 * zero (validate.c:3624-3631). The stencil-only clear is one. */
	if (!s->colormask)
		return s;
	/* A partial write mask goes through the blend path too, as a masked
	 * copy behind the blend (or alone): the channels masked off keep what
	 * the destination held, and only a read-modify-write draw is handed
	 * that. ISP word B carries the same mask as its pass key (UPASSCTL),
	 * which keeps a masked object in a pass of its own; the vendor masks
	 * in the program too (use.c:784, CreateColorMaskUSECode). */
	s->desc.rgb_src = (unsigned char)b->rt[0].rgb_src_factor;
	s->desc.rgb_dst = (unsigned char)b->rt[0].rgb_dst_factor;
	s->desc.alpha_src = (unsigned char)b->rt[0].alpha_src_factor;
	s->desc.alpha_dst = (unsigned char)b->rt[0].alpha_dst_factor;
	s->desc.rgb_func = (unsigned char)b->rt[0].rgb_func;
	s->desc.alpha_func = (unsigned char)b->rt[0].alpha_func;
	s->desc.mask = (unsigned char)s->colormask;
	s->desc.enable = b->rt[0].blend_enable ? 1 : 0;
	if (SGX_ENVS("SGX_DEBUG"))
		fprintf(sgx_log(), "sgx: create blend: factors %02x/%02x "
			"%02x/%02x func %u/%u, src1 %d\n", s->desc.rgb_src,
			s->desc.rgb_dst, s->desc.alpha_src, s->desc.alpha_dst,
			s->desc.rgb_func, s->desc.alpha_func,
			sgx_blend_uses_src1(&s->desc));
	if (s->desc.enable || s->colormask != 0xfu) {
		if (!sgx_blend_probe(s))
			s->have_insn = 1;
		else if (s->colormask != 0xfu && !s->desc.enable) {
			sgx_unsupported("a colour write mask this blend cannot "
					"carry is dropped and every channel is "
					"written");
			sgx_dbg("colour mask 0x%x cannot be built\n",
				s->colormask);
		}
	}
	/* Whether the ISP sorts it as translucent, which a write mask or a
	 * logic op does not make it. */
	s->translucent = b->rt[0].blend_enable &&
			 sgx_blend_translucent(b->rt[0].rgb_src_factor,
					       b->rt[0].rgb_dst_factor,
					       b->rt[0].alpha_src_factor,
					       b->rt[0].alpha_dst_factor);
	if (SGX_ENVS("SGX_DUMP_BLEND"))
		fprintf(sgx_log(), "sgx: blend: enable %d rgb %u/%u alpha %u/%u "
			"eq %u/%u mask 0x%x -> op %d insn %d\n",
			b->rt[0].blend_enable, b->rt[0].rgb_src_factor,
			b->rt[0].rgb_dst_factor, b->rt[0].alpha_src_factor,
			b->rt[0].alpha_dst_factor, b->rt[0].rgb_func,
			b->rt[0].alpha_func, s->colormask, (int)s->op,
			s->have_insn);
	/* Reported here and not from sgx_blend_op_of(): that is only the
	 * named-operator match, and the SOP2 path below builds the arbitrary
	 * pairs it does not name - including SRC_ALPHA/INV_SRC_ALPHA, which is
	 * most draws in most programs. Saying "not blended" there called every
	 * one of those a defect. This is the condition that means it: neither
	 * path produced anything. */
	if (b->rt[0].blend_enable && !s->have_insn && s->op == SGX_BLEND_NONE) {
		static int said;

		if (!said) {
			said = 1;
			fprintf(sgx_log(), "sgx: blend %u/%u alpha %u/%u equation "
				"%u/%u has neither a named operator nor an "
				"instruction - the draw is not blended and "
				"what is drawn will not match what was asked "
				"for\n", b->rt[0].rgb_src_factor,
				b->rt[0].rgb_dst_factor,
				b->rt[0].alpha_src_factor,
				b->rt[0].alpha_dst_factor,
				b->rt[0].rgb_func, b->rt[0].alpha_func);
		}
		sgx_dbg("blend: %u/%u with equation %u cannot be built, so the "
			"draw is unblended\n",
			b->rt[0].rgb_src_factor, b->rt[0].rgb_dst_factor,
			b->rt[0].rgb_func);
	}
	return s;
}

static void sgx_pipe_bind_blend(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	c->cur_blend = state;
	sgx_bind_blend(&c->ctx, state);
}

static void sgx_pipe_set_blend_color(struct pipe_context *pc,
				     const struct pipe_blend_color *bc)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	uint32_t packed = sgx_blend_const_pack(bc->color);

	/* The constant is loaded by the blend's own instructions, so a draw
	 * with a new one cannot share the record before it. */
	if (packed != c->blend_const)
		c->blend_const_serial++;
	c->blend_const = packed;
	sgx_set_blend_color(&c->ctx, packed);
}

static void sgx_pipe_set_stencil_ref(struct pipe_context *pc,
				     const struct pipe_stencil_ref ref)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	c->stencil_ref = ref;
	sgx_pipe_apply_dsa(c);
}

/* The sample mask.
 *
 * There is no per-sample write mask on this part. The ISP's multisample
 * registers carry positions and nothing else - EUR_CR_ISP_MULTISAMPLECTL is
 * four (x, y) pairs and EUR_CR_3D_AA_MODE has one field, ENABLE
 * (sgx535defs.h:1238-1241, 1441-1465) - and the vendor's own GLES driver
 * confirms it by omission: glSampleCoverage stores its value and its invert
 * flag and nothing ever reads them again (opengles2/state.c:908-919 against
 * every use of gc->sState.sMultisample, which is the two setters and the two
 * getters).
 *
 * So the state is answered rather than approximated:
 *
 *   every sample selected - the ordinary case, and the only one a mask of ~0
 *   produces - is the hardware's own behaviour and costs nothing;
 *
 *   no sample selected must draw nothing. That is exact, and it is honoured
 *   by dropping the draws while the mask stands. A stub let a mask of zero
 *   draw everything, which is a wrong answer the caller cannot see;
 *
 *   some samples selected cannot be expressed. It is refused with a
 *   diagnostic and the draws are dropped rather than drawn: a partial
 *   coverage mask asks for less than everything, so drawing everything is
 *   the one answer that is certainly wrong. Nothing this driver exposes
 *   reaches it - glSampleMaski needs GL 3.2 and this screen reports 2.1, and
 *   mesa/st only derives a partial mask from glSampleCoverage at a fraction
 *   strictly between zero and one (st_atom_msaa.c:117-135) - so it is a
 *   refusal, not a fallback path.
 */
static void sgx_pipe_set_sample_mask(struct pipe_context *pc, unsigned mask)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned n = c->fb_samples ? c->fb_samples : 1u;
	unsigned full = n >= 32u ? ~0u : (1u << n) - 1u;
	unsigned sel = mask & full;

	if (sel && sel != full && c->sample_mask != mask)
		fprintf(sgx_log(), "sgx: a sample mask of 0x%x over %u "
			"sample(s) selects some and not all, and this part has "
			"no per-sample write mask - the draws are dropped "
			"rather than drawn whole\n", mask, n);
	c->sample_mask = mask;
}

/* Whether the mask in force writes no fragment. Computed rather than cached,
 * so the answer cannot be stale across a framebuffer whose sample count
 * differs from the one the mask was set against. */
static int sgx_sample_mask_blocks(const struct sgx_pipe_context *c)
{
	unsigned n = c->fb_samples ? c->fb_samples : 1u;
	unsigned full = n >= 32u ? ~0u : (1u << n) - 1u;

	return (c->sample_mask & full) != full;
}

/* The scissor rectangle, kept in the screen space the vertex records use.
 *
 * Gallium gives it in framebuffer coordinates with y upward; this frame's
 * viewport transform flips y, so the rows are mirrored here once rather than
 * per triangle. Nothing in the reverse-engineered register set is a scissor,
 * so it is applied by clipping the geometry - see sgx_vbuf_scissor_tris(). */
static void sgx_pipe_set_scissor_states(struct pipe_context *pc,
					unsigned start, unsigned n,
					const struct pipe_scissor_state *sc)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	(void)start;
	if (n && sc)
		c->scissor_state = sc[0];
	if (!n || !sc) {
		c->ctx.scissor_on = 0;
		return;
	}
	/* The clipper tests the emitted vertices, which are already in the
	 * box's own space, so mirroring against the height inverted it - and
	 * did so against a stale height when the scissor was set first. */
	c->ctx.scissor_x0 = (float)sc[0].minx;
	c->ctx.scissor_x1 = (float)sc[0].maxx;
	c->ctx.scissor_y0 = (float)sc[0].miny;
	c->ctx.scissor_y1 = (float)sc[0].maxy;
	c->ctx.scissor_on = 1;
}

static void sgx_pipe_set_constant_buffer(struct pipe_context *pc,
					 mesa_shader_stage stage, unsigned index,
					 const struct pipe_constant_buffer *cb)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	const void *p = NULL;
	unsigned size = 0;

	if (cb) {
		if (cb->user_buffer) {
			p = cb->user_buffer;
			size = cb->buffer_size;
		} else if (cb->buffer) {
			p = sgx_pipe_resource_cpu(pc, cb->buffer);
			p = p ? (const char *)p + cb->buffer_offset : NULL;
			size = cb->buffer_size;
		}
	}
	/* The vertex stage's constants go two places: the draw module's copy
	 * for when it runs the program, and the primary attribute bank for
	 * when the part does. The fragment stage's go into the secondary
	 * attribute bank when the frame is built. */
	if (stage == MESA_SHADER_VERTEX && index == 0 && p && size) {
		unsigned n = size / 4;

		unsigned want = n;

		if (!sgx_hwtcl_limm_uniforms() && n > SGX_HWTCL_MAX_UNI)
			n = SGX_HWTCL_MAX_UNI;
		if (n > SGX_HWTCL_MAX_UNI_LIMM)
			n = SGX_HWTCL_MAX_UNI_LIMM;
		/* Truncating renders with whatever the bank held for the
		 * uniforms that did not fit, which looks like a shading bug
		 * rather than a limit being hit. */
		if (want != n)
			sgx_dbg("vertex uniforms: %u dwords truncated to %u\n",
				want, n);
		memcpy(c->vs_const, p, n * 4);
		c->vs_const_n = n;
		c->vs_const_trunc = want != n;
		sgx_set_vs_constants(&c->ctx, c->vs_const, n);
	}
	/* The fragment stage's uniforms live in the secondary attribute bank,
	 * which the secondary PDS program loads; nothing carried them before
	 * and a shader whose colour is a uniform painted with whatever was
	 * there. */
	if (stage == MESA_SHADER_FRAGMENT && index == 0) {
		if (cb)
			c->cur_fs_cb = *cb;
		else
			memset(&c->cur_fs_cb, 0, sizeof c->cur_fs_cb);
		sgx_set_fs_constants(&c->ctx, p, p ? size / 4 : 0);
		/* Inside the test: the serial opens a new draw record when it
		 * moves, and bumping it for a vertex-stage upload too started
		 * one per object. */
		c->fs_const_serial++;
	}
	/* The draw module runs the vertex stage and the stages that feed it,
	 * and asserts on anything else - the fragment stage's constants are
	 * the frame's business, not its. */
	if (stage == MESA_SHADER_VERTEX || stage == MESA_SHADER_GEOMETRY ||
	    stage == MESA_SHADER_TESS_CTRL || stage == MESA_SHADER_TESS_EVAL) {
		/* The JIT loads constants as aligned vectors, so an unaligned
		 * base is not merely slow there. */
		if (SGX_ENVS("SGX_DUMP_CB"))
			fprintf(sgx_log(), "sgx: cb: stage %u slot %u p %p "
				"align %u size %u off %u user %d res %u\n",
				(unsigned)stage, index, p,
				(unsigned)((uintptr_t)p & 15u), size,
				cb ? cb->buffer_offset : 0,
				cb && cb->user_buffer ? 1 : 0,
				(cb && cb->buffer) ? cb->buffer->width0 : 0);
		{
			/* Experiment: the JIT bounds-checks a constant read against
			 * this size and returns zero past it, where the interpreter
			 * does not. A matrix reading as zero is what w = 0 and an
			 * infinite RHW look like. */
			unsigned sz = size;
			const char *e = SGX_ENVS("SGX_CB_PAD");

			/* What the stage may read, not what the state tracker says it
			 * wrote. The JIT bounds-checks every constant read against this
			 * and returns zero past it, while the interpreter reads on - so
			 * a shader indexing past buffer_size gets a matrix of zeroes
			 * under one and the right one under the other, which is every
			 * vertex through the module arriving as -nan. The buffer is
			 * ours and the values past the mark are the ones the shader
			 * wants, so the readable extent is the rest of the resource. */
			if (cb && cb->buffer && !cb->user_buffer &&
			    cb->buffer->width0 > cb->buffer_offset)
				sz = cb->buffer->width0 - cb->buffer_offset;
			if (e && *e && sz)
				sz += (unsigned)atoi(e);
			draw_set_mapped_constant_buffer(c->draw, stage, index, p,
								sz);
		}
	}
}

/* Gallium's swizzle terms in the program's own encoding. Mapped rather than
 * cast: the two happen to agree today, and a silent disagreement would show
 * up as a wrong colour channel rather than as a build error. */
static unsigned sgx_swz_chan(unsigned char s)
{
	switch (s) {
	case PIPE_SWIZZLE_X:	return 0u;
	case PIPE_SWIZZLE_Y:	return 1u;
	case PIPE_SWIZZLE_Z:	return 2u;
	case PIPE_SWIZZLE_W:	return 3u;
	case PIPE_SWIZZLE_0:	return SGX_SWZ_ZERO;
	case PIPE_SWIZZLE_1:	return SGX_SWZ_ONE;
	default:		return SGX_SWZ_ZERO;
	}
}

/* DOUTT0 CHANREPLICATE on AL88, which the vendor sets for A8L8 alongside
 * the one-byte formats (sgx535pixfmts.h:603, opengles2/texmgmt.c:3466-3480,
 * "to reduce swizzle requirements") and this driver has never set. What the
 * unit delivers for U88 with the bit is not in the DDK's text; the lumalpha
 * feature case reads it out under both settings. Off until it has. */
static int sgx_al88_replicate(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = SGX_ENVS("SGX_AL88_REPLICATE");

		on = e && *e && *e != '0';
	}
	return on;
}

/* Which unpacked slot byte 0 and byte 1 of an AL88 texel arrive in. */
static void sgx_al88_slots(unsigned *s0, unsigned *s1)
{
	static int a = -1, b = -1;

	if (a < 0) {
		const char *e = SGX_ENVS("SGX_AL88_SWZ");

		if (e && e[0] >= '0' && e[0] <= '3' && e[1] >= '0' &&
		    e[1] <= '3') {
			a = e[0] - '0';
			b = e[1] - '0';
		} else if (sgx_al88_replicate()) {
			a = 2;
			b = 3;
		} else {
			a = 2;
			b = 1;
		}
	}
	*s0 = (unsigned)a;
	*s1 = (unsigned)b;
}

/* Whether the texture unit decodes sRGB before it filters - DOUTT0 GAMMA,
 * bit 27 on this core (sgxdefs.h:4344, in the branch that is neither 543/544/
 * 554 nor 545) - or the fragment program decodes the filtered texel as
 * before. The DDK says what the bit is for in its own words:
 * SGX_FEATURE_GAMMACORRECT_TEXTURES, "Gamma correction is supported on
 * texture reads" (sgxfeaturedefs.h:44-46), and SGX535 has the feature
 * (:192). A texture read is upstream of the filter, so the bit is the decode
 * GL asks for and the program's is the approximation.
 *
 * SGX_SRGB_SHADER=1 keeps the program's decode, which is the control the
 * srgbdec feature case compares against. */
static int sgx_srgb_hw(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = SGX_ENVS("SGX_SRGB_SHADER");

		on = !(e && *e && *e != '0');
	}
	return on;
}

/* Whether the unit's decode can serve this view, so that exactly one of the
 * two decodes runs. The bit is in DOUTT0, not in the format record, so what
 * it applies the curve to is whatever the TAG unpacked; the DDK's own format
 * table has no gamma row (sgx535pixfmts.h) and no vendor path sets the bit,
 * so the only formats claimed for it here are the ones the unit unpacks as
 * four unsigned bytes - the two sRGB rows sgx_format_of() maps. Anything
 * else - a block format, a float one - keeps the program's decode rather
 * than being handed to a bit whose behaviour on it is not established.
 *
 * The alpha channel is a separate question the DDK does not answer: GL never
 * decodes alpha, the program's decode writes rgb only, and whether the bit
 * spares alpha is an experiment. */
static int sgx_srgb_in_unit(const struct pipe_sampler_view *pv)
{
	if (!pv || !util_format_is_srgb(pv->format) || !sgx_srgb_hw())
		return 0;
	return pv->format == PIPE_FORMAT_B8G8R8A8_SRGB ||
	       pv->format == PIPE_FORMAT_R8G8B8A8_SRGB;
}

/* The border policy, sgx_border_policy() in sgx_resource.c, cached: it is
 * asked once per draw by sgx_pipe_settle_borders(). */
static enum sgx_border_policy sgx_border(void)
{
	static int p = -1;

	if (p < 0)
		p = (int)sgx_border_policy();
	return (enum sgx_border_policy)p;
}

/* Whether a border colour is the one CLAMPBDR was expected to clamp to. The
 * part has no border-colour state of any kind - DOUTT0 is allocated bit for
 * bit, DOUTT2 is the address, and this core has three texture words where
 * later cores have four, whose fourth is a swizzle - so a constant in the
 * hardware was all that was left, and transparent black was both GL's default
 * and the only value a constant would sensibly be.
 *
 * Measured 2026-09-03, and the part does not do it: with mode 5 selected and
 * no map, the frame comes back with neither the draw nor the clear in it. So
 * this comparison no longer decides a mode, it only decides which colour the
 * probe asks for; see sgx_wrap_of(). */
static int sgx_border_is_fixed_colour(const float rgba[4])
{
	return rgba[0] == 0.0f && rgba[1] == 0.0f &&
	       rgba[2] == 0.0f && rgba[3] == 0.0f;
}

static void sgx_set_unit_swizzle(struct sgx_pipe_context *c, unsigned unit,
				 const struct pipe_sampler_view *pv)
{
	unsigned ch[4];
	uint16_t k;

	if (!pv || SGX_ENVS("SGX_NO_TEX_SWIZZLE")) {
		k = SGX_SWZ_IDENTITY;
	} else {
		unsigned i;

		ch[0] = sgx_swz_chan(pv->swizzle_r);
		ch[1] = sgx_swz_chan(pv->swizzle_g);
		ch[2] = sgx_swz_chan(pv->swizzle_b);
		ch[3] = sgx_swz_chan(pv->swizzle_a);
		/* The part's one-byte format hands the fetched byte back in
		 * alpha. A luminance or red-only view names that byte as red,
		 * which is a channel the fetch never wrote - so every such
		 * texture sampled black. Whatever channel such a view names,
		 * there is only the one byte to name. */
		if (sgx_format_of(pv->format) == SGX_FMT_A8)
			for (i = 0; i < 4; i++)
				if (ch[i] < 4u)
					ch[i] = 3u;
		/* The two-byte format's bytes land where the same bytes of a
		 * 32-bit texel would: byte 0 in blue, byte 1 in green -
		 * measured raw in gl-re/textures.md section 10.1, a U88
		 * texel 0x14C8 sampling as (0, 20, 200). A view names them as
		 * red and green, so both are moved. With CHANREPLICATE set
		 * (SGX_AL88_REPLICATE) the vendor reads luminance from
		 * channel 0 and alpha from channel 3, so byte 1 is taken
		 * from alpha then; SGX_AL88_SWZ=<slot0><slot1> overrides
		 * either default while the lumalpha case settles it. */
		if (sgx_format_of(pv->format) == SGX_FMT_AL88) {
			unsigned s0, s1;

			sgx_al88_slots(&s0, &s1);
			for (i = 0; i < 4; i++)
				if (ch[i] == 0u)
					ch[i] = s0;
				else if (ch[i] == 1u)
					ch[i] = s1;
		}
		k = SGX_SWZ_MAKE(ch[0], ch[1], ch[2], ch[3]);
	}

	if (SGX_ENVS("SGX_DEBUG") && pv)
		sgx_dbg("unit %u view %s (hw %d) swizzle %u%u%u%u -> key %03x\n",
			unit, util_format_short_name(pv->format),
			(int)sgx_view_format_of(pv->format), pv->swizzle_r,
			pv->swizzle_g, pv->swizzle_b, pv->swizzle_a, k);
	/* Only grow for a unit that asks for something: an unbound unit and an
	 * ordinary view are both the identity, which the lookup supplies for
	 * anything past the end. */
	if (unit >= c->nswz) {
		unsigned n, i;
		uint16_t *p;

		if (k == SGX_SWZ_IDENTITY)
			return;
		n = unit + 1u;
		p = realloc(c->swz, n * sizeof *p);
		if (!p)
			return;
		for (i = c->nswz; i < n; i++)
			p[i] = SGX_SWZ_IDENTITY;
		c->swz = p;
		c->nswz = n;
	}
	c->swz[unit] = k;
}

/* Grow a per-unit key array to hold unit; the entries below it read as
 * zero, the identity of every key. Returns 0 when there is no room. */
static int sgx_unit_key_room(void **arr, unsigned *n, unsigned unit,
			     size_t size)
{
	void *p;
	unsigned want = unit + 1u;

	if (unit < *n)
		return 1;
	p = realloc(*arr, (size_t)want * size);
	if (!p)
		return 0;
	memset((char *)p + (size_t)*n * size, 0, (size_t)(want - *n) * size);
	*arr = p;
	*n = want;
	return 1;
}

/* What the unit's fetch delivers, from the view's format: the texel class
 * and the plane count, baked into the fragment program. */
static void sgx_set_unit_cls(struct sgx_pipe_context *c, unsigned unit,
			     const struct pipe_sampler_view *pv)
{
	unsigned char k = 0;

	if (pv) {
		enum sgx_format f = sgx_view_format_of(pv->format);

		k = SGX_TEXKEY(sgx_format_texclass(f),
			       sgx_format_chunks(pv->format));
	}
	if (!k && unit >= c->ncls)
		return;
	if (!sgx_unit_key_room((void **)&c->cls, &c->ncls, unit, sizeof *c->cls))
		return;
	c->cls[unit] = k;
}

/* The comparison a shadow sampler on this unit performs, with the view
 * swizzle it is read through: what nir_lower_tex_shadow is given, so a
 * change of either rebuilds the program from its NIR. */
static void sgx_set_unit_cmp(struct sgx_pipe_context *c, unsigned unit)
{
	const struct sgx_sampler_state *st = unit < SGX_MAX_TEX_UNITS ?
		c->cur_samplers[unit] : NULL;
	uint32_t k = 0;

	if (st && st->compare)
		k = SGX_CMPKEY(st->compare - 1u,
			       unit < c->nswz ? c->swz[unit] : SGX_SWZ_IDENTITY);
	if (!k && unit >= c->ncmp)
		return;
	if (!sgx_unit_key_room((void **)&c->cmp, &c->ncmp, unit, sizeof *c->cmp))
		return;
	c->cmp[unit] = k;
}

static void sgx_pipe_set_sampler_views(struct pipe_context *pc,
				       mesa_shader_stage stage,
				       unsigned start, unsigned n,
				       unsigned unbind,
				       struct pipe_sampler_view **views)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	static int move_va = -1;
	unsigned i;

	/* The vertex stage's views go to the draw module, which samples them
	 * on the CPU. They are not the fragment stage's and share none of the
	 * unit state below. */
	if (stage == MESA_SHADER_VERTEX) {
		for (i = 0; i < n && start + i < SGX_MAX_VTX_SAMPLERS; i++)
			c->vtx_views[start + i] = views ? views[i] : NULL;
		for (i = 0; i < unbind && start + n + i < SGX_MAX_VTX_SAMPLERS;
		     i++)
			c->vtx_views[start + n + i] = NULL;
		c->nvtx_views = 0;
		for (i = 0; i < SGX_MAX_VTX_SAMPLERS; i++)
			if (c->vtx_views[i])
				c->nvtx_views = i + 1u;
		draw_set_sampler_views(c->draw, MESA_SHADER_VERTEX,
				       c->vtx_views, c->nvtx_views);
		sgx_pipe_settle_hwtcl(c);
		return;
	}
	if (stage != MESA_SHADER_FRAGMENT)
		return;
	/* The vendor never names a texture address at all: a texture is a
	 * (buffer, offset) pair and the address is produced by an OFFSET
	 * relocation at submit time - Xpsb.h:61-88 carries no address field,
	 * and the same struct describes textures and the destination. Each
	 * record's PDS data names the texture's own base at ds1[2+2t], so one
	 * scene holds as many textures as the parameter heap has room for and
	 * a texture change costs one draw record rather than a whole submit.
	 *
	 * So a texture keeps the address it was created at, and each record
	 * names it. Cycling every texture through one fixed address per unit
	 * is what made a texture change cost a whole submit - five hundred a
	 * frame in a game - and what left a record naming whatever landed at
	 * that address last. SGX_TEX_MOVE_VA restores the old scheme. */
	if (move_va < 0)
		move_va = SGX_ENVS("SGX_TEX_MOVE_VA") != NULL;
	for (i = 0; i < n; i++) {
		struct pipe_sampler_view *pv = views ? views[i] : NULL;
		struct sgx_sampler_view v;

		/* The program's decode only where the unit's is not used. */
		if (start + i < 32) {
			unsigned bit = 1u << (start + i);

			if (pv && util_format_is_srgb(pv->format) &&
			    !sgx_srgb_in_unit(pv))
				c->srgb_mask |= bit;
			else
				c->srgb_mask &= ~bit;
			if (sgx_depth_in_shader(pv))
				c->depth_mask |= bit;
			else
				c->depth_mask &= ~bit;
		}
		sgx_set_unit_swizzle(c, start + i, pv);
		sgx_set_unit_cls(c, start + i, pv);
		sgx_set_unit_cmp(c, start + i);
		if (start + i < SGX_MAX_TEX_UNITS) {
			c->cur_views[start + i] = pv;
			if (start + i + 1u > c->ncur_views)
				c->ncur_views = start + i + 1u;
		}

		if (!pv || !pv->texture) {
			/* Not just the view: the caller's buffer is still
			 * bound at the unit's address, and the frame issues
			 * the unit's fetch whether or not anything is
			 * described there. Clearing the view alone left the
			 * descriptor all zeroes with a buffer behind it, and
			 * the tiler stalled on the fetch - "tiler did not
			 * finish, events 0", which is what left ioquake3
			 * black on its first frame. Releasing puts the
			 * context's own texture and descriptor back.
			 *
			 * Send the frame first, though: the draws already in
			 * it were made against this texture and the frame
			 * describes one, so releasing while they are still
			 * unsent left them sampling the context's own empty
			 * buffer - ioquake3's menu background came out black
			 * for it. */
			if (c->ctx.draws) {
				unsigned nd = c->ctx.draws;
				sgx_perf_note("texture released");
				int fret = sgx_flush(&c->ctx);

				sgx_dbg("view %u: sent %u draw(s) before the "
					"texture was let go: %d\n",
					start + i, nd, fret);
				/* What was just sent has to survive the frame
				 * that follows, so that one does not clear.
				 * A flush the caller did not ask for is a
				 * continuation, not a new picture - without
				 * this every state change threw away the
				 * draws before it and only the last of them
				 * reached the screen. */
				sgx_set_clear_enable(&c->ctx, 0);
			}
			sgx_release_texture(&c->ctx, start + i);
			continue;
		}
		{
			struct sgx_pipe_resource *r =
				(struct sgx_pipe_resource *)pv->texture;

			/* The frame relocates the texture address out of its
			 * own object, so the frame's first texture has to be
			 * that object. The ones after it keep the address they
			 * were allocated at and are named by the copy of the
			 * PDS data their draw record carries, which is what
			 * lets one frame sample more than one texture. */
			/* The frame relocates its first texture's address out
			 * of one object, so a texture that arrives once the
			 * frame has draws in it cannot become that object:
			 * the draws already there would sample the new one.
			 * Skipping the rebind instead left the frame sampling
			 * whatever was bound before - for a copy through a
			 * scratch pixmap, the destination itself, which is
			 * why a moved window came out in the root colour.
			 * Send what the frame holds first, exactly as a
			 * change of render target does. */
			/* A resource is already bound at an address of its own,
			 * and a draw record names the texture address in its
			 * own copy of the PDS data - so a second texture does
			 * not have to displace the first, and the frame does
			 * not have to end. Moving every texture onto the
			 * unit's fixed address is what made a texture change
			 * cost a whole frame: ioquake3 spent one full-screen
			 * submit per draw, five hundred of them a frame. */
			if (!move_va && r->r.bo.gpu_va &&
			    start + i < SGX_MAX_TEX_UNITS &&
			    c->ctx.tex_bo[start + i] != &r->r.bo) {
				/* The submit names every texture the frame
				 * samples and the kernel takes a bounded
				 * number, so the frame ends when that budget
				 * is spent - not when a texture changes. */
				if (c->ctx.draws &&
				    sgx_frame_add_tex(&c->ctx, &r->r.bo)) {
					unsigned nd = c->ctx.draws;
					sgx_perf_note("texture budget");
					int fret = sgx_flush(&c->ctx);

					sgx_dbg("view %u: sent %u draw(s), the "
						"frame was full of textures: "
						"%d\n", start + i, nd, fret);
					sgx_set_clear_enable(&c->ctx, 0);
					sgx_frame_add_tex(&c->ctx, &r->r.bo);
				}
				sgx_dbg("view %u: refresh %d\n", start + i,
					sgx_refresh_texture(&c->ctx,
							    &r->r.bo));
				sgx_note_texture(&c->ctx, start + i, &r->r.bo);
				sgx_dbg("view %u: kept at 0x%llx\n", start + i,
					(unsigned long long)r->r.bo.gpu_va);
			} else if (c->ctx.draws && start + i < 2 &&
				   c->ctx.tex_bo[start + i] != &r->r.bo) {
				unsigned nd = c->ctx.draws;
				sgx_perf_note("texture change");
				int fret = sgx_flush(&c->ctx);

				sgx_dbg("view %u: flushed %u draw(s) before a "
					"new texture: %d\n", start + i, nd,
					fret);
				/* What was just sent has to survive the frame
				 * that follows, so that one does not clear.
				 * A flush the caller did not ask for is a
				 * continuation, not a new picture - without
				 * this every state change threw away the
				 * draws before it and only the last of them
				 * reached the screen. */
				sgx_set_clear_enable(&c->ctx, 0);
			}
			/* Only when the frame is empty does the unit's fixed
			 * address still have to hold it: the frame's own
			 * relocation names that object for the first record. */
			if ((move_va || !r->r.bo.gpu_va) &&
			    sgx_use_texture(&c->ctx, start + i, &r->r.bo)) {
				sgx_dbg("view %u: the texture would not take "
					"the unit's address\n", start + i);
				continue;
			}
			c->cur_tex = pv->texture;
			memset(&v, 0, sizeof(v));
			/* The texels, behind the border map and its guard if
			 * there is one - level 0's own offset either way. */
			v.gpu_va = (uint32_t)r->r.bo.gpu_va +
				   r->r.border_guard + r->r.border_map;
			/* The depth surface is sampled as the packed dword it
			 * holds; its stride is already the four-byte rule's
			 * (sgx_resource_create). */
			v.format = (r->r.bind & SGX_BIND_DEPTH_STENCIL) ?
				   sgx_view_format_of(pv->format) : r->r.format;
			v.width = r->r.width;
			v.height = r->r.height;
			v.stride = r->r.stride;
			v.twiddled = r->r.twiddled;
			v.depth = r->r.depth;
			v.nchunks = r->r.nchunks;
			v.chunk_size = r->r.chunk_size;
			v.border_map = r->r.border_map;
			v.border_base = sgx_border() == SGX_BORDER_MAP_TEXELS ||
					sgx_border() == SGX_BORDER_BDR_TEXELS;
			v.srgb = sgx_srgb_in_unit(pv);
			v.chanrep = r->r.format == SGX_FMT_AL88 &&
				    sgx_al88_replicate();
			/* A twiddled chain is described to the hardware. A
			 * linear one is laid out the vendor's way now - the
			 * STRIDE rule in sgx_resource_level_texels() - which
			 * accounts for two of the four level divergences that
			 * were measured against the blob's layout and not for
			 * the other two, so it is opt-in under SGX_LINEAR_MIPS
			 * until the part has been asked; a non-power-of-two
			 * texture otherwise samples its base level. The levels
			 * are still allocated and uploaded, so nothing else
			 * has to know.
			 *
			 * The hardware has no first-level field, so a view
			 * that starts above level 0 is described by pointing
			 * at that level and shortening the chain. */
			v.levels_undescribed = r->r.nlevels > 1 &&
					       !r->r.twiddled &&
					       !sgx_linear_mips();
			/* a single level is always described on its own */
			if (r->r.nlevels > 1 &&
			    (r->r.twiddled || sgx_linear_mips() ||
			     pv->u.tex.first_level == pv->u.tex.last_level) &&
			    pv->u.tex.first_level < r->r.nlevels) {
				unsigned f = pv->u.tex.first_level;
				unsigned l = pv->u.tex.last_level < r->r.nlevels
					   ? pv->u.tex.last_level
					   : r->r.nlevels - 1u;

				if (l < f)
					l = f;
				v.gpu_va += r->r.level[f].offset -
					    r->r.level[0].offset;
				v.width = r->r.level[f].width;
				v.height = r->r.level[f].height;
				v.stride = r->r.level[f].stride;
				v.depth = r->r.level[f].depth > 1 ?
					  r->r.level[f].depth : 0u;
				v.nlevels = l - f + 1u;
				if (v.nlevels == 1)
					v.levels_undescribed = 0;
				/* The map's rings for the smaller levels sit
				 * at its start, not at a fixed distance ahead
				 * of level f, so a view from a lower level
				 * has no map the unit could be pointed at. */
				if (f)
					v.border_map = 0;
			}
			{
				int ret;
				/* A view has to describe no more than the
				 * object behind it. Nothing checked, and a
				 * sample of the rows past the end faults the
				 * MMU with the texture cache as requestor -
				 * which is what ioquake3 does once it starts
				 * minifying. Clamp to what is there and say
				 * so; the descriptor that asked for more is
				 * the defect to find. */
				uint64_t off = v.gpu_va - r->r.bo.gpu_va;
				uint64_t have = r->r.bo.size > off ?
						r->r.bo.size - off : 0;
				uint64_t want = (uint64_t)v.height * v.stride;

				/* Only when the object's size is known and the
				 * clamp leaves something to sample: a shared
				 * or imported object carries no size here, and
				 * clamping that to nothing renders nothing. */
				if (v.stride && r->r.bo.size && want > have &&
				    have >= v.stride) {
					unsigned rows =
						(unsigned)(have / v.stride);

					sgx_dbg("view %u: %ux%u at stride %u "
						"needs %llu byte(s) and the "
						"object holds %llu - clamped "
						"to %u row(s)\n", start + i,
						v.width, v.height, v.stride,
						(unsigned long long)want,
						(unsigned long long)have,
						rows);
					v.height = rows;
				}
				ret = sgx_set_sampler_view(&c->ctx,
							   start + i, &v);
				if (start + i < SGX_MAX_TEX_UNITS)
					c->view_base[start + i] =
						r->r.bo.gpu_va;

				sgx_dbg("view %u: va 0x%08x fmt %d %ux%u "
					"stride %u levels %u tw %u size %llu "
					"-> %d\n",
					start + i, v.gpu_va, (int)v.format,
					v.width, v.height, v.stride,
					v.nlevels, v.twiddled,
					(unsigned long long)r->r.bo.size, ret);
			}
		}
	}
	for (i = 0; i < unbind; i++)
		sgx_set_sampler_view(&c->ctx, start + n + i, NULL);
}

static struct pipe_sampler_view *
sgx_pipe_create_sampler_view(struct pipe_context *pc,
			     struct pipe_resource *texture,
			     const struct pipe_sampler_view *templ)
{
	struct pipe_sampler_view *v = CALLOC_STRUCT(pipe_sampler_view);

	(void)pc;
	if (!v)
		return NULL;
	*v = *templ;
	v->reference.count = 1;
	v->texture = NULL;
	pipe_resource_reference(&v->texture, texture);
	v->context = pc;
	return v;
}

static void sgx_pipe_sampler_view_destroy(struct pipe_context *pc,
					  struct pipe_sampler_view *v)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned i;

	/* Same reason as the state objects above: the blitter would reference
	 * a view that no longer exists. */
	if (c)
		for (i = 0; i < SGX_MAX_TEX_UNITS; i++) {
			if (c->cur_views[i] == v)
				c->cur_views[i] = NULL;
			if (c->frame_views[i] == v)
				c->frame_views[i] = NULL;
		}
	pipe_resource_reference(&v->texture, NULL);
	FREE(v);
}

/* Whether to program the texture unit's anisotropic ratio. No vendor code
 * path writes one, but measured on the part each doubling of the ratio picks
 * one level finer on an oblique plane (driver/test/sgx_egl_lodplane.c), which
 * is what the isotropic formula needs: it picks up to half a level coarser
 * than GL there. SGX_ANISO=0 turns it off. */
static int sgx_aniso_enabled(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = SGX_ENVS("SGX_ANISO");

		on = !(e && *e == '0');
	}
	return on;
}

/* Whether a linear (non-power-of-two) chain is described to the unit at all.
 * The layout is the vendor's STRIDE rule now, but two of the four level
 * divergences measured against the old layout are not explained by it, so the
 * chain stays unannounced - level 0 only, as before - until the part has been
 * asked with SGX_LINEAR_MIPS=1 (work/feat-mipmap/TESTPLAN.md). */
static int sgx_linear_mips(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = SGX_ENVS("SGX_LINEAR_MIPS");

		on = e && *e && *e != '0';
	}
	return on;
}

/* GL_MIRROR_CLAMP_TO_EDGE is a real mode here rather than an approximation -
 * it is the unit's FLIPCLAMP - so it no longer collapses onto clamp-to-edge.
 *
 * GL_CLAMP does not get the mode that bears its name. The address-mode field
 * has an OGLCLAMP encoding, code 7, and mapping GL_CLAMP to it renders
 * nothing at all: the draw is submitted and accepted and the target comes
 * back without even the clear. No vendor code selects it either - the DDK
 * defines the constant and never uses it - so code 7 is treated here as an
 * encoding this part does not implement, and GL_CLAMP takes the ordinary
 * clamp instead. That is what GL_CLAMP degrades to without a border colour,
 * and it is what every driver lacking border support does.
 *
 * GL_CLAMP_TO_BORDER has two forms on this part and neither is free. CLAMPBDR
 * (5) reads no map, so it costs nothing and works on any shape, but the colour
 * it clamps to is fixed in the hardware; CLAMPBDRMEM (6) reads a border map
 * the resource layer lays out in front of a square twiddled texture, which is
 * any colour but only that shape and only under SGX_BORDER - a texture without
 * a map is caught at draw time by sgx_pipe_settle_borders().
 * GL_MIRROR_CLAMP_TO_BORDER has no form at all and stays an approximation. */
static enum sgx_wrap sgx_wrap_of(unsigned pipe_wrap, int fixed_colour)
{
	switch (pipe_wrap) {
	case PIPE_TEX_WRAP_REPEAT:		return SGX_WRAP_REPEAT;
	case PIPE_TEX_WRAP_MIRROR_REPEAT:	return SGX_WRAP_MIRROR_REPEAT;
	case PIPE_TEX_WRAP_MIRROR_CLAMP:
	case PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE:
	/* No mode mirrors and reads a border: the border codes 4-6 have no
	 * FLIP form (sgxdefs.h:4407-4414). Mirror-clamp-to-border keeps the
	 * mirror and loses the border, which is what the diagnostic below
	 * says; falling to the default lost the mirror as well. */
	case PIPE_TEX_WRAP_MIRROR_CLAMP_TO_BORDER:
						return SGX_WRAP_MIRROR_CLAMP;
	case PIPE_TEX_WRAP_CLAMP_TO_BORDER:
		switch (sgx_border()) {
		/* The map-free mode, which renders nothing on this part: the
		 * probe that measured that, still asking for the colour it
		 * was expected to supply. */
		case SGX_BORDER_FIXED:
			return fixed_colour ? SGX_WRAP_CLAMP_TO_BORDER_FIXED :
					      SGX_WRAP_CLAMP_TO_EDGE;
		/* The same mode with a map in front of the texture. Measured
		 * 2026-09-03: indistinguishable from CLAMPBDRMEM at both
		 * ends, which is how we know neither code is missing. */
		case SGX_BORDER_BDR_BASE:
		case SGX_BORDER_BDR_TEXELS:
			return SGX_WRAP_CLAMP_TO_BORDER_FIXED_MAP;
		case SGX_BORDER_MAP_BASE:
		case SGX_BORDER_MAP_TEXELS:
			return SGX_WRAP_CLAMP_TO_BORDER;
		default:
			return SGX_WRAP_CLAMP_TO_EDGE;
		}
	default:				return SGX_WRAP_CLAMP_TO_EDGE;
	}
}

/* The hardware's reduction, and the caller's state as given for the draw
 * module, which samples for a vertex program the part does not run. */
struct sgx_pipe_sampler {
	struct sgx_sampler_state s;
	struct pipe_sampler_state pipe;
};

static void *sgx_pipe_create_sampler_state(struct pipe_context *pc,
					   const struct pipe_sampler_state *st)
{
	struct sgx_pipe_sampler *ps = CALLOC_STRUCT(sgx_pipe_sampler);
	struct sgx_sampler_state *s = ps ? &ps->s : NULL;
	int fixed;

	(void)pc;
	if (!s)
		return NULL;
	ps->pipe = *st;
	s->min_filter = st->min_img_filter == PIPE_TEX_FILTER_LINEAR ?
			SGX_FILTER_LINEAR : SGX_FILTER_NEAREST;
	s->mag_filter = st->mag_img_filter == PIPE_TEX_FILTER_LINEAR ?
			SGX_FILTER_LINEAR : SGX_FILTER_NEAREST;
	s->mip_filter = st->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR ?
			SGX_MIPFILTER_LINEAR :
			st->min_mip_filter == PIPE_TEX_MIPFILTER_NEAREST ?
			SGX_MIPFILTER_NEAREST : SGX_MIPFILTER_NONE;
	/* Gallium's numbering is not the hardware's, and casting one to the
	 * other made CLAMP_TO_EDGE into MIRROR_REPEAT. The part has three
	 * modes; the ones it does not have are refused by taking the nearest
	 * it does, which is what every driver without a border colour does. */
	fixed = sgx_border_is_fixed_colour(st->border_color.f);
	s->wrap_s = sgx_wrap_of(st->wrap_s, fixed);
	s->wrap_t = sgx_wrap_of(st->wrap_t, fixed);
	s->wrap_r = sgx_wrap_of(st->wrap_r, fixed);
	memcpy(s->border_color, st->border_color.f, sizeof s->border_color);
	/* The unit samples these as clamp to edge and the program mixes in
	 * the colour - see sgx_border_wrap(). GL_CLAMP too: it is the same
	 * border with the coordinate clamped to [0, 1] first. */
	if (sgx_border() == SGX_BORDER_EDGE) {
		const unsigned w[3] = { st->wrap_s, st->wrap_t, st->wrap_r };
		unsigned a;

		for (a = 0; a < 3; a++) {
			if (w[a] == PIPE_TEX_WRAP_CLAMP_TO_BORDER)
				s->border_axes |= (unsigned char)(1u << a);
			if (w[a] == PIPE_TEX_WRAP_CLAMP) {
				s->border_axes |= (unsigned char)(1u << a);
				s->clamp_axes |= (unsigned char)(1u << a);
			}
		}
	}
	if (sgx_border() == SGX_BORDER_FIXED && !fixed &&
	    (st->wrap_s == PIPE_TEX_WRAP_CLAMP_TO_BORDER ||
	     st->wrap_t == PIPE_TEX_WRAP_CLAMP_TO_BORDER ||
	     st->wrap_r == PIPE_TEX_WRAP_CLAMP_TO_BORDER))
		sgx_unsupported("a border colour the map-free mode cannot "
				"supply is sampled as clamp to edge");
	/* The one mode measured to produce no frame at all. It stays
	 * reachable because it is the probe, but never silently. */
	if (sgx_border() == SGX_BORDER_FIXED && fixed &&
	    (st->wrap_s == PIPE_TEX_WRAP_CLAMP_TO_BORDER ||
	     st->wrap_t == PIPE_TEX_WRAP_CLAMP_TO_BORDER ||
	     st->wrap_r == PIPE_TEX_WRAP_CLAMP_TO_BORDER))
		sgx_unsupported("SGX_BORDER=fixed selects CLAMPBDR without a "
				"map, which was measured returning no frame at "
				"all on this part - it is a probe, not a mode");
	if (st->wrap_s == PIPE_TEX_WRAP_MIRROR_CLAMP_TO_BORDER ||
	    st->wrap_t == PIPE_TEX_WRAP_MIRROR_CLAMP_TO_BORDER ||
	    st->wrap_r == PIPE_TEX_WRAP_MIRROR_CLAMP_TO_BORDER)
		sgx_unsupported("mirror-clamp-to-border has no address mode "
				"on this part and is sampled as mirror clamp "
				"to edge");
	/* The comparison is not in the unit on this core: it is lowered into
	 * the fragment program from this, keyed per unit. */
	s->compare = st->compare_mode != PIPE_TEX_COMPARE_NONE ?
		     (unsigned)st->compare_func + 1u : 0u;
	/* The unit has a LOD adjust and a maximum-level clamp, so both are
	 * carried rather than dropped. There is no minimum-LOD field on this
	 * part, so st->min_lod cannot be honoured; GL asks for a clamp the
	 * hardware does not have and the level it would have skipped is
	 * sampled instead. */
	s->lod_bias = st->lod_bias;
	s->max_lod = st->max_lod;
	/* Off unless the caller asks and SGX_ANISO allows it. The ratio field
	 * and the anisotropic filter modes are in the hardware and the DDK
	 * names them for this core, but no vendor code path ever writes a
	 * ratio - the one place that selects the filter mode forces the ratio
	 * to none - so nothing here has been seen working on silicon. Opt-in
	 * until it is. */
	if (sgx_aniso_enabled())
		s->max_anisotropy = st->max_anisotropy;
	return s;
}

static void sgx_pipe_bind_sampler_states(struct pipe_context *pc,
					 mesa_shader_stage stage,
					 unsigned start, unsigned n,
					 void **states)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned i;

	if (stage == MESA_SHADER_VERTEX) {
		for (i = 0; i < n && start + i < SGX_MAX_VTX_SAMPLERS; i++) {
			c->vtx_samplers[start + i] = states ? states[i] : NULL;
			c->vtx_pipe_samplers[start + i] =
				states && states[i] ?
				&((struct sgx_pipe_sampler *)states[i])->pipe :
				NULL;
		}
		c->nvtx_samplers = 0;
		for (i = 0; i < SGX_MAX_VTX_SAMPLERS; i++)
			if (c->vtx_samplers[i])
				c->nvtx_samplers = i + 1u;
		draw_set_samplers(c->draw, MESA_SHADER_VERTEX,
				  c->vtx_pipe_samplers, c->nvtx_samplers);
		sgx_pipe_settle_hwtcl(c);
		return;
	}
	if (stage != MESA_SHADER_FRAGMENT)
		return;
	for (i = 0; i < n; i++) {
		if (start + i < SGX_MAX_TEX_UNITS) {
			c->cur_samplers[start + i] = states ? states[i] : NULL;
			c->border_sub[start + i] = 0;
			if (start + i + 1u > c->ncur_samplers)
				c->ncur_samplers = start + i + 1u;
		}
		sgx_set_unit_cmp(c, start + i);
		sgx_bind_sampler_state(&c->ctx, start + i,
				       states ? states[i] : NULL);
	}
}

/* A border-mode sampler needs the map its texture was laid out with, and
 * the map needs the sampler's colour - two objects that only meet at a draw.
 * A texture without a map (not square, not a power of two, not twiddled, or
 * viewed from a lower level) is sampled clamp-to-edge and said so, exactly
 * as the whole mode was before; one with a map gets it filled here. */
static void sgx_pipe_settle_borders(struct sgx_pipe_context *c)
{
	unsigned u;

	/* Only the map modes have anything to settle: CLAMPBDR reads no map,
	 * so sgx_sampler_uses_border() is false for it and no fill is due. */
	if (sgx_border() < SGX_BORDER_MAP_BASE)
		return;
	for (u = 0; u < c->ncur_samplers && u < SGX_MAX_TEX_UNITS; u++) {
		const struct sgx_sampler_state *st =
			(const struct sgx_sampler_state *)c->cur_samplers[u];
		struct pipe_sampler_view *pv = u < c->ncur_views ?
					       c->cur_views[u] : NULL;
		struct sgx_pipe_resource *r = pv ?
			(struct sgx_pipe_resource *)pv->texture : NULL;
		int has_map;

		if (!st || !sgx_sampler_uses_border(st))
			continue;
		has_map = r && r->r.border_map && !pv->u.tex.first_level;
		if (has_map) {
			enum sgx_resource_status rs =
				sgx_resource_fill_border(&r->r, c->ctx.ws,
							 st->border_color);

			if (rs != SGX_RESOURCE_OK)
				sgx_dbg("unit %u: border map not filled: %s\n",
					u, sgx_resource_status_name(rs));
			if (c->border_sub[u]) {
				c->border_sub[u] = 0;
				sgx_bind_sampler_state(&c->ctx, u, st);
			}
		} else if (!c->border_sub[u]) {
			struct sgx_sampler_state edge = *st;

			if (sgx_wrap_needs_map(edge.wrap_s))
				edge.wrap_s = SGX_WRAP_CLAMP_TO_EDGE;
			if (sgx_wrap_needs_map(edge.wrap_t))
				edge.wrap_t = SGX_WRAP_CLAMP_TO_EDGE;
			if (sgx_wrap_needs_map(edge.wrap_r))
				edge.wrap_r = SGX_WRAP_CLAMP_TO_EDGE;
			sgx_unsupported("a border-colour wrap on a texture "
					"without a border map - not square, "
					"power of two and twiddled - is sampled "
					"as clamp to edge");
			c->border_sub[u] = 1;
			sgx_bind_sampler_state(&c->ctx, u, &edge);
		}
	}
}

/* --- transfers ---------------------------------------------------------- */

/* Whether the fourth byte of a texel of this resource is the alpha the
 * missing-alpha fill may write. True for the packed 8888 codes and nothing
 * else: an F32 or F1616 texel is four bytes as well, and writing 0xff over
 * its top byte turned 0.5 into -1.7e38 - which is what rendered the
 * single-plane float textures black. */
static int sgx_format_has_alpha_byte(const struct sgx_resource *r)
{
	return (r->format == SGX_FMT_A8R8G8B8 ||
		r->format == SGX_FMT_A8B8G8R8) &&
	       (!r->nchunks || r->nchunks == 1);
}


static void sgx_pipe_submit_pending(struct sgx_pipe_context *c);
static void sgx_pipe_submit_pending_why(struct sgx_pipe_context *c,
					const char *why);

/* A texture transfer. The level's own mapping is kept so the unmap can walk
 * exactly the level - the staging copy of a twiddled one, the padded rows of
 * a linear one - rather than the whole object. */

static void *sgx_pipe_texture_map(struct pipe_context *pc,
				  struct pipe_resource *pres, unsigned level,
				  unsigned usage, const struct pipe_box *box,
				  struct pipe_transfer **out)
{
	sgx_xfer_texmap++;
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	struct sgx_transfer *t;
	uint32_t lstride = 0;
	unsigned face = r && r->r.nfaces ? (unsigned)box->z : 0u;
	/* box->z is a cube's face or a volume's slice; a volume's level is
	 * staged whole, so its slices are all there. */
	unsigned slice = r && r->r.depth ? (unsigned)box->z : 0u;
	void *p = NULL;

	/* One face of a cube at a time: its faces are separate chains, and a
	 * twiddled face has one staging copy. mesa/st maps a cube a face at a
	 * time (st_texture_image_map, depth 1), so refusing more is refusing
	 * nothing it does. */
	if (r && r->r.nfaces && (box->depth > 1 || face >= r->r.nfaces)) {
		sgx_dbg("texmap: cube face %u depth %d refused\n", face,
			box->depth);
		return NULL;
	}
	/* A planar or twiddled surface is read through a staging copy the map
	 * takes from the part's memory, so the draws pending for it have to
	 * be done first: afterwards they land in the surface, not the copy. */
	if (r && (usage & PIPE_MAP_READ) &&
	    (r->r.twiddled || r->r.nchunks > 1)) {
		sgx_pipe_submit_pending_why(c, "upload: sgx_pipe_texture_map");
		sgx_wait_idle(c->ctx.ws);
	}
	if (!r || sgx_resource_map_face_level(&r->r, c->ctx.ws, face, level,
					      &p, &lstride) != SGX_RESOURCE_OK)
		return NULL;
	/* Reading a surface must see the draws that were meant to be in it.
	 * Without this a glReadPixels returned whatever the buffer held from
	 * the frame before - which is why a scene whose model rendered
	 * correctly still validated as black. After the map, not before: a
	 * map that cannot be served was making every frame pay a synchronous
	 * submit for a read that never happened. */
	/* On a write as much as on a read. The frame holds draws that have
	 * been accumulated and not yet submitted, and they are meant to have
	 * happened before whatever the caller is about to do to the surface -
	 * so leaving them pending puts them *after* it. That is how twm's
	 * menu lost its text: the X server filled the menu background through
	 * the part, drew the text into the same pixmap with the CPU, and the
	 * fill it had asked for first landed last and covered it.
	 *
	 * Then wait. The map above waits for whatever was already
	 * outstanding, which is not the frame submitted on the line before
	 * it: a deferred submit returns as soon as the render starts. Both
	 * halves were free while the submit was synchronous. */
	if (usage & (PIPE_MAP_READ | PIPE_MAP_WRITE)) {
		sgx_pipe_submit_pending_why(c, "upload: sgx_pipe_texture_map");
		sgx_wait_idle(c->ctx.ws);
	}
	sgx_dbg("texmap: %ux%u bind 0x%x face %u level %u of %u, stride %u, "
		"tw %u, box %dx%d at %d,%d, usage 0x%x\n",
		r->r.width, r->r.height, r->r.bind, face, level,
		r->r.nlevels, lstride, r->r.twiddled,
		box->width, box->height, box->x, box->y, usage);
	t = CALLOC_STRUCT(sgx_transfer);
	if (!t) {
		sgx_resource_unmap_level(&r->r);
		return NULL;
	}
	t->b.b.resource = NULL;
	pipe_resource_reference(&t->b.b.resource, pres);
	t->b.b.level = level;
	t->b.b.usage = usage;
	t->b.b.box = *box;
	if (!lstride)
		lstride = r->r.stride ? r->r.stride : pres->width0;
	t->b.b.stride = lstride;
	/* A cube's faces are a face stride apart in the object, but the
	 * pointer handed back is one face's level, so the caller cannot step
	 * to the next; the depth check above makes sure it does not try. */
	t->b.b.layer_stride = r->r.nfaces ? r->r.face_stride :
			       t->b.b.stride *
			       (r->r.depth && level < r->r.nlevels ?
				r->r.level[level].height : pres->height0);
	t->face = face;
	t->level_base = p;
	t->level_stride = lstride;
	t->level_rows = r->r.nlevels ? r->r.level[level].height :
			r->r.height;
	if (r->r.depth && level < r->r.nlevels)
		t->level_rows *= r->r.level[level].depth;
	*out = &t->b.b;
	/* A depth resource is one float a pixel however the caller named
	 * it, so the CPU sees it through a copy in its own format: what a
	 * glTexImage2D of GL_DEPTH_COMPONENT writes and glReadPixels reads.
	 * A packed format carries the stencil byte through srow. */
	if (r->zfmt != PIPE_FORMAT_NONE) {
		unsigned bs = util_format_get_blocksize(r->zfmt);
		size_t need = (size_t)bs * box->width * box->height;

		if (r->zstage_size < need) {
			void *z = realloc(r->zstage, need);

			if (!z) {
				sgx_resource_unmap_level(&r->r);
				pipe_resource_reference(&t->b.b.resource, NULL);
				FREE(t);
				return NULL;
			}
			r->zstage = z;
			r->zstage_size = (unsigned)need;
		}
		if ((unsigned)box->width > r->zrow_n) {
			float *f = realloc(r->zrow,
					   (size_t)box->width * sizeof *f);
			uint8_t *sr = f ? realloc(r->srow,
						  (size_t)box->width) : NULL;

			if (f)
				r->zrow = f;
			if (sr)
				r->srow = sr;
			if (!f || !sr) {
				sgx_resource_unmap_level(&r->r);
				pipe_resource_reference(&t->b.b.resource, NULL);
				FREE(t);
				return NULL;
			}
			r->zrow_n = (unsigned)box->width;
		}
		if (usage & PIPE_MAP_READ) {
			int y;

			/* Out of the form the ISP stored, then into the one
			 * the caller asked for: reading the surface as floats
			 * is what made every depth read back as nothing. */
			for (y = 0; y < box->height; y++) {
				const char *src = (const char *)p +
					(size_t)(box->y + y) * lstride +
					(size_t)box->x * 4u;

				util_format_unpack_z_float(SGX_DEPTH_SURF_FMT,
					r->zrow, src, box->width);
				util_format_pack_z_float(r->zfmt,
					(char *)r->zstage +
					(size_t)y * bs * box->width,
					r->zrow, box->width);
				if (util_format_has_stencil(
					    util_format_description(r->zfmt))) {
					util_format_unpack_s_8uint(
						SGX_DEPTH_SURF_FMT, r->srow,
						src, box->width);
					util_format_pack_s_8uint(r->zfmt,
						(char *)r->zstage +
						(size_t)y * bs * box->width,
						r->srow, box->width);
				}
			}
		} else {
			memset(r->zstage, 0, need);
		}
		r->zbox = *box;
		r->zlevel = level;
		t->b.b.stride = bs * box->width;
		t->b.b.layer_stride = t->b.b.stride * box->height;
		t->level_base = NULL;
		return r->zstage;
	}
	{
		unsigned bw, bh, bb, bpp = r->r.format != SGX_FMT_NONE ?
			       xpsb_format_bpp((uint32_t)r->r.format) : 1;

		/* A block format's box is in texels; its rows are blocks. */
		if (sgx_format_block(r->r.format, &bw, &bh, &bb))
			return (char *)p +
			       (size_t)(box->y / bh) * t->b.b.stride +
			       (size_t)(box->x / bw) * bb;
		/* The staging copy interleaves the planes. */
		if (r->r.nchunks > 1)
			bpp = sgx_resource_texel_bytes(&r->r);
		return (char *)p + (size_t)slice * t->b.b.layer_stride +
		       (size_t)box->y * t->b.b.stride +
		       (size_t)box->x * (bpp ? bpp : 1);
	}
}

static void sgx_pipe_texture_unmap(struct pipe_context *pc,
				   struct pipe_transfer *pt)
{
	struct sgx_transfer *t = (struct sgx_transfer *)pt;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pt->resource;

	(void)pc;
	/* Whether anything was actually written into a big surface: a display
	 * server that renders on the CPU leaves its result here, so a surface
	 * that unmaps still empty says the drawing never happened. */
	if (r && sgx_debug() && r->r.map && r->r.size >= (1u << 20)) {
		const uint32_t *px = r->r.map;
		unsigned i, n = r->r.size / 4, nz = 0;

		for (i = 0; i < n && i < 65536; i++)
			if (px[i] & 0x00ffffffu)
				nz++;
		sgx_dbg("texunmap: %ux%u, %u of the first 65536 dwords are "
			"non-black, first 0x%08x\n", r->r.width, r->r.height,
			nz, px[0]);
	}
	/* The caller's format has no alpha, so whatever it left in that byte
	 * is not alpha - and GL says the texture samples one there. Written
	 * before the surface goes back, because the state tracker maps and
	 * writes these directly rather than going through texture_subdata.
	 * Without it an RGB texture blended by its source alpha disappears:
	 * ioquake3's cinematics played as a black rectangle. */
	if (SGX_ENVS("SGX_DEBUG") && r && r->no_alpha)
		fprintf(sgx_log(), "sgx: unmap: no-alpha resource, map %p bpp %u "
			"usage 0x%x box %dx%d\n", r->r.map,
			xpsb_format_bpp((uint32_t)r->r.format), pt->usage,
			pt->box.width, pt->box.height);
	if (r && r->no_alpha && t->level_base && sgx_format_has_alpha_byte(&r->r) &&
	    (pt->usage & PIPE_MAP_WRITE)) {
		/* Every fourth byte of the level that was mapped, before it
		 * goes back: for a twiddled level that is the staging copy,
		 * which the unmap below swizzles into the object - filling
		 * the object first, as this used to, was undone by that
		 * swizzle and left the level with whatever alpha the state
		 * tracker wrote for a format that has none. */
		unsigned char *px = t->level_base;
		size_t i, n = (size_t)t->level_stride * t->level_rows;

		for (i = 3; i < n; i += 4)
			px[i] = 0xff;
		if (SGX_ENVS("SGX_DEBUG"))
			fprintf(sgx_log(), "sgx: unmap: filled alpha over %u "
				"bytes of face %u level %u\n", (unsigned)n,
				t->face, pt->level);
	}
	/* And back the same way round, into the form the ISP stores. */
	if (r && r->zfmt != PIPE_FORMAT_NONE && r->zstage && r->r.map &&
	    r->zrow && (unsigned)r->zbox.width <= r->zrow_n &&
	    (pt->usage & PIPE_MAP_WRITE)) {
		struct sgx_pipe_context *zc = (struct sgx_pipe_context *)pc;

		/* What was written is what the next frame loads */
		r->r.bo.zs_valid = 1;
		if (zc->ctx.depth_bo == &r->r.bo)
			zc->ctx.depth_stored = 1;
		unsigned bs = util_format_get_blocksize(r->zfmt);
		unsigned zl = r->r.nlevels > 1 && r->zlevel < r->r.nlevels ?
			      r->zlevel : 0u;
		uint32_t stride = r->r.level[zl].stride ? r->r.level[zl].stride :
				  r->r.stride ? r->r.stride : r->r.width * 4u;
		int y;

		for (y = 0; y < r->zbox.height; y++) {
			char *dst = (char *)r->r.map + r->r.level[zl].offset +
				(size_t)(r->zbox.y + y) * stride +
				(size_t)r->zbox.x * 4u;

			util_format_unpack_z_float(r->zfmt, r->zrow,
				(const char *)r->zstage +
				(size_t)y * bs * r->zbox.width, r->zbox.width);
			util_format_pack_z_float(SGX_DEPTH_SURF_FMT, dst,
				r->zrow, r->zbox.width);
			if (util_format_has_stencil(
				    util_format_description(r->zfmt))) {
				util_format_unpack_s_8uint(r->zfmt, r->srow,
					(const char *)r->zstage +
					(size_t)y * bs * r->zbox.width,
					r->zbox.width);
				util_format_pack_s_8uint(SGX_DEPTH_SURF_FMT,
					dst, r->srow, r->zbox.width);
			}
		}
	}
	if (r)
		sgx_resource_unmap_level(&r->r);
	pipe_resource_reference(&pt->resource, NULL);
	FREE(t);
}

static void sgx_pipe_buffer_subdata(struct pipe_context *pc,
				    struct pipe_resource *pres, unsigned usage,
				    unsigned offset, unsigned size,
				    const void *data)
{
	sgx_xfer_bufsub++;
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	void *p = NULL;

	(void)usage;
	if (!r || sgx_resource_map(&r->r, c->ctx.ws, &p) != SGX_RESOURCE_OK)
		return;
	if ((uint64_t)offset + size <= r->r.size)
		memcpy((char *)p + offset, data, size);
	/* a valid copy takes the write too, rather than being read back */
	if (r->r.shadow && !r->r.shadow_stale && !r->write_mapped &&
	    (uint64_t)offset + size <= r->r.shadow_size)
		memcpy((char *)r->r.shadow + offset, data, size);
	else
		sgx_pipe_shadow_dirty(pres);
	sgx_resource_unmap(&r->r);
}

static void sgx_pipe_texture_subdata(struct pipe_context *pc,
				     struct pipe_resource *pres, unsigned level,
				     unsigned usage, const struct pipe_box *box,
				     const void *data, unsigned stride,
				     uintptr_t layer_stride)
{
	sgx_xfer_texsub++;
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	/* The CPU's texel: every plane's, or a block's. */
	unsigned bpp = r ? sgx_resource_texel_bytes(&r->r) : 0;
	unsigned nfaces = r ? (r->r.nfaces ? r->r.nfaces : 1u) : 0u;
	unsigned bw = 1, bh = 1, z, faces, face0;
	int y;

	(void)usage;
	if (!r || !bpp || r->zfmt != PIPE_FORMAT_NONE)
		return;
	sgx_format_block(r->r.format, &bw, &bh, NULL);
	/* box->z and depth walk a cube's faces; anything else is one layer
	 * deep. A face is mapped on its own because a twiddled one has a
	 * single staging copy. */
	faces = r->r.nfaces ? (unsigned)box->depth : 1u;
	/* A volume's box->z is a slice, and it has one face. */
	face0 = r->r.nfaces ? (unsigned)box->z : 0u;
	if (face0 + faces > nfaces)
		return;
	for (z = 0; z < faces; z++) {
		uint32_t dstride = 0;
		void *p = NULL;
		const char *src = (const char *)data + (size_t)z * layer_stride;

		if (sgx_resource_map_face_level(&r->r, c->ctx.ws,
						face0 + z, level,
						&p, &dstride) !=
		    SGX_RESOURCE_OK)
			return;
		if (!dstride)
			dstride = r->r.stride;
		/* A volume's slices are the level's height apart in the
		 * staging copy; box->z and depth walk them. */
		size_t dslice = r->r.depth && level < r->r.nlevels ?
				(size_t)dstride * r->r.level[level].height : 0;
		int slices = r->r.depth ? box->depth : 1;

		sgx_dbg("subdata: face %u level %u box %d,%d,%d %dx%dx%d "
			"stride %u -> off %u\n", face0 + z, level,
			box->x, box->y, box->z, box->width, box->height,
			box->depth, dstride,
			sgx_resource_face_offset(&r->r, face0 + z, level));
		if (r->r.depth && (unsigned)box->z + (unsigned)slices >
		    r->r.level[level].depth) {
			sgx_resource_unmap_level(&r->r);
			return;
		}
		int rows = (int)((box->height + bh - 1u) / bh);

		for (y = 0; y < slices * rows; y++) {
			int sl = y / rows, yy = y % rows;
			char *row = (char *)p +
				    (size_t)(r->r.depth ? box->z + sl : 0) * dslice +
				    (size_t)(box->y / bh + yy) * dstride +
				    (size_t)(box->x / bw) * bpp;

			memcpy(row, src + (size_t)sl * layer_stride +
			       (size_t)yy * stride,
			       (size_t)((box->width + bw - 1u) / bw) * bpp);
			/* A format without alpha is stored in one that has
			 * it, and the caller's rows carry nothing useful in
			 * that byte. GL says the texture samples alpha as
			 * one, so it is written here rather than left as
			 * whatever arrived - an RGB texture blended by its
			 * source alpha vanishes otherwise. */
			if (r->no_alpha && sgx_format_has_alpha_byte(&r->r)) {
				int x;

				for (x = 0; x < (int)box->width; x++)
					row[x * 4 + 3] = (char)0xff;
			}
		}
		sgx_resource_unmap_level(&r->r);
	}
}

/* The pattern is the draw module's: its pstipple stage wraps this entry,
 * keeps the pattern and uploads it into its own texture. Nothing in the
 * hardware takes one, so there is nothing to do here. */
static void sgx_pipe_set_polygon_stipple(struct pipe_context *pc,
					 const struct pipe_poly_stipple *st)
{
	(void)pc; (void)st;
}

static void sgx_pipe_set_clip_state(struct pipe_context *pc,
				    const struct pipe_clip_state *clip)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	draw_set_clip_state(c->draw, clip);
}

static void sgx_pipe_set_min_samples(struct pipe_context *pc, unsigned n)
{
	(void)pc; (void)n;
}

/* Submit whatever the frame has accumulated. A caller that is about to look
 * at a surface has to see the draws that were meant to be in it. */
static void sgx_pipe_submit_pending_why(struct sgx_pipe_context *c,
					const char *why)
{
	if (!c->ctx.draws && !sgx_clear_pending(&c->ctx))
		return;
	{
		unsigned n = c->ctx.draws;
		int ret;

		int had_clear = sgx_clear_pending(&c->ctx);

		sgx_context_dump_ranges(&c->ctx);
		sgx_perf_note(why);
		ret = sgx_flush(&c->ctx);
		sgx_dbg("readback flush: %u draw(s), %d\n", n, ret);
		{
			const char *path = SGX_ENVS("SGX_DUMP_RT");

			if (path)
				sgx_dump_target(&c->ctx, path);
		}
		/* Only when the frame reached the hardware. A flush that
		 * dropped its frame - sgx_context_drop_frame() forgets the
		 * pending clear along with everything else - has not painted
		 * the clear the caller asked for, and turning clearing off
		 * anyway loses it silently: the next frame keeps the picture
		 * the last one left, which is the previous draw's, not the
		 * clear colour. A clear that was never painted stays owed. */
		if (!ret)
			sgx_set_clear_enable(&c->ctx, 0);
		else if (had_clear)
			sgx_request_clear(&c->ctx);
	}
}

static void sgx_pipe_submit_pending(struct sgx_pipe_context *c)
{
	sgx_pipe_submit_pending_why(c, "readback or upload");
}

/* ---- occlusion queries -------------------------------------------------
 *
 * The ISP counts, per object, into one of eight registers: ISP word B bit 3
 * enables the test and bits [2:0] name the register (EURASIA_ISPB_VISTEST and
 * EURASIA_ISPB_VISREG, sgxdefs.h:1435-1438). The registers are registers -
 * SGX535 does not define SGX_FEATURE_VISTEST_IN_MEMORY (sgxfeaturedefs.h:
 * 189-232) - so the kernel reads them when the render ends and keeps a running
 * total per open file, and a query's count is the difference between the total
 * when it began and the total when it ended. That is also what makes a query
 * survive a frame split: every split fires a render, the kernel sums each one,
 * and the difference has all of them. The vendor's microkernel keeps the same
 * running total in the client's own buffer and accumulates "after every render
 * including SPM partial renders" (3d.asm:1170-1191).
 *
 * What the count is has one caveat worth stating: the register field is named
 * COUNT and is 32 bits (sgx535defs.h:1379-1380), and the unit is a fragment
 * that passed the depth and stencil test - which is what the block it lives in
 * does - but the DDK in gfx_linux_ddk/ says so nowhere, because it ships no
 * query implementation at all. The suite's case is what settles it.
 */

/* The pool the winsys reads back and the field the ISP word encodes are the
 * same eight registers; the two layers name the count separately because
 * neither includes the other's header. */
_Static_assert(SGX_VISTEST_COUNTERS == SGX_ISP_VISTEST_REGS,
	       "the winsys and the ISP word disagree on the counter count");

/* Only what the counter can serve. A predicate is that counter tested
 * against zero; this core has no boolean mode of its own - EURASIA_ISPA_VISBOOL
 * (sgxdefs.h:1345) belongs to the in-memory form. */
static int sgx_query_servable(unsigned type)
{
	return type == PIPE_QUERY_OCCLUSION_COUNTER ||
	       type == PIPE_QUERY_OCCLUSION_PREDICATE ||
	       type == PIPE_QUERY_OCCLUSION_PREDICATE_CONSERVATIVE;
}

static struct pipe_query *sgx_pipe_create_query(struct pipe_context *pc,
						unsigned type, unsigned index)
{
	struct sgx_pipe_query *q;

	(void)pc; (void)index;
	if (!sgx_query_servable(type)) {
		/* By name, so a caller that asked for something this part
		 * cannot count is told which one rather than left with a
		 * null it has to guess about. */
		fprintf(sgx_log(), "sgx: %s is not a query this part can "
			"answer - the ISP counts fragments that passed, and "
			"nothing else\n", util_str_query_type(type, false));
		return NULL;
	}
	q = CALLOC_STRUCT(sgx_pipe_query);
	if (!q)
		return NULL;
	q->type = type;
	q->reg = -1;
	return (struct pipe_query *)q;
}

/* Give the register back. Only once the result is in hand: the count is a
 * difference of running totals, so another query taking the register before
 * this one has read its end value would add its own draws to it. */
static void sgx_query_release(struct sgx_pipe_context *c,
			      struct sgx_pipe_query *q)
{
	if (q->reg < 0)
		return;
	c->screen->vis_used &= ~(1u << q->reg);
	q->reg = -1;
}

static void sgx_pipe_destroy_query(struct pipe_context *pc,
				   struct pipe_query *pq)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_query *q = (struct sgx_pipe_query *)pq;

	if (!q)
		return;
	if (c->vis_active == q) {
		sgx_set_vistest(&c->ctx, -1);
		c->vis_active = NULL;
	}
	/* A query thrown away without its result may still have a render on
	 * the core counting into its register. Handing that register on now
	 * would give the next query a base taken before the harvest, and it
	 * would count this one's draws as well - so the frame goes and the
	 * render is drained first. */
	if (q->reg >= 0 && !q->have_result) {
		uint64_t counts[SGX_VISTEST_COUNTERS];

		sgx_pipe_submit_pending_why(c, "occlusion query dropped");
		(void)sgx_vistest_read(c->ctx.ws, 1, counts, NULL);
	}
	sgx_query_release(c, q);
	FREE(q);
}

static bool sgx_pipe_begin_query(struct pipe_context *pc, struct pipe_query *pq)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_query *q = (struct sgx_pipe_query *)pq;
	uint64_t counts[SGX_VISTEST_COUNTERS];
	unsigned r;

	if (!q)
		return false;
	/* ISP word B names one counter per object, so a draw cannot be in two
	 * queries. Refused rather than served wrong. */
	if (c->vis_active) {
		fprintf(sgx_log(), "sgx: a second occlusion query cannot begin "
			"while one is counting - the object's ISP word names "
			"one counter\n");
		return false;
	}
	if (q->reg < 0) {
		for (r = 0; r < SGX_VISTEST_COUNTERS; r++)
			if (!(c->screen->vis_used & (1u << r)))
				break;
		if (r == SGX_VISTEST_COUNTERS) {
			/* The three-bit field cannot name a ninth and two
			 * queries cannot share one, so the caller is told.
			 * A register is spoken for from begin_query until its
			 * result is collected or the query is destroyed. */
			fprintf(sgx_log(), "sgx: all %u visibility counters are "
				"in flight - this query cannot begin until one "
				"of them is read back\n",
				SGX_VISTEST_COUNTERS);
			return false;
		}
		c->screen->vis_used |= 1u << r;
		q->reg = (int)r;
	}
	/* The running total for this register cannot have moved since it was
	 * free - nothing armed it - so the base needs no drain. */
	if (sgx_vistest_read(c->ctx.ws, 0, counts, NULL)) {
		fprintf(sgx_log(), "sgx: the kernel has no visibility counter "
			"read-back; occlusion queries need one\n");
		sgx_query_release(c, q);
		return false;
	}
	q->base = counts[q->reg];
	q->result = 0;
	q->ended = 0;
	q->have_result = 0;
	c->vis_active = q;
	if (!c->query_paused)
		sgx_set_vistest(&c->ctx, q->reg);
	return true;
}

static bool sgx_pipe_end_query(struct pipe_context *pc, struct pipe_query *pq)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_query *q = (struct sgx_pipe_query *)pq;

	if (!q || c->vis_active != q)
		return false;
	sgx_set_vistest(&c->ctx, -1);
	c->vis_active = NULL;
	q->ended = 1;
	/* The counted draws have to reach the core before anything can be
	 * read back, and only a fired render moves the counters. */
	sgx_pipe_submit_pending_why(c, "occlusion query ended");
	return true;
}

static bool sgx_pipe_get_query_result(struct pipe_context *pc,
				      struct pipe_query *pq, bool wait,
				      union pipe_query_result *result)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_query *q = (struct sgx_pipe_query *)pq;
	uint64_t counts[SGX_VISTEST_COUNTERS];
	int pending = 0;

	if (!q || !result)
		return false;
	if (!q->have_result) {
		if (!q->ended || q->reg < 0)
			return false;
		/* A draw made after the query ended may still be sitting in
		 * the frame, and the frame is what the render is made of. */
		sgx_pipe_submit_pending_why(c, "occlusion query result");
		if (sgx_vistest_read(c->ctx.ws, wait, counts, &pending))
			return false;
		/* Without the drain the counts are only what has landed, so a
		 * render of ours still on the core means not yet. */
		if (!wait && pending)
			return false;
		q->result = counts[q->reg] - q->base;
		q->have_result = 1;
		sgx_query_release(c, q);
	}
	if (q->type == PIPE_QUERY_OCCLUSION_COUNTER)
		result->u64 = q->result;
	else
		result->b = q->result != 0;
	return true;
}

/* The state tracker turns counting off around draws that are not the
 * application's - a blit, the mipmap generator - and back on afterwards. The
 * query stays open; its records simply stop carrying the counter. */
static void sgx_pipe_set_active_query_state(struct pipe_context *pc, bool on)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	if (c->query_paused == !on)
		return;
	c->query_paused = !on;
	if (c->vis_active)
		sgx_set_vistest(&c->ctx, on ? c->vis_active->reg : -1);
}

static void sgx_pipe_flush_resource(struct pipe_context *pc,
				    struct pipe_resource *r)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	sgx_xfer_flushres++;
	(void)r;
	sgx_pipe_submit_pending_why(c, "upload: sgx_pipe_flush_resource");
	/* Whoever asked is about to hand this resource to something outside
	 * this driver, so a blit that has only been promised has to run. */
	sgx_twod_flush(c->ctx.ws);
}

static void sgx_pipe_invalidate_resource(struct pipe_context *pc,
					 struct pipe_resource *r)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	if (r && r == c->fb.zsbuf.texture)
		sgx_invalidate_depth(&c->ctx);
}

static void sgx_pipe_set_debug_callback(struct pipe_context *pc,
					const struct util_debug_callback *cb)
{
	(void)pc; (void)cb;
}

/* --- copies -------------------------------------------------------------
 *
 * On the CPU. Both resources are linear and mappable, and the state tracker
 * uses a blit to upload texture data, so this is on the path of every
 * glTexImage2D - but a copy the hardware could do is a copy this driver has no
 * frame for yet, and doing it slowly is better than not at all.
 */
/* Levels matter here because Mesa uploads a mip chain one level at a time
 * into a staging resource of its own and then copies it across - so a copy
 * that ignored the level would stack every level on top of level 0, which is
 * exactly what it used to do. */
static void *sgx_pipe_map_res_level(struct sgx_pipe_context *c,
				    struct pipe_resource *pres, unsigned level,
				    unsigned *stride, enum pipe_format *fmt)
{
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	uint32_t ls = 0;
	void *p = NULL;

	if (!r)
		return NULL;
	if (level >= (r->r.nlevels ? r->r.nlevels : 1u))
		level = 0;
	if (sgx_resource_map_level(&r->r, c->ctx.ws, level, &p, &ls) !=
	    SGX_RESOURCE_OK)
		return NULL;
	*stride = ls ? ls : r->r.stride;
	/* a depth or stencil surface holds what the ISP stores, whatever it is called */
	*fmt = util_format_is_depth_or_stencil(pres->format) ?
	       SGX_DEPTH_SURF_FMT : pres->format;
	return p;
}

static void sgx_res_level_size(const struct sgx_pipe_resource *r,
			       unsigned level, int *w, int *h)
{
	if (r->r.nlevels && level < r->r.nlevels) {
		*w = (int)r->r.level[level].width;
		*h = (int)r->r.level[level].height;
	} else {
		*w = (int)r->r.width;
		*h = (int)r->r.height;
	}
}

static void *sgx_pipe_map_res(struct sgx_pipe_context *c,
			      struct pipe_resource *pres, unsigned *stride,
			      enum pipe_format *fmt)
{
	return sgx_pipe_map_res_level(c, pres, 0, stride, fmt);
}

/* --- the 2D block --------------------------------------------------------
 *
 * Copies and solid fills of linear surfaces go to the SGX535's 2D engine: no
 * scene, no shader, no tiler, and nothing read through the write-combining
 * mapping. It handles the layouts a display server keeps its pixmaps in;
 * what it cannot take is refused here and takes the path it always took.
 *
 * Linear only: the engine walks rows at a byte stride and has no notion of
 * the twiddled layout. Same format only: with SRCCOPY the engine moves bits
 * and never converts, which is also why a surface the engine has no code for
 * can be copied as one with the same pixel size - the code only matters when
 * the two ends differ, and here they never do. A fill is the exception: the
 * engine converts the ARGB8888 colour word into the destination's code, so a
 * fill is only offered for the formats the code really describes.
 */
static uint32_t sgx_twod_code_of(enum sgx_format f, int fill)
{
	switch (f) {
	case SGX_FMT_A8R8G8B8:	return SGX_2D_FMT_8888ARGB;
	case SGX_FMT_R5G6B5:	return SGX_2D_FMT_565RGB;
	case SGX_FMT_A1R5G5B5:	return SGX_2D_FMT_1555ARGB;
	case SGX_FMT_A4R4G4B4:	return SGX_2D_FMT_4444ARGB;
	/* Byte-order and channel-count differences the engine never sees on
	 * a copy: four bytes are four bytes, two are two, one is one. */
	case SGX_FMT_A8B8G8R8:	return fill ? 0 : SGX_2D_FMT_8888ARGB;
	case SGX_FMT_AL88:
	case SGX_FMT_YUY2:
	case SGX_FMT_UYVY:	return fill ? 0 : SGX_2D_FMT_565RGB;
	case SGX_FMT_A8:	return fill ? 0 : SGX_2D_FMT_332RGB;
	default:		return 0;
	}
}

/* A level of a resource as the engine sees it, or 0 for one it cannot. */
static int sgx_twod_surf_of(struct pipe_resource *pres, unsigned level,
			    int fill, struct sgx_twod_surf *out,
			    unsigned *w, unsigned *h)
{
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	uint32_t code;

	if (!r || pres->target == PIPE_BUFFER || r->r.twiddled ||
	    !r->r.bound || !r->r.bo.gpu_va || r->r.bo.window != SGX_VM_SURFACE)
		return 0;
	code = sgx_twod_code_of(r->r.format, fill);
	if (!code)
		return 0;
	if (r->r.nlevels) {
		if (level >= r->r.nlevels)
			return 0;
		out->offset = r->r.level[level].offset;
		out->stride = r->r.level[level].stride;
		*w = r->r.level[level].width;
		*h = r->r.level[level].height;
	} else {
		if (level)
			return 0;
		out->offset = 0;
		out->stride = r->r.stride;
		*w = r->r.width;
		*h = r->r.height;
	}
	if (!out->stride || (out->stride & 3u) || (out->offset & 3u))
		return 0;
	out->bo = &r->r.bo;
	out->format = code;
	return 1;
}

/* Below this many bytes a copy stays on the CPU.
 *
 * It was 4096, because a job was one synchronous ioctl of about 48 us against
 * the engine's 420 MB/s and the CPU's 36 MB/s over the write-combining
 * mapping - so a glyph, a few hundred bytes, measured 25x slower on the
 * engine. A copy no longer costs an ioctl of its own: it is appended to the
 * job the winsys keeps open, and one ioctl carries the whole string. What is
 * left is the engine's own per-blit cost against a short memcpy, which is why
 * there is still a floor and why it is small. SGX_2D_MIN overrides, in bytes;
 * 0 puts everything on the engine. */
static uint64_t sgx_twod_min_bytes(void)
{
	static uint64_t min;
	static int set;

	if (!set) {
		const char *e = getenv("SGX_2D_MIN");

		min = e && *e ? strtoull(e, NULL, 0) : 256u;
		set = 1;
	}
	return min;
}

/* Nonzero once the copy is done on the engine. Zero means the caller takes
 * its usual path; a job the kernel refused or lost also lands there, since
 * the CPU copy that follows writes the whole rectangle again. */
static int sgx_pipe_twod_copy(struct sgx_pipe_context *c,
			      struct pipe_resource *dst, unsigned dst_level,
			      unsigned dstx, unsigned dsty,
			      struct pipe_resource *src, unsigned src_level,
			      const struct pipe_box *box)
{
	struct sgx_twod_surf d, s;
	unsigned dw, dh, sw, sh;
	int ret;

	/* Everything that can be decided from the arguments comes first, and
	 * nothing above the last of them may have an effect the caller would
	 * notice - a copy the engine will not take has to cost what it cost
	 * before the engine existed, which is nothing. sgx_twod_available()
	 * is below them because the first call to it asks the kernel. */
	if (dst->format != src->format || box->depth != 1 || box->z ||
	    box->width <= 0 || box->height <= 0 || box->x < 0 || box->y < 0)
		return sgx_twod_no(SGX_TWOD_FORMAT);
	if (!sgx_twod_surf_of(dst, dst_level, 0, &d, &dw, &dh) ||
	    !sgx_twod_surf_of(src, src_level, 0, &s, &sw, &sh))
		return sgx_twod_no(SGX_TWOD_SURF);
	if (dstx + box->width > dw || dsty + box->height > dh ||
	    (unsigned)box->x + box->width > sw ||
	    (unsigned)box->y + box->height > sh)
		return sgx_twod_no(SGX_TWOD_BOUNDS);
	if ((uint64_t)box->width * box->height *
	    util_format_get_blocksize(dst->format) < sgx_twod_min_bytes())
		return sgx_twod_no(SGX_TWOD_SMALL);
	if (SGX_ENVS("SGX_NO_2D") || !sgx_twod_available(c->ctx.ws))
		return sgx_twod_no(SGX_TWOD_OFF);
	/* The draws accumulated so far are meant to have happened before this
	 * copy, and the kernel drains the render they become before it runs
	 * the job - so nothing here waits on its own. */
	sgx_pipe_submit_pending_why(c, "upload: sgx_pipe_twod_copy");
	/* Appended, not run: the winsys hands the job over when something has
	 * to see it. Refused here means the caller takes its usual path, so
	 * everything that could refuse the job is tested at this point - once
	 * it is in the job there is no falling back. */
	ret = sgx_twod_queue_copy(c->ctx.ws, &d, (int)dstx, (int)dsty, &s,
				  box->x, box->y, box->width, box->height);
	if (ret) {
		sgx_dbg("2D copy not offered: %d\n", ret);
		return sgx_twod_no(SGX_TWOD_REFUSED);
	}
	sgx_twod_why[SGX_TWOD_TOOK]++;
	/* Kept open only when the caller has asked for it. The queue is what
	 * makes a job cost one ioctl for a whole string of copies, and it is
	 * worth having - but a queued copy is the same unverifiable promise
	 * the fill above refuses to make, and two rounds of blank rectangles
	 * came of promises. SGX_2D_BATCH=1 opens the job; the default runs
	 * each copy before returning, which is what the caller believes
	 * happened. */
	if (!SGX_ENVS("SGX_2D_BATCH")) {
		ret = sgx_twod_flush(c->ctx.ws);
		if (ret) {
			fprintf(sgx_log(), "sgx: a 2D copy of %dx%d was "
				"refused (%d); copying on the CPU instead\n",
				box->width, box->height, ret);
			return sgx_twod_no(SGX_TWOD_REFUSED);
		}
	}
	sgx_dbg("2D copy: %dx%d from %d,%d to %u,%u, level %u->%u %s\n",
		box->width, box->height, box->x, box->y, dstx, dsty, src_level,
		dst_level, SGX_ENVS("SGX_2D_BATCH") ? "queued" : "done");
	return 1;
}

/* The engine takes its colour as ARGB8888 and converts to the destination's
 * code; a surface stored the other way round has to be told so. */
static uint32_t sgx_twod_colour(enum sgx_format f,
				const union pipe_color_union *color)
{
	uint32_t r = (uint32_t)(CLAMP(color->f[0], 0.0f, 1.0f) * 255.0f + 0.5f);
	uint32_t g = (uint32_t)(CLAMP(color->f[1], 0.0f, 1.0f) * 255.0f + 0.5f);
	uint32_t b = (uint32_t)(CLAMP(color->f[2], 0.0f, 1.0f) * 255.0f + 0.5f);
	uint32_t a = (uint32_t)(CLAMP(color->f[3], 0.0f, 1.0f) * 255.0f + 0.5f);

	(void)f;
	return a << 24 | r << 16 | g << 8 | b;
}

static int sgx_pipe_twod_fill(struct sgx_pipe_context *c,
			      struct pipe_surface *dst,
			      const union pipe_color_union *color,
			      unsigned x, unsigned y, unsigned w, unsigned h)
{
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)dst->texture;
	struct sgx_twod_surf d;
	unsigned dw, dh;
	int ret;

	/* The arguments first, the kernel last: see sgx_pipe_twod_copy(). */
	if (!w || !h)
		return 0;
	if (!sgx_twod_surf_of(dst->texture, dst->level, 1, &d, &dw, &dh))
		return 0;
	if (x + w > dw || y + h > dh || dst->first_layer)
		return 0;
	if (SGX_ENVS("SGX_NO_2D") || !sgx_twod_available(c->ctx.ws))
		return 0;
	/* The draws the caller has accumulated are meant to have happened
	 * before this clear, so they go first - on this path and on the CPU
	 * one below it, which makes the same call for the same reason. It is
	 * not the engine's requirement: it is what "clear this surface now"
	 * means when there is a frame open on the same surface, and leaving
	 * it out puts the fill under the drawing it was meant to precede.
	 * That is how twm's menu lost its text once already.
	 *
	 * Below the refusals, so a clear the engine will not take does not
	 * pay for it here - it pays for it once, in the CPU path. */
	sgx_pipe_submit_pending_why(c, "upload: sgx_pipe_twod_fill");
	ret = sgx_twod_queue_fill(c->ctx.ws, &d, (int)x, (int)y, (int)w,
				  (int)h, sgx_twod_colour(r->r.format, color));
	if (ret) {
		sgx_dbg("2D fill not offered: %d\n", ret);
		return 0;
	}
	/* Run it now, and say it was done only if it was.
	 *
	 * A queued blit is a promise, and the caller of a clear has no way to
	 * find out later that the promise was broken: it returns believing
	 * the surface is cleared, and if the job is refused - or simply never
	 * closed - the surface keeps whatever it held, which for a fresh
	 * pixmap is black. That is a promise the caller cannot check, so it
	 * is not made. The fallback below is still available at this instant,
	 * because nothing has moved between the queue and here; a moment
	 * later it would not be.
	 *
	 * Clears are rare next to copies - one in several hundred flushes on
	 * a display server - so the ioctl this costs is not the cost the open
	 * job was opened to avoid. */
	ret = sgx_twod_flush(c->ctx.ws);
	if (ret) {
		fprintf(sgx_log(), "sgx: a 2D fill of %ux%u was refused (%d); "
			"clearing on the CPU instead\n", w, h, ret);
		return 0;
	}
	sgx_dbg("2D fill: %ux%u at %u,%u done\n", w, h, x, y);
	return 1;
}

/* pipe_context::clear_render_target. The engine when it can; otherwise the
 * CPU through the level's mapping, the way the copy below does it. Mesa's
 * util_clear_render_target() would do the same map-and-fill, but through a
 * transfer of the whole surface. */
static void sgx_pipe_clear_render_target(struct pipe_context *pc,
					 struct pipe_surface *dst,
					 const union pipe_color_union *color,
					 unsigned dstx, unsigned dsty,
					 unsigned width, unsigned height,
					 bool render_condition_enabled)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)dst->texture;
	unsigned stride = 0;
	enum pipe_format fmt = PIPE_FORMAT_NONE;
	void *p;

	(void)render_condition_enabled;
	if (!r || !width || !height)
		return;
	if (sgx_pipe_twod_fill(c, dst, color, dstx, dsty, width, height))
		return;
	sgx_pipe_submit_pending_why(c, "upload: sgx_pipe_clear_render_target");
	sgx_wait_idle(c->ctx.ws);
	p = sgx_pipe_map_res_level(c, dst->texture, dst->level, &stride, &fmt);
	if (!p) {
		/* Loud. Mesa has no fallback behind this hook - before the
		 * driver had one at all, the state tracker cleared with a
		 * draw of its own - so a quiet return here is a surface the
		 * caller believes cleared and nothing cleared. */
		fprintf(sgx_log(), "sgx: clear_render_target: the surface "
			"would not map; it has NOT been cleared\n");
		return;
	}
	if (dst->level < (r->r.nlevels ? r->r.nlevels : 1u)) {
		unsigned lw = r->r.nlevels ? r->r.level[dst->level].width : r->r.width;
		unsigned lh = r->r.nlevels ? r->r.level[dst->level].height : r->r.height;

		if (dstx < lw && dsty < lh) {
			union util_color uc;

			if (width > lw - dstx)
				width = lw - dstx;
			if (height > lh - dsty)
				height = lh - dsty;
			util_pack_color(color->f, dst->format, &uc);
			util_fill_rect(p, dst->format, stride, dstx, dsty, width,
				       height, &uc);
			if (SGX_ENVS("SGX_CLEAR_TRACE"))
				fprintf(sgx_log(), "sgx: cpu clear: %ux%u at "
					"%u,%u level %ux%u stride %u rgba "
					"%.3f %.3f %.3f %.3f\n", width, height,
					dstx, dsty, lw, lh, stride,
					color->f[0], color->f[1], color->f[2],
					color->f[3]);
		} else {
			fprintf(sgx_log(), "sgx: clear_render_target: %u,%u is "
				"outside the %ux%u level; it has NOT been "
				"cleared\n", dstx, dsty, lw, lh);
		}
	} else {
		fprintf(sgx_log(), "sgx: clear_render_target: level %u of %u "
			"does not exist; it has NOT been cleared\n",
			dst->level, r->r.nlevels);
	}
	sgx_resource_unmap_level(&r->r);
}

/* What the caller had bound, handed to the blitter so it can put it back
 * after binding its own. The blitter restores from these; the driver keeps
 * them for no other reason. */
static void sgx_blitter_save(struct sgx_pipe_context *c)
{
	util_blitter_save_blend(c->blitter, c->cur_blend);
	util_blitter_save_depth_stencil_alpha(c->blitter, c->cur_dsa);
	util_blitter_save_stencil_ref(c->blitter, &c->stencil_ref);
	util_blitter_save_rasterizer(c->blitter, c->cur_rast);
	util_blitter_save_fragment_shader(c->blitter, c->pipe_fs);
	util_blitter_save_vertex_shader(c->blitter, c->vs);
	util_blitter_save_vertex_elements(c->blitter, c->velems);
	util_blitter_save_viewport(c->blitter, &c->viewport);
	util_blitter_save_scissor(c->blitter, &c->scissor_state);
	util_blitter_save_framebuffer(c->blitter, &c->fb);
	util_blitter_save_fragment_sampler_states(c->blitter,
						  c->ncur_samplers,
						  c->cur_samplers);
	util_blitter_save_fragment_sampler_views(c->blitter, c->ncur_views,
						 c->cur_views);
	util_blitter_save_vertex_buffers(c->blitter, c->vb, c->nvb);
	util_blitter_save_fragment_constant_buffer_slot(c->blitter,
							&c->cur_fs_cb);
}

static void sgx_pipe_bind_fs_outer(struct pipe_context *pc, void *fs)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	c->pipe_fs = fs;
	c->stage_bind_fs(pc, fs);
}

static void sgx_pipe_delete_fs_outer(struct pipe_context *pc, void *fs)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	if (c->pipe_fs == fs)
		c->pipe_fs = NULL;
	c->stage_delete_fs(pc, fs);
}

static void sgx_pipe_resource_copy_region(struct pipe_context *pc,
					  struct pipe_resource *dst,
					  unsigned dst_level, unsigned dstx,
					  unsigned dsty, unsigned dstz,
					  struct pipe_resource *src,
					  unsigned src_level,
					  const struct pipe_box *box)
{
	/* The copy writes the object behind dst, so any cached copy of it is
	 * out of date. */
	sgx_pipe_shadow_dirty(dst);
	sgx_xfer_copy++;
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned ds = 0, ss = 0;
	enum pipe_format df = PIPE_FORMAT_NONE, sf = PIPE_FORMAT_NONE;
	void *dp, *sp;

	(void)dstz;
	/* The 2D block first: a copy it can take costs no scene, no shader
	 * and no tiler, and it never disturbs the frame the caller has open. */
	if (!dstz && sgx_pipe_twod_copy(c, dst, dst_level, dstx, dsty, src,
					src_level, box))
		return;
	/* On the part, as a textured draw, whenever it can be. The path below
	 * is a CPU copy, and the CPU reads this memory through a
	 * write-combining mapping - which is an order of magnitude slower than
	 * a cached read, and is what made a window move take seconds: 86% of
	 * the server's time went to util_copy_rect while the core sat idle.
	 *
	 * Linear surfaces of one format only. A twiddled level has no row
	 * order - the CPU path goes through a map that knows the swizzle - and
	 * a copy that also converts is not a copy: taking those broke every
	 * texture test, which is what a texture upload is, a 32x32 from one
	 * format into another. util_blitter_is_copy_supported() accepts both;
	 * the hardware here does not. What is left is the case that matters,
	 * a surface copied to a surface like it, which is every window move
	 * and every scroll.
	 *
	 * Not depth or stencil: the blitter writes those from the fragment
	 * program, which the part does not, so the copy left nothing.
	 *
	 * in_blit stops the recursion: the blitter draws, the draw flushes,
	 * and a flush can want a copy of its own. */
	if (c->blitter && !c->in_blit && !SGX_ENVS("SGX_NO_GPU_COPY") &&
	    dst->target != PIPE_BUFFER && src->target != PIPE_BUFFER &&
	    !((struct sgx_pipe_resource *)dst)->r.twiddled &&
	    !((struct sgx_pipe_resource *)src)->r.twiddled &&
	    dst->format == src->format &&
	    !util_format_is_depth_or_stencil(dst->format) &&
	    util_blitter_is_copy_supported(c->blitter, dst, src)) {
		/* The caller's frame goes first. A frame carries one render
		 * target and one set of state, and the blit is a draw into a
		 * different target - joining what the caller has open mixes
		 * the two, which took out even the shader cases that sample
		 * nothing. */
		sgx_dbg("gpu copy: %ux%u+%d+%d -> +%u+%u, dst fmt %u tw %u, "
			"src fmt %u tw %u\n", box->width, box->height, box->x,
			box->y, dstx, dsty, (unsigned)dst->format,
			((struct sgx_pipe_resource *)dst)->r.twiddled,
			(unsigned)src->format,
			((struct sgx_pipe_resource *)src)->r.twiddled);
		c->in_blit = 1;
		sgx_pipe_submit_pending_why(c, "upload: sgx_pipe_resource_copy_region");
		sgx_blitter_save(c);
		util_blitter_copy_texture(c->blitter, dst, dst_level, dstx,
					  dsty, dstz, src, src_level, box);
		c->in_blit = 0;
		return;
	}
	/* This copy is done by the CPU, so the frame the caller has been
	 * building has to have happened first. sgx_resource_map() waits for
	 * what is already submitted, which is not the same thing: draws sit
	 * accumulated until something flushes them, and reading the source
	 * before that copies the surface as it was without them.
	 *
	 * That is how twm's menu lost its text. The X server rendered the
	 * menu into its own pixmap - correctly, the pixmap dumps show every
	 * glyph - and then copied it to the screen with a CopyArea, which
	 * lands here. The glyphs were still pending, so what reached the
	 * screen was the background fill that had been flushed earlier. */
	/* Not between two buffers: every draw takes its vertices, indices and
	 * constants out of them on the CPU when it is made, and no render
	 * reads one, so neither the frame nor the part has anything to finish.
	 * ioquake3 opengl1 copied a buffer 255 times in 319 frames, and each
	 * drained the render the overlapped tiler was meant to hide. */
	if (dst->target != PIPE_BUFFER || src->target != PIPE_BUFFER) {
		sgx_pipe_submit_pending_why(c,
			"upload: sgx_pipe_resource_copy_region");
		sgx_wait_idle(c->ctx.ws);
	}
	dp = sgx_pipe_map_res_level(c, dst, dst_level, &ds, &df);
	sp = sgx_pipe_map_res_level(c, src, src_level, &ss, &sf);
	sgx_dbg("copy: level %u->%u, %dx%d from %d,%d to %u,%u, stride %u->%u, "
		"%s res\n", src_level, dst_level, box->width, box->height,
		box->x, box->y, dstx, dsty, ss, ds,
		src == dst ? "same" : "two");
	if (!dp || !sp) {
		sgx_dbg("copy: a resource would not map\n");
		goto out;
	}
	if (dst->target == PIPE_BUFFER || src->target == PIPE_BUFFER) {
		unsigned bytes = box->width;

		/* A buffer's width0 is its size in bytes, and box->width here
		 * is a byte count the caller chose. Unchecked, this overwrites
		 * the heap past either mapping. */
		if ((size_t)dstx + bytes > dst->width0 ||
		    (size_t)box->x + bytes > src->width0) {
			sgx_dbg("copy: %u byte(s) at %u/%d is past the %u/%u "
				"the buffers hold\n", bytes, dstx, box->x,
				dst->width0, src->width0);
			goto out;
		}
		memcpy((char *)dp + dstx, (const char *)sp + box->x, bytes);
		goto out;
	}
	if (!util_format_translate(df, dp, ds, dstx, dsty,
				   sf, sp, ss, box->x, box->y,
				   box->width, box->height))
		sgx_dbg("copy: %s to %s is not a conversion util_format has\n",
			util_format_short_name(sf), util_format_short_name(df));
	/* What landed, read back out of the destination: a copy that names the
	 * right rectangle says nothing about the bytes in it. */
	if (SGX_ENVS("SGX_DUMP_COPY") && box->height > 4) {
		const uint32_t *row = (const uint32_t *)((const char *)dp +
					(size_t)(dsty + box->height / 2) * ds) +
				      dstx;
		unsigned q;

		fprintf(sgx_log(), "sgx: copy %s->%s %dx%d to %u,%u mid row:",
			util_format_short_name(sf), util_format_short_name(df),
			box->width, box->height, dstx, dsty);
		for (q = 0; q < (unsigned)box->width && q < 8; q++)
			fprintf(sgx_log(), " %08x", row[q]);
		fprintf(sgx_log(), "\n");
	}
out:
	/* The twiddle happens on unmap, so the destination has to be released
	 * through the level-aware path or the copy never reaches the object. */
	if (sp)
		sgx_resource_unmap_level(&((struct sgx_pipe_resource *)src)->r);
	if (dp)
		sgx_resource_unmap_level(&((struct sgx_pipe_resource *)dst)->r);
}

/* A blit the part can draw: the source sampled, the destination a linear
 * render target. A depth blit would go as the raw 32-bit words it is - a
 * depth surface is sampled as BGRA and put back together in the shader, so a
 * nearest BGRA copy moves every bit - for ioquake3's per-frame flipped depth
 * copy, 3.6 MB read back through write-combining memory on the CPU. */
static int sgx_pipe_blit_gpu(struct sgx_pipe_context *c,
			     const struct pipe_blit_info *info)
{
	const struct sgx_pipe_resource *sr =
		(const struct sgx_pipe_resource *)info->src.resource;
	const struct sgx_pipe_resource *dr =
		(const struct sgx_pipe_resource *)info->dst.resource;
	struct pipe_blit_info b = *info;
	int zs = util_format_is_depth_or_stencil(info->src.format) ||
		 util_format_is_depth_or_stencil(info->dst.format);

	if (!c->blitter || c->in_blit || SGX_ENVS("SGX_NO_GPU_BLIT") ||
	    info->src.resource->target == PIPE_BUFFER ||
	    info->dst.resource->target == PIPE_BUFFER ||
	    sr->r.twiddled || dr->r.twiddled ||
	    info->scissor_enable || info->render_condition_enable ||
	    info->dst.box.width <= 0 || info->dst.box.height <= 0)
		return 0;
	/* Only between surfaces made to be drawn to. A texture upload is a
	 * blit too, from a staging copy in another format, and converting on
	 * the part broke every texture test and recovered the core. */
	/* Opt-in: ioquake3's flipped depth copy drawn this way leaves every
	 * render unfinished and the core recovered, cause not yet found */
	if (zs) {
		if (!SGX_ENVS("SGX_GPU_DEPTH_BLIT") ||
		    !util_format_is_depth_or_stencil(info->src.format) ||
		    !util_format_is_depth_or_stencil(info->dst.format) ||
		    util_format_get_blocksize(info->src.format) != 4 ||
		    util_format_get_blocksize(info->dst.format) != 4 ||
		    !(info->dst.resource->bind & PIPE_BIND_DEPTH_STENCIL))
			return 0;
		b.src.format = PIPE_FORMAT_B8G8R8A8_UNORM;
		b.dst.format = PIPE_FORMAT_B8G8R8A8_UNORM;
		b.mask = PIPE_MASK_RGBA;
		b.filter = PIPE_TEX_FILTER_NEAREST;
	} else if (info->mask != PIPE_MASK_RGBA ||
		   !(info->dst.resource->bind & PIPE_BIND_RENDER_TARGET) ||
		   (info->src.format != info->dst.format &&
		    !(info->src.resource->bind & PIPE_BIND_RENDER_TARGET))) {
		/* a format conversion only from a surface drawn to, as a
		 * half-float scene copied to the window is; an upload's
		 * staging copy converts on the CPU */
		return 0;
	}
	if (!util_blitter_is_blit_supported(c->blitter, &b))
		return 0;
	sgx_dbg("gpu blit: %s %dx%d -> %s %dx%d%s\n",
		util_format_short_name(info->src.format), info->src.box.width,
		info->src.box.height, util_format_short_name(info->dst.format),
		info->dst.box.width, info->dst.box.height,
		zs ? " (as raw words)" : "");
	((struct sgx_pipe_resource *)info->dst.resource)->r.stage_valid = 0;
	c->in_blit = 1;
	sgx_pipe_submit_pending_why(c, "blit");
	sgx_blitter_save(c);
	util_blitter_blit(c->blitter, &b, NULL);
	c->in_blit = 0;
	return 1;
}

/* One destination pixel of a linear blit: the four source texels around its
 * centre, clamped to the source level as a sampler clamps to edge. */
static void sgx_blit_linear_px(enum pipe_format df, void *dp, unsigned ds,
			       int x, int y, enum pipe_format sf,
			       const void *sp, unsigned ss, int sw, int sh,
			       const struct pipe_box *sb,
			       const struct pipe_box *db)
{
	unsigned bs = util_format_get_blocksize(sf);
	double fx = sb->x + ((double)(x - db->x) + 0.5) * sb->width /
		    db->width - 0.5;
	double fy = sb->y + ((double)(y - db->y) + 0.5) * sb->height /
		    db->height - 0.5;
	int ix = (int)floor(fx), iy = (int)floor(fy), i, k;
	float ax = (float)(fx - ix), ay = (float)(fy - iy), t[4][4], o[4];

	for (i = 0; i < 4; i++) {
		int tx = CLAMP(ix + (i & 1), 0, sw - 1);
		int ty = CLAMP(iy + (i >> 1), 0, sh - 1);

		util_format_unpack_rgba(sf, t[i], (const char *)sp +
					(size_t)ty * ss + (size_t)tx * bs, 1);
	}
	for (k = 0; k < 4; k++)
		o[k] = (t[0][k] * (1 - ax) + t[1][k] * ax) * (1 - ay) +
		       (t[2][k] * (1 - ax) + t[3][k] * ax) * ay;
	util_format_pack_rgba(df, (char *)dp + (size_t)y * ds +
			      (size_t)x * util_format_get_blocksize(df), o, 1);
}

static void sgx_pipe_blit(struct pipe_context *pc,
			  const struct pipe_blit_info *info)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned ds = 0, ss = 0;
	enum pipe_format df = PIPE_FORMAT_NONE, sf = PIPE_FORMAT_NONE;
	void *dp, *sp;
	int x, y;

	if (SGX_ENVS("SGX_BLIT_TRACE"))
		fprintf(sgx_log(), "sgx: blit %s %dx%d lvl %u tw %u -> %s %dx%d "
			"lvl %u tw %u, mask %x filter %u\n",
			util_format_short_name(info->src.format),
			info->src.box.width, info->src.box.height,
			info->src.level,
			((struct sgx_pipe_resource *)info->src.resource)->r.twiddled,
			util_format_short_name(info->dst.format),
			info->dst.box.width, info->dst.box.height,
			info->dst.level,
			((struct sgx_pipe_resource *)info->dst.resource)->r.twiddled,
			info->mask, info->filter);
	if (sgx_pipe_blit_gpu(c, info))
		return;
	/* a plain copy only without scissor, mask, conversion or out-of-bounds boxes */
	if (util_can_blit_via_copy_region(info, false, false)) {
		sgx_pipe_resource_copy_region(pc, info->dst.resource,
					      info->dst.level, info->dst.box.x,
					      info->dst.box.y, info->dst.box.z,
					      info->src.resource,
					      info->src.level, &info->src.box);
		return;
	}
	/* Scaled, flipped, clipped, masked or converting, so each destination
	 * pixel is sampled rather than copied, nearest or bilinear as asked.
	 * ioquake3's opengl2 renderer lands here every frame with its depth
	 * buffer flipped upside down, 1280x-720: a translate per pixel made
	 * that 2.6 s a frame, so a row whose width is unchanged goes in one. */
	/* The CPU reads it, so the draws still pending have to land first */
	sgx_pipe_submit_pending_why(c, "blit");
	sgx_wait_idle(c->ctx.ws);
	dp = sgx_pipe_map_res_level(c, info->dst.resource, info->dst.level,
				    &ds, &df);
	sp = sgx_pipe_map_res_level(c, info->src.resource, info->src.level,
				    &ss, &sf);
	if (!dp || !sp) {
		sgx_dbg("blit: a resource would not map\n");
		goto out;
	}
	{
		const struct pipe_box *sb = &info->src.box, *db = &info->dst.box;
		struct sgx_pipe_resource *sr =
			(struct sgx_pipe_resource *)info->src.resource;
		struct sgx_pipe_resource *dr =
			(struct sgx_pipe_resource *)info->dst.resource;
		int zs = util_format_is_depth_or_stencil(info->dst.format);
		/* the stored Z24S8 word: depth in [23:0], stencil above */
		uint32_t zkeep = ((info->mask & PIPE_MASK_Z) ? 0u : 0x00ffffffu) |
				 ((info->mask & PIPE_MASK_S) ? 0u : 0xff000000u);
		enum pipe_format bdf = zs ? df : info->dst.format;
		enum pipe_format bsf = zs ? sf : info->src.format;
		int sw, sh, dw, dh, x0, y0, x1, y1;
		int lin = info->filter == PIPE_TEX_FILTER_LINEAR && !zs &&
			  (sb->width != db->width || sb->height != db->height) &&
			  !util_format_is_pure_integer(bsf) &&
			  util_format_get_blockwidth(bsf) == 1 &&
			  util_format_get_blockheight(bsf) == 1;

		/* Mesa passes the unclipped boxes and clips with the scissor */
		sgx_res_level_size(dr, info->dst.level, &dw, &dh);
		sgx_res_level_size(sr, info->src.level, &sw, &sh);
		x0 = MAX2(db->x, 0);
		y0 = MAX2(db->y, 0);
		x1 = MIN2(db->x + db->width, dw);
		y1 = MIN2(db->y + db->height, dh);
		if (info->scissor_enable) {
			x0 = MAX2(x0, (int)info->scissor.minx);
			y0 = MAX2(y0, (int)info->scissor.miny);
			x1 = MIN2(x1, (int)info->scissor.maxx);
			y1 = MIN2(y1, (int)info->scissor.maxy);
		}
		if (zs != util_format_is_depth_or_stencil(info->src.format) ||
		    (zs && util_format_get_blocksize(df) !=
			   util_format_get_blocksize(sf)))
			x1 = x0;
		for (y = y0; y < y1; y++) {
			/* Pixel centres, so a flipped box starts at its last row */
			int sy = sb->y + (int)floor(((double)(y - db->y) + 0.5) *
						    sb->height / db->height);

			if (sy < 0 || sy >= sh)
				continue;
			for (x = x0; x < x1; ) {
				int sx = sb->x + (int)floor(((double)(x - db->x) +
							     0.5) * sb->width /
							    db->width);
				int n = 1;

				if (sx < 0 || sx >= sw) {
					x++;
					continue;
				}
				/* unscaled: the whole run inside the source at once */
				if (sb->width == db->width)
					n = MIN2(x1 - x, sw - sx);
				if (lin) {
					sgx_blit_linear_px(bdf, dp, ds, x, y, bsf,
							   sp, ss, sw, sh, sb, db);
				} else if (zs) {
					uint32_t *d = (uint32_t *)((char *)dp +
						(size_t)y * ds) + x;
					const uint32_t *sv =
						(const uint32_t *)((const char *)sp +
						(size_t)sy * ss) + sx;
					int k;

					for (k = 0; k < n; k++)
						d[k] = (d[k] & zkeep) |
						       (sv[k] & ~zkeep);
				} else {
					util_format_translate(bdf, dp, ds, x, y,
							      bsf, sp, ss, sx,
							      sy, n, 1);
				}
				x += n;
			}
		}
	}
out:
	if (sp)
		sgx_resource_unmap_level(&((struct sgx_pipe_resource *)info->src.resource)->r);
	if (dp)
		sgx_resource_unmap_level(&((struct sgx_pipe_resource *)info->dst.resource)->r);
}

/* The channels of a texel, for the reduction below: where each sits in the
 * little-endian texel and how wide it is. Every channel is averaged on its
 * own, which is what a box filter is; the eight-bit formats are one byte a
 * channel and the sixteen-bit ones are unpacked from their fields. Zero
 * channels is a format the filter does not know, which the caller refuses. */
struct sgx_channel { unsigned char shift, bits; };

static unsigned sgx_texel_channels(enum sgx_format fmt,
				   struct sgx_channel ch[4])
{
	static const struct sgx_channel c8[4] = {
		{ 0, 8 }, { 8, 8 }, { 16, 8 }, { 24, 8 } };
	static const struct sgx_channel c565[3] = {
		{ 0, 5 }, { 5, 6 }, { 11, 5 } };
	static const struct sgx_channel c1555[4] = {
		{ 0, 5 }, { 5, 5 }, { 10, 5 }, { 15, 1 } };
	static const struct sgx_channel c4444[4] = {
		{ 0, 4 }, { 4, 4 }, { 8, 4 }, { 12, 4 } };
	unsigned n;

	switch (fmt) {
	case SGX_FMT_A8:	n = 1; memcpy(ch, c8, sizeof *ch * n); return n;
	case SGX_FMT_AL88:	n = 2; memcpy(ch, c8, sizeof *ch * n); return n;
	case SGX_FMT_A8R8G8B8:
	case SGX_FMT_A8B8G8R8:	n = 4; memcpy(ch, c8, sizeof *ch * n); return n;
	case SGX_FMT_R5G6B5:	n = 3; memcpy(ch, c565, sizeof c565); return n;
	case SGX_FMT_A1R5G5B5:	n = 4; memcpy(ch, c1555, sizeof c1555); return n;
	case SGX_FMT_A4R4G4B4:	n = 4; memcpy(ch, c4444, sizeof c4444); return n;
	default:		return 0;
	}
}

static uint32_t sgx_texel_load(const unsigned char *p, unsigned bpp)
{
	uint32_t v = 0;
	unsigned i;

	for (i = 0; i < bpp; i++)
		v |= (uint32_t)p[i] << (8u * i);
	return v;
}

static void sgx_texel_store(unsigned char *p, unsigned bpp, uint32_t v)
{
	unsigned i;

	for (i = 0; i < bpp; i++)
		p[i] = (unsigned char)(v >> (8u * i));
}

/* One level from the one above it: each texel the rounded mean of the 2x2
 * block it covers, which is the box filter glGenerateMipmap is specified to
 * produce and the vendor's own CPU path (opengles2/makemips.c:244-250,
 * (sum + 2) >> 2). A source side that is not twice the destination's -
 * an odd size, or a side already at one - clamps the block to what exists. */
static void sgx_reduce_level(unsigned char *dst, uint32_t dstride,
			     unsigned dw, unsigned dh,
			     const unsigned char *src, uint32_t sstride,
			     unsigned sw, unsigned sh, unsigned bpp,
			     const struct sgx_channel *ch, unsigned nch)
{
	unsigned x, y, k;

	for (y = 0; y < dh; y++) {
		for (x = 0; x < dw; x++) {
			unsigned x0 = x * 2 < sw ? x * 2 : sw - 1;
			unsigned y0 = y * 2 < sh ? y * 2 : sh - 1;
			unsigned x1 = x0 + 1 < sw ? x0 + 1 : x0;
			unsigned y1 = y0 + 1 < sh ? y0 + 1 : y0;
			uint32_t t[4], o = 0;

			t[0] = sgx_texel_load(src + (size_t)y0 * sstride +
					      (size_t)x0 * bpp, bpp);
			t[1] = sgx_texel_load(src + (size_t)y0 * sstride +
					      (size_t)x1 * bpp, bpp);
			t[2] = sgx_texel_load(src + (size_t)y1 * sstride +
					      (size_t)x0 * bpp, bpp);
			t[3] = sgx_texel_load(src + (size_t)y1 * sstride +
					      (size_t)x1 * bpp, bpp);
			for (k = 0; k < nch; k++) {
				uint32_t m = (1u << ch[k].bits) - 1u, v = 0;
				unsigned i;

				for (i = 0; i < 4; i++)
					v += (t[i] >> ch[k].shift) & m;
				o |= ((v + 2u) / 4u) << ch[k].shift;
			}
			sgx_texel_store(dst + (size_t)y * dstride +
					(size_t)x * bpp, bpp, o);
		}
	}
}

/* Mesa asks the driver first and only falls back to its own path if this
 * returns false - and its fallback wants to render into each level, which this
 * driver cannot do for a twiddled surface. The vendor reduces on the transfer
 * queue where it can and on the CPU where it cannot (opengles2/makemips.c:
 * HardwareMakeTextureMipmapLevels, MakeMapLevel8/16/32bpp); this driver has no
 * transfer queue, and the CPU path is what glGenerateMipmap is specified to
 * produce. Every face of a cube, since each is a chain of its own. */
static bool sgx_pipe_generate_mipmap(struct pipe_context *pc,
				     struct pipe_resource *pres,
				     enum pipe_format format,
				     unsigned base_level, unsigned last_level,
				     unsigned first_layer, unsigned last_layer)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	unsigned bpp = sgx_format_bytes(r ? r->r.format : SGX_FMT_NONE);
	struct sgx_channel ch[4];
	unsigned nch, l, f, faces;

	(void)format;
	if (!r || !bpp || !r->r.nlevels || last_level >= r->r.nlevels)
		return false;
	/* A linear level can be rendered into, so the part reduces each from
	 * the one above: a bilinear sample at the centre of a level's texel
	 * is the mean of the 2x2 block under it. SGX_CPU_GENMIP reduces here
	 * instead. */
	if (!r->r.twiddled && !r->r.depth && c->blitter && !c->in_blit &&
	    (pres->bind & PIPE_BIND_RENDER_TARGET) &&
	    pres->target != PIPE_TEXTURE_3D &&
	    !SGX_ENVS("SGX_CPU_GENMIP") &&
	    pc->screen->is_format_supported(pc->screen, format, pres->target,
					    0, 0, PIPE_BIND_RENDER_TARGET |
					    PIPE_BIND_SAMPLER_VIEW)) {
		c->in_blit = 1;
		sgx_pipe_submit_pending_why(c, "mipmap");
		sgx_blitter_save(c);
		util_blitter_generate_mipmap(c->blitter, pres, format,
					     base_level, last_level,
					     first_layer, last_layer);
		c->in_blit = 0;
		sgx_dbg("genmip: levels %u..%u of %ux%u on the part\n",
			base_level + 1u, last_level, r->r.width, r->r.height);
		return true;
	}
	/* A format the filter cannot take apart is refused so Mesa does it,
	 * and so is a volume: the reduction here is a 2D one. */
	nch = sgx_texel_channels(r->r.format, ch);
	if (!nch || r->r.depth)
		return false;
	faces = r->r.nfaces ? r->r.nfaces : 1u;
	if (first_layer >= faces || last_layer >= faces ||
	    last_layer < first_layer)
		return false;

	for (f = first_layer; f <= last_layer; f++) {
		for (l = base_level + 1; l <= last_level; l++) {
			unsigned char *src = NULL, *dst = NULL, *keep;
			uint32_t sstride = 0, dstride = 0;
			unsigned sw, sh;

			/* One level at a time, and the source unmapped
			 * before the destination is mapped: a twiddled
			 * resource has one staging buffer, so holding both
			 * at once would alias them. */
			if (sgx_resource_map_face_level(&r->r, c->ctx.ws, f,
							l - 1u, (void **)&src,
							&sstride) !=
			    SGX_RESOURCE_OK)
				return false;
			sw = r->r.level[l - 1u].width;
			sh = r->r.level[l - 1u].height;
			if (!sstride)
				sstride = bpp * sw;
			keep = malloc((size_t)sstride * sh);
			if (!keep) {
				sgx_resource_unmap_level(&r->r);
				return false;
			}
			memcpy(keep, src, (size_t)sstride * sh);
			sgx_resource_unmap_level(&r->r);
			if (sgx_resource_map_face_level(&r->r, c->ctx.ws, f, l,
							(void **)&dst,
							&dstride) !=
			    SGX_RESOURCE_OK) {
				free(keep);
				return false;
			}
			if (!dstride)
				dstride = bpp * r->r.level[l].width;
			sgx_reduce_level(dst, dstride, r->r.level[l].width,
					 r->r.level[l].height, keep, sstride,
					 sw, sh, bpp, ch, nch);
			sgx_resource_unmap_level(&r->r);
			free(keep);
		}
	}
	sgx_dbg("genmip: levels %u..%u of %ux%u, faces %u..%u\n",
		base_level + 1u, last_level, r->r.width, r->r.height,
		first_layer, last_layer);
	return true;
}

/* "Flush any pending framebuffer writes and invalidate texture caches", which
 * on this part is the frame boundary and nothing else.
 *
 * A scene's writes reach memory when its render ends, and the kernel fires one
 * render at a time, so the scene that samples the result cannot start before
 * the one that wrote it finished. The caches are invalidated by the kick
 * itself - sgx_kick_preamble() flushes the bus interface and hands the USSE a
 * cache invalidate before every scene - so there is nothing further to do than
 * end the frame.
 *
 * It was a no-op while the cap was off, which is why nothing depended on it. */
static void sgx_pipe_texture_barrier(struct pipe_context *pc, unsigned flags)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	(void)flags;
	if (!c || (!c->ctx.draws && !sgx_clear_pending(&c->ctx)))
		return;
	sgx_perf_note("texture barrier");
	if (!sgx_flush(&c->ctx))
		sgx_set_clear_enable(&c->ctx, 0);
}

static void sgx_pipe_memory_barrier(struct pipe_context *pc, unsigned flags)
{
	(void)pc; (void)flags;
}

static void sgx_pipe_flush(struct pipe_context *pc,
			   struct pipe_fence_handle **fence, unsigned flags)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	c->draws_seen = 0;
	sgx_pipe_reap(c->screen);
	/* A plain flush into a surface only this context reads - a display
	 * server's glFlush at idle, into an off-screen pixmap - keeps the
	 * frame open: everything that can read the surface ends the frame
	 * itself (a map, a target switch, a sample of it). GTK's menus cost
	 * a one-draw scene a request otherwise. SGX_NO_LAZY_FLUSH submits. */
	if (!fence && !(flags & PIPE_FLUSH_END_OF_FRAME) && c->ctx.draws &&
	    c->fb.nr_cbufs && c->fb.cbufs[0].texture &&
	    !(c->fb.cbufs[0].texture->bind &
	      (PIPE_BIND_SCANOUT | PIPE_BIND_SHARED |
	       PIPE_BIND_DISPLAY_TARGET)) &&
	    !((struct sgx_pipe_resource *)c->fb.cbufs[0].texture)->external &&
	    !SGX_ENVS("SGX_NO_LAZY_FLUSH")) {
		sgx_dbg("flush: kept open, %u draw(s) into an off-screen "
			"target\n", c->ctx.draws);
		return;
	}
	/* A clear with no draw behind it is still work. Testing only for
	 * draws here is what made glClear do nothing at all: the frame's
	 * first record is the clear itself, and sgx_flush() knows that, but
	 * it was never reached. */
	if (c->ctx.draws || sgx_clear_pending(&c->ctx)) {
		/* Read before the flush: it zeroes the counter on success, so
		 * reporting afterwards always said none. */
		unsigned n = c->ctx.draws;
		int had_clear = sgx_clear_pending(&c->ctx);
		int ret;

		/* Dumped before the flush for the same reason the count is
		 * read before it: the flush resets the records, so afterwards
		 * there is nothing left to report. */
		sgx_context_dump_ranges(&c->ctx);
		sgx_perf_note("caller asked to flush");
		ret = sgx_flush(&c->ctx);

		sgx_dbg("flush: %u draw(s), %u dropped, %u primitive(s) with "
			"no path, %d\n", n, sgx_context_dropped(&c->ctx),
			c->ctx.prim_dropped, ret);
		{
			const uint32_t *h = c->ctx.bo[SGX_CTX_BO_HEAP].map;

			sgx_dbg("flush: tex0 va 0x%llx size %llu bound %d, "
				"texstate %08x %08x ctl %08x\n",
				(unsigned long long)
				c->ctx.bo[SGX_CTX_BO_TEX].gpu_va,
				(unsigned long long)
				c->ctx.bo[SGX_CTX_BO_TEX].size,
				c->ctx.bound[SGX_CTX_BO_TEX],
				h ? h[XPSB_TEXSTATE_OFF / 4] : 0,
				h ? h[XPSB_TEXSTATE_OFF / 4 + 1] : 0,
				h ? h[XPSB_TEXCTL_OFF / 4] : 0);
			/* Gated like everything around it. These two were bare
			 * fprintf()s, so every flush wrote a line and up to
			 * thirty-two hex words to stderr whether or not
			 * anything was being debugged - per frame, on a part
			 * whose frames are measured in tens of milliseconds,
			 * and into the X server's log for every glamor
			 * operation. */
			if (h && sgx_debug()) {
				const uint32_t *b = h + SGX_FS_CONST_OFF / 4;
				unsigned q;

				unsigned nq = c->ctx.fs ?
					c->ctx.fs->pool_base +
					c->ctx.fs->pool_dwords : 12u;

				if (nq < 12u)
					nq = 12u;
				if (nq > 32u)
					nq = 32u;
				fprintf(sgx_log(),
					"sgx: flush: vs %u insn %u temp %u secattr %u limm, hwtcl %d, sa %u, vtx_floats %u\n",
					c->ctx.vs ? c->ctx.vs->ninsns : 0,
					c->ctx.vs ? c->ctx.vs->ntemps : 0,
					c->ctx.vs ? c->ctx.vs->nsecattr : 0,
					c->ctx.vs ? c->ctx.vs->nlimm : 0,
					c->hwtcl, c->ctx.sa_dwords,
					c->ctx.vtx_floats);
				fprintf(sgx_log(), "sgx: flush: sa bank");
				for (q = 0; q < nq; q++)
					fprintf(sgx_log(), " %s%08x",
						q % 4 ? "" : "| ", b[q]);
				fprintf(sgx_log(), " (preiter %d, nuni %u, "
					"pool_base %u)\n",
					c->ctx.fs ?
					(int)c->ctx.fs->tex_preiterated : -1,
					c->ctx.fs ? c->ctx.fs->nuniform : 0,
					c->ctx.fs ? c->ctx.fs->pool_base : 0);
			}
		}
		/* A whole picture, not the one pixel a test happens to look
		 * at: SGX_DUMP_RT names a file the colour buffer is written
		 * to after each frame, as a binary PPM. Reasoning from a
		 * single sampled pixel is how several evenings went. */
		{
			const char *path = SGX_ENVS("SGX_DUMP_RT");
			/* SGX_DUMP_RT_W dumps only frames whose target is that
			 * wide, each to its own file: under X every frame
			 * overwrites the last, so a pixmap drawn once is gone
			 * before it can be looked at. */
			const char *wo = SGX_ENVS("SGX_DUMP_RT_W");

			if (path && wo && *wo) {
				static unsigned seq;

				if (c->ctx.fb.width == (unsigned)atoi(wo)) {
					char nm[256];

					snprintf(nm, sizeof nm, "%s-%u.ppm",
						 path, seq++);
					sgx_dump_target(&c->ctx, nm);
				}
			} else if (path) {
				sgx_dump_target(&c->ctx, path);
			}
		}
		/* A frame that did not reach the hardware is a frame the
		 * caller will never see, and the return was read only to be
		 * logged under SGX_DEBUG. Said once: a submit that fails
		 * usually keeps failing, and a message per frame buries the
		 * first one. */
		if (ret) {
			static int said;

			if (!said) {
				said = 1;
				fprintf(sgx_log(), "sgx: a frame was not "
					"submitted (%d) - what it drew will "
					"not appear\n", ret);
			}
		}
		/* The next frame keeps what this one drew unless its caller
		 * asks for a clear of its own - but only if this one drew.
		 * A frame that was dropped painted no clear, and forgetting
		 * it here leaves the previous picture standing. */
		if (!ret)
			sgx_set_clear_enable(&c->ctx, 0);
		else if (had_clear)
			sgx_request_clear(&c->ctx);
	} else {
		sgx_dbg("flush: nothing to submit\n");
	}
	/* After the frame, because the frame path flushes the job itself and
	 * the order is blits first; this catches a flush with no draws behind
	 * it, which is what a display server's copy-only frame is. The fence
	 * below is handed out signalled, so it must not be handed out with a
	 * blit still promised. */
	sgx_twod_flush(c->ctx.ws);
	if (fence) {
		struct sgx_pipe_fence *f = CALLOC_STRUCT(sgx_pipe_fence);

		/* On allocation failure the caller gets no fence, which it must
		 * treat as already signalled - so drain rather than lie. */
		if (f) {
			pipe_reference_init(&f->reference, 1);
			f->seq = sgx_winsys_submitted(c->ctx.ws);
		} else {
			sgx_wait_idle(c->ctx.ws);
		}
		*fence = (struct pipe_fence_handle *)f;
	}
	if (SGX_ENVS("SGX_XFER_STATS")) {
		static unsigned n;

		if (!(++n % 32u)) {
			unsigned q;

			fprintf(sgx_log(), "sgx: xfer over %u flush(es): "
				"texmap %u bufmap %u texsub %u bufsub %u "
				"copy %u flushres %u\n", n, sgx_xfer_texmap,
				sgx_xfer_bufmap, sgx_xfer_texsub,
				sgx_xfer_bufsub, sgx_xfer_copy,
				sgx_xfer_flushres);
			fprintf(sgx_log(), "sgx: 2D copies:");
			for (q = 0; q < SGX_TWOD_WHY_N; q++)
				fprintf(sgx_log(), " %s %u",
					sgx_twod_why_name[q], sgx_twod_why[q]);
			fprintf(sgx_log(), "\n");
		}
	}
	sgx_perf_swap();
}

/* A short if is cheaper flattened into a select than branched around, so the
 * small ones still are. The limit used to be infinite because the backend had
 * no conditional jump at all, and that cost more than it saved: flattening
 * keeps both arms of every if live at once, and the X server's composite
 * shader came to fifty-four temporaries where the task's count can name
 * thirty-one, so it was refused and nothing was drawn. With TEST decoded it
 * branches instead and comes to thirty.
 *
 * SGX_CF_LIMIT sets the limit, 0 branching everything, for comparing the two.
 */
#define SGX_CF_FLATTEN_LIMIT	8u
static void sgx_nir_flatten_cf(struct nir_shader *nir)
{
	nir_opt_peephole_select_options flatten = {
		.limit = SGX_CF_FLATTEN_LIMIT,
		.indirect_load_ok = true,
		.expensive_alu_ok = true,
		.discard_ok = true,
	};
	const char *e = SGX_ENVS("SGX_CF_LIMIT");
	bool progress;
	unsigned round = 0;

	if (e && *e)
		flatten.limit = (unsigned)atoi(e);

	do {
		progress = false;
		NIR_PASS(progress, nir, nir_opt_loop);
		NIR_PASS(progress, nir, nir_opt_loop_unroll);
		NIR_PASS(progress, nir, nir_opt_if, 0);
		NIR_PASS(progress, nir, nir_opt_peephole_select, &flatten);
		NIR_PASS(progress, nir, nir_opt_copy_prop);
		NIR_PASS(progress, nir, nir_opt_constant_folding);
		NIR_PASS(progress, nir, nir_opt_algebraic);
		NIR_PASS(progress, nir, nir_opt_dce);
		/* A pass that keeps reporting progress without removing any
		 * control flow would spin here, and a display server starting
		 * up is the worst place to discover that. */
	} while (progress && ++round < 16);
}

/* pipe_context::create_fs_state and ::create_vs_state.
 *
 * Gallium hands over a token stream, so this is where the decoder and the
 * compiler meet Mesa. A shader that does not compile returns NULL rather than
 * a broken object: by bind time the caller no longer knows which shader it
 * was, and by draw time neither does anything else. */
static int sgx_fs_fits(const struct sgx_shader *sh, char *why, size_t n);
static void *sgx_pipe_create_shader(struct pipe_context *pc,
				    const struct pipe_shader_state *st,
				    int stage);
static int sgx_vs_add_epilogue(struct tgsi_insn *insns, unsigned *n,
			       unsigned cap, unsigned ntemp, int mte);

/* Why the shader was refused, for the caller that asked to be told. Mesa
 * turns this into a link failure, which is the answer glamor is written for:
 * it retries its composite shader without the repeat sampler and falls back
 * to software for what it cannot get through. Returning NULL without a reason
 * instead left every draw of a refused program silently blank. */
static void sgx_shader_refuse(const struct pipe_shader_state *st,
			      const char *why)
{
	/* Said whatever the caller asked for. The hardware vertex compile does
	 * not ask - it takes the refusal as "the draw module runs this one" -
	 * so every reason a vertex program was kept off the part used to go
	 * nowhere, and "no hardware form" was all that could be seen. */
	sgx_dbg("shader refused: %s\n", why);
	if (!st || !st->report_compile_error || st->error_message)
		return;
	((struct pipe_shader_state *)st)->error_message = strdup(why);
}


/* Which input a sample takes its coordinate from, and which two of that
 * input's components carry it. Follows the temporary nir_to_tgsi routes the
 * coordinate through - the rule tex_coord_is_input() applies - but keeps the
 * components rather than insisting they are already x and y. */
/* IF, ELSE, ENDIF, BRK, CONT, BGNLOOP, ENDLOOP in Mesa's numbering. */
static int sgx_fs_is_cf(unsigned op)
{
	return op == 74u || op == 75u || op == 77u || op == 78u ||
	       op == 73u || op == 96u || op == 99u || op == 101u;
}

/* skip_unread says the sample has channels of the temporary it does not
 * read, so a write to those is none of the coordinate's business and the
 * search may step over it. A TEX reads its target's components and nothing
 * else; a TXB or TXL reads the level or bias from w, which sgx_fs_lod_src()
 * takes separately. A TXP is the exception - w is its projector, so it has
 * no spare channel at all, and folding one onto its varying without the
 * projector left every pixel reading a single texel and the projective
 * cases came back a flat corner colour.
 *
 * Getting this too narrow costs as much as too wide: a plain sample whose
 * temporary has a third channel written stays unfolded, and an unfolded
 * coordinate is packed to f16 in a temporary - the form measured to leave
 * the sampler at texel (0,0), which is a flat fill that looks like a
 * render. That is what a shadow map came back as. */
static int sgx_fs_coord_src(const struct tgsi_insn *insns, unsigned at,
			    unsigned char *c0, unsigned char *c1,
			    unsigned char *cq, int skip_unread)
{
	const struct tgsi_src *c = &insns[at].src[0];
	unsigned char s0, s1, s2;
	unsigned i, depth = 0;
	int in = -1;
	unsigned writes = 0;
	/* A volume or cube sample reads a third component, which the move
	 * has to define too and the fold has to carry. */
	int three = tgsi_tex_coord_dim(insns[at].tex_target) == 3;

	if (c->negate || c->absolute)
		return -1;
	s0 = (unsigned char)(c->swizzle & 3u);
	s1 = (unsigned char)((c->swizzle >> 2) & 3u);
	s2 = (unsigned char)((c->swizzle >> 4) & 3u);
	if (c->file == TGSI_F_INPUT) {
		*c0 = s0;
		*c1 = s1;
		if (cq)
			*cq = (unsigned char)((c->swizzle >> 6) & 3u);
		return (int)c->index;
	}
	if (c->file != TGSI_F_TEMPORARY)
		return -1;
	/* The write that reaches this read, not every write that ever named
	 * the same index. Mesa's TGSI recycles temporary numbers - a
	 * lightmapped surface builds both of its coordinates in the same one,
	 * because the first is dead by the time the second is built - so
	 * scanning the whole prefix found two different varyings and gave up.
	 * The sample then stayed unfolded, its dead move kept reading the
	 * varying, and the program was put on the path that costs this part
	 * 450 ns a shaded pixel against 25. That is ioquake3's whole world:
	 * 3996 draws on the slow path against 120 on the fast one. */
	i = at;
	while (i--) {
		const struct tgsi_insn *w = &insns[i];

		/* A whole IF/ENDIF between the write and the read is stepped
		 * over when nothing in it writes the coordinate, and so is the
		 * IF the read sits in: ioquake3's alpha test puts one between
		 * every lightall sample and its move, and those programs all
		 * went to the shader-issued path. Loops, and an ELSE that
		 * opens the read's own branch, are still not answered. */
		if (sgx_fs_is_cf(w->opcode)) {
			if (w->opcode == 78u) {
				depth++;
				continue;
			}
			if ((w->opcode == 74u || w->opcode == 75u) && depth) {
				depth--;
				continue;
			}
			if (w->opcode == 74u || w->opcode == 75u)
				continue;
			if (w->opcode == 77u && depth)
				continue;
			return -1;
		}
		if (w->dst.file != TGSI_F_TEMPORARY ||
		    w->dst.index != c->index)
			continue;
		/* Inside a block stepped over the write may not happen */
		if (depth && !(skip_unread &&
			       !(w->dst.writemask & ((1u << s0) | (1u << s1) |
						     (three ? 1u << s2 : 0u)))))
			return -1;
		/* A write to the other channels - the level or bias a TXB
		 * or TXL carries in w - is not the coordinate's. */
		if (skip_unread &&
		    !(w->dst.writemask & ((1u << s0) | (1u << s1) |
					  (three ? 1u << s2 : 0u))))
			continue;
		/* It has to define both components the sample reads. */
		if ((w->dst.writemask & ((1u << s0) | (1u << s1))) !=
		    ((1u << s0) | (1u << s1)))
			return -1;
		if (three && !(w->dst.writemask & (1u << s2)))
			return -1;
		if (w->opcode != 1 || w->nsrc != 1 ||
		    w->src[0].file != TGSI_F_INPUT ||
		    w->src[0].negate || w->src[0].absolute)
			return -1;
		/* The move's swizzle read through the sample's: the sample
		 * names channels of the temporary, the move says which input
		 * component each of those holds. */
		*c0 = (unsigned char)((w->src[0].swizzle >> (2u * s0)) & 3u);
		*c1 = (unsigned char)((w->src[0].swizzle >> (2u * s1)) & 3u);
		/* And a projected sample's divisor, when the same move wrote
		 * it: the program divides by it on the shader-issued path. */
		if (cq) {
			unsigned s3 = (c->swizzle >> 6) & 3u;

			if (!(w->dst.writemask & (1u << s3)))
				return -1;
			*cq = (unsigned char)((w->src[0].swizzle >>
					       (2u * s3)) & 3u);
		}
		/* The third has to follow the second in the varying: the set
		 * carries the coordinate as three consecutive floats and the
		 * record moves only a pair to the front. */
		if (three &&
		    ((w->src[0].swizzle >> (2u * s2)) & 3u) != *c1 + 1u)
			return -1;
		return (int)w->src[0].index;
	}
	(void)in;
	(void)writes;
	return -1;
}


/* SGX_DUMP_TGSI: a program as the backend is handed it */
static void sgx_dump_tgsi(int stage, const struct tgsi_insn *insns,
			  unsigned n)
{
	unsigned k, s2;

	if (!SGX_ENVS("SGX_DUMP_TGSI"))
		return;
	fprintf(sgx_log(), "sgx: stage %d, %u instruction(s):\n", stage, n);
	for (k = 0; k < n; k++) {
		fprintf(sgx_log(), "sgx:  %3u: op %3u  dst f%u[%u].%x",
			k, insns[k].opcode, insns[k].dst.file,
			insns[k].dst.index, insns[k].dst.writemask);
		for (s2 = 0; s2 < insns[k].nsrc; s2++)
			fprintf(sgx_log(), "  src%u f%u[%u] swz %02x%s%s",
				s2, insns[k].src[s2].file,
				insns[k].src[s2].index,
				insns[k].src[s2].swizzle,
				insns[k].src[s2].negate ? " neg" : "",
				insns[k].src[s2].absolute ? " abs" : "");
		fprintf(sgx_log(), "\n");
	}
}

/* SGX_DUMP_FAILED=<dir>: what the backend was handed for a program it
 * refused, for driver/test/sgx_tgsi_replay on the host; SGX_DUMP_ALL=<dir>
 * writes every program that compiled as well. */
static void sgx_dump_prog(const char *env, const char *tag, int stage,
			  const struct tgsi_insn *insns, unsigned n,
			  const struct tgsi_io *io)
{
	static unsigned seq;
	const char *dir = SGX_ENVS(env);
	uint32_t hdr[6];
	char path[512];
	FILE *f;

	if (!dir || !*dir)
		return;
	snprintf(path, sizeof path, "%s/%s-%d-%u-s%d.bin", dir, tag,
		 (int)getpid(), seq++, stage);
	f = fopen(path, "wb");
	if (!f)
		return;
	hdr[0] = 0x54584753u;	/* "SGXT" */
	hdr[1] = 1;
	hdr[2] = (uint32_t)stage;
	hdr[3] = n;
	hdr[4] = sizeof *insns;
	hdr[5] = sizeof *io;
	if (fwrite(hdr, sizeof hdr, 1, f) == 1 &&
	    fwrite(insns, sizeof *insns, n, f) == n)
		(void)fwrite(io, sizeof *io, 1, f);
	fclose(f);
	fprintf(sgx_log(), "sgx: stage %d program written to %s\n", stage, path);
}

static void sgx_dump_failed(int stage, const struct tgsi_insn *insns,
			    unsigned n, const struct tgsi_io *io)
{
	sgx_dump_prog("SGX_DUMP_FAILED", "fail", stage, insns, n, io);
}

/* Lay a sampled varying out as the record will carry it.
 *
 * A varying the unit samples and the program also reads is given one set of
 * four floats: the coordinate, then the one component the program reads, then
 * a divisor of one. The unit takes the coordinate off the front and the
 * program is handed the same four registers, so both arrive. The program's
 * reads are rewritten to the new positions here and sgx_pipe_vbuf.c fills the
 * record from the same order, so the two cannot disagree.
 *
 * Returns 1 when it laid one out, with c[] naming the three original
 * components in record order. */
static int sgx_fs_lay_coord(struct tgsi_insn *insns, unsigned n, int *in_out,
			    unsigned char *c)
{
	unsigned char c0 = 0, c1 = 0, used = 0, inv[4], keep = 0;
	int in = -1;
	unsigned i, k, j;

	*in_out = -1;
	/* The same switch the set description is built under: this rewrites
	 * the program's reads, and doing it while the record is written the
	 * other way round leaves the two disagreeing - the cube renders black
	 * and reports sixty frames a second doing it. */
	if (!SGX_ENVS("SGX_COORD_SPLIT"))
		return 0;
	for (i = 0; i < n; i++) {
		unsigned char a = 0, b = 0;
		int t;

		if (insns[i].opcode != 52 || !insns[i].nsrc)
			continue;
		t = sgx_fs_coord_src(insns, i, &a, &b, NULL, 0);
		if (t < 0)
			return 0;
		if (in >= 0 && (in != t || a != c0 || b != c1))
			return 0;
		in = t;
		c0 = a;
		c1 = b;
	}
	if (in < 0 || c0 == c1)
		return 0;
	/* What the program reads of it besides the coordinate. */
	for (i = 0; i < n; i++)
		for (k = 0; k < insns[i].nsrc; k++) {
			const struct tgsi_src *sr = &insns[i].src[k];

			if (k == 0 && insns[i].opcode == 52)
				continue;
			if (sr->file != TGSI_F_INPUT ||
			    sr->index != (unsigned)in)
				continue;
			for (j = 0; j < 4; j++)
				used |= (unsigned char)
					(1u << ((sr->swizzle >> (2u * j)) & 3u));
		}
	used &= (unsigned char)~((1u << c0) | (1u << c1));
	if (!used)
		return 0;		/* a coordinate and nothing else */
	/* One spare slot, so one component besides the coordinate. */
	for (j = 0; j < 4; j++)
		if (used & (1u << j)) {
			if (used & ~(unsigned char)(1u << j))
				return 0;
			keep = (unsigned char)j;
		}
	/* The coordinate, then what the program reads. A set this wide is
	 * sampled with texdim 2, so nothing is a divisor and the third float
	 * is free; the fourth is not delivered. */
	c[0] = c0;
	c[1] = c1;
	c[2] = keep;
	inv[c0] = 0;
	inv[c1] = 1;
	inv[keep] = 2;
	for (j = 0; j < 4; j++)
		if (j != c0 && j != c1 && j != keep)
			inv[j] = 3;
	for (i = 0; i < n; i++)
		for (k = 0; k < insns[i].nsrc; k++) {
			struct tgsi_src *sr = &insns[i].src[k];
			unsigned char sw = 0;

			if (sr->file != TGSI_F_INPUT ||
			    sr->index != (unsigned)in)
				continue;
			for (j = 0; j < 4; j++)
				sw |= (unsigned char)
					(inv[(sr->swizzle >> (2u * j)) & 3u] <<
					 (2u * j));
			sr->swizzle = sw;
		}
	*in_out = in;
	sgx_dbg("coord: varying %d laid out %u%u%u\n", in, c[0], c[1],
		c[2]);
	return 1;
}

/* Name the varying the sample's coordinate comes from, rather than the
 * temporary nir_to_tgsi moved it through.
 *
 * The iterated path does not read the coordinate at all - the texture unit
 * has already sampled and the texel arrives in a primary attribute - but it
 * checks that the coordinate is the set the unit iterated, and a temporary
 * is not something it can check. Every sample whose coordinate is a plain
 * move of a varying's first two components is therefore that varying, and
 * saying so is what lets the iterator serve it. */
/* The moves the fold above left behind. Their temporary was the sample's
 * coordinate and nothing reads it any more, but frag_input_used() still counts
 * their read of the varying - which says the program reads the coordinate for
 * something other than sampling, and puts it on the shader-issued path. That
 * path carries no texture issue and costs this part 450 ns a shaded pixel
 * against 25, so ioquake3 drew a full-screen quad in 138 ms and its cinematic
 * ran at one frame a second. */
static unsigned sgx_fs_drop_dead_moves(struct tgsi_insn *insns, unsigned n)
{
	unsigned i, j, k, out = 0;

	if (SGX_ENVS("SGX_NO_DEAD_MOVE"))
		return n;
	for (i = 0; i < n; i++) {
		int dead = insns[i].opcode == 1 &&
			   insns[i].dst.file == TGSI_F_TEMPORARY;
		/* depth relative to the move, the shallowest seen since, and
		 * the depth of an ELSE arm the move is not on (or INT_MAX) */
		int depth = 0, mind = 0, alt = INT_MAX;

		/* Forward to the first read or the first overwrite, not
		 * "is this register named anywhere". A sample writes its
		 * result into the very temporary its coordinate came from -
		 * "TXP TEMP[0], TEMP[0]" is what Mesa emits - so the whole
		 * program still names that register, while what the move put
		 * there died at the sample. Testing for any mention kept every
		 * one of these moves alive, and with it the read of the
		 * varying that forces the slow path. */
		for (j = i + 1; j < n && dead; j++) {
			/* Into and out of IF blocks, where a read still keeps
			 * the move and an overwrite that may not run does not
			 * end it; a loop can read it on its next pass. */
			/* an IF's condition is a read like any other */
			if (insns[j].opcode == 74u || insns[j].opcode == 75u) {
				for (k = 0; k < insns[j].nsrc; k++)
					if (insns[j].src[k].file ==
						    TGSI_F_TEMPORARY &&
					    insns[j].src[k].index ==
						    insns[i].dst.index)
						dead = 0;
				depth++;
				continue;
			}
			if (insns[j].opcode == 78u) {
				depth--;
				if (depth < mind)
					mind = depth;
				if (depth < alt)
					alt = INT_MAX;
				continue;
			}
			if (insns[j].opcode == 77u) {
				if (depth == mind && alt == INT_MAX)
					alt = depth;
				continue;
			}
			if (sgx_fs_is_cf(insns[j].opcode)) {
				dead = 0;
				break;
			}
			for (k = 0; k < insns[j].nsrc; k++)
				if (insns[j].src[k].file == TGSI_F_TEMPORARY &&
				    insns[j].src[k].index ==
					    insns[i].dst.index) {
					dead = 0;
					break;
				}
			if (!dead)
				break;
			/* Only an overwrite every path from the move runs */
			if (depth == mind && alt == INT_MAX &&
			    insns[j].dst.file == TGSI_F_TEMPORARY &&
			    insns[j].dst.index == insns[i].dst.index &&
			    (insns[j].dst.writemask &
			     insns[i].dst.writemask) ==
			    insns[i].dst.writemask)
				break;	/* overwritten before it was read */
		}
		if (!dead)
			insns[out++] = insns[i];
		else
			sgx_dbg("coord: the move to temp %u is dead now\n",
				insns[i].dst.index);
	}
	return out;
}

/* The value a TXB or TXL carries in its coordinate's w: the move that wrote
 * that channel of the temporary, so the level or bias can be read from its
 * source once the coordinate itself has been folded onto the varying. Fails
 * across a branch, or on anything but a plain move of a uniform, an
 * immediate, an input or another temporary. */
static int sgx_fs_lod_src(const struct tgsi_insn *insns, unsigned at,
			  struct tgsi_src *out)
{
	const struct tgsi_src *c = &insns[at].src[0];
	unsigned char sw = (unsigned char)((c->swizzle >> 6) & 3u), ch;
	unsigned i = at;

	if (c->file != TGSI_F_TEMPORARY)
		return -1;
	while (i--) {
		const struct tgsi_insn *w = &insns[i];

		if (sgx_fs_is_cf(w->opcode))
			return -1;
		if (w->dst.file != TGSI_F_TEMPORARY ||
		    w->dst.index != c->index ||
		    !(w->dst.writemask & (1u << sw)))
			continue;
		if (w->opcode != 1 || w->nsrc != 1 ||
		    (w->src[0].file != TGSI_F_CONSTANT &&
		     w->src[0].file != TGSI_F_IMMEDIATE &&
		     w->src[0].file != TGSI_F_INPUT &&
		     w->src[0].file != TGSI_F_TEMPORARY))
			return -1;
		*out = w->src[0];
		ch = (unsigned char)((w->src[0].swizzle >> (2u * sw)) & 3u);
		out->swizzle = (unsigned char)(ch | (ch << 2) | (ch << 4) |
					       (ch << 6));
		return 0;
	}
	return -1;
}

static void sgx_fs_fold_coord(struct tgsi_insn *insns, unsigned n)
{
	unsigned i;

	if (SGX_ENVS("SGX_NO_COORD_FOLD"))
		return;
	for (i = 0; i < n; i++) {
		unsigned char c0 = 0, c1 = 0, cq = 3;
		struct tgsi_src lod;
		int in, lodop = insns[i].opcode == 68 || insns[i].opcode == 72;
		/* Every form but the projective one has channels the sample
		 * does not read. */
		int spare = insns[i].opcode != 54;

		/* A projected sample too. Its coordinate reaches the sample
		 * the same way, and naming the varying is what lets the
		 * iterator deliver it - which is the only way this part
		 * samples at all, and the only way a projected one can be
		 * done, because the divide happens on the way in. A biased
		 * sample and one at a level (TXB, TXL) likewise: the SMP
		 * takes the coordinate from the iterator and the level from
		 * a register, so the two halves of the temporary Mesa built
		 * go their separate ways - measured, the packed-temporary
		 * form read the wrong level for every bias. */
		if ((insns[i].opcode != 52 && insns[i].opcode != 54 &&
		     !lodop) || !insns[i].nsrc ||
		    insns[i].src[0].file != TGSI_F_TEMPORARY)
			continue;
		if (lodop && sgx_fs_lod_src(insns, i, &lod))
			continue;
		in = sgx_fs_coord_src(insns, i, &c0, &c1,
				      insns[i].opcode == 54 ? &cq : NULL,
				      spare);
		if (in < 0)
			continue;
		if (lodop) {
			insns[i].src[2] = lod;
			insns[i].nsrc = 3;
		}
		/* Only a coordinate that leads its varying. One Mesa packed
		 * behind a scalar has been laid out to lead by
		 * sgx_fs_lay_coord() already; one that has not cannot be
		 * served by the iterator, because the set it would name is
		 * three floats projected and the coordinate would be divided
		 * by whatever shares it. Those keep sampling for themselves,
		 * which is slower and right. */
		/* Any pair, not only the leading one: the record moves a
		 * set's coordinate to its front, so a coordinate Mesa packed
		 * at .zw is served by a set of its own. */
		if (c0 == c1)
			continue;
		memset(&insns[i].src[0], 0, sizeof insns[i].src[0]);
		insns[i].src[0].file = TGSI_F_INPUT;
		insns[i].src[0].index = (unsigned)in;
		/* The components the coordinate is in, kept: the shader-issued
		 * path samples with them, and the iterated path reads them off
		 * this operand to know which two of the varying the unit's own
		 * set has to carry - three for a volume, the third one on
		 * from the second, which sgx_fs_coord_src() required. */
		if (tgsi_tex_coord_dim(insns[i].tex_target) == 3)
			insns[i].src[0].swizzle = (unsigned char)
				(c0 | (c1 << 2) | ((c1 + 1u) << 4) |
				 ((c1 + 1u) << 6));
		else if (insns[i].opcode == 54)
			/* The divisor stays in w, where the projected sample
			 * reads it; (c0, c1, c1, c1) divided by y. */
			insns[i].src[0].swizzle = (unsigned char)
				(c0 | (c1 << 2) | (cq << 4) | (cq << 6));
		else
			insns[i].src[0].swizzle = (unsigned char)
				(c0 | (c1 << 2) | (c1 << 4) | (c1 << 6));
		sgx_dbg("coord: sample %u reads varying %d.%u%u directly\n", i,
			in, c0, c1);
	}
}

/* Which sampler units the program reads through a shadow sampler. */
static unsigned sgx_nir_shadow_samplers(nir_shader *s)
{
	unsigned m = 0;

	nir_foreach_function_impl(impl, s) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				nir_tex_instr *tex;

				if (instr->type != nir_instr_type_tex)
					continue;
				tex = nir_instr_as_tex(instr);
				if (tex->is_shadow)
					m |= 1u << (tex->sampler_index & 31u);
			}
		}
	}
	return m;
}

/* Lower every shadow sample to a plain one and the comparison the bound
 * sampler asks for, read through the view's swizzle - what GL's
 * sampler2DShadow means on a part whose unit compares nothing. A unit
 * with no comparison bound compares ALWAYS, which is what GL leaves
 * undefined. The reference is clamped to [0, 1] first, as it is for a
 * fixed-point depth texture, which is what the caller declared. */
static void sgx_nir_lower_shadow(struct sgx_pipe_context *c, nir_shader *s)
{
	unsigned n = c->ncmp ? c->ncmp : 1u, i;
	enum compare_func *func = malloc(n * sizeof *func);
	nir_lower_tex_shadow_swizzle *swz = malloc(n * sizeof *swz);

	if (!func || !swz) {
		free(func);
		free(swz);
		return;
	}
	for (i = 0; i < n; i++) {
		uint32_t k = i < c->ncmp ? c->cmp[i] : 0u;
		uint16_t sw = k ? SGX_CMPKEY_SWZ(k) : SGX_SWZ_IDENTITY;

		func[i] = k ? (enum compare_func)SGX_CMPKEY_FUNC(k) :
			      COMPARE_FUNC_ALWAYS;
		swz[i].swizzle_r = SGX_SWZ_CHAN(sw, 0);
		swz[i].swizzle_g = SGX_SWZ_CHAN(sw, 1);
		swz[i].swizzle_b = SGX_SWZ_CHAN(sw, 2);
		swz[i].swizzle_a = SGX_SWZ_CHAN(sw, 3);
	}
	NIR_PASS(_, s, nir_lower_tex_shadow, n, func, swz, true);
	free(func);
	free(swz);
}

/* Build a fragment program again from its NIR for the comparison now bound
 * on its shadow samplers, in place: the object's address is what the
 * context and the caller hold. */
static int sgx_pipe_fs_rebuild_cmp(struct sgx_pipe_context *c,
				   struct sgx_shader *sh)
{
	struct pipe_shader_state conv;
	struct sgx_shader *fresh;
	nir_shader *nir;
	void *keep_nir = sh->src_nir;
	unsigned keep_shadow = sh->shadow_mask;
	uint32_t *key;
	unsigned n = c->ncmp;

	if (!keep_nir)
		return -1;
	nir = nir_shader_clone(NULL, keep_nir);
	if (!nir)
		return -1;
	key = n ? malloc(n * sizeof *key) : NULL;
	if (n && !key) {
		ralloc_free(nir);
		return -1;
	}
	if (n)
		memcpy(key, c->cmp, n * sizeof *key);
	sgx_nir_lower_shadow(c, nir);
	memset(&conv, 0, sizeof conv);
	conv.type = PIPE_SHADER_IR_TGSI;
	conv.tokens = nir_to_tgsi(nir, c->base.screen);
	if (!conv.tokens) {
		free(key);
		return -1;
	}
	/* Compiled as a fresh object, and its contents moved over. */
	sh->src_nir = NULL;
	fresh = sgx_pipe_create_shader(&c->base, &conv, UIR_STAGE_FRAGMENT);
	FREE((void *)conv.tokens);
	free(conv.error_message);
	if (!fresh) {
		sh->src_nir = keep_nir;
		free(key);
		return -1;
	}
	sgx_fs_drop_cspec(&c->ctx, sh);
	sgx_fs_drop_nokill(&c->ctx, sh);
	sgx_fs_drop_white(&c->ctx, sh);
	sgx_fs_drop_f16(&c->ctx, sh);
	sgx_shader_fini(sh);
	free(sh->src_insns);
	free(sh->src_io);
	free(sh->swz_key);
	free(sh->cls_key);
	free(sh->border_key);
	free(sh->txq_key);
	free(sh->cmp_key);
	*sh = *fresh;
	free(fresh);
	sh->src_nir = keep_nir;
	sh->shadow_mask = keep_shadow;
	sh->cmp_key = key;
	sh->ncmp_key = n;
	return 0;
}

static void *sgx_pipe_create_shader(struct pipe_context *pc,
				    const struct pipe_shader_state *st,
				    int stage)
{
	/* The compile block below names its status `st` as well. */
	const struct pipe_shader_state *shst = st;
	struct sgx_shader *sh;
	/* Grown to fit the program rather than fixed at 256: a shader with
	 * more instructions than that was refused outright, and lighting or
	 * bump-mapping shaders go well past it. The epilogue needs room on top
	 * of what was parsed, which is what the slack below is for. */
	struct tgsi_insn *insns = NULL;
	unsigned insn_cap = 0;
	struct tgsi_io io;
	unsigned n = 0;
	int tstage = 0;

	sgx_dbg("create shader: stage %d, ir %d\n", stage, st ? (int)st->type : -1);
	if (!st)
		return NULL;
	/* mesa/st hands drivers NIR now, so the tokens this compiler takes
	 * come from nir_to_tgsi rather than from the state tracker. The tokens
	 * are freed below: they exist only to be compiled. */
	if (st->type == PIPE_SHADER_IR_NIR && st->ir.nir) {
		struct pipe_shader_state conv = *st;
		struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
		nir_shader *keep = NULL;
		unsigned shadow = 0;
		void *sh;

		/* The stipple stage's variant of a program samples its
		 * pattern on the unit after the program's own, and the frame
		 * issues SGX_MAX_TEX_UNITS; a unit past that reports itself
		 * and samples black, which would stipple everything away. The
		 * stage draws that program unstippled when this refuses. */
		if (stage == UIR_STAGE_FRAGMENT) {
			nir_foreach_uniform_variable(var, st->ir.nir) {
				if (!glsl_type_is_sampler(var->type) ||
				    !var->name ||
				    strcmp(var->name, "stipple_tex"))
					continue;
				if (var->data.binding < SGX_MAX_TEX_UNITS) {
					((struct sgx_pipe_context *)pc)->
						stipple_unit =
						(int)var->data.binding;
					continue;
				}
				{
					static int said;

					if (!said++)
						fprintf(sgx_log(), "sgx: "
							"glPolygonStipple on a "
							"program using every "
							"texture unit: it wants "
							"unit %u of %u and "
							"draws unstippled\n",
							var->data.binding,
							(unsigned)SGX_MAX_TEX_UNITS);
				}
				ralloc_free(st->ir.nir);
				return NULL;
			}
		}
		conv.type = PIPE_SHADER_IR_TGSI;
		/* A shadow sampler's comparison is not in the unit. It is
		 * lowered here, for the comparison bound now, and the NIR is
		 * kept so another can be lowered later - ARB_shadow, which
		 * Mesa advertises whatever the driver says, and the ES2
		 * depth texture with it. */
		if (stage == UIR_STAGE_FRAGMENT &&
		    (shadow = sgx_nir_shadow_samplers(st->ir.nir)) != 0) {
			keep = nir_shader_clone(NULL, st->ir.nir);
			sgx_nir_lower_shadow(c, st->ir.nir);
		}
		/* A 1D sample becomes a 2D one at t = 0.5 - row zero of the
		 * one-row surface under every wrap mode - because the unit
		 * has no 1D type and the frontend reads every TEX as 2D. */
		{
			nir_lower_tex_options lo = { .lower_1d = true };

			NIR_PASS(_, st->ir.nir, nir_lower_tex, &lo);
		}
		/* No divider: a reciprocal estimate corrected by 16-bit
		 * multiplies, which is what the part has */
		if (sgx_integers()) {
			nir_lower_idiv_options io = { 0 };

			NIR_PASS(_, st->ir.nir, nir_lower_idiv, &io);
			NIR_PASS(_, st->ir.nir, nir_lower_alu);
		}
		sgx_nir_flatten_cf(st->ir.nir);
		conv.tokens = nir_to_tgsi(st->ir.nir, pc->screen);
		if (!conv.tokens) {
			sgx_dbg("stage %d: nir_to_tgsi produced nothing\n", stage);
			ralloc_free(keep);
			return NULL;
		}
		if (sgx_debug()) {
			const uint32_t *t = (const uint32_t *)conv.tokens;
			unsigned k, ntok = (t[0] & 0xffu) + ((t[0] >> 8) & 0xffffffu);

			fprintf(sgx_log(), "sgx: nir_to_tgsi produced %u tokens:\n", ntok);
			for (k = 0; k < ntok && k < 64; k++)
				fprintf(sgx_log(), "  [%2u] %08x\n", k, t[k]);
			tgsi_dump(conv.tokens, 0);
		}
		sh = sgx_pipe_create_shader(pc, &conv, stage);
		FREE((void *)conv.tokens);
		/* The refusal was recorded against the converted tokens; the
		 * caller waiting for it holds the original state object. */
		if (!sh && conv.error_message)
			((struct pipe_shader_state *)st)->error_message =
				conv.error_message;
		if (sh && keep) {
			struct sgx_shader *fs = sh;

			fs->src_nir = keep;
			fs->shadow_mask = shadow;
			fs->cmp_key = c->ncmp ?
				      malloc(c->ncmp * sizeof *fs->cmp_key) :
				      NULL;
			if (fs->cmp_key) {
				memcpy(fs->cmp_key, c->cmp,
				       c->ncmp * sizeof *fs->cmp_key);
				fs->ncmp_key = c->ncmp;
			}
		} else {
			ralloc_free(keep);
		}
		return sh;
	}
	if (st->type != PIPE_SHADER_IR_TGSI || !st->tokens) {
		sgx_dbg("stage %d: shader is neither NIR nor TGSI\n", stage);
		return NULL;
	}

	/* The length comes from the header, not from a guess. tgsi_header
	 * carries HeaderSize in bits [7:0] and BodySize in [31:8], and the
	 * total is header plus body. Passing a fixed upper bound instead reads
	 * past the end of whatever Mesa allocated - which is what the first
	 * version of this did. */
	{
		const uint32_t *tok = (const uint32_t *)st->tokens;
		unsigned hdr = tok[0] & 0xffu;
		unsigned body = (tok[0] >> 8) & 0xffffffu;
		unsigned ntok = hdr + body;

		if (!hdr || ntok < 2 || ntok > 65536) {
			sgx_dbg("stage %d: a %u token header is not one\n",
				stage, ntok);
			return NULL;
		}
		/* One token cannot become more than one instruction, so the
		 * token count bounds what the parse can produce; the slack is
		 * the viewport epilogue's. */
		insn_cap = ntok + 8 + TGSI_PARSE_MAX_IO;
		insns = calloc(insn_cap, sizeof *insns);
		if (!insns)
			return NULL;
		{
			int pr = tgsi_parse_tokens_io(tok, ntok, insns,
						      insn_cap, &n, &tstage,
						      &io);

			if (pr != TGSI_PARSE_OK) {
				/* Unconditionally: refusing the shader means
				 * every draw that uses it is skipped and the
				 * picture is silently missing whatever it drew.
				 * Behind SGX_DEBUG this looked like a driver
				 * that renders nothing for no reason. */
				/* A vertex program still runs in the draw
				 * module; only its hardware form is lost. */
				fprintf(sgx_log(), "sgx: stage %d: %u tokens did "
					"not parse: %s - %s\n",
					stage, ntok, tgsi_parse_status_name(pr),
					stage == UIR_STAGE_VERTEX ?
					"the draw module transforms its draws" :
					"the shader is refused and its draws "
					"will not appear");
				free(insns);
				return NULL;
			}
		}
	}

	/* A vertex program has to end in window coordinates; the shader ends
	 * in clip space. */
	if (stage == UIR_STAGE_VERTEX) {
		unsigned ntemp = 0, k, s;

		for (k = 0; k < n; k++) {
			if (insns[k].dst.file == TGSI_F_TEMPORARY &&
			    insns[k].dst.index + 1 > ntemp)
				ntemp = insns[k].dst.index + 1;
			for (s = 0; s < insns[k].nsrc; s++)
				if (insns[k].src[s].file == TGSI_F_TEMPORARY &&
				    insns[k].src[s].index + 1 > ntemp)
					ntemp = insns[k].src[s].index + 1;
		}
		/* With the MTE doing the perspective divide and the viewport
		 * map, the program emits clip space and needs no epilogue -
		 * which is also what frees the record dwords the viewport was
		 * passed in. That is what the vendor's captured hardware
		 * program does: o0..o3 = MVP * pos, then emitvtx, with no
		 * reciprocal anywhere in it. */
		if (!sgx_vs_add_epilogue(insns, &n, insn_cap, ntemp,
					 sgx_mte_viewport())) {
			sgx_dbg("stage 0: no room for the viewport epilogue\n");
			free(insns);
			return NULL;
		}
	}

	sh = calloc(1, sizeof(*sh));
	if (!sh) {
		free(insns);
		return NULL;
	}
	unsigned char coord_c[3] = { 0, 1, 2 };
	int coord_in = -1;

	if (stage == UIR_STAGE_FRAGMENT) {
		(void)sgx_fs_lay_coord(insns, n, &coord_in, coord_c);
		sgx_fs_fold_coord(insns, n);
		n = sgx_fs_drop_dead_moves(insns, n);
	}
	/* What the backend is handed, which is what its refusals name. The
	 * TGSI Mesa prints is not this: the driver parses it into its own
	 * form, and a coordinate the iterator could serve or not is decided on
	 * these operands. */
	sgx_dump_tgsi(stage, insns, n);
	{
		char cerr[256] = "";
		enum sgx_shader_status st;

		/* The iterator serves two texture units and the shader-issued
		 * path does not, so try the iterator first and only fall back
		 * when the program cannot be expressed that way - a projected
		 * or computed coordinate is not something it can apply. */
		/* SGX_NO_ITER_FIRST goes back to letting each program's own
		 * shape choose the path, which accelerates more of them but
		 * draws the X server's text as solid boxes. */
		int iter_first = SGX_ENVS("SGX_NO_ITER_FIRST") == NULL;
		struct sgx_pipe_context *fc = (struct sgx_pipe_context *)pc;

		sgx_shader_compile_lock();
		sgx_shader_face_swap(fc->cur_rast ? (int)sgx_face_swap_of(
			&((const struct sgx_pipe_rast *)fc->cur_rast)->hw) : 0);
		sgx_shader_prefer_preiterated(iter_first ? 1 : -1);
		st = sgx_shader_from_tgsi_io(sh, stage, insns, n, NULL, 0,
					     &io, cerr, sizeof cerr);
		/* A program the iterator cannot serve goes to the
		 * shader-issued path. Refusing it outright instead was meant
		 * to send the caller elsewhere, but there is nowhere to go:
		 * the bind leaves no fragment program, sgx_draw() refuses
		 * every draw that follows and the frame renders nothing -
		 * which is why ioquake3, whose fixed-function shaders sample
		 * with TXP, drew a black window while reporting no faults.
		 *
		 * What that refusal was protecting against is a masked
		 * composite sampled on this path, which delivers the mask as
		 * opaque and leaves a solid box where a glyph should be. The
		 * ntex > 1 check below still refuses exactly those, and glamor
		 * retries without the repeat sampler, so the desktop keeps
		 * what it had. SGX_NO_SMP_FALLBACK restores the old refusal. */
		if (st != SGX_SHADER_OK && stage == UIR_STAGE_FRAGMENT &&
		    !SGX_ENVS("SGX_NO_SMP_FALLBACK")) {
			struct sgx_shader *sh2 = calloc(1, sizeof(*sh2));

			/* The reason the iterator could not serve it, which
			 * was thrown away here: the retry overwrites cerr, so
			 * a program that ends up sampling for itself gave no
			 * account of why. The two paths are not close in cost
			 * - a shader-issued sample put glmark2's textured cube
			 * at 1.4 us a pixel - so which programs land on this
			 * one, and for what reason, is worth saying. */
			sgx_dbg("the iterator cannot serve this program, so it "
				"samples for itself: %s\n", cerr);

			sgx_shader_fini(sh);
			free(sh);
			sh = sh2;
			if (!sh) {
				free(insns);
				sgx_shader_prefer_preiterated(-1);
				sgx_shader_compile_unlock();
				return NULL;
			}
			sgx_shader_prefer_preiterated(0);
			st = sgx_shader_from_tgsi_io(sh, stage, insns, n, NULL,
						     0, &io, cerr, sizeof cerr);
		}
		sgx_shader_prefer_preiterated(-1);
		sgx_shader_face_swap(0);
		sgx_shader_compile_unlock();

		if (st != SGX_SHADER_OK) {
			char why[320];

			snprintf(why, sizeof why,
				 "sgx: %u instructions did not compile: %s%s%s",
				 n, sgx_shader_status_name(st),
				 cerr[0] ? " - " : "", cerr);
			/* A program that does not compile is a draw that will
			 * not render, so it is said unconditionally rather
			 * than only under SGX_DEBUG - the symptom is a blank
			 * window, and the reason belongs in the log. */
			fprintf(sgx_log(), "sgx: stage %d: %u TGSI instructions "
				"did not compile: %s%s%s\n", stage, n,
				sgx_shader_status_name(st),
				cerr[0] ? " - " : "", cerr);
			sgx_dump_failed(stage, insns, n, &io);
			sgx_shader_refuse(shst, why);
			sgx_shader_fini(sh);
			free(sh);
			free(insns);
			return NULL;
		}
		sgx_dump_prog("SGX_DUMP_ALL", "prog", stage, insns, n, &io);
	}
	if (sh->coord_split_in >= 0) {
		unsigned q;

		for (q = 0; q < 3; q++)
			sh->coord_c[q] = coord_c[q];
	}
	/* Two units on this path were refused because the second was thought
	 * to come back as whatever the first held. It does not: a program
	 * with two textures, a red one and a green one added, and a
	 * coordinate computed so the iterator cannot deliver it, renders both
	 * correctly twenty times of twenty. What was really refusing those
	 * composites was the register budget - the X server's glyph shader
	 * wants thirty-two registers for its values where a task can name
	 * thirty-one - and a refusal here only hid it.
	 *
	 * So they are let through. SGX_ITER_FIRST=1 puts the refusal back. */
	if (stage == UIR_STAGE_FRAGMENT && sh->compiled &&
	    !sh->tex_preiterated && SGX_ENVS("SGX_ITER_FIRST")) {
		unsigned u, ntex = 0;

		/* Indexed by varying, counting the samplers that read it. */
		for (u = 0; u < sizeof sh->tex_units / sizeof sh->tex_units[0];
		     u++)
			ntex += sh->tex_units[u];
		if (ntex > 1) {
			sgx_dbg("stage %d: %u units sampled by the program "
				"itself\n", stage, ntex);
			sgx_shader_refuse(shst,
					  "sgx: the program samples more than "
					  "one texture for itself");
			sgx_shader_fini(sh);
			free(sh);
			free(insns);
			return NULL;
		}
	}
	/* A fragment program needing more temporaries than the task's count
	 * can name never runs: the frame is refused at submit and the draw
	 * disappears silently. Refusing it here fails the link instead, which
	 * is the answer callers are written for - glamor retries its composite
	 * shader without the repeat sampler when the link fails. */
	if (stage == UIR_STAGE_FRAGMENT) {
		char why[192];

		if (!sgx_fs_fits(sh, why, sizeof why)) {
			sgx_dbg("stage %d: %s\n", stage, why);
			sgx_dump_failed(stage, insns, n, &io);
			sgx_shader_refuse(shst, why);
			sgx_shader_fini(sh);
			free(sh);
			free(insns);
			return NULL;
		}
	}
	/* The secondary attribute bank holds thirty-two registers. Past that
	 * the program renders differently run to run and nothing is logged:
	 * measured with a shader whose only variable is how many constants it
	 * reads, ten runs each - sa 28 and sa 32 pass ten of ten, sa 36 passes
	 * one, sa 44 passes one. The X server's masked composite asks for
	 * thirty-six, which is exactly why it has always been flaky.
	 *
	 * Refused here rather than left to corrupt: a failed link sends the
	 * caller somewhere that works, where a frame that renders differently
	 * every time cannot be worked around at all. */
	/* A fragment program is kept in the form it arrived in: an sRGB view
	 * bound later changes what the sample has to compute, and the program
	 * is then built again from this rather than refused. */
	if (stage == UIR_STAGE_FRAGMENT) {
		struct tgsi_io *sio = malloc(sizeof *sio);

		if (sio) {
			*sio = io;
			sh->src_insns = insns;
			sh->src_n = n;
			sh->src_io = sio;
		} else {
			free(insns);
		}
	} else {
		free(insns);
	}
	sgx_dbg("stage %d: %u TGSI in, %u USSE out, %u temps, program %p\n",
		stage, n, sh->ninsns, sh->ntemps, (void *)sh);
	return sh;
}

/* Rebuild a fragment program for the sampler units that now carry an sRGB
 * view. Nothing to do for the usual case of none, which is why the key is
 * checked before anything is touched. Returns 0 when the program in hand is
 * the right one. */
/* What a fragment program has to fit for the hardware to be told about it.
 * Non-zero when it does; otherwise why says which budget it passed.
 *
 * Applied at create, and again after an sRGB retarget: that rebuild adds
 * instructions and registers to a program that was already accepted, so one
 * sitting just under either budget passed create and then overflowed with
 * nothing checking. */
static int sgx_fs_fits(const struct sgx_shader *sh, char *why, size_t n)
{
	if (!sgx_temp_ok(sh->ntemps)) {
		snprintf(why, n, "sgx: the program needs %u temporaries and "
			 "a task can name %u", sh->ntemps, sgx_temp_max());
		return 0;
	}
	if (sh->nsecattr > sgx_sa_max()) {
		snprintf(why, n, "sgx: the program needs %u secondary "
			 "attributes and the bank holds %u (%u uniform, "
			 "samplers at %u, literals at %u)", sh->nsecattr,
			 sgx_sa_max(), sh->nuniform, sh->smp_base,
			 sh->pool_base);
		return 0;
	}
	return 1;
}

/* Rebuild a fragment program for the swizzles the bound views ask for. The
 * same shape as the sRGB rebuild, and for the same reason: the part has no
 * texture swizzle, so what GL_ALPHA and GL_LUMINANCE mean is baked into the
 * program and changes with the view. */
/* The swizzles a program is compiled with: the views' own, except on a
 * shadow sampler, whose swizzle its comparison's lowering already applied.
 * buf holds n entries. */
static const uint16_t *swz_less_cmp(const struct sgx_shader *sh,
				    const uint16_t *swz, unsigned n,
				    uint16_t *buf)
{
	unsigned i;

	if (!sh->ncmp_key || !swz)
		return swz;
	for (i = 0; i < n; i++)
		buf[i] = i < sh->ncmp_key && sh->cmp_key[i] ?
			 SGX_SWZ_IDENTITY : swz[i];
	return buf;
}

/* Every key a fragment program has baked in, set from the program for a
 * rebuild - which then overrides the one it is rebuilding for - and cleared
 * after it. One place, so a rebuild for one key never drops another. */
static void sgx_fs_keys_set(const struct sgx_shader *sh)
{
	sgx_shader_face_swap((int)sh->face_key);
	sgx_shader_srgb_units(sh->srgb_key);
	sgx_shader_depth_units(sh->depth_key);
	sgx_shader_npot_units(sh->npot_key);
	sgx_shader_swz_units(sh->swz_key, sh->nswz_key);
	sgx_shader_cls_units(sh->cls_key, sh->ncls_key);
	sgx_shader_border_units(sh->border_key, sh->nborder_key);
	sgx_shader_txq_sizes(sh->txq_key, sh->ntxq_key);
}

static void sgx_fs_keys_clear(void)
{
	sgx_shader_face_swap(0);
	sgx_shader_srgb_units(0);
	sgx_shader_depth_units(0);
	sgx_shader_npot_units(0);
	sgx_shader_swz_units(NULL, 0);
	sgx_shader_cls_units(NULL, 0);
	sgx_shader_border_units(NULL, 0);
	sgx_shader_txq_sizes(NULL, 0);
}

/* Rebuild a fragment program for the units that wrap to a border colour. */
int sgx_shader_retarget_border(struct sgx_shader *sh,
			       const struct sgx_border_unit *b, unsigned n)
{
	char cerr[256] = "";
	enum sgx_shader_status st;

	if (!sh || sh->stage != UIR_STAGE_FRAGMENT ||
	    !sgx_shader_border_differs(sh, b, n))
		return 0;
	if (!sh->src_insns || !sh->src_io)
		return -1;
	sgx_shader_compile_lock();
	sgx_fs_keys_set(sh);
	sgx_shader_border_units(b, n);
	sgx_shader_prefer_preiterated(sh->tex_preiterated ? 1 : 0);
	st = sgx_shader_from_tgsi_io(sh, UIR_STAGE_FRAGMENT, sh->src_insns,
				     sh->src_n, NULL, 0, sh->src_io,
				     cerr, sizeof cerr);
	sgx_shader_prefer_preiterated(-1);
	sgx_fs_keys_clear();
	sgx_shader_compile_unlock();
	if (st != SGX_SHADER_OK) {
		fprintf(sgx_log(), "sgx: rebuilding for the border wrap "
			"failed: %s%s%s\n", sgx_shader_status_name(st),
			cerr[0] ? " - " : "", cerr);
		return -1;
	}
	return sgx_fs_fits(sh, cerr, sizeof cerr) ? 0 : -1;
}

/* Rebuild a fragment program for the sizes of the views it queries. */
int sgx_shader_retarget_txq(struct sgx_shader *sh, const float *sz,
			    unsigned n)
{
	char cerr[256] = "";
	enum sgx_shader_status st;

	if (!sh || sh->stage != UIR_STAGE_FRAGMENT ||
	    !sgx_shader_txq_differs(sh, sz, n))
		return 0;
	if (!sh->src_insns || !sh->src_io)
		return -1;
	sgx_shader_compile_lock();
	sgx_fs_keys_set(sh);
	sgx_shader_txq_sizes(sz, n);
	sgx_shader_prefer_preiterated(sh->tex_preiterated ? 1 : 0);
	st = sgx_shader_from_tgsi_io(sh, UIR_STAGE_FRAGMENT, sh->src_insns,
				     sh->src_n, NULL, 0, sh->src_io,
				     cerr, sizeof cerr);
	sgx_shader_prefer_preiterated(-1);
	sgx_fs_keys_clear();
	sgx_shader_compile_unlock();
	if (st != SGX_SHADER_OK) {
		fprintf(sgx_log(), "sgx: rebuilding for the queried texture "
			"sizes failed: %s%s%s\n", sgx_shader_status_name(st),
			cerr[0] ? " - " : "", cerr);
		return -1;
	}
	return sgx_fs_fits(sh, cerr, sizeof cerr) ? 0 : -1;
}

/* A variant's compile reads these keys from its own object, so it borrows
 * the program's for the build and hands the arrays back after */
static void sgx_fs_lend_keys(struct sgx_shader *v, const struct sgx_shader *sh)
{
	v->swz_key = sh->swz_key;
	v->nswz_key = sh->nswz_key;
	v->cmp_key = sh->cmp_key;
	v->ncmp_key = sh->ncmp_key;
	v->shadow_mask = sh->shadow_mask;
	v->clamp_key = sh->clamp_key;
}

/* The swizzles a build of sh is compiled with, as an array of v's own: a
 * swizzle build shares none with the program its other keys come from.
 * Returns -1 when there is no memory for it. */
static int sgx_fs_own_swz(struct sgx_shader *v, const struct sgx_shader *sh)
{
	v->swz_key = NULL;
	v->nswz_key = sh->nswz_key;
	if (!sh->nswz_key)
		return 0;
	v->swz_key = malloc(sh->nswz_key * sizeof *v->swz_key);
	if (!v->swz_key)
		return -1;
	memcpy(v->swz_key, sh->swz_key, sh->nswz_key * sizeof *v->swz_key);
	return 0;
}

static void sgx_fs_return_keys(struct sgx_shader *v)
{
	v->swz_key = NULL;
	v->nswz_key = 0;
	v->cmp_key = NULL;
	v->ncmp_key = 0;
}

/* Drop the kill-free build of a program, wherever the context names it */
static void sgx_fs_drop_nokill(struct sgx_context *ctx, struct sgx_shader *sh)
{
	if (!sh || !sh->nokill)
		return;
	if (ctx)
		sgx_forget_fs(ctx, sh->nokill);
	sgx_fs_drop_white(ctx, sh->nokill);
	sgx_fs_drop_f16(ctx, sh->nokill);
	sgx_shader_fini(sh->nokill);
	free(sh->nokill->src_insns);
	free(sh->nokill->src_io);
	free(sh->nokill->swz_key);
	free(sh->nokill);
	sh->nokill = NULL;
}

/* A build of the program from the TGSI ins (n instructions, owned from here),
 * with the keys the program has now, the border units bu (nb of them; -1
 * keeps the program's) and the laid-out coordinate cc (NULL, the program's);
 * NULL when it does not build. preiter is the form wanted, or -1 for the
 * program's own, which it then must have. swz (nswz units) are the view
 * swizzles to build for, NULL for the program's; the build keeps its own. */
static struct sgx_shader *sgx_fs_variant(struct sgx_shader *sh,
					 struct tgsi_insn *ins, unsigned n,
					 int preiter, int nb,
					 const struct sgx_border_unit *bu,
					 const unsigned char *cc,
					 const uint16_t *swz, unsigned nswz,
					 const char *what)
{
	struct sgx_shader *v = calloc(1, sizeof *v);
	char cerr[256] = "";
	enum sgx_shader_status st;
	uint16_t *own_swz = NULL;
	unsigned own_nswz;

	if (!swz) {
		swz = sh->swz_key;
		nswz = sh->nswz_key;
	}
	own_nswz = nswz;
	if (v && nswz) {
		own_swz = malloc(nswz * sizeof *own_swz);
		if (own_swz && swz_less_cmp(sh, swz, nswz, own_swz) == swz)
			memcpy(own_swz, swz, nswz * sizeof *own_swz);
	}
	if (!v || (nswz && !own_swz)) {
		free(v);
		free(own_swz);
		free(ins);
		return NULL;
	}
	sgx_shader_compile_lock();
	sgx_fs_keys_set(sh);
	if (nb >= 0)
		sgx_shader_border_units(bu, (unsigned)nb);
	sgx_shader_swz_units(own_swz, own_nswz);
	sgx_fs_lend_keys(v, sh);
	v->swz_key = own_swz;
	v->nswz_key = own_nswz;
	sgx_shader_prefer_preiterated(preiter >= 0 ? preiter :
				      sh->tex_preiterated ? 1 : 0);
	st = sgx_shader_from_tgsi_io(v, UIR_STAGE_FRAGMENT, ins, n, NULL, 0,
				     sh->src_io, cerr, sizeof cerr);
	sgx_shader_prefer_preiterated(-1);
	own_swz = v->swz_key;
	own_nswz = v->nswz_key;
	sgx_fs_return_keys(v);
	v->swz_key = own_swz;
	v->nswz_key = own_nswz;
	sgx_fs_keys_clear();
	sgx_shader_compile_unlock();
	/* Kept, like any program's, so its own builds can follow it */
	v->key_src = sh;
	v->src_insns = ins;
	v->src_n = n;
	v->src_io = malloc(sizeof *v->src_io);
	if (v->src_io)
		*v->src_io = *sh->src_io;
	if (st != SGX_SHADER_OK || !v->src_io ||
	    (preiter < 0 && v->tex_preiterated != sh->tex_preiterated) ||
	    (preiter >= 0 && v->tex_preiterated != (unsigned)preiter) ||
	    !sgx_fs_fits(v, cerr, sizeof cerr)) {
		sgx_dbg("no %s build of program %p: %s (%s)\n", what,
			(void *)sh, st != SGX_SHADER_OK ?
			sgx_shader_status_name(st) :
			"it differs from the program in form", cerr);
		sgx_shader_fini(v);
		free(v->src_insns);
		free(v->src_io);
		free(v->swz_key);
		free(v);
		return NULL;
	}
	if (v->coord_split_in >= 0)
		memcpy(v->coord_c, cc ? cc : sh->coord_c, sizeof v->coord_c);
	return v;
}

static void sgx_fs_free_variant(struct sgx_context *ctx, struct sgx_shader *v)
{
	if (ctx)
		sgx_forget_fs(ctx, v);
	sgx_fs_drop_nokill(ctx, v);
	sgx_fs_drop_white(ctx, v);
	sgx_fs_drop_f16(ctx, v);
	sgx_shader_fini(v);
	free(v->src_insns);
	free(v->src_io);
	free(v->swz_key);
	free(v->cls_key);
	free(v->border_key);
	free(v->txq_key);
	free(v);
}

/* The program without its kills, built with the keys the program has now */
static struct sgx_shader *sgx_fs_nokill(struct sgx_pipe_context *c,
					struct sgx_shader *sh)
{
	struct tgsi_insn *ins;
	struct sgx_shader *v;

	if (sh->nokill && sh->nokill_gen == sh->gen)
		return sh->nokill;
	sgx_fs_drop_nokill(&c->ctx, sh);
	if (sh->nokill_bad == 1 && sh->nokill_gen == sh->gen)
		return NULL;
	sh->nokill_gen = sh->gen;
	sh->nokill_bad = 1;
	if (!sh->src_insns || !sh->src_io)
		return NULL;
	ins = malloc(sh->src_n * sizeof *ins);
	if (!ins)
		return NULL;
	v = sgx_fs_variant(sh, ins, sgx_strip_kills(sh->src_insns, sh->src_n,
						     ins), -1, -1, NULL, NULL,
			   NULL, 0, "kill-free");
	if (v && v->uses_kill) {
		sgx_fs_free_variant(&c->ctx, v);
		v = NULL;
	}
	if (!v)
		return NULL;
	sh->nokill = v;
	sh->nokill_bad = 0;
	return v;
}

/* One build of a constant specialisation, for the border units it emulates
 * and the swizzles of the views its units sample */
struct sgx_cspec_build {
	struct sgx_cspec_build *next;
	struct sgx_shader *v;
	unsigned nb;
	struct sgx_border_unit *bu;
	unsigned nswz;
	uint16_t *swz;
};

/* One constant specialisation: the constant dwords and values it holds for,
 * the program's TGSI with the IFs they decide resolved (NULL when none was:
 * the program's own), which input and components each unit samples, and its
 * builds */
struct sgx_cspec {
	struct sgx_cspec *next;
	unsigned nkey;
	uint32_t *kidx, *kval;
	struct tgsi_insn *ins;
	unsigned n;
	unsigned char coord_c[3];
	int laid;
	int unit_in[SGX_MAX_TEX_UNITS];
	unsigned char unit_c[SGX_MAX_TEX_UNITS][2];
	struct sgx_cspec_build *builds;
	unsigned nbuilds;
};

/* Past this many a program's IFs depend on constants that keep changing;
 * it runs as it is from then on rather than building for each. The same
 * bound for the border keys of one specialisation. */
#define SGX_CSPEC_MAX	16u

static void sgx_fs_drop_cspec(struct sgx_context *ctx, struct sgx_shader *sh)
{
	while (sh && sh->cspec) {
		struct sgx_cspec *e = sh->cspec;

		sh->cspec = e->next;
		while (e->builds) {
			struct sgx_cspec_build *b = e->builds;

			e->builds = b->next;
			if (b->v)
				sgx_fs_free_variant(ctx, b->v);
			free(b->bu);
			free(b->swz);
			free(b);
		}
		free(e->kidx);
		free(e->kval);
		free(e->ins);
		free(e);
	}
	if (sh)
		sh->ncspec = 0;
}

/* Which input and components each unit's samples read: -1 for a unit not
 * sampled, -2 for one sampled at anything else */
static void sgx_cspec_units(struct sgx_cspec *e, const struct tgsi_insn *in,
			    unsigned n)
{
	unsigned i, u;

	for (u = 0; u < SGX_MAX_TEX_UNITS; u++)
		e->unit_in[u] = -1;
	for (i = 0; i < n; i++) {
		const struct tgsi_insn *t = &in[i];
		unsigned c0, c1;

		if (t->nsrc < 2 || t->src[1].file != TGSI_F_SAMPLER)
			continue;
		u = t->src[1].index;
		if (u >= SGX_MAX_TEX_UNITS)
			continue;
		c0 = t->src[0].swizzle & 3u;
		c1 = (t->src[0].swizzle >> 2) & 3u;
		if (t->opcode != TGSI_OPCODE_TEX ||
		    t->src[0].file != TGSI_F_INPUT || t->src[0].negate ||
		    t->src[0].absolute || t->tex_target != TGSI_TEX_2D ||
		    (e->unit_in[u] >= 0 &&
		     (e->unit_in[u] != (int)t->src[0].index ||
		      e->unit_c[u][0] != c0 || e->unit_c[u][1] != c1))) {
			e->unit_in[u] = -2;
			continue;
		}
		if (e->unit_in[u] == -2)
			continue;
		e->unit_in[u] = (int)t->src[0].index;
		e->unit_c[u][0] = (unsigned char)c0;
		e->unit_c[u][1] = (unsigned char)c1;
	}
}

/* The range of one float component of a vertex input over the draw's
 * vertices; 0 when it cannot be read */
static int sgx_draw_input_range(struct sgx_pipe_context *c,
				const struct pipe_draw_info *info,
				const struct pipe_draw_start_count_bias *draws,
				unsigned num_draws, unsigned in, unsigned comp,
				float *lo_v, float *hi_v)
{
	const struct pipe_vertex_element *el;
	const struct pipe_vertex_buffer *vb;
	const unsigned char *p;
	int64_t lo, hi, k;
	size_t size, base;
	unsigned stride, nc;

	if (!c->velems || num_draws != 1 || in >= c->velems->n)
		return 0;
	el = &c->velems->el[in];
	if (el->instance_divisor || el->vertex_buffer_index >= c->nvb)
		return 0;
	switch (el->src_format) {
	case PIPE_FORMAT_R32_FLOAT: nc = 1; break;
	case PIPE_FORMAT_R32G32_FLOAT: nc = 2; break;
	case PIPE_FORMAT_R32G32B32_FLOAT: nc = 3; break;
	case PIPE_FORMAT_R32G32B32A32_FLOAT: nc = 4; break;
	default: return 0;
	}
	if (comp >= nc)
		return 0;
	vb = &c->vb[el->vertex_buffer_index];
	p = vb->is_user_buffer ? vb->buffer.user :
	    vb->buffer.resource ? sgx_pipe_resource_cpu(&c->base,
							vb->buffer.resource) :
	    NULL;
	if (!p)
		return 0;
	size = !vb->is_user_buffer ? (size_t)vb->buffer.resource->width0 :
				     SIZE_MAX;
	if (info->index_size) {
		if (!info->index_bounds_valid)
			return 0;
		lo = (int64_t)info->min_index + draws[0].index_bias;
		hi = (int64_t)info->max_index + draws[0].index_bias;
	} else {
		if (!draws[0].count)
			return 0;
		lo = draws[0].start;
		hi = (int64_t)draws[0].start + draws[0].count - 1;
	}
	stride = el->src_stride;
	if (!stride)
		lo = hi = 0;
	base = (size_t)vb->buffer_offset + el->src_offset + comp * 4u;
	if (lo < 0 || hi < lo || base + (size_t)hi * stride + 4u > size)
		return 0;
	for (k = lo; k <= hi; k++) {
		float f;

		memcpy(&f, p + base + (size_t)k * stride, sizeof f);
		if (f != f)
			return 0;
		if (k == lo || f < *lo_v)
			*lo_v = f;
		if (k == lo || f > *hi_v)
			*hi_v = f;
	}
	return 1;
}

/* Whether the unit's coordinates stay inside the texture over the draw, so
 * its border can never be sampled: the varying copies a vertex input, and an
 * interpolated value lies between the vertices'. Nearest reads inside for
 * [0, 1]; filtered, half a texel in from each edge. */
static int sgx_cspec_unit_inside(struct sgx_pipe_context *c,
				 const struct sgx_cspec *e,
				 const struct sgx_shader *sh, unsigned u,
				 const struct sgx_border_unit *b,
				 const struct pipe_draw_info *info,
				 const struct pipe_draw_start_count_bias *draws,
				 unsigned num_draws)
{
	const struct sgx_pipe_vs *v = c->vs;
	const struct sgx_vs_pass *pass = NULL;
	int fi = e->unit_in[u];
	unsigned k, a;

	if (fi < 0 || !v || !sh->src_io || (unsigned)fi >= sh->src_io->nin ||
	    b->clamp || (b->axes & 4u))
		return 0;
	for (k = 0; k < v->npass; k++)
		if (v->pass[k].sem_name == sh->src_io->in_semantic[fi] &&
		    v->pass[k].sem_index == sh->src_io->in_index[fi])
			pass = &v->pass[k];
	if (!pass)
		return 0;
	for (a = 0; a < 2; a++) {
		unsigned vc = e->unit_c[u][a];
		float lo = 0.0f, hi = 0.0f, size = b->size[a], m, top;

		if (!((b->axes >> a) & 1u))
			continue;
		if (pass->in[vc] < 0 ||
		    !sgx_draw_input_range(c, info, draws, num_draws,
					  (unsigned)pass->in[vc],
					  pass->comp[vc], &lo, &hi))
			return 0;
		top = b->rect ? size : 1.0f;
		m = !b->linear ? 0.0f : b->rect ? 0.5f : 0.5f / size;
		if (lo < m || hi > top - m)
			return 0;
	}
	return 1;
}

/* The build of the program for the constants and the draw: an IF the
 * constants decide costs every pixel both arms and its test otherwise -
 * glamor's composite program tests its repeat modes, uniforms, and ran all
 * four for both source and mask, 398 instructions a pixel - and a border
 * the draw cannot reach costs the unit its fetch before the program runs.
 * bu is the border key of the bound samplers; NULL when the program itself
 * is to run. */
static struct sgx_shader *sgx_fs_cspec(struct sgx_pipe_context *c,
				       struct sgx_shader *sh,
				       const struct sgx_border_unit *bu,
				       unsigned nb,
				       const struct pipe_draw_info *info,
				       const struct pipe_draw_start_count_bias
				       *draws, unsigned num_draws)
{
	const uint32_t *k = c->ctx.fs_const;
	unsigned nk = c->ctx.fs_const_dwords, dw = (nk + 31u) / 32u, i, m;
	struct sgx_border_unit eff[SGX_MAX_TEX_UNITS];
	unsigned neff = 0, dropped = 0, nswz = 0, swzd = 0;
	uint16_t swz[SGX_MAX_TEX_UNITS];
	struct sgx_cspec_build *b;
	struct sgx_cspec *e;
	struct tgsi_insn *ins;
	uint32_t *key;

	if (!sh->src_insns || !sh->src_io)
		return NULL;
	/* The bound views' swizzles on the units the program samples: a build
	 * per swizzle, so an X8 view beside an A8 one costs no rebuild */
	for (i = 0; i < SGX_MAX_TEX_UNITS && (sh->sampler_mask >> i); i++) {
		swz[i] = (sh->sampler_mask >> i) & 1u && i < c->nswz ?
			 c->swz[i] : SGX_SWZ_IDENTITY;
		if (swz[i] != SGX_SWZ_IDENTITY)
			nswz = i + 1u;
	}
	if (!SGX_ENVS("SGX_NO_SWZ_BUILD"))
		swzd = sgx_shader_swz_differs(sh, swz, nswz);
	else if (sgx_shader_swz_differs(sh, swz, nswz))
		return NULL;
	if (sh->cspec_gen != sh->gen) {
		sgx_fs_drop_cspec(&c->ctx, sh);
		sh->cspec_gen = sh->gen;
	}
	for (e = sh->cspec; e; e = e->next) {
		for (i = 0; i < e->nkey; i++)
			if (e->kidx[i] >= nk || k[e->kidx[i]] != e->kval[i])
				break;
		if (i == e->nkey)
			break;
	}
	if (!e) {
		if (sh->ncspec >= SGX_CSPEC_MAX)
			return NULL;
		e = calloc(1, sizeof *e);
		key = calloc(dw ? dw : 1u, sizeof *key);
		ins = malloc(sh->src_n * sizeof *ins);
		if (!e || !key || !ins) {
			free(e);
			free(key);
			free(ins);
			return NULL;
		}
		m = sgx_branch_spec(sh->src_insns, sh->src_n, k, nk, ins, key);
		for (i = 0; i < nk; i++)
			e->nkey += (key[i / 32] >> (i % 32)) & 1u;
		e->kidx = malloc((e->nkey ? e->nkey : 1u) * sizeof *e->kidx);
		e->kval = malloc((e->nkey ? e->nkey : 1u) * sizeof *e->kval);
		if (!e->kidx || !e->kval) {
			free(e->kidx);
			free(e->kval);
			free(e);
			free(key);
			free(ins);
			return NULL;
		}
		e->nkey = 0;
		for (i = 0; i < nk; i++)
			if ((key[i / 32] >> (i % 32)) & 1u) {
				e->kidx[e->nkey] = i;
				e->kval[e->nkey++] = k[i];
			}
		free(key);
		e->coord_c[0] = 0;
		e->coord_c[1] = 1;
		e->coord_c[2] = 2;
		if (m) {
			/* Branch-free now, so a sample the IFs kept reading
			 * a temporary can name its varying */
			int cin = -1;

			if (sh->coord_split_in < 0)
				e->laid = sgx_fs_lay_coord(ins, m, &cin,
							   e->coord_c);
			sgx_fs_fold_coord(ins, m);
			m = sgx_fs_drop_dead_moves(ins, m);
			sgx_dump_tgsi(UIR_STAGE_FRAGMENT, ins, m);
			e->ins = ins;
			e->n = m;
		} else {
			free(ins);
		}
		sgx_cspec_units(e, e->ins ? e->ins : sh->src_insns,
				e->ins ? e->n : sh->src_n);
		e->next = sh->cspec;
		sh->cspec = e;
		sh->ncspec++;
		if (m)
			sgx_dbg("program %p: %u of %u instructions for %u "
				"constant dword(s)\n", (void *)sh, m,
				sh->src_n, e->nkey);
	}
	/* The border units this draw can reach */
	memset(eff, 0, sizeof eff);
	for (i = 0; i < nb && i < SGX_MAX_TEX_UNITS; i++) {
		if (!bu[i].axes)
			continue;
		if (!SGX_ENVS("SGX_NO_BORDER_DROP") &&
		    sgx_cspec_unit_inside(c, e, sh, i, &bu[i], info, draws,
					  num_draws)) {
			dropped++;
			continue;
		}
		eff[i] = bu[i];
		neff = i + 1;
	}
	if (!e->ins && !dropped && !swzd)
		return NULL;
	for (b = e->builds; b; b = b->next)
		if (b->nb == neff &&
		    (!neff || !memcmp(b->bu, eff, neff * sizeof *eff)) &&
		    b->nswz == nswz &&
		    (!nswz || !memcmp(b->swz, swz, nswz * sizeof *swz)))
			return b->v;
	if (e->nbuilds >= SGX_CSPEC_MAX)
		return NULL;
	b = calloc(1, sizeof *b);
	ins = malloc((e->ins ? e->n : sh->src_n) * sizeof *ins);
	if (b && neff)
		b->bu = malloc(neff * sizeof *b->bu);
	if (b && nswz)
		b->swz = malloc(nswz * sizeof *b->swz);
	if (!b || !ins || (neff && !b->bu) || (nswz && !b->swz)) {
		if (b) {
			free(b->bu);
			free(b->swz);
		}
		free(b);
		free(ins);
		return NULL;
	}
	b->nb = neff;
	if (neff)
		memcpy(b->bu, eff, neff * sizeof *eff);
	b->nswz = nswz;
	if (nswz)
		memcpy(b->swz, swz, nswz * sizeof *swz);
	memcpy(ins, e->ins ? e->ins : sh->src_insns,
	       (e->ins ? e->n : sh->src_n) * sizeof *ins);
	/* The fetch before the program runs first, then the program's own
	 * form. A border the program emulates computes the coordinate, so a
	 * build with one takes the program's form. */
	if (!neff && !SGX_ENVS("SGX_CSPEC_SAME_FORM")) {
		struct tgsi_insn *copy = malloc((e->ins ? e->n : sh->src_n) *
						sizeof *copy);

		if (copy) {
			memcpy(copy, ins, (e->ins ? e->n : sh->src_n) *
			       sizeof *copy);
			b->v = sgx_fs_variant(sh, copy, e->ins ? e->n :
					      sh->src_n, 1, neff, eff,
					      e->laid ? e->coord_c : NULL,
					      swz, nswz,
					      "pre-iterated specialised");
		}
	}
	if (b->v)
		free(ins);
	else
		b->v = sgx_fs_variant(sh, ins, e->ins ? e->n : sh->src_n, -1,
				      neff, eff, e->laid ? e->coord_c : NULL,
				      swz, nswz, "constant-specialised");
	sgx_dbg("program %p: build for %u border unit(s), %u dropped: %u USSE "
		"instructions, preiterated %d\n", (void *)sh, neff, dropped,
		b->v ? b->v->ninsns : 0, b->v ? (int)b->v->tex_preiterated : -1);
	b->next = e->builds;
	e->builds = b;
	e->nbuilds++;
	return b->v;
}

static void sgx_fs_drop_f16(struct sgx_context *ctx, struct sgx_shader *sh)
{
	unsigned p;

	for (p = 0; sh && p < 2; p++) {
		if (!sh->f16v[p])
			continue;
		if (ctx)
			sgx_forget_fs(ctx, sh->f16v[p]);
		sgx_shader_fini(sh->f16v[p]);
		free(sh->f16v[p]);
		sh->f16v[p] = NULL;
	}
}

static void sgx_fs_drop_white(struct sgx_context *ctx, struct sgx_shader *sh)
{
	if (!sh || !sh->white)
		return;
	if (ctx)
		sgx_forget_fs(ctx, sh->white);
	sgx_fs_drop_f16(ctx, sh->white);
	sgx_shader_fini(sh->white);
	free(sh->white->src_insns);
	free(sh->white->src_io);
	free(sh->white->cls_key);
	free(sh->white->border_key);
	free(sh->white->txq_key);
	free(sh->white->swz_key);
	free(sh->white);
	sh->white = NULL;
}

/* The fragment input carrying the primary colour, or -1 */
static int sgx_fs_colour_input(const struct sgx_shader *sh)
{
	unsigned i;

	for (i = 0; sh->src_io && i < sh->src_io->nin; i++)
		if (sh->src_io->in_semantic[i] == SGX_SEM_COLOR &&
		    sh->src_io->in_index[i] == 0)
			return (int)i;
	return -1;
}

/* The program with its colour input read as 1.0 and no longer declared, so
 * the record carries no colour and nothing is iterated for it. Exact for a
 * draw whose every vertex colour is white. */
static struct sgx_shader *sgx_fs_white(struct sgx_pipe_context *c,
				       struct sgx_shader *sh)
{
	const struct sgx_shader *ks = sh->key_src ? sh->key_src : sh;
	struct tgsi_insn *ins;
	struct tgsi_io *io;
	struct sgx_shader *v;
	char cerr[256] = "";
	enum sgx_shader_status st;
	unsigned i, k;
	int ci;

	if (sh->white && sh->white_gen == sh->gen)
		return sh->white;
	sgx_fs_drop_white(&c->ctx, sh);
	if (sh->white_bad && sh->white_gen == sh->gen)
		return NULL;
	sh->white_gen = sh->gen;
	sh->white_bad = 1;
	ci = sgx_fs_colour_input(sh);
	/* a split coordinate names an input by number */
	if (ci < 0 || !sh->src_insns || sh->coord_split_in >= 0)
		return NULL;
	ins = malloc(sh->src_n * sizeof *ins);
	io = malloc(sizeof *io);
	v = calloc(1, sizeof *v);
	if (!ins || !io || !v) {
		free(ins);
		free(io);
		free(v);
		return NULL;
	}
	memcpy(ins, sh->src_insns, sh->src_n * sizeof *ins);
	for (i = 0; i < sh->src_n; i++)
		for (k = 0; k < ins[i].nsrc; k++) {
			struct tgsi_src *r = &ins[i].src[k];

			if (r->file != TGSI_F_INPUT)
				continue;
			if (r->index == (unsigned)ci) {
				r->file = TGSI_F_IMMEDIATE;
				r->index = 0;
				r->imm[0] = r->imm[1] = r->imm[2] =
					r->imm[3] = 1.0f;
			} else if (r->index > (unsigned)ci) {
				r->index--;
			}
		}
	*io = *sh->src_io;
	for (i = (unsigned)ci; i + 1 < io->nin; i++) {
		io->in_semantic[i] = io->in_semantic[i + 1];
		io->in_index[i] = io->in_index[i + 1];
	}
	io->nin--;
	sgx_shader_compile_lock();
	sgx_fs_keys_set(ks);
	sgx_fs_lend_keys(v, ks);
	if (sgx_fs_own_swz(v, sh)) {
		v->swz_key = NULL;
		st = SGX_SHADER_TRANSLATE_FAILED;
	} else {
		uint16_t *own;
		unsigned nown;

		sgx_shader_swz_units(v->swz_key, v->nswz_key);
		v->clamp_key = sh->clamp_key;
		sgx_shader_prefer_preiterated(sh->tex_preiterated ? 1 : 0);
		st = sgx_shader_from_tgsi_io(v, UIR_STAGE_FRAGMENT, ins,
					     sh->src_n, NULL, 0, io, cerr,
					     sizeof cerr);
		sgx_shader_prefer_preiterated(-1);
		own = v->swz_key;
		nown = v->nswz_key;
		sgx_fs_return_keys(v);
		v->swz_key = own;
		v->nswz_key = nown;
	}
	sgx_fs_keys_clear();
	sgx_shader_compile_unlock();
	v->key_src = ks;
	v->src_insns = ins;
	v->src_n = sh->src_n;
	v->src_io = io;
	if (st != SGX_SHADER_OK || v->uses_kill != sh->uses_kill ||
	    v->tex_preiterated != sh->tex_preiterated ||
	    !sgx_fs_fits(v, cerr, sizeof cerr)) {
		sgx_dbg("no white-colour build of program %p: %s\n",
			(void *)sh, st != SGX_SHADER_OK ?
			sgx_shader_status_name(st) :
			"it differs from the program in form");
		sgx_shader_fini(v);
		free(v->src_insns);
		free(v->src_io);
		free(v->cls_key);
		free(v->border_key);
		free(v->txq_key);
		free(v->swz_key);
		free(v);
		return NULL;
	}
	sh->white = v;
	sh->white_bad = 0;
	return v;
}

/* The build of a program for one pass of a half-float target: the same
 * source and keys, packing that pass's two channels as an f16 pair. Kept
 * until the program is rebuilt. */
static struct sgx_shader *sgx_fs_f16(struct sgx_context *ctx,
				     struct sgx_shader *sh, unsigned pass)
{
	struct sgx_shader *v;
	char cerr[256] = "";
	enum sgx_shader_status st;

	if (!sh || pass > 1 || sh->stage != UIR_STAGE_FRAGMENT)
		return NULL;
	if (sh->f16v[pass] && sh->f16v_gen[pass] == sh->gen)
		return sh->f16v[pass];
	if (sh->f16v[pass]) {
		sgx_forget_fs(ctx, sh->f16v[pass]);
		sgx_shader_fini(sh->f16v[pass]);
		free(sh->f16v[pass]);
		sh->f16v[pass] = NULL;
	}
	if (!sh->src_insns || !sh->src_io) {
		sgx_dbg("no half-float pass %u build of program %p: no source "
			"kept (f16 key %u)\n", pass, (void *)sh, sh->f16_key);
		return NULL;
	}
	v = calloc(1, sizeof *v);
	if (!v)
		return NULL;
	sgx_shader_compile_lock();
	sgx_fs_keys_set(sh->key_src ? sh->key_src : sh);
	sgx_fs_lend_keys(v, sh->key_src ? sh->key_src : sh);
	if (sgx_fs_own_swz(v, sh)) {
		v->swz_key = NULL;
		st = SGX_SHADER_TRANSLATE_FAILED;
	} else {
		sgx_shader_swz_units(v->swz_key, v->nswz_key);
		sgx_shader_f16_out((int)pass + 1);
		sgx_shader_prefer_preiterated(sh->tex_preiterated ? 1 : 0);
		st = sgx_shader_from_tgsi_io(v, UIR_STAGE_FRAGMENT,
					     sh->src_insns, sh->src_n, NULL, 0,
					     sh->src_io, cerr, sizeof cerr);
		sgx_shader_prefer_preiterated(-1);
		free(v->swz_key);
	}
	sgx_fs_return_keys(v);
	sgx_shader_f16_out(0);
	sgx_fs_keys_clear();
	sgx_shader_compile_unlock();
	if (st != SGX_SHADER_OK) {
		fprintf(sgx_log(), "sgx: no half-float pass %u build of program "
			"%p: %s%s%s\n", pass, (void *)sh,
			sgx_shader_status_name(st), cerr[0] ? " - " : "", cerr);
		sgx_shader_fini(v);
		free(v);
		return NULL;
	}
	if (sh->coord_split_in >= 0)
		memcpy(v->coord_c, sh->coord_c, sizeof v->coord_c);
	sh->f16v[pass] = v;
	sh->f16v_gen[pass] = sh->gen;
	return v;
}

/* sgx_context's hook for the pass variants of a record's program */
static const struct sgx_shader *sgx_fs_pass_hook(struct sgx_context *ctx,
						 const struct sgx_shader *fs,
						 unsigned pass)
{
	return sgx_fs_f16(ctx, (struct sgx_shader *)fs, pass);
}

int sgx_shader_retarget_swz(struct sgx_shader *sh, const uint16_t *swz,
			    unsigned n)
{
	char cerr[256] = "";
	enum sgx_shader_status st;
	uint16_t *buf;

	if (!sh || sh->stage != UIR_STAGE_FRAGMENT)
		return 0;
	if (!sgx_shader_swz_differs(sh, swz, n))
		return 0;
	if (!sh->src_insns || !sh->src_io)
		return -1;
	buf = n ? malloc(n * sizeof *buf) : NULL;
	if (n && !buf)
		return -1;
	sgx_shader_compile_lock();
	sgx_fs_keys_set(sh);
	sgx_shader_swz_units(swz_less_cmp(sh, swz, n, buf), n);
	sgx_shader_prefer_preiterated(sh->tex_preiterated ? 1 : 0);
	st = sgx_shader_from_tgsi_io(sh, UIR_STAGE_FRAGMENT, sh->src_insns,
				     sh->src_n, NULL, 0, sh->src_io,
				     cerr, sizeof cerr);
	sgx_shader_prefer_preiterated(-1);
	sgx_fs_keys_clear();
	sgx_shader_compile_unlock();
	free(buf);
	if (st != SGX_SHADER_OK) {
		fprintf(sgx_log(), "sgx: rebuilding for texture swizzles "
			"failed: %s%s%s\n", sgx_shader_status_name(st),
			cerr[0] ? " - " : "", cerr);
		return -1;
	}
	if (!sgx_fs_fits(sh, cerr, sizeof cerr)) {
		fprintf(sgx_log(), "sgx: rebuilding for texture swizzles no "
			"longer fits: %s - the draw is skipped\n", cerr);
		return -1;
	}
	return 0;
}

/* A texture the unit cannot wrap by itself: its size is not a power of two,
 * and the sampler asks for a wrap that repeats. Clamping modes are exact at
 * any size and are left to the unit. */
static int npot_axis(uint32_t size, enum sgx_wrap w, int mirror)
{
	if (!size || !(size & (size - 1u)))
		return 0;
	return mirror ? w == SGX_WRAP_MIRROR_REPEAT : w == SGX_WRAP_REPEAT;
}

/* A fragment program is rebuilt in place, and the draws already in the frame
 * name that object - so they go out first, as for every other key. */
static void sgx_fs_before_rebuild(struct sgx_pipe_context *c, const char *why)
{
	if (!c->ctx.draws)
		return;
	sgx_perf_note(why);
	sgx_flush(&c->ctx);
	sgx_set_clear_enable(&c->ctx, 0);
}

/* What each unit that wraps to a border colour needs baked in: its axes,
 * its filter, the base level's size and the colour. Returns the count of
 * entries up to the last such unit. */
/* The size of each bound view at its first level, as a texture size query
 * answers it: width, height, depth and the levels the view has. */
static unsigned sgx_txq_key(const struct sgx_pipe_context *c, float *out)
{
	unsigned u, n = 0;

	memset(out, 0, SGX_MAX_TEX_UNITS * SGX_TXQ_DW * sizeof *out);
	for (u = 0; u < SGX_MAX_TEX_UNITS; u++) {
		const struct pipe_sampler_view *pv = c->cur_views[u];
		const struct pipe_resource *t;
		unsigned lvl;

		if (!pv || !pv->texture)
			continue;
		t = pv->texture;
		lvl = pv->u.tex.first_level;
		out[u * SGX_TXQ_DW + 0] = (float)u_minify(t->width0, lvl);
		out[u * SGX_TXQ_DW + 1] = (float)u_minify(t->height0, lvl);
		out[u * SGX_TXQ_DW + 2] = (float)u_minify(t->depth0, lvl);
		out[u * SGX_TXQ_DW + 3] = (float)(pv->u.tex.last_level -
						  lvl + 1u);
		n = u + 1;
	}
	return n;
}

static unsigned sgx_border_key(const struct sgx_pipe_context *c,
			       struct sgx_border_unit *out)
{
	unsigned u, n = 0;

	memset(out, 0, SGX_MAX_TEX_UNITS * sizeof *out);
	for (u = 0; u < SGX_MAX_TEX_UNITS; u++) {
		const struct sgx_sampler_state *st = c->cur_samplers[u];
		const struct pipe_sampler_view *pv = c->cur_views[u];
		const struct pipe_resource *t;
		unsigned lvl;

		if (!st || !pv || !pv->texture || !st->border_axes ||
		    pv->target == PIPE_TEXTURE_CUBE)
			continue;
		t = pv->texture;
		lvl = pv->u.tex.first_level;
		{
			/* Only the axes the view has: a 2D sampler's r wrap
			 * is state the sample never reads. */
			unsigned char dim = pv->target == PIPE_TEXTURE_3D ? 7u :
					    pv->target == PIPE_TEXTURE_1D ? 1u :
					    3u;

			out[u].axes = st->border_axes & dim;
			out[u].clamp = st->clamp_axes & dim;
		}
		if (!out[u].axes)
			continue;
		out[u].rect = pv->target == PIPE_TEXTURE_RECT;
		out[u].linear = st->mag_filter == SGX_FILTER_LINEAR;
		out[u].size[0] = (float)u_minify(t->width0, lvl);
		out[u].size[1] = (float)u_minify(t->height0, lvl);
		out[u].size[2] = (float)u_minify(t->depth0, lvl);
		memcpy(out[u].rgba, st->border_color, sizeof out[u].rgba);
		n = u + 1;
	}
	return n;
}

static unsigned sgx_npot_wrap_mask(const struct sgx_pipe_context *c)
{
	unsigned rs = 0, rt = 0, ms = 0, mt = 0, u;

	/* SGX_NO_NPOT_WRAP gives the unit's own REPEAT back, which wraps at
	 * the padded power of two. It is wrong for a texture that is not one,
	 * and it is the only way to tell this pass apart from a defect that
	 * merely arrived with it - which is what it was wanted for. */
	if (SGX_ENVS("SGX_NO_NPOT_WRAP"))
		return 0;
	for (u = 0; u < SGX_MAX_TEX_UNITS; u++) {
		const struct sgx_sampler_state *st = c->cur_samplers[u];
		const struct pipe_sampler_view *pv = c->cur_views[u];
		const struct sgx_pipe_resource *r;

		if (!st || !pv || !pv->texture)
			continue;
		r = (const struct sgx_pipe_resource *)pv->texture;
		rs |= (unsigned)npot_axis(r->r.width, st->wrap_s, 0) << u;
		rt |= (unsigned)npot_axis(r->r.height, st->wrap_t, 0) << u;
		ms |= (unsigned)npot_axis(r->r.width, st->wrap_s, 1) << u;
		mt |= (unsigned)npot_axis(r->r.height, st->wrap_t, 1) << u;
	}
	return SGX_NPOT_KEY(rs, rt, ms, mt);
}

int sgx_shader_retarget_srgb(struct sgx_shader *sh, unsigned mask)
{
	char cerr[256] = "";
	enum sgx_shader_status st;

	if (!sh || sh->stage != UIR_STAGE_FRAGMENT || sh->srgb_key == mask)
		return 0;
	if (!sh->src_insns || !sh->src_io)
		return -1;
	sgx_shader_compile_lock();
	sgx_fs_keys_set(sh);
	sgx_shader_srgb_units(mask);
	sgx_shader_prefer_preiterated(sh->tex_preiterated ? 1 : 0);
	st = sgx_shader_from_tgsi_io(sh, UIR_STAGE_FRAGMENT, sh->src_insns,
				     sh->src_n, NULL, 0, sh->src_io,
				     cerr, sizeof cerr);
	sgx_shader_prefer_preiterated(-1);
	sgx_fs_keys_clear();
	sgx_shader_compile_unlock();
	if (st != SGX_SHADER_OK) {
		fprintf(sgx_log(), "sgx: rebuilding for sRGB units %x failed: "
			"%s%s%s\n", mask, sgx_shader_status_name(st),
			cerr[0] ? " - " : "", cerr);
		return -1;
	}
	if (!sgx_fs_fits(sh, cerr, sizeof cerr)) {
		fprintf(sgx_log(), "sgx: rebuilding for sRGB units %x no longer "
			"fits: %s - the draw is skipped\n", mask, cerr);
		return -1;
	}
	return 0;
}

/* And the same for the units carrying a depth view: the reassembly is baked
 * into the program, so binding a depth texture where a colour one was rebuilds
 * it. */
int sgx_shader_retarget_depth(struct sgx_shader *sh, unsigned mask)
{
	char cerr[256] = "";
	enum sgx_shader_status st;

	if (!sh || sh->stage != UIR_STAGE_FRAGMENT || sh->depth_key == mask)
		return 0;
	if (!sh->src_insns || !sh->src_io)
		return -1;
	sgx_shader_compile_lock();
	sgx_fs_keys_set(sh);
	sgx_shader_depth_units(mask);
	sgx_shader_prefer_preiterated(sh->tex_preiterated ? 1 : 0);
	st = sgx_shader_from_tgsi_io(sh, UIR_STAGE_FRAGMENT, sh->src_insns,
				     sh->src_n, NULL, 0, sh->src_io,
				     cerr, sizeof cerr);
	sgx_shader_prefer_preiterated(-1);
	sgx_fs_keys_clear();
	sgx_shader_compile_unlock();
	if (st != SGX_SHADER_OK) {
		fprintf(sgx_log(), "sgx: rebuilding for depth units %x failed: "
			"%s%s%s\n", mask, sgx_shader_status_name(st),
			cerr[0] ? " - " : "", cerr);
		return -1;
	}
	if (!sgx_fs_fits(sh, cerr, sizeof cerr)) {
		fprintf(sgx_log(), "sgx: rebuilding for depth units %x no "
			"longer fits: %s - the draw is skipped\n", mask, cerr);
		return -1;
	}
	return 0;
}

/* Rebuild a program for a different set of self-wrapped units. Which units
 * need it depends on the bound views and samplers, not on the program, so it
 * is baked in the way the sRGB mask is and rebuilt when it changes. */
int sgx_shader_retarget_npot(struct sgx_shader *sh, unsigned mask)
{
	char cerr[256] = "";
	enum sgx_shader_status st;

	if (!sh || sh->stage != UIR_STAGE_FRAGMENT || sh->npot_key == mask)
		return 0;
	if (!sh->src_insns || !sh->src_io)
		return -1;
	sgx_shader_compile_lock();
	sgx_fs_keys_set(sh);
	sgx_shader_npot_units(mask);
	sgx_shader_prefer_preiterated(sh->tex_preiterated ? 1 : 0);
	st = sgx_shader_from_tgsi_io(sh, UIR_STAGE_FRAGMENT, sh->src_insns,
				     sh->src_n, NULL, 0, sh->src_io,
				     cerr, sizeof cerr);
	sgx_shader_prefer_preiterated(-1);
	sgx_fs_keys_clear();
	sgx_shader_compile_unlock();
	if (st != SGX_SHADER_OK) {
		fprintf(sgx_log(), "sgx: rebuilding for the wrap of units %x "
			"failed: %s%s%s\n", mask, sgx_shader_status_name(st),
			cerr[0] ? " - " : "", cerr);
		return -1;
	}
	if (!sgx_fs_fits(sh, cerr, sizeof cerr)) {
		fprintf(sgx_log(), "sgx: rebuilding for the wrap of units %x "
			"no longer fits: %s - the draw is skipped\n", mask,
			cerr);
		return -1;
	}
	return 0;
}

/* Rebuild a program reading gl_FrontFacing for the other winding: which
 * device-space winding is front is baked in, the way the vendor's driver
 * carries it as a uniform (opengles2/uniform.c GLSLBV_PMXSWAPFRONTFACE), and
 * glFrontFace changes it. */
int sgx_shader_retarget_face(struct sgx_shader *sh, unsigned swap)
{
	char cerr[256] = "";
	enum sgx_shader_status st;

	if (!sh || sh->stage != UIR_STAGE_FRAGMENT || sh->face_in < 0 ||
	    sh->face_key == swap)
		return 0;
	if (!sh->src_insns || !sh->src_io)
		return -1;
	sgx_shader_compile_lock();
	sgx_fs_keys_set(sh);
	sgx_shader_face_swap((int)swap);
	sgx_shader_prefer_preiterated(sh->tex_preiterated ? 1 : 0);
	st = sgx_shader_from_tgsi_io(sh, UIR_STAGE_FRAGMENT, sh->src_insns,
				     sh->src_n, NULL, 0, sh->src_io,
				     cerr, sizeof cerr);
	sgx_shader_prefer_preiterated(-1);
	sgx_fs_keys_clear();
	sgx_shader_compile_unlock();
	if (st != SGX_SHADER_OK) {
		fprintf(sgx_log(), "sgx: rebuilding for the front face failed: "
			"%s%s%s\n", sgx_shader_status_name(st),
			cerr[0] ? " - " : "", cerr);
		return -1;
	}
	/* Over budget, and still the program every draw after this one will
	 * use: the key was set by the compile above, so nothing rebuilds
	 * again and the caller stops asking. Skipping only the draw that
	 * happened to trigger the rebuild is not a budget being enforced, it
	 * is one quad missing from the picture - which is what
	 * "front facing, GL_CW" was: the counter-clockwise quad, the draw
	 * glFrontFace changed the winding for, came back black while the
	 * clockwise one drawn with the very same program came back right.
	 * So it is reported, once, and drawn. */
	if (!sgx_fs_fits(sh, cerr, sizeof cerr)) {
		static int said;

		if (!said++)
			fprintf(sgx_log(), "sgx: the program rebuilt for the "
				"front face is past a budget: %s - it is drawn "
				"with anyway, as every later draw is\n", cerr);
	}
	return 0;
}

int sgx_shader_retarget_clamp(struct sgx_shader *sh, unsigned clamp)
{
	char cerr[256] = "";
	enum sgx_shader_status st;

	if (!sh || sh->stage != UIR_STAGE_FRAGMENT || !sh->modulate ||
	    sh->clamp_key == clamp)
		return 0;
	if (!sh->src_insns || !sh->src_io)
		return -1;
	sgx_shader_compile_lock();
	sgx_fs_keys_set(sh);
	sh->clamp_key = clamp;
	sgx_shader_prefer_preiterated(sh->tex_preiterated ? 1 : 0);
	st = sgx_shader_from_tgsi_io(sh, UIR_STAGE_FRAGMENT, sh->src_insns,
				     sh->src_n, NULL, 0, sh->src_io,
				     cerr, sizeof cerr);
	sgx_shader_prefer_preiterated(-1);
	sgx_fs_keys_clear();
	sgx_shader_compile_unlock();
	if (st != SGX_SHADER_OK) {
		fprintf(sgx_log(), "sgx: rebuilding for colour clamping failed: "
			"%s%s%s\n", sgx_shader_status_name(st),
			cerr[0] ? " - " : "", cerr);
		return -1;
	}
	/* Kept and drawn with over a budget, for the reason the front face
	 * rebuild gives: every later draw uses it too. */
	if (!sgx_fs_fits(sh, cerr, sizeof cerr)) {
		static int said;

		if (!said++)
			fprintf(sgx_log(), "sgx: the program rebuilt for colour "
				"clamping is past a budget: %s\n", cerr);
	}
	return 0;
}

/* Rebuild a fragment program for what the bound views' fetches return. The
 * same shape again: a float or 16-bit texel is unpacked differently from
 * a packed one and takes as many state blocks as it has planes, and both
 * are laid down by the compiler. */
int sgx_shader_retarget_cls(struct sgx_shader *sh, const unsigned char *cls,
			    unsigned n)
{
	char cerr[256] = "";
	enum sgx_shader_status st;
	int preiter;

	if (!sh || sh->stage != UIR_STAGE_FRAGMENT)
		return 0;
	if (!sgx_shader_cls_differs(sh, cls, n))
		return 0;
	if (!sh->src_insns || !sh->src_io)
		return -1;
	/* Read before the compile: a failed one leaves the object cleared,
	 * and the retry below was deciding on that cleared flag - so the
	 * float texture cases rebuilt once, failed, and drew nothing. */
	preiter = sh->tex_preiterated ? 1 : 0;
	sgx_shader_compile_lock();
	sgx_fs_keys_set(sh);
	sgx_shader_cls_units(cls, n);
	sgx_shader_prefer_preiterated(preiter);
	st = sgx_shader_from_tgsi_io(sh, UIR_STAGE_FRAGMENT, sh->src_insns,
				     sh->src_n, NULL, 0, sh->src_io,
				     cerr, sizeof cerr);
	/* A program the iterator served cannot deliver a float texel; it
	 * samples for itself from here on, as the create path would have
	 * had the view been bound then. */
	if (st != SGX_SHADER_OK && preiter) {
		sgx_shader_prefer_preiterated(0);
		st = sgx_shader_from_tgsi_io(sh, UIR_STAGE_FRAGMENT,
					     sh->src_insns, sh->src_n, NULL,
					     0, sh->src_io, cerr, sizeof cerr);
	}
	sgx_shader_prefer_preiterated(-1);
	sgx_fs_keys_clear();
	sgx_shader_compile_unlock();
	if (st != SGX_SHADER_OK) {
		fprintf(sgx_log(), "sgx: rebuilding for the texel formats "
			"failed: %s%s%s\n", sgx_shader_status_name(st),
			cerr[0] ? " - " : "", cerr);
		return -1;
	}
	if (!sgx_fs_fits(sh, cerr, sizeof cerr)) {
		fprintf(sgx_log(), "sgx: rebuilding for the texel formats no "
			"longer fits: %s - the draw is skipped\n", cerr);
		return -1;
	}
	return 0;
}

static void *sgx_pipe_create_fs(struct pipe_context *pc,
				const struct pipe_shader_state *st)
{
	return sgx_pipe_create_shader(pc, st, UIR_STAGE_FRAGMENT);
}

/* The vertex shader is the draw module's: it is what executes it. The
 * hardware still runs the frame's pass-through program, which is what the
 * draw module's output is shaped for. */

/* The vertex program the part runs has to hand the tiler window coordinates:
 * the MTE's own viewport transform is programmed only on the closed driver's
 * hardware branch, which needs state this frame does not carry
 * (gl-re/hw-tcl-vertex-format.md section 4). So the divide and the viewport
 * are appended to the shader here, in TGSI, before it is compiled.
 *
 * The six viewport floats ride in the vertex record's spare dwords - 8..13,
 * which is what is left when two attributes have taken 0..7 - because the
 * primary attribute bank has no room for them beside a 4x4 matrix: fourteen
 * dwords of record and sixteen of uniform already fill thirty of its
 * thirty-two. Those spare dwords are IN[2].xyzw and IN[3].xy.
 *
 * The way to lift the two-attribute limit is the vertex secondary PDS
 * program, which puts constants in the secondary bank and leaves the primary
 * bank to the record; work/tcl-capture/ has the descriptors a capture used and
 * work/vertex-pds/ section 7 the chunking rule. Its binding word is not in
 * this frame, so it is not something this driver can write yet. */
#define SGX_HWTCL_VP_IN		2	/* first input holding the viewport */

static void sgx_vs_src(struct tgsi_src *s, enum tgsi_file file, unsigned index,
		       unsigned char swizzle)
{
	memset(s, 0, sizeof *s);
	s->file = file;
	s->index = index;
	s->swizzle = swizzle;
}

/* swizzle selecting one channel in all four positions */
#define SWZ1(c)	(unsigned char)((c) | ((c) << 2) | ((c) << 4) | ((c) << 6))
#define SWZ_ID	0xe4

static int sgx_vs_add_epilogue(struct tgsi_insn *insns, unsigned *n,
			       unsigned cap, unsigned ntemp, int mte)
{
	unsigned pos = ntemp, rcp = ntemp + 1, i, k;
	unsigned char written[TGSI_PARSE_MAX_IO];
	struct tgsi_insn *o;

	if (*n + 6 + TGSI_PARSE_MAX_IO > cap)
		return 0;

	/* What the shader leaves unwritten in a varying is not zero, it is
	 * whatever the output registers held - and the record has fixed slots,
	 * so an unwritten component is still read. A coordinate's third
	 * component is the projective divisor and a colour's is a channel;
	 * one is right for both. */
	memset(written, 0, sizeof written);
	for (i = 0; i < *n; i++)
		if (insns[i].dst.file == TGSI_F_OUTPUT &&
		    insns[i].dst.index < TGSI_PARSE_MAX_IO)
			written[insns[i].dst.index] |= insns[i].dst.writemask;

	/* Everything the shader wrote to the position now lands in a temp, so
	 * the epilogue has something to read: an output register cannot be
	 * read back. */
	/* Only when this epilogue transforms: with the MTE doing it, the
	 * position stays in the output register and its w must survive, since
	 * the divide happens downstream of emitvtx. */
	if (!mte)
		for (i = 0; i < *n; i++)
			if (insns[i].dst.file == TGSI_F_OUTPUT &&
			    insns[i].dst.index == 0)
				insns[i].dst.file = TGSI_F_TEMPORARY,
				insns[i].dst.index = pos;

	/* The END the shader already carries has to stay last. */
	if (*n && insns[*n - 1].opcode == 117)
		(*n)--;
	else
		return 0;

	/* SGX_VS_NODIV drops the projective divide, which is a no-op for any
	 * draw whose w is one: it tells a defect in the divide apart from one
	 * in the viewport MADs that follow. */
	if (mte)
		goto varyings;
	if (SGX_ENVS("SGX_VS_NODIV"))
		goto viewport;
	o = &insns[(*n)++];
	memset(o, 0, sizeof *o);
	o->opcode = 3;			/* RCP */
	o->dst.file = TGSI_F_TEMPORARY;
	o->dst.index = rcp;
	o->dst.writemask = 0xf;
	o->nsrc = 1;
	sgx_vs_src(&o->src[0], TGSI_F_TEMPORARY, pos, SWZ1(3));

	o = &insns[(*n)++];
	memset(o, 0, sizeof *o);
	o->opcode = 7;			/* MUL */
	o->dst.file = TGSI_F_TEMPORARY;
	o->dst.index = pos;
	o->dst.writemask = 0x7;
	o->nsrc = 2;
	sgx_vs_src(&o->src[0], TGSI_F_TEMPORARY, pos, SWZ_ID);
	sgx_vs_src(&o->src[1], TGSI_F_TEMPORARY, rcp, SWZ1(0));

viewport:
	/* SGX_VS_NOVP leaves the position where the shader put it instead of
	 * running it through the viewport, so a caller that already writes
	 * window coordinates drives the hardware path as a pass-through -
	 * which is what the software path does, and that renders. */
	if (SGX_ENVS("SGX_VS_NOVP")) {
		o = &insns[(*n)++];
		memset(o, 0, sizeof *o);
		o->opcode = 1;			/* MOV */
		o->dst.file = TGSI_F_OUTPUT;
		o->dst.index = 0;
		o->dst.writemask = 0x7;
		o->nsrc = 1;
		sgx_vs_src(&o->src[0], TGSI_F_TEMPORARY, pos, SWZ_ID);
		goto wdone;
	}
	/* x, y and z each scale and offset by their own pair. */
	for (k = 0; k < 3; k++) {
		static const unsigned char in[3] = {
			SGX_HWTCL_VP_IN, SGX_HWTCL_VP_IN, SGX_HWTCL_VP_IN + 1
		};
		static const unsigned char sc[3] = { 0, 2, 0 };
		static const unsigned char tr[3] = { 1, 3, 1 };

		o = &insns[(*n)++];
		memset(o, 0, sizeof *o);
		o->opcode = 16;		/* MAD */
		o->dst.file = TGSI_F_OUTPUT;
		o->dst.index = 0;
		o->dst.writemask = 1u << k;
		o->nsrc = 3;
		sgx_vs_src(&o->src[0], TGSI_F_TEMPORARY, pos, SWZ1(k));
		sgx_vs_src(&o->src[1], TGSI_F_INPUT, in[k], SWZ1(sc[k]));
		sgx_vs_src(&o->src[2], TGSI_F_INPUT, in[k], SWZ1(tr[k]));
	}

wdone:
	/* w is spent - the divide has already happened. */
	o = &insns[(*n)++];
	memset(o, 0, sizeof *o);
	o->opcode = 1;			/* MOV */
	o->dst.file = TGSI_F_OUTPUT;
	o->dst.index = 0;
	o->dst.writemask = 0x8;
	o->nsrc = 1;
	memset(&o->src[0], 0, sizeof o->src[0]);
	o->src[0].file = TGSI_F_IMMEDIATE;
	o->src[0].swizzle = SWZ_ID;
	o->src[0].imm[0] = o->src[0].imm[1] = 1.0f;
	o->src[0].imm[2] = o->src[0].imm[3] = 1.0f;

varyings:
	for (i = 1; i < TGSI_PARSE_MAX_IO; i++) {
		if (!written[i] || written[i] == 0xf)
			continue;
		o = &insns[(*n)++];
		memset(o, 0, sizeof *o);
		o->opcode = 1;			/* MOV */
		o->dst.file = TGSI_F_OUTPUT;
		o->dst.index = i;
		o->dst.writemask = (unsigned char)(0xf & ~written[i]);
		o->nsrc = 1;
		o->src[0].file = TGSI_F_IMMEDIATE;
		o->src[0].swizzle = SWZ_ID;
		o->src[0].imm[0] = o->src[0].imm[1] = 1.0f;
		o->src[0].imm[2] = o->src[0].imm[3] = 1.0f;
	}

	o = &insns[(*n)++];
	memset(o, 0, sizeof *o);
	o->opcode = 117;		/* END */
	return 1;
}

/* Compile the caller's vertex shader for the part. `st` must already be the
 * clone taken in sgx_pipe_create_vs(): nir_to_tgsi consumes the NIR it is
 * given, and so does the draw module, so the two cannot share one. */
static struct sgx_shader *sgx_pipe_compile_vs(struct pipe_context *pc,
					      const struct pipe_shader_state *st)
{
	struct sgx_shader *sh;

	if (!st)
		return NULL;
	/* Vertex colours are clamped, which the draw module does under the
	 * rasterizer's flag and the part's transform did not at all
	 * (glsl-clamp-vertex-color); sgx_hwtcl_can() keeps the other case. */
	if (st->type == PIPE_SHADER_IR_NIR && st->ir.nir &&
	    st->ir.nir->info.io_lowered)
		nir_lower_clamp_color_outputs(st->ir.nir);
	sh = sgx_pipe_create_shader(pc, st, UIR_STAGE_VERTEX);
	if (!sh)
		return NULL;
	/* A program whose uniforms do not fit the primary attribute bank has
	 * no way to be fed, so it is not a hardware program at all. */
	if (sh->nprimattr > SGX_HWTCL_PA_DEPTH) {
		sgx_dbg("vs: %u primary attributes is past the bank\n",
			sh->nprimattr);
		goto refuse;
	}
	/* A program the vertex task cannot run stops the core, and a stopped
	 * core needs the machine power-cycled - so the budget is applied here,
	 * where the answer is "the draw module runs it", rather than being
	 * discovered by the part. glxgears' lighting program is the measured
	 * case: 87 to 95 instructions and 28 temporaries, engaged, and stalled
	 * on its first frame with no fault reported; the cases that pass use a
	 * handful of instructions at sixteen temporaries. See
	 * sgx_hwtcl_max_temps(). */
	if (sh->ntemps > sgx_hwtcl_max_temps()) {
		sgx_dbg("vs: %u temporaries is past the %u a vertex task is "
			"known to run\n", sh->ntemps, sgx_hwtcl_max_temps());
		goto refuse;
	}
	if (sh->ninsns > sgx_hwtcl_max_insns()) {
		sgx_dbg("vs: %u instructions is past the %u a vertex task is "
			"known to run\n", sh->ninsns, sgx_hwtcl_max_insns());
		goto refuse;
	}
	return sh;
refuse:
	sgx_shader_fini(sh);
	free(sh);
	return NULL;
}

/* A colour store's value is a saturate, a vector of them, or constants in
 * range - the forms nir_lower_clamp_color_outputs leaves once optimised. */
static int sgx_nir_in_unit_range(const nir_def *d, int depth)
{
	const nir_instr *in = nir_def_instr_const(d);
	unsigned i;

	if (in->type == nir_instr_type_load_const) {
		const nir_load_const_instr *lc = nir_instr_as_load_const(in);

		if (d->bit_size != 32)
			return 0;
		for (i = 0; i < d->num_components; i++)
			if (!(lc->value[i].f32 >= 0.0f && lc->value[i].f32 <= 1.0f))
				return 0;
		return 1;
	}
	if (in->type != nir_instr_type_alu)
		return 0;
	{
		const nir_alu_instr *alu = nir_instr_as_alu(in);

		if (alu->op == nir_op_fsat)
			return 1;
		if (!nir_op_is_vec(alu->op) || depth)
			return 0;
		for (i = 0; i < nir_op_infos[alu->op].num_inputs; i++)
			if (!sgx_nir_in_unit_range(alu->src[i].src.ssa, 1))
				return 0;
		return 1;
	}
}

static int sgx_vs_colours_saturated(const nir_shader *nir, int *writes)
{
	int any = 0;

	*writes = 0;

	nir_foreach_function_impl(impl, nir) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				nir_intrinsic_instr *io;
				unsigned loc;

				if (instr->type != nir_instr_type_intrinsic)
					continue;
				io = nir_instr_as_intrinsic(instr);
				/* Before or after the state tracker lowers the
				 * outputs to slots. */
				if (io->intrinsic == nir_intrinsic_store_output) {
					loc = nir_intrinsic_io_semantics(io).location;
				} else if (io->intrinsic ==
					   nir_intrinsic_store_deref) {
					nir_variable *var =
						nir_intrinsic_get_var(io, 0);

					if (!var ||
					    var->data.mode != nir_var_shader_out)
						continue;
					loc = (unsigned)var->data.location;
				} else {
					continue;
				}
				if (loc != VARYING_SLOT_COL0 &&
				    loc != VARYING_SLOT_COL1 &&
				    loc != VARYING_SLOT_BFC0 &&
				    loc != VARYING_SLOT_BFC1)
					continue;
				*writes = 1;
				if (!sgx_nir_in_unit_range(io->src[io->intrinsic ==
					    nir_intrinsic_store_deref ? 1 : 0].ssa,
					    0))
					return 0;
				any = 1;
			}
		}
	}
	return any;
}

/* Whether every vertex colour the draw reads is white: the vertex program
 * copies it from an input, and that input's data is all ones over the
 * draw's vertices. */
static int sgx_draw_colour_white(struct sgx_pipe_context *c,
				 const struct pipe_draw_info *info,
				 const struct pipe_draw_start_count_bias *draws,
				 unsigned num_draws)
{
	const struct sgx_pipe_vs *v = c->vs;
	const struct sgx_pipe_rast *r = c->cur_rast;
	const struct pipe_vertex_element *el;
	const struct pipe_vertex_buffer *vb;
	const unsigned char *p;
	int64_t lo, hi, k;
	size_t size, base, esz;
	unsigned stride;
	enum pipe_format f;

	if (!v || v->colour_in < 0 || !c->velems || num_draws != 1 ||
	    (unsigned)v->colour_in >= c->velems->n ||
	    (r && r->pipe.light_twoside))
		return 0;
	el = &c->velems->el[v->colour_in];
	if (el->instance_divisor || el->vertex_buffer_index >= c->nvb)
		return 0;
	vb = &c->vb[el->vertex_buffer_index];
	p = vb->is_user_buffer ? vb->buffer.user :
	    vb->buffer.resource ? sgx_pipe_resource_cpu(&c->base,
							vb->buffer.resource) :
	    NULL;
	if (!p)
		return 0;
	size = !vb->is_user_buffer ? (size_t)vb->buffer.resource->width0 :
				     SIZE_MAX;
	if (info->index_size) {
		if (!info->index_bounds_valid)
			return 0;
		lo = (int64_t)info->min_index + draws[0].index_bias;
		hi = (int64_t)info->max_index + draws[0].index_bias;
	} else {
		if (!draws[0].count)
			return 0;
		lo = draws[0].start;
		hi = (int64_t)draws[0].start + draws[0].count - 1;
	}
	stride = el->src_stride;
	if (!stride)
		lo = hi = 0;
	f = el->src_format;
	esz = f == PIPE_FORMAT_R8G8B8A8_UNORM ||
	      f == PIPE_FORMAT_B8G8R8A8_UNORM ? 4u :
	      f == PIPE_FORMAT_R8G8B8_UNORM ? 3u :
	      f == PIPE_FORMAT_R32G32B32A32_FLOAT ? 16u :
	      f == PIPE_FORMAT_R32G32B32_FLOAT ? 12u : 0u;
	base = (size_t)vb->buffer_offset + el->src_offset;
	if (!esz || lo < 0 || hi < lo ||
	    base + (size_t)hi * stride + esz > size)
		return 0;
	for (k = lo; k <= hi; k++) {
		const unsigned char *q = p + base + (size_t)k * stride;
		unsigned j;

		if (esz <= 4) {
			for (j = 0; j < esz; j++)
				if (q[j] != 0xffu)
					return 0;
		} else {
			for (j = 0; j < esz / 4u; j++) {
				float one;

				memcpy(&one, q + j * 4u, 4);
				if (one != 1.0f)
					return 0;
			}
		}
	}
	return 1;
}

/* The vertex input the primary colour output copies unchanged, saturated or
 * not, or -1: a draw whose data there is all white then has a white colour */
static int sgx_vs_colour_input(const nir_shader *nir)
{
	int in = -1, n = 0;

	nir_foreach_function_impl(impl, nir) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				nir_intrinsic_instr *io;
				const nir_intrinsic_instr *ld;
				const nir_instr *pi;
				const nir_def *d;
				unsigned loc, wm, k;

				if (instr->type != nir_instr_type_intrinsic)
					continue;
				io = nir_instr_as_intrinsic(instr);
				if (io->intrinsic == nir_intrinsic_store_output) {
					loc = nir_intrinsic_io_semantics(io).location;
					wm = nir_intrinsic_write_mask(io) <<
					     nir_intrinsic_component(io);
					d = io->src[0].ssa;
				} else if (io->intrinsic ==
					   nir_intrinsic_store_deref) {
					nir_variable *var =
						nir_intrinsic_get_var(io, 0);

					if (!var ||
					    var->data.mode != nir_var_shader_out)
						continue;
					loc = (unsigned)var->data.location;
					wm = nir_intrinsic_write_mask(io);
					d = io->src[1].ssa;
				} else {
					continue;
				}
				if (loc != VARYING_SLOT_COL0)
					continue;
				n++;
				if (wm != 0xfu || d->num_components != 4)
					return -1;
				pi = nir_def_instr_const(d);
				if (pi->type == nir_instr_type_alu &&
				    nir_instr_as_alu(pi)->op == nir_op_fsat) {
					const nir_alu_instr *alu =
						nir_instr_as_alu(pi);

					for (k = 0; k < 4; k++)
						if (alu->src[0].swizzle[k] != k)
							return -1;
					d = alu->src[0].src.ssa;
					pi = nir_def_instr_const(d);
				}
				if (pi->type != nir_instr_type_intrinsic ||
				    d->num_components != 4)
					return -1;
				ld = nir_instr_as_intrinsic(pi);
				if (ld->intrinsic == nir_intrinsic_load_input) {
					if (!nir_src_is_const(ld->src[0]) ||
					    nir_src_as_uint(ld->src[0]) ||
					    nir_intrinsic_component(ld))
						return -1;
					in = (int)nir_intrinsic_base(ld);
				} else if (ld->intrinsic ==
					   nir_intrinsic_load_deref) {
					nir_deref_instr *dr =
						nir_src_as_deref(ld->src[0]);
					nir_variable *var =
						nir_intrinsic_get_var(ld, 0);

					if (!dr || dr->deref_type !=
						   nir_deref_type_var ||
					    !var ||
					    var->data.mode != nir_var_shader_in)
						return -1;
					in = var->data.driver_location;
				} else {
					return -1;
				}
			}
		}
	}
	return n == 1 ? in : -1;
}

/* The vertex input and component a scalar of def copies, through moves and
 * vectors; 0 when it is computed */
static int sgx_nir_copied_input(const nir_def *d, unsigned comp, int *in,
				unsigned *c)
{
	const nir_instr *pi = nir_def_instr_const(d);

	if (pi->type == nir_instr_type_alu) {
		const nir_alu_instr *alu = nir_instr_as_alu(pi);

		if (alu->op == nir_op_mov)
			return sgx_nir_copied_input(alu->src[0].src.ssa,
						    alu->src[0].swizzle[comp],
						    in, c);
		if ((alu->op == nir_op_vec2 || alu->op == nir_op_vec3 ||
		     alu->op == nir_op_vec4) && comp < nir_op_infos[alu->op].
							 num_inputs)
			return sgx_nir_copied_input(alu->src[comp].src.ssa,
						    alu->src[comp].swizzle[0],
						    in, c);
		return 0;
	}
	if (pi->type == nir_instr_type_intrinsic) {
		const nir_intrinsic_instr *ld = nir_instr_as_intrinsic(pi);

		if (ld->intrinsic == nir_intrinsic_load_input &&
		    nir_src_is_const(ld->src[0]) &&
		    !nir_src_as_uint(ld->src[0])) {
			*in = (int)nir_intrinsic_base(ld);
			*c = nir_intrinsic_component(ld) + comp;
			return 1;
		}
		if (ld->intrinsic == nir_intrinsic_load_deref) {
			nir_deref_instr *dr = nir_src_as_deref(ld->src[0]);
			nir_variable *var = nir_intrinsic_get_var(ld, 0);

			if (!dr || dr->deref_type != nir_deref_type_var ||
			    !var || var->data.mode != nir_var_shader_in)
				return 0;
			*in = var->data.driver_location;
			*c = var->data.location_frac + comp;
			return 1;
		}
	}
	return 0;
}

/* Every generic output component the program copies from an input, so a
 * draw can read a varying's range off the vertex data */
static unsigned sgx_vs_passthrough(const nir_shader *nir,
				   struct sgx_vs_pass **out)
{
	struct sgx_vs_pass *p = NULL;
	unsigned n = 0, a = 0;

	*out = NULL;
	nir_foreach_function_impl(impl, nir) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				nir_intrinsic_instr *io;
				const nir_def *d;
				unsigned loc, wm, cb = 0, name, index, k, j;
				struct sgx_vs_pass *e = NULL;

				if (instr->type != nir_instr_type_intrinsic)
					continue;
				io = nir_instr_as_intrinsic(instr);
				if (io->intrinsic == nir_intrinsic_store_output) {
					loc = nir_intrinsic_io_semantics(io).location;
					cb = nir_intrinsic_component(io);
					wm = nir_intrinsic_write_mask(io);
					d = io->src[0].ssa;
				} else if (io->intrinsic ==
					   nir_intrinsic_store_deref) {
					nir_variable *var =
						nir_intrinsic_get_var(io, 0);

					if (!var ||
					    var->data.mode != nir_var_shader_out)
						continue;
					loc = (unsigned)var->data.location;
					cb = var->data.location_frac;
					wm = nir_intrinsic_write_mask(io);
					d = io->src[1].ssa;
				} else {
					continue;
				}
				if (loc < VARYING_SLOT_VAR0 &&
				    (loc < VARYING_SLOT_TEX0 ||
				     loc > VARYING_SLOT_TEX7))
					continue;
				tgsi_get_gl_varying_semantic(
					(gl_varying_slot)loc, true, &name,
					&index);
				for (k = 0; k < n; k++)
					if (p[k].sem_name == name &&
					    p[k].sem_index == index)
						e = &p[k];
				if (!e) {
					if (n == a) {
						unsigned na = a ? 2 * a : 8;
						struct sgx_vs_pass *np =
							realloc(p, na * sizeof *np);

						if (!np)
							continue;
						p = np;
						a = na;
					}
					e = &p[n++];
					e->sem_name = name;
					e->sem_index = index;
					for (j = 0; j < 4; j++)
						e->in[j] = -1;
				}
				/* a later write replaces the copy */
				for (j = 0; j < 4 && cb + j < 4; j++) {
					int in;
					unsigned c;

					if (!((wm >> j) & 1))
						continue;
					if (j < d->num_components &&
					    sgx_nir_copied_input(d, j, &in, &c) &&
					    c < 4) {
						e->in[cb + j] = in;
						e->comp[cb + j] = (unsigned char)c;
					} else {
						e->in[cb + j] = -1;
					}
				}
			}
		}
	}
	*out = p;
	return n;
}

static void *sgx_pipe_create_vs(struct pipe_context *pc,
				const struct pipe_shader_state *st)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_vs *v = calloc(1, sizeof(*v));
	struct pipe_shader_state copy, pcopy;
	int cloned = 0, pcloned = 0;

	if (!v || !st) {
		free(v);
		return NULL;
	}
	v->colour_in = -1;
	/* The clone comes first. Both the draw module and nir_to_tgsi consume
	 * the NIR they are handed, so compiling from the caller's after the
	 * draw module has taken it reads a shader that is already gone -
	 * which is exactly what it did, as a segfault inside nir_to_tgsi. */
	copy = *st;
	pcopy = *st;
	v->reads_id = 1;
	if (st->type == PIPE_SHADER_IR_NIR && st->ir.nir) {
		const BITSET_WORD *sv = st->ir.nir->info.system_values_read;

		v->reads_id = BITSET_TEST(sv, SYSTEM_VALUE_VERTEX_ID) ||
			      BITSET_TEST(sv, SYSTEM_VALUE_VERTEX_ID_ZERO_BASE) ||
			      BITSET_TEST(sv, SYSTEM_VALUE_INSTANCE_ID) ||
			      BITSET_TEST(sv, SYSTEM_VALUE_BASE_VERTEX) ||
			      BITSET_TEST(sv, SYSTEM_VALUE_FIRST_VERTEX) ||
			      BITSET_TEST(sv, SYSTEM_VALUE_DRAW_ID);
		v->colour_sat = sgx_vs_colours_saturated(st->ir.nir,
							 &v->colour_out);
		/* sgx_pipe_compile_vs() clamps lowered colour outputs */
		v->colour_hw_clamped = v->colour_sat ||
				       st->ir.nir->info.io_lowered;
		v->colour_in = sgx_vs_colour_input(st->ir.nir);
		v->npass = sgx_vs_passthrough(st->ir.nir, &v->pass);
		copy.ir.nir = nir_shader_clone(NULL, st->ir.nir);
		cloned = copy.ir.nir != NULL;
		/* Both clones before the draw module takes the original, for
		 * the same reason the first one is taken here: it consumes
		 * what it is handed, and cloning afterwards read a shader
		 * that was already gone. */
		pcopy.ir.nir = nir_shader_clone(NULL, st->ir.nir);
		pcloned = pcopy.ir.nir != NULL;
		/* And one kept whole, to compile a variant from later. Here
		 * with the others: the draw module below consumes what it is
		 * handed, so a clone taken afterwards reads a shader that is
		 * already gone. */
		v->src.ir.nir = nir_shader_clone(NULL, st->ir.nir);
		v->have_src = v->src.ir.nir != NULL;
	}
	v->src.type = st->type;
	v->draw_vs = draw_create_vertex_shader(c->draw, st);
	if (!v->draw_vs) {
		free(v);
		return NULL;
	}
	v->hw = (st->type != PIPE_SHADER_IR_NIR || cloned) ?
		sgx_pipe_compile_vs(pc, &copy) : NULL;
	if (v->hw && (st->type != PIPE_SHADER_IR_NIR || pcloned)) {
		sgx_shader_vtx_pack_colour(1);
		v->hw_packed = sgx_pipe_compile_vs(pc, &pcopy);
		sgx_shader_vtx_pack_colour(0);
	}
	sgx_dbg("create vs: draw module yes, hardware %s, packed %s, "
		"colours saturated %d\n", v->hw ? "yes" : "no",
		v->hw_packed ? "yes" : "no", v->colour_sat);
	return v;
}

/* Whether this pair of programs can run the transform on the part. Both binds
 * settle it, because the record's width is built into the frame and switching
 * it once a frame has content loses the geometry already in it.
 *
 * A fragment program that iterates anything used to be refused outright, which
 * is every textured or Gouraud-shaded draw there is - so the CPU ran the
 * vertex stage for all of them. That exclusion existed because the record's
 * dwords 8..13 carried the viewport for the shader epilogue; with the MTE
 * applying the viewport (the default now) they are the caller's again, and
 * what is left to decide is only whether the vertex program has a hardware
 * form. It keeps the old rule when SGX_MTE_VP=0 puts the epilogue back. */
/* The vertex program numbered for the frame this fragment program builds.
 *
 * Compiled once per pairing and kept; the key changes only when the fragment
 * program's sampled inputs, packed colour or set assignment do. */
static struct sgx_shader *sgx_vs_variant(struct pipe_context *pc,
					 struct sgx_pipe_vs *v,
					 const struct sgx_shader *fs)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	const unsigned char *fsem = NULL, *fidx = NULL;
	unsigned char sem[16], idx[16], slot[16];
	unsigned char dw[16];
	struct pipe_shader_state copy;
	struct sgx_shader *sh;
	struct sgx_vs_vkey key;
	unsigned n, i, q;

	if (!v->have_src || !fs)
		return NULL;
	n = sgx_fs_inputs(&c->ctx, &fsem, &fidx);
	if (!n || !fsem)
		return NULL;
	memset(&key, 0, sizeof key);
	key.tex_inputs = fs->tex_inputs;
	key.packed_in = fs->packed_in;
	key.nset = fs->attribs.nset;
	for (q = 0; q < fs->attribs.nset && q < XPSB_NSET_MAX; q++)
		key.set_varying[q] = fs->set_varying[q];
	for (i = 0; i < v->nvar; i++)
		if (!memcmp(&v->var_key[i], &key, sizeof key))
			return v->hw_var[i];
	if (v->nvar == v->avar) {
		unsigned want = v->avar ? v->avar * 2u : 4u;
		struct sgx_shader **hv;
		struct sgx_vs_vkey *vk;

		hv = realloc(v->hw_var, want * sizeof(*hv));
		if (!hv)
			return NULL;
		v->hw_var = hv;
		vk = realloc(v->var_key, want * sizeof(*vk));
		if (!vk)
			return NULL;
		v->var_key = vk;
		v->avar = want;
	}

	memset(slot, 0, sizeof(slot));
	memset(dw, 0, sizeof(dw));
	for (i = 0; i < n && i < 16; i++) {
		int at = -1;

		sem[i] = fsem[i];
		idx[i] = fidx ? fidx[i] : 0;
		if (fs->packed_in >= 0 && (int)i == fs->packed_in) {
			/* The colour is the second fixed quad of the record.
			 * Its dword was left unwritten here, so the vertex
			 * program was told to put it at whatever the stack
			 * held - which is one of the two reasons a program
			 * that samples and reads its own attributes could not
			 * take the part's transform. */
			slot[i] = 1;
			dw[i] = SGX_VTX_COLOUR_DW;
			continue;
		}
		for (q = 0; q < fs->attribs.nset && q < XPSB_NSET_MAX; q++)
			if (fs->set_varying[q] == (unsigned char)i) {
				at = (int)q;
				break;
			}
		slot[i] = (unsigned char)(at < 0 ? 2 : 2 + at);
		/* And where that set really starts: the iterator packs them
		 * by their own widths behind position and colour, so set k
		 * begins at eight plus the widths before it, not at a quad
		 * per slot. */
		if (at >= 0 && fs->attribs.set[at].on_colour) {
			/* A set carried on a colour iterator lives in the
			 * colour quad the MTE reads it from, not behind
			 * the coordinate sets. */
			slot[i] = 1;
			dw[i] = (unsigned char)
				(fs->attribs.set[at].on_colour == 2u ?
				 SGX_VTX_COLOUR_DW + 4u : SGX_VTX_COLOUR_DW);
		} else if (at >= 0) {
			unsigned w = sgx_vtx_set_dw(), q2;

			if (!getenv("SGX_SET_BASE"))
				w = xpsb_attrib_set_base(&fs->attribs);
			for (q2 = 0; q2 < (unsigned)at &&
				     q2 < XPSB_NSET_MAX; q2++)
				if (!fs->attribs.set[q2].on_colour)
					w += fs->attribs.set[q2].width;
			dw[i] = (unsigned char)w;
		} else if (sem[i] == SGX_SEM_COLOR) {
			/* A colour the fragment program reads beside a set of
			 * its own. It belongs in the record's colour quad;
			 * this used to give it dword 8, which is where set 0
			 * begins, so it landed on top of a sampled coordinate
			 * and both came out wrong. */
			slot[i] = 1;
			dw[i] = SGX_VTX_COLOUR_DW;
		} else {
			/* Neither a coordinate set nor the colour, so nothing
			 * in the record iterates it and there is no honest
			 * place to write it. Refuse the variant rather than
			 * put it somewhere and render whatever that gives. */
			sgx_dbg("vs variant: input %u semantic %u is neither a "
				"coordinate set nor the colour\n", i, sem[i]);
			return NULL;
		}
	}

	copy = v->src;
	copy.ir.nir = nir_shader_clone(NULL, v->src.ir.nir);
	if (!copy.ir.nir)
		return NULL;
	sgx_shader_vtx_layout_dw(sem, idx, slot, dw, n < 16 ? n : 16);
	if (fs->packed_in >= 0)
		sgx_shader_vtx_pack_colour(1);
	sh = sgx_pipe_compile_vs(pc, &copy);
	sgx_shader_vtx_pack_colour(0);
	sgx_shader_vtx_layout(NULL, NULL, NULL, 0);
	if (!sh)
		return NULL;
	v->hw_var[v->nvar] = sh;
	v->var_key[v->nvar] = key;
	v->nvar++;
	sgx_dbg("vs variant %u: %u set(s), tex inputs %x, for %u input(s)\n",
		v->nvar, key.nset, key.tex_inputs, n);
	return sh;
}

/* How many frames have to open on the part and fall out of it before the
 * offer is withdrawn. Low enough that a screen of text does not pay it twice,
 * high enough that a frame or two of a caller warming up does not. */
#define SGX_HWTCL_GIVEUP_MIN	8u

static int sgx_hwtcl_adapt_off(void)
{
	const char *e = SGX_ENVS("SGX_HWTCL_ADAPT");

	return e && *e == '0';
}

/* A vertex sampler the part can serve: a plain 2D view of one plane at its
 * base level, read as stored. Anything else is sampled by the draw module. */
static int sgx_vs_view(const struct sgx_pipe_context *c, unsigned u,
		       struct sgx_sampler_view *v,
		       const struct sgx_sampler_state **st,
		       struct sgx_pipe_resource **pr)
{
	const struct pipe_sampler_view *pv =
		u < SGX_MAX_VTX_SAMPLERS ? c->vtx_views[u] : NULL;
	const struct sgx_sampler_state *s =
		u < SGX_MAX_VTX_SAMPLERS ? c->vtx_samplers[u] : NULL;
	struct sgx_pipe_resource *r;

	if (!pv || !pv->texture || !s) {
		sgx_dbg("vs view %u refused: view %p sampler %p\n", u,
			(const void *)pv, (const void *)s);
		return -1;
	}
	r = (struct sgx_pipe_resource *)pv->texture;
	if ((pv->texture->target != PIPE_TEXTURE_2D &&
	     pv->texture->target != PIPE_TEXTURE_RECT) ||
	    r->zfmt != PIPE_FORMAT_NONE || r->r.nfaces || r->r.depth ||
	    r->r.nchunks > 1 || r->r.border_map || pv->u.tex.first_level ||
	    util_format_is_srgb(pv->format) ||
	    sgx_format_of(pv->format) != r->r.format ||
	    pv->swizzle_r != PIPE_SWIZZLE_X || pv->swizzle_g != PIPE_SWIZZLE_Y ||
	    pv->swizzle_b != PIPE_SWIZZLE_Z || pv->swizzle_a != PIPE_SWIZZLE_W ||
	    s->compare || s->border_axes) {
		sgx_dbg("vs view %u refused: target %d zfmt %d faces %u depth %u "
			"chunks %u border %d level %u fmt %d/%d swz %d%d%d%d "
			"cmp %d baxes %d\n", u, pv->texture->target, r->zfmt,
			r->r.nfaces, r->r.depth, r->r.nchunks, !!r->r.border_map,
			pv->u.tex.first_level, sgx_format_of(pv->format),
			r->r.format, pv->swizzle_r, pv->swizzle_g,
			pv->swizzle_b, pv->swizzle_a, s->compare,
			s->border_axes);
		return -1;
	}
	memset(v, 0, sizeof *v);
	v->gpu_va = (uint32_t)r->r.bo.gpu_va + r->r.border_guard;
	v->format = r->r.format;
	v->width = r->r.width;
	v->height = r->r.height;
	v->stride = r->r.stride;
	v->twiddled = r->r.twiddled;
	v->nchunks = r->r.nchunks;
	v->chunk_size = r->r.chunk_size;
	v->nlevels = r->r.nlevels ? r->r.nlevels : 1u;
	v->levels_undescribed = r->r.nlevels > 1 && !r->r.twiddled &&
				!sgx_linear_mips();
	if (st)
		*st = s;
	if (pr)
		*pr = r;
	return 0;
}

/* Whether every sampler a vertex program reads can be served on the part */
static int sgx_vs_samplers_ok(const struct sgx_pipe_context *c,
			      const struct sgx_shader *hw)
{
	struct sgx_sampler_view v;
	unsigned u;

	if (!hw || !hw->nsamp)
		return 1;
	/* opt-in until it has run on the part */
	if (!SGX_ENVS("SGX_VTX_TEX") || hw->nsamp > SGX_MAX_VTX_SAMPLERS) {
		sgx_dbg("vs samplers: %u\n", hw->nsamp);
		return 0;
	}
	for (u = 0; u < hw->nsamp; u++)
		if (sgx_vs_view(c, u, &v, NULL, NULL))
			return 0;
	return 1;
}

/* The vertex program's texture state words, in its limm layout: SMP_SLOT a
 * block, blocks in its sampler slot order. The buffers join the frame. */
static int sgx_vs_sampler_words(struct sgx_pipe_context *c,
				const struct sgx_shader *hw)
{
	uint32_t w[SGX_MAX_VS_SMP_DW];
	unsigned u, n = 0;

	memset(w, 0, sizeof w);
	for (u = 0; hw && u < hw->nsamp; u++) {
		const struct sgx_sampler_state *st;
		struct sgx_pipe_resource *r;
		struct sgx_sampler_view v;
		unsigned slot = hw->smp_slot ? hw->smp_slot[u] : u, k, nch;
		uint32_t w0 = 0, w1 = 0;

		nch = (u + 1u < hw->nsamp && hw->smp_slot ?
		       hw->smp_slot[u + 1] : hw->nsmp_slots) - slot;
		if (!nch)
			nch = 1;
		if (sgx_vs_view(c, u, &v, &st, &r))
			return -1;
		if (sgx_bind_texture_bo(&c->ctx, &r->r.bo))
			return -1;
		v.gpu_va = (uint32_t)r->r.bo.gpu_va + r->r.border_guard;
		sgx_refresh_texture(&c->ctx, &r->r.bo);
		if (sgx_frame_add_tex(&c->ctx, &r->r.bo)) {
			sgx_perf_note("texture budget");
			sgx_flush(&c->ctx);
			sgx_set_clear_enable(&c->ctx, 0);
			sgx_frame_add_tex(&c->ctx, &r->r.bo);
		}
		if (sgx_sampler_words(&v, st, &w0, &w1) != SGX_SAMPLER_OK)
			return -1;
		for (k = 0; k < nch; k++) {
			unsigned b = SGX_SMP_SLOT * (slot + k);

			if (b + 3u > SGX_MAX_VS_SMP_DW)
				return -1;
			w[b] = w0;
			w[b + 1] = w1;
			w[b + 2] = sgx_sampler_view_base(&v, st);
			if (b + 3u > n)
				n = b + 3u;
		}
	}
	/* a frame patches one set of them into its programs */
	if (c->ctx.draws && (n != c->ctx.vs_smp_dwords ||
			     memcmp(w, c->ctx.vs_smp, n * sizeof *w))) {
		sgx_perf_note("vertex texture state");
		sgx_flush(&c->ctx);
		sgx_set_clear_enable(&c->ctx, 0);
	}
	sgx_set_vs_sampler_words(&c->ctx, w, n);
	return 0;
}

static void sgx_pipe_settle_hwtcl(struct sgx_pipe_context *c)
{
	const struct sgx_shader *fs = c->cur_fs;
	const struct sgx_pipe_vs *v = c->vs;
	/* nprimattr, not just the coordinate sets: a fragment program that
	 * reads an interpolated colour has no coordinate set of its own and
	 * would slip past a test on those alone. */
	/* A program that both samples and reads primary attributes of its own
	 * cannot take the part's transform. Freeing record dwords 8..13 was
	 * supposed to make that work and does not: the attributes never reach
	 * the record and the draw comes out blank. That is the X server's
	 * composite - nset 1, nprimattr 2, one sampled set - and it is why
	 * twm's menu had no text.
	 *
	 * Both halves are needed in the test. ioquake3's hwtcl geometry has
	 * nprimattr 0 and is unaffected either way; iterset has eight primary
	 * attributes and samples nothing, and refusing it as well only moved
	 * it onto a software path that renders its second set as zero. A
	 * coordinate set on its own also stays on the part - that is
	 * ioquake3's textured geometry - and is only kept off it under the
	 * epilogue scheme.
	 *
	 * Retested 2026-09-01 after the vertex program was given the
	 * iterator's packed offsets, in case that was what this rule was
	 * really working around. It is not. Lifting it puts every one of
	 * ioquake3's draws on the part - 12725 against 566 - and costs about
	 * fifteen per cent less CPU, and the frame comes out wrong: geometry
	 * blown up across the middle of the screen, which is this failure.
	 * The frame rate does not move either way, because the scene is bound
	 * by the render and not by the transform. */
	int sampled = 0;

	c->hwtcl_scissor = sgx_scissor_clips(&c->ctx);
	if (fs) {
		unsigned q;

		for (q = 0; q < fs->attribs.nset && q < XPSB_NSET_MAX; q++)
			sampled += fs->attribs.set[q].sampled ? 1 : 0;
	}
	/* And never a vertex program that samples. The part has no vertex
	 * texture unit at all - that is why the draw module does the fetch on
	 * the CPU and why max_texture_samplers is reported from
	 * SGX_MAX_VTX_SAMPLERS rather than from anything the hardware has. Sent
	 * to the part anyway, such a program samples texture state nothing
	 * wrote: the submit comes back -16 and the frame is lost with it.
	 * sgx_egl_vtxnormal reproduces that in one quad. */
	int vsamp = v && v->hw && v->hw->nsamp &&
		    !sgx_vs_samplers_ok(c, v->hw);

	int on = c->hwtcl && !c->hwtcl_unprofitable && v && v->hw && !vsamp &&
		 (!(fs && fs->nprimattr && sampled) || SGX_ENVS("SGX_SAMPITER")) &&
		 (sgx_mte_viewport() || !(fs && fs->attribs.nset));

	if (SGX_ENVS("SGX_DEBUG") && !on)
		sgx_dbg("settle hwtcl: off - want %d vs %d hw %d vsamp %d "
			"nprimattr %u sampled %d nset %u mte %d\n", c->hwtcl,
			v ? 1 : 0, (v && v->hw) ? 1 : 0, vsamp,
			fs ? fs->nprimattr : 0u, sampled,
			fs ? fs->attribs.nset : 0u, sgx_mte_viewport());

	/* A fixed-function draw - a fragment program that passes an
	 * interpolated colour straight out and declares no coordinate set of
	 * its own - used to be refused here: given to the part it stopped the
	 * tiling engine mid-scene, about nine frames in ten, with no MMU
	 * fault, and the kernel recovered the core each time.
	 *
	 * That shape carried the colour on the MTE's base slot, iterated as
	 * the packed dword on USEISSUE_V0. FIX_HW_BRN_25211 is on this
	 * revision's errata list (hwdefs/sgxerrata.h:785) and its whole
	 * workaround is to stop using that slot: the vendor routes the vertex
	 * colour through a texture coordinate set instead
	 * (opengles1/fftnlgles.c:900-975, usegles.c:2077-2118). The fragment
	 * program can be compiled that way under SGX_FF_COLOUR_SET=1 - see
	 * sgx_shader.c's ff_colour_set - but not by default: the routing
	 * loses the triangle, the five packed-colour cases and the line strip
	 * on the part, so it costs more than the stall it avoids until that
	 * is understood. driver/test/sgx_ff_quads.c is the twenty-second
	 * reproducer of the stall itself. */
	if (on && fs && fs->colour_passthrough && !fs->attribs.nset &&
	    !SGX_ENVS("SGX_FF_COLOUR_HWTCL")) {
		sgx_dbg("settle hwtcl: a fixed-function colour pass-through "
			"stops the part\n");
		on = 0;
	}

	/* A program with no input, uniform or constant - what a draw into a
	 * stencil- or depth-only FBO binds - stalls the render on the part's
	 * transform (fbo-stencil readpixels: 4 records, core recovered). */
	if (on && fs && !fs->nprimattr && !fs->attribs.nset && !fs->nuniform &&
	    !fs->pool_dwords && !SGX_ENVS("SGX_EMPTY_FS_HWTCL")) {
		sgx_dbg("settle hwtcl: a program that reads nothing stops the "
			"part\n");
		on = 0;
	}

	sgx_pipe_settle_flatshade(c);

	/* Not while anything is clipped. The scissor is enforced by cutting
	 * the triangles up in sgx_vbuf_emit(), which is the draw module's
	 * path: on the part's own transform nothing cuts them and the clip is
	 * simply not applied. Measured against a server with no acceleration
	 * at all, every clipped draw came out unclipped - a rectangle clip
	 * filled 1600 pixels where 576 were asked for, and a bitmap clip 1600
	 * where 208 were - while all nineteen other requests matched exactly.
	 * That is a window manager's buttons drawn as solid blocks and the
	 * black bar across the top of a Window Maker screen.
	 *
	 * Refused rather than fixed here: the honest fix is a scissor the
	 * hardware applies, and this is the same rule sgx_vbuf_native_prim()
	 * already follows for the same reason. SGX_HWTCL_SCISSOR keeps the
	 * transform on, which is what this did before. */
	/* gl_FragCoord is fed from the record's position slot
	 * (sgx_vbuf_layout: the set is emitted from the position), which
	 * holds window coordinates only when the draw module put them there.
	 * Under the part's transform the slot is the program's clip-space
	 * output and the MTE's viewport never reaches the iterated set, so
	 * such a program stays on the draw module. */
	if (on && fs && fs->fragcoord_set >= 0) {
		sgx_dbg("settle hwtcl: the program reads gl_FragCoord, which "
			"only the draw module's record carries\n");
		on = 0;
	}

	if (on && c->hwtcl_scissor && !SGX_ENVS("SGX_HWTCL_SCISSOR")) {
		sgx_dbg("settle hwtcl: a scissor is in force and only the "
			"draw module applies one\n");
		on = 0;
	}

	/* Where the two stages disagree about a second coordinate set. The
	 * vertex program writes output slot k at emitted dword 4*k - position,
	 * colour, then a set per slot - while the iterator packs the sets by
	 * their own widths behind the eight fixed dwords. They agree on the
	 * first set, and on any set that is four floats wide; a three-float
	 * set 0 puts everything after it two dwords out, and the second set
	 * would be iterated from the wrong place. */
	/* The two stages used to disagree about a second coordinate set: the
	 * vertex program wrote output slot k at emitted dword 4*k while the
	 * iterator packs the sets by their own widths behind the eight fixed
	 * dwords, so anything but a four-float set 0 put the sets after it two
	 * dwords out. The vertex program is now told the packed offset - see
	 * sgx_shader_vtx_layout_dw() - so they agree for any width and this
	 * no longer has to refuse the transform. SGX_NO_PACKED_VSOUT puts the
	 * old refusal back. */
	if (on && fs && fs->attribs.nset > 1 && fs->attribs.set[0].width != 4 &&
	    SGX_ENVS("SGX_NO_PACKED_VSOUT")) {
		sgx_dbg("settle hwtcl: %u coordinate set(s), the first %u "
			"float(s) wide - the second would not line up with "
			"the vertex program's slots\n", fs->attribs.nset,
			(unsigned)fs->attribs.set[0].width);
		on = 0;
	}

	c->hwtcl_ok = on;
	/* The record's width is built into the frame, so a switch has to
	 * happen at a frame boundary: doing it with geometry in the frame
	 * rebuilds the frame and throws that geometry away. Which is reachable
	 * now that most programs qualify - a scene binding one program the
	 * part transforms and one it does not lands here on every bind. */
	/* Only one direction has to end the frame. Going from the part's
	 * transform to the draw module's does: the record the frame has
	 * already built is fourteen dwords and the software path emits
	 * eleven, so the geometry in it would be read at the wrong stride.
	 * Going the other way does not - the draw module can emit any
	 * program, including one the part would have taken - so a frame that
	 * has started in software finishes in software and the switch waits
	 * for the next one.
	 *
	 * ioquake3 binds programs the part takes and programs it does not
	 * throughout the frame, and used to split on every change in either
	 * direction. SGX_SPLIT_BOTH_WAYS restores that. */
	/* A frame may hold both kinds - a record carries its own vertex width
	 * and its own vertex PDS copy, and the copy's program slot is the
	 * record's answer rather than the frame's; before that last part a
	 * mixed frame rendered a texture atlas instead of the scene.
	 *
	 * It is still not worth doing. Taking the part's transform mid-frame
	 * turns the vertex-program split back on for the rest of that frame -
	 * that split is guarded on the frame's own hwtcl - and ioquake3 pays
	 * two extra submits a swap for a handful of draws the part is slower
	 * at anyway: 3.0 submits a swap and 21 fps against 1.0 and 23, with
	 * the whole difference in flush and draw. So the frame's transform is
	 * settled by the draw that opened it. SGX_MIX_TRANSFORM allows both
	 * kinds in one frame again. */
	if (on && !c->ctx.hwtcl && c->ctx.draws &&
	    !SGX_ENVS("SGX_MIX_TRANSFORM") &&
	    !SGX_ENVS("SGX_SPLIT_BOTH_WAYS")) {
		sgx_dbg("settle hwtcl: staying on the draw module for the "
			"rest of the frame rather than splitting it\n");
		on = 0;
		c->hwtcl_ok = 0;
	}
	if (on != c->ctx.hwtcl && c->ctx.draws &&
	    !SGX_ENVS("SGX_MIX_TRANSFORM")) {
		sgx_dbg("settle hwtcl: %d -> %d with %u draw(s) in the frame; "
			"sending them first\n", c->ctx.hwtcl, on,
			c->ctx.draws);
		sgx_perf_note("transform path");
		/* The frame opened on the part and could not stay there.
		 * Counted rather than only paid: see below. */
		c->hwtcl_fallbacks++;
		sgx_flush(&c->ctx);
		sgx_set_clear_enable(&c->ctx, 0);
	}
	/* A caller that keeps opening frames on the part and falling out of
	 * them is paying a submit each time for a transform it does not get
	 * to keep. The X server is the case: its shaders sample and read
	 * primary attributes of their own, which the part cannot transform,
	 * but enough of its draws qualify to open a frame on it - a hundred
	 * and twenty-two early submits painting one screen of text, which is
	 * most of the two seconds that took. Measured rather than assumed,
	 * and only once there is enough of a history to mean anything.
	 *
	 * SGX_HWTCL_ADAPT=0 keeps offering it however badly it does. */
	if (!c->hwtcl_unprofitable &&
	    c->hwtcl_fallbacks >= SGX_HWTCL_GIVEUP_MIN &&
	    !sgx_hwtcl_adapt_off()) {
		c->hwtcl_unprofitable = 1;
		sgx_dbg("settle hwtcl: %u frame(s) opened on the part had to "
			"be sent early; staying on the draw module\n",
			c->hwtcl_fallbacks);
	}
	sgx_set_hwtcl(&c->ctx, on);
}

static void sgx_pipe_bind_fs(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;

	sgx_dbg("bind fs: %s\n", state ? "a compiled program" : "none");
	/* A frame carries one attribute configuration, and it is built from
	 * whatever program is bound when the frame is flushed. So a program
	 * whose varyings are laid out differently ends the frame rather than
	 * joining it: alacritty draws its glyphs and then a rectangle whose
	 * program has one input, and the glyph records were iterated with that
	 * one - their packed colour never arrived, and the background colour
	 * they read out of the stale register painted a blue rectangle behind
	 * every run of text. */
	if (c->ctx.draws && state && c->cur_fs && state != c->cur_fs &&
	    !SGX_ENVS("SGX_NO_ATTRIB_SPLIT")) {
		const struct sgx_shader *ns = state, *os = c->cur_fs;

		/* The frame ends on any program change, not only on a layout
		 * change. A frame also carries one fragment
		 * literal pool - ctx_upload_pools() writes the bound program's
		 * into the single constant block - and one iterator
		 * configuration, which ctx_emit_samplers() builds from the
		 * first record's program, so two programs sharing a frame is
		 * a real hazard.
		 *
		 * A recorded negative, and a warning about how noisy this
		 * measurement is: on ioquake3's ammo counter it looked like
		 * the fix - 6 of 8 frames correct against 0 of 32 for four
		 * other configurations - and two fresh runs with the same
		 * rule made default were 0 of 24. That stays a caution about
		 * the measurement, not a verdict on the rule. */
		/* Any change of program, not only a change of attribute
		 * layout. The reasoning above is the whole argument for it:
		 * the frame carries one fragment literal pool and one
		 * iterator configuration, both built from a single program,
		 * so a second program in the same frame runs against the
		 * first one's. Comparing layouts caught only the cases where
		 * that difference was visible in the attribute sets.
		 *
		 * glmark2's ideas scene is what settled it. Its page, its text
		 * and its background gradient all rendered black, and every
		 * one of them came back when the frame was split on each
		 * program change - while comparing tex_inputs and
		 * set_varying[] as well as the sets, which is everything
		 * sgx_vs_variant() keys on, changed nothing. So the programs
		 * that collide need not differ in their layout at all.
		 *
		 * The ideas logo settled the rest of it: its own program's
		 * output had no effect on the pixels at all - a literal, a
		 * different literal and a uniform all rendered pure white -
		 * because the record ran the program the frame had installed.
		 * Splitting on every program change is what makes a draw run
		 * its own program, so it is the default.
		 *
		 * SGX_NO_FS_SPLIT keeps the old layout-only comparison. */
		/* Narrowed to the one thing a frame really cannot carry two
		 * of: the width of the record the vertex fetch walks.
		 *
		 * Splitting on every program change - and before that on any
		 * difference in the sets - both predate per-record attributes.
		 * ctx_emit_draw_records() now writes each record's own
		 * group-14 word, group-10 width and primary PDS pointer into
		 * its own state window before copying it, so two programs that
		 * describe their varyings differently no longer read each
		 * other's iterator. What is still frame-global is the vertex
		 * fetch: its DMA control and byte stride sit at heap 0x3a4 and
		 * 0x3c0, outside that window, so one frame names one width.
		 *
		 * Every split is a whole frame - its own setup, its own tiler
		 * pass and a render that loads back and stores every tile - so
		 * this is the difference between ioquake3 costing ten submits
		 * a swap and seven. SGX_FS_SPLIT_ALL restores the old rule.
		 */
		/* The width no longer ends the frame: each record carries its
		 * own vertex PDS program copy, and the fetch's DMA control and
		 * byte stride are that program's data. SGX_WIDTH_SPLIT and
		 * SGX_FS_SPLIT_ALL put the old rule back.
		 *
		 * The packed-input half is gone with it. Counted apart over 64
		 * swaps of ioquake3 it fired zero times: it tests something
		 * ctx_emit_draw_records() has written per record since the
		 * group-14 work, so it cannot fire. SGX_PACKED_SPLIT restores
		 * it for anyone who finds a case that disagrees. */
		int width_split = (SGX_ENVS("SGX_WIDTH_SPLIT") ||
				   SGX_ENVS("SGX_NO_VPDS_COPY")) &&
				  xpsb_attrib_stride(&ns->attribs) !=
				  xpsb_attrib_stride(&os->attribs);

		if (SGX_ENVS("SGX_FS_SPLIT_ALL") || width_split ||
		    (SGX_ENVS("SGX_PACKED_SPLIT") &&
		     ns->packed_in != os->packed_in)) {
			unsigned nd = c->ctx.draws;
			int fret;

			sgx_perf_note(width_split ? "record width" :
						    "packed input");
			fret = sgx_flush(&c->ctx);
			/* Pixmap frames leave through here, not through the
			 * framebuffer switch, so this is where they can be
			 * looked at. Same gate: SGX_DUMP_RT plus a width. */
			{
				const char *dp = SGX_ENVS("SGX_DUMP_RT");
				const char *dw = SGX_ENVS("SGX_DUMP_RT_W");

				if (dp && dw && *dw && !fret && c->ctx.fb.width &&
				    c->ctx.fb.width <= (unsigned)atoi(dw)) {
					static unsigned dseq;
					char dn[256];

					snprintf(dn, sizeof dn, "%s-fs%u.ppm",
						 dp, dseq++);
					sgx_dump_target(&c->ctx, dn);
				}
			}

			sgx_dbg("bind fs: sent %u draw(s) first; the frame "
				"cannot carry both layouts: %d\n", nd, fret);
			sgx_set_clear_enable(&c->ctx, 0);
		}
	}
	c->cur_fs = state;
	sgx_bind_fs(&c->ctx, (const struct sgx_shader *)state);
	sgx_pipe_settle_hwtcl(c);
}

/* Bind whichever vertex program the transform path now calls for. Split out of
 * sgx_pipe_bind_vs() because the choice depends on c->hwtcl, which the re-arm
 * in sgx_pipe_draw_vbo() can change *after* the bind has already happened: a
 * frame that fell back to the draw module leaves the pass-through bound, and
 * the next shader was bound while the flag was still down, so re-arming the
 * flag alone left the part running a program with no instructions and the draw
 * came out empty. That is the "uniform mat4" case - it passes on its own and
 * fails after any test that falls back. */
static void sgx_pipe_apply_vs(struct sgx_pipe_context *c)
{
	struct pipe_context *pc = &c->base;
	struct sgx_pipe_vs *v = c->vs;

	/* Under hardware transform the part runs the caller's own program;
	 * otherwise it runs the frame's pass-through, because what reaches it
	 * has already been through the draw module. The context refuses a draw
	 * without one or the other. */
	if (c->hwtcl && v && v->hw) {
		const struct sgx_shader *fs = c->cur_fs;
		/* Numbered for this pairing where one can be built; the forms
		 * compiled at create time are the fallback. */
		struct sgx_shader *pick = sgx_vs_variant(pc, v, fs);

		if (!pick)
			pick = (fs && fs->packed_in >= 0 && v->hw_packed) ?
			       v->hw_packed : v->hw;
		/* What the part will actually run, against what it is running.
		 * The frame ends on a change of pipe object, but two objects
		 * can compile to the same code - which is the whole question
		 * of whether the split is needed as often as it fires. */
		/* The frame ends here, not only in bind_vs. The program the
		 * part actually runs is picked from the *pairing* - a
		 * different fragment program can select a different vertex
		 * variant with no bind_vs between - and a frame carries one
		 * vertex entry point, patched frame-wide out of the
		 * relocation table. Watching the pipe object alone let two
		 * programs share a frame whenever the pairing changed, and
		 * what came out was the second program's transform over the
		 * first program's geometry.
		 *
		 * Behind SGX_VS_PAIR_SPLIT and NOT yet shown to work: the run
		 * that first carried it took the machine down hard - no ping,
		 * a power cycle to recover - and whether that was this or
		 * something the run happened to reach is unestablished. A
		 * flush per pairing change may simply be far more submits than
		 * the part will take. Reproduce on a machine you can power
		 * cycle, and watch the submit count before the frame rate. */
		if (SGX_ENVS("SGX_VS_PAIR_SPLIT") &&
		    c->ctx.draws && pick && c->ctx.vs && pick != c->ctx.vs &&
		    c->ctx.hwtcl && !SGX_ENVS("SGX_NO_VS_SPLIT")) {
			unsigned nd = c->ctx.draws;

			sgx_perf_note("vertex program");
			sgx_flush(&c->ctx);
			if (nd)
				sgx_set_clear_enable(&c->ctx, 0);
			sgx_dbg("apply vs: sent %u draw(s) first; the frame "
				"carries one vertex program\n", nd);
		}
		if (SGX_ENVS("SGX_VS_IDENT")) {
			uint32_t h = 2166136261u;
			unsigned q;

			for (q = 0; pick && pick->code && q < pick->ninsns * 2u;
			     q++)
				h = (h ^ ((const uint32_t *)pick->code)[q]) *
				    16777619u;
			fprintf(sgx_log(), "sgx: vs ident: %p code %08x "
				"insns %u\n", (const void *)pick, h,
				pick ? pick->ninsns : 0u);
		}
		sgx_bind_vs(&c->ctx, pick);
	}
	else
		sgx_bind_vs(&c->ctx, sgx_passthrough_vs());
	sgx_dbg("bind vs: %s\n", (c->hwtcl && v && v->hw) ? "on the part" :
		"the draw module's");
}

static void sgx_pipe_bind_vs(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_vs *v = state;

	/* A vertex program change ends the frame too, when one is open. The
	 * record layout a frame is built for comes from the pairing, so two
	 * vertex programs in one frame have the same hazard two fragment
	 * programs do - and every rule guarding that was on the fragment side
	 * only, so a scene that changes vertex program with the fragment one
	 * held was never covered. SGX_NO_VS_SPLIT turns it off. */
	/* Only when the part is running the transform. The hazard this guards
	 * is the record layout, and the vertex program writes that only on the
	 * hardware path; on the draw module's path the record comes from the
	 * fragment program's attributes, so two vertex programs in one frame
	 * describe the same record and there is nothing to split for.
	 *
	 * Splitting anyway cost glxgears two of its three gears: fixed
	 * function makes a vertex program per material, so each gear ended the
	 * frame, and only the first survived to be seen. Off the hardware path
	 * it renders all three at 60 fps against 39. */
	if (c->ctx.draws && state && c->vs && state != c->vs && c->ctx.hwtcl &&
	    !SGX_ENVS("SGX_NO_VS_SPLIT")) {
		unsigned nd = c->ctx.draws;

		sgx_perf_note("vertex program");
		sgx_flush(&c->ctx);
		if (nd)
			sgx_set_clear_enable(&c->ctx, 0);
		sgx_dbg("bind vs: sent %u draw(s) first; the frame carries one "
			"record layout\n", nd);
	}
	c->vs = state;
	draw_bind_vertex_shader(c->draw, v ? v->draw_vs : NULL);
	/* The frame is built for one record width, so whether the part runs
	 * the transform is settled here, before any draw. A shader with no
	 * hardware program puts the frame back to the narrow record. */
	sgx_pipe_settle_hwtcl(c);
	sgx_pipe_apply_vs(c);
}

static void sgx_pipe_delete_vs(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_vs *v = state;
	unsigned i;

	if (!v)
		return;
	if (c->vs == state)
		c->vs = NULL;
	/* ctx->vs points at v->hw, not at v, so clearing c->vs is not enough:
	 * the upload path would still read the freed hardware shader. */
	sgx_forget_vs(&c->ctx, v->hw);
	sgx_forget_vs(&c->ctx, v->hw_packed);
	for (i = 0; i < v->nvar; i++)
		sgx_forget_vs(&c->ctx, v->hw_var[i]);
	draw_delete_vertex_shader(c->draw, v->draw_vs);
	sgx_shader_fini(v->hw);
	free(v->hw);
	sgx_shader_fini(v->hw_packed);
	free(v->hw_packed);
	for (i = 0; i < v->nvar; i++) {
		sgx_shader_fini(v->hw_var[i]);
		free(v->hw_var[i]);
	}
	free(v->hw_var);
	free(v->var_key);
	free(v->pass);
	if (v->have_src && v->src.ir.nir)
		ralloc_free(v->src.ir.nir);
	free(v);
}

/* pipe_context::set_vertex_buffers and the vertex element state.
 *
 * Gallium describes a vertex any way the application likes; the hardware's
 * record is eleven floats. The conversion is by element index: the first is
 * the position, the second the colour, the third a coordinate set. */
/* Float vertex data, at 32 or 16 bits a component, and the component count
 * with it. *half, when given, says which.
 *
 * Half floats are a vertex format this part reads without help: the fetch is
 * a byte DMA that rounds only to whole dwords (codegen/pds/pds.c:1730,
 * "Size is in bytes - round up to nearest 32 bit word") and carries no format
 * field at all (EURASIA_PDS_DOUTD0/1, sgxdefs.h:4212-4258 - a source address,
 * a burst size, a line count, an attribute offset and a stride), and the
 * expansion is one UNPCKF32F16 a component, which the vendor emits for
 * exactly this case (opengles2/use.c:1512-1530, GLES2_STREAMTYPE_HALFFLOAT ->
 * EURASIA_USE1_PCK_FMT_F16). */
/* Takes either a whole enum pipe_format or the low byte a
 * pipe_vertex_element carries: every format named here is below 256, so the
 * two are the same value. */
/* What the part's vertex fetch can be handed, which is wider than what the
 * draw module ever emits. The draw module transforms on the CPU and hands over
 * floats, so sgx_pipe_float_comps_fmt() below stays float-only and the software
 * path is untouched; this one is the transform path's, and it also takes the
 * normalised byte colour every GL application sends. Refusing that was what
 * kept ioquake3 off the part: one lightmapped draw a frame carries a
 * four-byte colour, and the first draw that cannot go to the part takes the
 * rest of the frame back to the draw module with it. */
static unsigned sgx_pipe_attr_comps_fmt(unsigned f, int *half, int *u8n,
					int *bgra)
{
	unsigned n = sgx_pipe_float_comps_fmt(f, half);

	if (u8n)
		*u8n = 0;
	if (bgra)
		*bgra = 0;
	if (n)
		return n;
	if (f == PIPE_FORMAT_R8G8B8A8_UNORM || f == PIPE_FORMAT_B8G8R8A8_UNORM) {
		if (half)
			*half = 0;
		if (u8n)
			*u8n = 1;
		if (bgra)
			*bgra = f == PIPE_FORMAT_B8G8R8A8_UNORM;
		return 4;
	}
	return 0;
}

static unsigned sgx_pipe_float_comps_fmt(unsigned f, int *half)
{
	unsigned n = 0, h = 0;

	if (f == PIPE_FORMAT_R32_FLOAT)               n = 1;
	else if (f == PIPE_FORMAT_R32G32_FLOAT)       n = 2;
	else if (f == PIPE_FORMAT_R32G32B32_FLOAT)    n = 3;
	else if (f == PIPE_FORMAT_R32G32B32A32_FLOAT) n = 4;
	else if (f == PIPE_FORMAT_R16_FLOAT)          { n = 1; h = 1; }
	else if (f == PIPE_FORMAT_R16G16_FLOAT)       { n = 2; h = 1; }
	else if (f == PIPE_FORMAT_R16G16B16_FLOAT)    { n = 3; h = 1; }
	else if (f == PIPE_FORMAT_R16G16B16A16_FLOAT) { n = 4; h = 1; }
	if (half)
		*half = (int)h;
	return n;
}

static unsigned sgx_pipe_float_comps(uint8_t f)
{
	return sgx_pipe_float_comps_fmt(f, NULL);
}

/* The vertex elements and buffers go to the draw module, which is what reads
 * them: it runs the vertex shader, and the hardware never sees the caller's
 * layout at all. */
static void *sgx_pipe_create_velems(struct pipe_context *pc, unsigned n,
				    const struct pipe_vertex_element *el)
{
	struct sgx_pipe_velems *v;

	(void)pc;
	if (!el || n > PIPE_MAX_ATTRIBS)
		return NULL;
	v = calloc(1, sizeof(*v));
	if (!v)
		return NULL;
	memcpy(v->el, el, n * sizeof(*el));
	v->n = n;
	return v;
}

static void sgx_pipe_bind_velems(struct pipe_context *pc, void *state)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_velems *v = state;

	c->velems = v;
	draw_set_vertex_elements(c->draw, v ? v->n : 0, v ? v->el : NULL);
}

static void sgx_pipe_delete_velems(struct pipe_context *pc, void *state)
{
	(void)pc;
	free(state);
}

static void sgx_pipe_set_vertex_buffers(struct pipe_context *pc, unsigned n,
					const struct pipe_vertex_buffer *vb)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned i;

	if (n > PIPE_MAX_ATTRIBS)
		return;
	for (i = 0; i < PIPE_MAX_ATTRIBS; i++)
		c->vb[i] = (i < n && vb) ? vb[i] :
			   (struct pipe_vertex_buffer){ 0 };
	c->nvb = n;
	draw_set_vertex_buffers(c->draw, n, vb);
}

/* The draw module reads vertices and indices with the CPU, so a resource has
 * to be mapped for it. The mapping is left in place: a resource is mapped once
 * and drawn from many times, and the winsys counts the nesting. */
static const void *sgx_pipe_resource_cpu(struct pipe_context *pc,
					 struct pipe_resource *pres)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	void *p = NULL;

	if (!r || sgx_resource_map(&r->r, c->ctx.ws, &p) != SGX_RESOURCE_OK)
		return NULL;
	return p;
}

/* The same contents, in cached memory.
 *
 * The object is mapped write-combining and a CPU read from that is an order of
 * magnitude slower than a cached one. sgx_hwtcl_draw() reads the caller's
 * vertex data once per triangle corner per attribute, which for a seven
 * thousand triangle model is tens of thousands of small scattered reads a
 * frame - fifty-six per cent of the process's CPU time on glmark2's shading
 * scene, which spends eight milliseconds of its seventy on the part. One bulk
 * sequential read, which write-combining memory is good at, serves them all.
 *
 * Only for buffers: a texture is twiddled and has sgx_resource_map_level() for
 * this. Falls back to the mapping itself if the copy cannot be made, so a
 * failure here costs speed and not correctness. */
static const void *sgx_pipe_resource_cpu_cached(struct pipe_context *pc,
						struct pipe_resource *pres)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;
	const void *p = sgx_pipe_resource_cpu(pc, pres);

	if (!p || !r)
		return p;
	if (pres->target != PIPE_BUFFER || SGX_ENVS("SGX_NO_VTX_SHADOW"))
		return p;
	/* Not while someone can be writing it. The copy is refreshed when a
	 * write is announced, and a mapping that stays open announces nothing
	 * - which is how xsetroot's fill reached the part as four vertices at
	 * the origin, and drew nothing. */
	if (r->write_mapped) {
		r->r.shadow_stale = 1;
		return p;
	}
	{
		/* What the object holds, not what the resource declares: a
		 * copy of width0 out of a smaller mapping reads past its end. */
		uint32_t n = pres->width0 < r->r.size ? pres->width0 :
						       (uint32_t)r->r.size;

		if (!n)
			return p;
		if (!r->r.shadow || r->r.shadow_size < n) {
			void *b = realloc(r->r.shadow, n);

			if (!b)
				return p;
			r->r.shadow = b;
			r->r.shadow_size = n;
			r->r.shadow_stale = 1;
		}
		if (r->r.shadow_stale) {
			memcpy(r->r.shadow, p, n);
			r->r.shadow_stale = 0;
		} else if (SGX_ENVS("SGX_VTX_SHADOW_CHECK") &&
			   memcmp(r->r.shadow, p, n)) {
			uint32_t q, bad = 0, first = n;

			for (q = 0; q < n; q++)
				if (((const char *)r->r.shadow)[q] !=
				    ((const char *)p)[q]) {
					if (first == n) first = q;
					bad++;
				}
			fprintf(sgx_log(), "sgx: vertex shadow stale: %u of "
				"%u byte(s) differ from offset %u, resource "
				"%p\n", bad, n, first, (void *)pres);
		}
	}
	(void)c;
	return r->r.shadow;
}

/* Anything that writes a buffer has to say so, or the next draw reads the copy
 * taken before the write. */
static void sgx_pipe_shadow_dirty(struct pipe_resource *pres)
{
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)pres;

	if (r)
		r->r.shadow_stale = 1;
}


/* ---- hardware transform ------------------------------------------------
 *
 * When the vertex program runs on the part, the draw module is out of the
 * path entirely: what the hardware fetches is the caller's own vertex data,
 * and the program reads it as primary attributes. The compiler puts input i
 * at pa[4*i], so the record is the caller's attributes at four-dword strides
 * - fourteen dwords for three of them, widened four dwords an input past that.
 *
 * The hardware's draw record is a triangle list, so anything else has to be
 * expanded into one here. That is index arithmetic, not vertex processing:
 * no attribute is read, computed or transformed on the CPU. */
/* How many of the caller's vertex attributes the part's own transform path
 * will take. The compiler puts input i at pa[4*i] and sgx_hwtcl_draw() writes
 * it at record dword 4*i, so the record's width is the whole limit:
 *
 *   - with the shader epilogue applying the viewport it rides in dwords
 *     8..13, so two attributes fit;
 *   - with the MTE applying it those dwords are the caller's, so three fit in
 *     the fourteen-dword record - a position, a texture coordinate and a
 *     colour, which is what a fixed-function draw is made of.
 *
 * Two is what the suite was measured at (56 of 63, no faults, 2026-08-28);
 * three is the same record with the dwords the viewport vacated used for what
 * they were always meant to carry. Past that the record widens to four dwords
 * an input (sgx_set_vs_inputs()), up to the fetch's primary attribute depth.
 * SGX_HWTCL_MAX_IN pins it either way.
 *
 * One was the value before, and it is why almost nothing used this path: any
 * real draw has a position and a colour or a coordinate, so it fell back to
 * interpreting the vertex program on the CPU, which is where a profile of
 * ioquake3 puts a sixth of the time. */
#define SGX_HWTCL_MAX_IN	sgx_hwtcl_max_in()

static unsigned sgx_hwtcl_max_in(void)
{
	static int n = -1;

	if (n < 0) {
		const char *e = SGX_ENVS("SGX_HWTCL_MAX_IN");
		unsigned room = SGX_HWTCL_PA_DEPTH / 4u;

		n = e && *e ? atoi(e) : (sgx_mte_viewport() ? (int)room : 2);
		if (n < 1)
			n = 1;
		/* An attribute past the record's end would be written outside
		 * it and read as another attribute's dwords. */
		if ((unsigned)n > room)
			n = (int)room;
	}
	return (unsigned)n;
}

static int sgx_hwtcl_prim_ok(unsigned mode)
{
	switch (mode) {
	case MESA_PRIM_TRIANGLES:
	case MESA_PRIM_TRIANGLE_STRIP:
	case MESA_PRIM_TRIANGLE_FAN:
	case MESA_PRIM_QUADS:
	case MESA_PRIM_QUAD_STRIP:
		return 1;
	default:
		return 0;
	}
}

/* How many triangle corners `n` vertices of this mode produce. */
static unsigned sgx_hwtcl_tri_verts(unsigned mode, unsigned n)
{
	switch (mode) {
	case MESA_PRIM_TRIANGLES:	return (n / 3) * 3;
	case MESA_PRIM_TRIANGLE_STRIP:
	case MESA_PRIM_TRIANGLE_FAN:	return n >= 3 ? (n - 2) * 3 : 0;
	case MESA_PRIM_QUADS:		return (n / 4) * 6;
	case MESA_PRIM_QUAD_STRIP:	return n >= 4 ? ((n - 2) / 2) * 6 : 0;
	default:			return 0;
	}
}

/* The corner-th corner of the tri-th triangle, as an offset into the draw.
 *
 * The MTE's flat-shade field names the corner the colour is taken from -
 * the last by default, the first under flatshade_first (sgx_raster_word())
 * - so the decomposition puts GL's provoking vertex at that corner. A
 * rotation of the three corners keeps the winding. */
static unsigned sgx_hwtcl_corner(unsigned mode, unsigned tri, unsigned corner,
				 unsigned first, unsigned flat)
{
	switch (mode) {
	case MESA_PRIM_TRIANGLES:
		return tri * 3 + corner;
	case MESA_PRIM_TRIANGLE_STRIP:
		/* Odd triangles wind the other way, so two corners swap; the
		 * provoking vertex is tri + 2, or tri under the first
		 * convention. */
		if (tri & 1)
			return first ?
			       tri + (corner == 0 ? 0 : corner == 1 ? 2 : 1) :
			       tri + (corner == 0 ? 1 : corner == 1 ? 0 : 2);
		return tri + corner;
	case MESA_PRIM_TRIANGLE_FAN:
		/* Provoking vertex tri + 2, or tri + 1 under the first one. */
		if (first)
			return corner == 2 ? 0 : tri + 1 + corner;
		return corner == 0 ? 0 : tri + corner;
	case MESA_PRIM_QUADS: {
		/* A quad's provoking vertex is its fourth, and only the other
		 * diagonal has it in both triangles - taken for a flat-shaded
		 * draw alone, so a smooth one keeps the split it had. */
		static const unsigned c[6] = { 0, 1, 2, 0, 2, 3 };
		static const unsigned cl[6] = { 0, 1, 3, 1, 2, 3 };

		return (tri / 2) * 4 +
		       (flat && !first ? cl : c)[(tri & 1) * 3 + corner];
	}
	case MESA_PRIM_QUAD_STRIP: {
		static const unsigned c[6] = { 0, 1, 3, 0, 3, 2 };
		static const unsigned cl[6] = { 0, 1, 3, 2, 0, 3 };

		return (tri / 2) * 2 + (first ? c : cl)[(tri & 1) * 3 + corner];
	}
	default:
		return 0;
	}
}

/* Whether this draw can go straight to the part. */
static int sgx_hwtcl_can(struct sgx_pipe_context *c,
			 const struct pipe_draw_info *info)
{
	const struct sgx_pipe_vs *v = c->vs;
	unsigned i;

	if (!c->hwtcl || !c->hwtcl_ok || !v || !v->hw || !c->velems ||
	    !c->nvb) {
		/* Settled at bind time, so every draw after the first reports
		 * the same thing - and each term separately, because "refused"
		 * used to name only the one reason that no longer applies. */
		if (c->hwtcl)
			sgx_dbg("hwtcl: refused - hwtcl %d ok %d vs %d hw %d "
				"velems %d nvb %u%s\n",
				c->hwtcl, c->hwtcl_ok, v != NULL,
				(v && v->hw) ? 1 : 0, c->velems != NULL,
				c->nvb,
				(v && !v->hw) ? " (the vertex program has no "
				"hardware form: see create vs)" :
				(!c->hwtcl_ok && !sgx_mte_viewport()) ?
				" (a fragment program with any varying cannot "
				"use the part's transform while the record's "
				"slots 8..13 hold the viewport; SGX_MTE_VP)" :
				"");
		return 0;
	}
	/* The hardware program clamps its colours or it does not; a draw
	 * asking for the other goes through the draw module, which follows
	 * the flag. */
	if (v->colour_out && c->cur_rast) {
		const struct sgx_pipe_rast *r = c->cur_rast;

		if (r->pipe.clamp_vertex_color ? !v->colour_hw_clamped :
		    v->colour_hw_clamped && !v->colour_sat) {
			sgx_dbg("hwtcl: refused - vertex colour clamp %d, the "
				"program's %d\n", r->pipe.clamp_vertex_color,
				v->colour_hw_clamped);
			return 0;
		}
	}
	if (info->instance_count > 1 || info->index_size > 4) {
		sgx_dbg("hwtcl: refused - %u instance(s), index size %u\n",
			info->instance_count, info->index_size);
		return 0;
	}
	/* Every element in a form the record's fetch can read. The screen
	 * offers more than this for a vertex buffer because the draw module
	 * reads them, and a format resolved to no components here would be
	 * fetched as nothing at all. */
	for (i = 0; i < c->velems->n; i++)
		if (!sgx_pipe_attr_comps_fmt((unsigned)c->velems->el[i].src_format,
					     NULL, NULL, NULL)) {
			sgx_dbg("hwtcl: refused - attribute %u is format %u, "
				"which the fetch cannot take\n", i,
				(unsigned)c->velems->el[i].src_format);
			return 0;
		}
	/* A restart index is a value inside the index buffer, not a count, so
	 * the fetch would take 0xffff or 0xffffffff for a vertex number and
	 * read far outside the buffer - a bad submit, which on this part is a
	 * lock that needs the power button. The draw module honours it. */
	if (info->primitive_restart) {
		sgx_dbg("hwtcl: refused - primitive restart\n");
		return 0;
	}
	if (!sgx_hwtcl_prim_ok(info->mode)) {
		sgx_dbg("hwtcl: refused - primitive mode %u\n", info->mode);
		return 0;
	}
	/* State the draw module applies in its own pipeline
	 * (draw_need_pipeline()) and the part's transform has no path for:
	 * an unfilled polygon mode, two-sided lighting and the user clip
	 * planes. The MTE has clip planes, but the state block carries no
	 * cull-plane group yet, so the draw that needs them goes where it is
	 * rendered right. A filled polygon's depth bias is ISP word B's
	 * (sgx_isp_word1()); a line's or a point's is still widened on the
	 * CPU with the primitive. */
	if (c->cur_rast) {
		const struct pipe_rasterizer_state *r =
			&((const struct sgx_pipe_rast *)c->cur_rast)->pipe;

		if (r->fill_front != PIPE_POLYGON_MODE_FILL ||
		    r->fill_back != PIPE_POLYGON_MODE_FILL ||
		    r->offset_line || r->offset_point ||
		    r->light_twoside || r->clip_plane_enable ||
		    r->poly_stipple_enable) {
			sgx_dbg("hwtcl: refused - polygon mode %u/%u, line/"
				"point offset %u/%u, two-sided %u, clip planes "
				"0x%x, stipple %u are the draw module's\n",
				r->fill_front, r->fill_back, r->offset_line,
				r->offset_point, r->light_twoside,
				r->clip_plane_enable, r->poly_stipple_enable);
			return 0;
		}
	}
	/* The record is fourteen dwords and attribute i sits at 4*i, so what
	 * fits depends on whether the viewport still rides in dwords 8..13.
	 * See sgx_hwtcl_max_in() and sgx_vs_add_epilogue(). */
	if (c->velems->n > SGX_HWTCL_MAX_IN) {
		sgx_dbg("hwtcl: refused, %u attribute(s) and the record takes "
			"%u\n", c->velems->n, SGX_HWTCL_MAX_IN);
		return 0;
	}
	/* One record is both what the fetch reads and what the fragment
	 * program's iterators take, so it has to hold the wider of the two
	 * inside the fetch's depth; past it the frame is refused at flush
	 * and everything drawn into it is lost. */
	{
		const struct sgx_shader *fs = c->cur_fs;
		unsigned need = sgx_hwtcl_record_dwords(c->vs_const_n);

		if (c->velems->n * 4u > need)
			need = c->velems->n * 4u;
		if (fs && fs->attribs.nset &&
		    xpsb_attrib_stride(&fs->attribs) > need)
			need = xpsb_attrib_stride(&fs->attribs);
		if (xpsb_record_floats(need) > need)
			need = xpsb_record_floats(need);
		if (need > SGX_HWTCL_PA_DEPTH) {
			sgx_dbg("hwtcl: refused, the record needs %u dwords "
				"and the fetch takes %u\n", need,
				SGX_HWTCL_PA_DEPTH);
			return 0;
		}
	}

	sgx_dbg("hwtcl: %u attribute(s), %u vertex constant(s)\n",
		c->velems->n, c->vs_const_n);
	if (c->vs_const_n > (sgx_hwtcl_limm_uniforms() ?
			     SGX_HWTCL_MAX_UNI_LIMM : SGX_HWTCL_MAX_UNI)) {
		sgx_dbg("hwtcl: refused - %u vertex constant(s), the bank "
			"carries %u\n", c->vs_const_n,
			sgx_hwtcl_limm_uniforms() ? SGX_HWTCL_MAX_UNI_LIMM :
			SGX_HWTCL_MAX_UNI);
		return 0;
	}
	/* The buffer the caller set was longer than what is carried, so the
	 * program would read compiled-in values for the dwords past the end -
	 * a shading defect rather than a limit. The draw module has the whole
	 * buffer, so it renders this one correctly. */
	if (c->vs_const_trunc) {
		sgx_dbg("hwtcl: refused, the vertex uniforms were truncated to "
			"%u dword(s)\n", c->vs_const_n);
		return 0;
	}
	/* A vertex program that samples reads its texture state from words
	 * patched into it, built here from the views bound now */
	if (v->hw->nsamp) {
		const struct sgx_shader *hw = c->ctx.vs ? c->ctx.vs : v->hw;

		if (!sgx_vs_samplers_ok(c, hw) || sgx_vs_sampler_words(c, hw)) {
			sgx_dbg("hwtcl: refused, a vertex texture the part "
				"cannot sample\n");
			return 0;
		}
	} else {
		sgx_set_vs_sampler_words(&c->ctx, NULL, 0);
	}
	/* A frame is built for one record width, so it is all hardware or all
	 * draw module - a draw that falls back into a frame the part shaped
	 * writes eleven-float records where fourteen are read. A caller that
	 * changes its uniforms between draws therefore turns the hardware
	 * path off for good, and the draw module takes every draw from here.
	 * What would lift that is a record per uniform set, and a frame with
	 * more than one draw record does not survive on this path yet - see
	 * driver/mesa/. */
	/* Only when nothing can carry the change. The limm scheme gives each
	 * record its own copy of the vertex program with that record's
	 * uniforms compiled into it (ctx_upload_vs), so a uniform change
	 * opens a record rather than ending hardware transform for the life
	 * of the context - which is what stopped glxgears, whose three gears
	 * each set their own modelview. */
	if (!sgx_hwtcl_inrec_uniforms() && !sgx_hwtcl_limm_uniforms() &&
	    sgx_vs_constants_changed(&c->ctx)) {
		unsigned nd = c->ctx.draws;

		/* One set of uniform values per frame when nothing can carry
		 * a change, so the frame ends and the next one opens with the
		 * new values - the part keeps running the transform. Turning
		 * hardware transform off instead gave it up for the life of
		 * the context, which is what kept glxgears on the CPU: its
		 * three gears each set their own modelview. */
		sgx_dbg("hwtcl: the uniforms changed inside a frame; sending "
			"%u draw(s) and opening another\n", nd);
		sgx_perf_note("uniform values");
		if (sgx_flush(&c->ctx))
			return 0;
		if (nd)
			sgx_set_clear_enable(&c->ctx, 0);
	}
	/* Where the record carries them, a change opens one: a draw extending
	 * the open record runs that record's program copy, whose uniforms are
	 * the first draw's, and every piglit vs-* compare read the same. */
	if ((sgx_hwtcl_inrec_uniforms() || sgx_hwtcl_limm_uniforms()) &&
	    c->ctx.draws && sgx_vs_constants_changed(&c->ctx))
		sgx_next_draw_record(&c->ctx);
	/* One vertex program per frame means one set of uniform values, and a
	 * frame cannot mix records the part transformed with records the draw
	 * module did - they are not the same width. So a caller that changes
	 * its uniforms between draws turns the hardware path off for good and
	 * the draw module takes every draw from here, including this one.
	 * Giving each record its own copy of the program is what would lift
	 * this; see driver/mesa/ for why a copy does not run yet. */

	for (i = 0; i < c->velems->n; i++) {
		const struct pipe_vertex_element *e = &c->velems->el[i];

		if (!sgx_pipe_attr_comps_fmt((unsigned)e->src_format,
					     NULL, NULL, NULL)) {
			sgx_dbg("hwtcl: refused - element %u is format %u, "
				"which the fetch cannot take\n", i,
				(unsigned)e->src_format);
			return 0;
		}
		if (e->instance_divisor || e->vertex_buffer_index >= c->nvb) {
			sgx_dbg("hwtcl: refused - element %u has divisor %u, "
				"buffer %u of %u\n", i, e->instance_divisor,
				e->vertex_buffer_index, c->nvb);
			return 0;
		}
	}
	/* A shader with no uniforms would need nothing bound, but letting it
	 * through would put frames with several draw records on the hardware
	 * path, and those do not come out right yet - see driver/mesa/. */
	if (!c->vs_const_n)
		return 0;
	return 1;
}

/* Read one index. */
static unsigned sgx_hwtcl_index(const void *p, unsigned size, unsigned at)
{
	if (size == 1)
		return ((const uint8_t *)p)[at];
	if (size == 2)
		return ((const uint16_t *)p)[at];
	return ((const uint32_t *)p)[at];
}

/* Build the record the hardware fetches and hand it to the context. Nothing
 * here computes: every float is copied from the caller's buffer to the slot
 * the compiled program reads it from. */
/* Returns 0, or -EINVAL for a buffer the fetch cannot be bounded against.
 * sgx_pipe_resource_cpu_cached() maps the resource and re-checks its cached
 * copy, which is why calling this per corner cost what it did: glmark2's model
 * is twenty-one thousand corners, and every element of every one of them came
 * through here. */
static int hwtcl_resolve_elem(struct sgx_pipe_context *c, unsigned e,
			      struct sgx_hwtcl_elem *o)
{
	const struct pipe_vertex_element *el = &c->velems->el[e];
	const struct pipe_vertex_buffer *vb = &c->vb[el->vertex_buffer_index];
	const char *p = vb->is_user_buffer ? vb->buffer.user :
		sgx_pipe_resource_cpu_cached(&c->base, vb->buffer.resource);

	/* A stride of zero is a constant attribute, glColor's: every vertex
	 * reads the same value */
	if (!p)
		return -EINVAL;
	if (!vb->is_user_buffer && !vb->buffer.resource)
		return -EINVAL;
	o->base = p;
	o->off = vb->buffer_offset + el->src_offset;
	o->stride = el->src_stride;
	{
		int h = 0, u = 0, bg = 0;

		o->ncomp = sgx_pipe_attr_comps_fmt((unsigned)el->src_format,
						   &h, &u, &bg);
		o->half = (unsigned char)h;
		o->u8n = (unsigned char)u;
		o->bgra = (unsigned char)bg;
	}
	/* A resource knows its size; a user buffer does not carry one, and the
	 * draw module bounds its own fetch, so those go unbounded. */
	o->limit = vb->is_user_buffer ? 0 : vb->buffer.resource->width0;
	return 0;
}

/* Room for a de-duplication of n corners into a table of m slots. */
static int hwtcl_idx_room(struct sgx_pipe_context *c, unsigned n, unsigned m)
{
	if (n > c->hwidx_n) {
		uint16_t *q = realloc(c->hwidx, n * sizeof *q);

		if (!q)
			return -1;
		c->hwidx = q;
		c->hwidx_n = n;
	}
	if (n > c->hwsrc_n) {
		unsigned *q = realloc(c->hwsrc, n * sizeof *q);

		if (!q)
			return -1;
		c->hwsrc = q;
		c->hwsrc_n = n;
	}
	if (m > c->hwmap_n) {
		unsigned *q = realloc(c->hwmap, m * sizeof *q);

		if (!q)
			return -1;
		c->hwmap = q;
		c->hwmap_n = m;
	}
	return 0;
}

static int sgx_hwtcl_draw(struct sgx_pipe_context *c,
			  const struct pipe_draw_info *info,
			  const struct pipe_draw_start_count_bias *d)
{
	const void *ib = NULL;
	unsigned nout = sgx_hwtcl_tri_verts(info->mode, d->count);
	unsigned stride_dw, nel;
	unsigned ntri = nout / 3, t, k, e;
	/* An indexed draw of plain triangles names each vertex about three
	 * times over, and a record per corner builds each of them that often.
	 * The part indexes its own records, so build one per vertex of the
	 * range the draw touches and hand it the caller's indices. Only for
	 * MESA_PRIM_TRIANGLES, where the corner decomposition is the identity,
	 * and only smooth-shaded: the decomposition is also what puts the
	 * provoking vertex where the MTE's flat-shade field expects it, and an
	 * indexed draw cannot rotate corners. */
	unsigned ncorner = nout, vmin = 0, nvert = 0;
	int idxmode = 0;
	struct sgx_vertex_buffer sv;
	struct sgx_vertex_element se[SGX_MAX_VERTEX_ELEMENTS];
	static int hoist_off = -1;
	int no_hoist;
	float *rec;
	int ret;

	if (hoist_off < 0)
		hoist_off = SGX_ENVS("SGX_NO_ELEM_HOIST") != NULL;
	no_hoist = hoist_off;
	sgx_dbg("hwtcl: mode %u, %u vertices -> %u corners\n", info->mode,
		d->count, nout);
	if (!nout)
		return 0;
	/* This path decomposes into triangle corners, and nothing else sets
	 * the frame's ISP object type - the vbuf owns it, and it is not on
	 * this path. A frame the draw module left on a sprite object would
	 * rasterise each corner as a point, which is what a native point
	 * followed by a transformed triangle would have done. */
	if (c->ctx.prim_objtype != SGX_ISP_OBJ_TRI) {
		sgx_perf_note("primitive type");
		if (c->ctx.draws && !sgx_mix_prim() && !sgx_flush(&c->ctx))
			sgx_set_clear_enable(&c->ctx, 0);
		c->ctx.prim_objtype = SGX_ISP_OBJ_TRI;
	}
	if (info->index_size) {
		ib = info->has_user_indices ? info->index.user :
		     sgx_pipe_resource_cpu_cached(&c->base,
						  info->index.resource);
		if (!ib)
			return -EINVAL;
	}

	/* The width the frame was configured for, not this function's own
	 * idea of it. sgx_hwtcl_record_dwords() sizes a record at three floats
	 * a set, which is what a sampled set carries; a set that is four wide
	 * needs one more, and ctx_hwtcl_record_floats() already widens the
	 * frame to suit. Building the staging record at the narrower figure
	 * left the last set off the end of every vertex - a frame with a
	 * three-float sampled set and a four-float one wants fifteen dwords
	 * and got fourteen - so the second set's coordinates were never
	 * written and the draw sampled with whatever the record happened to
	 * hold. */
	sgx_set_vs_inputs(&c->ctx, c->velems->n);
	stride_dw = sgx_hwtcl_record_dwords(c->vs_const_n);
	if (c->ctx.vtx_floats > stride_dw)
		stride_dw = c->ctx.vtx_floats;
	if (ib && info->index_size && info->mode == MESA_PRIM_TRIANGLES &&
	    !c->ctx.rast.flatshade && !SGX_ENVS("SGX_NO_HWTCL_INDEX") &&
	    ncorner && ncorner <= c->hwidx_max_n) {
		/* De-duplicated, not a min/max range: the caller's indices for
		 * one draw are scattered across a shared array, so the range
		 * they span is no smaller than the corner count even where the
		 * vertices repeat. Measured, a range test took 0 of 52000
		 * draws. An open-addressed table over the corners finds the
		 * repeats themselves, at about twenty cycles a corner against
		 * the record build it saves. */
		unsigned mask = 1u, q;

		while (mask < ncorner * 2u)
			mask <<= 1;
		mask -= 1u;
		if (hwtcl_idx_room(c, ncorner, mask + 1u))
			return -ENOMEM;
		memset(c->hwmap, 0xff, (mask + 1u) * sizeof *c->hwmap);
		for (t = 0; t < ncorner; t++) {
			unsigned v = sgx_hwtcl_index(ib, info->index_size,
						     d->start + t) +
				     (unsigned)d->index_bias;
			unsigned h = (v * 2654435761u) & mask;

			while (c->hwmap[h] != 0xffffffffu &&
			       c->hwsrc[c->hwmap[h]] != v)
				h = (h + 1u) & mask;
			if (c->hwmap[h] == 0xffffffffu) {
				c->hwmap[h] = nvert;
				c->hwsrc[nvert++] = v;
			}
			c->hwidx[t] = (uint16_t)c->hwmap[h];
		}
		(void)q;
		/* Only when it is actually fewer records. */
		if (nvert < ncorner && nvert <= 0xffffu) {
			idxmode = 1;
			nout = nvert;
		}
		if (SGX_ENVS("SGX_IDX_STATS")) {
			static unsigned n, took, corners, verts;

			n++; took += idxmode;
			corners += ncorner; verts += idxmode ? nvert : ncorner;
			if (!(n % 2000))
				fprintf(sgx_log(), "sgx: idx: %u draw(s), %u "
					"indexed, %u corners -> %u record(s)\n",
					n, took, corners, verts);
		}
	}
	/* A triangle list without indices repeats each shared vertex as
	 * equal attribute bytes, so equal corners are merged into one record
	 * and the part indexes them. */
	if (!ib && info->mode == MESA_PRIM_TRIANGLES && !c->ctx.rast.flatshade &&
	    c->vs && !((const struct sgx_pipe_vs *)c->vs)->reads_id && !no_hoist &&
	    !SGX_ENVS("SGX_NO_HWTCL_DEDUP") && ncorner >= 96 &&
	    ncorner <= c->hwidx_max_n && c->velems->n <= SGX_MAX_VERTEX_ELEMENTS) {
		struct sgx_hwtcl_elem el[SGX_MAX_VERTEX_ELEMENTS];
		unsigned bytes[SGX_MAX_VERTEX_ELEMENTS];
		unsigned mask = 1u, ok = 1;

		for (e = 0; e < c->velems->n && ok; e++) {
			ok = !hwtcl_resolve_elem(c, e, &el[e]);
			bytes[e] = el[e].ncomp * (el[e].half ? 2u :
						  el[e].u8n ? 1u : 4u);
			if (el[e].limit &&
			    el[e].off + (size_t)(d->start + ncorner - 1) *
			    el[e].stride + bytes[e] > el[e].limit)
				ok = 0;
		}
		while (mask < ncorner * 2u)
			mask <<= 1;
		mask -= 1u;
		if (ok && hwtcl_idx_room(c, ncorner, mask + 1u))
			return -ENOMEM;
		if (ok)
			memset(c->hwmap, 0xff, (mask + 1u) * sizeof *c->hwmap);
		for (t = 0; ok && t < ncorner; t++) {
			unsigned v = d->start + t, h = 2166136261u;

			for (e = 0; e < c->velems->n; e++) {
				const unsigned char *p = (const unsigned char *)
					el[e].base + el[e].off +
					(size_t)v * el[e].stride;
				unsigned b;

				for (b = 0; b < bytes[e]; b++)
					h = (h ^ p[b]) * 16777619u;
			}
			h &= mask;
			for (;; h = (h + 1u) & mask) {
				unsigned w = c->hwmap[h];

				if (w == 0xffffffffu) {
					c->hwmap[h] = nvert;
					c->hwsrc[nvert++] = v;
					break;
				}
				for (e = 0; e < c->velems->n; e++)
					if (memcmp(el[e].base + el[e].off +
						   (size_t)v * el[e].stride,
						   el[e].base + el[e].off +
						   (size_t)c->hwsrc[w] *
						   el[e].stride, bytes[e]))
						break;
				if (e == c->velems->n)
					break;
			}
			c->hwidx[t] = (uint16_t)c->hwmap[h];
		}
		if (ok && nvert < ncorner && nvert <= 0xffffu) {
			idxmode = 1;
			nout = nvert;
		}
		sgx_dbg("hwtcl: %u corner(s) are %u vertices\n", ncorner,
			ok ? nvert : ncorner);
	}
	{
		size_t want = (size_t)nout * stride_dw;

		if (want > c->hwrec_floats) {
			float *n = realloc(c->hwrec, want * sizeof *n);

			if (!n)
				return -ENOMEM;
			c->hwrec = n;
			c->hwrec_floats = want;
		}
		if (c->velems->n > c->hwel_n) {
			struct sgx_hwtcl_elem *q = realloc(c->hwel,
				c->velems->n * sizeof *q);

			if (!q)
				return -ENOMEM;
			c->hwel = q;
			c->hwel_n = c->velems->n;
		}
		if (!no_hoist)
			for (e = 0; e < c->velems->n; e++)
				if (hwtcl_resolve_elem(c, e, &c->hwel[e]))
					return -EINVAL;
		rec = c->hwrec;
		/* Still cleared: the loop below writes the attributes, the
		 * viewport and the uniforms, and whatever the record's width
		 * leaves between them has to read as zero. */
		memset(rec, 0, want * sizeof *rec);
	}

	for (t = 0; t < (idxmode ? nout : ntri); t++)
		for (k = 0; k < (idxmode ? 1u : 3u); k++) {
			unsigned i = idxmode ? t : t * 3 + k;
			unsigned src;
			float *o = rec + (size_t)i * stride_dw;

			if (idxmode) {
				/* One record per distinct vertex; the index
				 * array names them. */
				src = c->hwsrc[i];
			} else {
				unsigned at = sgx_hwtcl_corner(info->mode, t, k,
						c->ctx.rast.flatshade_first,
						c->ctx.rast.flatshade);

				src = d->start + at;
				if (info->index_size) {
					src = sgx_hwtcl_index(ib,
							info->index_size,
							d->start + at);
					src += (unsigned)d->index_bias;
				}
			}
			/* This draw's uniforms, one copy per vertex, where
			 * the uniform DMA would otherwise have put them.
			 * That is what lets consecutive draws with different
			 * values share a single draw record. */
			if (sgx_hwtcl_inrec_uniforms()) {
				unsigned u, un = c->vs_const_n;

				if (un > SGX_HWTCL_MAX_UNI)
					un = SGX_HWTCL_MAX_UNI;
				for (u = 0; u < un; u++)
					o[SGX_HWTCL_MAT_AO + u] =
						c->vs_const[u];
			}

			/* The viewport, in the dwords the attributes leave
			 * free, where the epilogue reads it from. */
			if (SGX_ENVS("SGX_DEBUG") && src == 0)
				fprintf(sgx_log(), "sgx: hwtcl viewport: scale "
					"%g %g %g translate %g %g %g\n",
					c->viewport.scale[0],
					c->viewport.scale[1],
					c->viewport.scale[2],
					c->viewport.translate[0],
					c->viewport.translate[1],
					c->viewport.translate[2]);
			/* A record too narrow to hold it belongs to the
			 * built-in transform, which reads the viewport out
			 * of its matrix instead. */
			if (stride_dw < SGX_HWTCL_VP_AO + 6)
				goto attribs;
			/* With the MTE applying the viewport the program has
			 * no epilogue to read this, and dwords 8..13 are a
			 * third attribute's - writing it there would be
			 * overwritten at best and corrupt the attribute at
			 * worst. */
			if (sgx_mte_viewport())
				goto attribs;
			o[SGX_HWTCL_VP_AO + 0] = c->viewport.scale[0];
			o[SGX_HWTCL_VP_AO + 1] = c->viewport.translate[0];
			o[SGX_HWTCL_VP_AO + 2] = c->viewport.scale[1];
			o[SGX_HWTCL_VP_AO + 3] = c->viewport.translate[1];
			o[SGX_HWTCL_VP_AO + 4] = c->viewport.scale[2];
			o[SGX_HWTCL_VP_AO + 5] = c->viewport.translate[2];
attribs:
			for (e = 0; e < c->velems->n; e++) {
				const struct sgx_hwtcl_elem *le = &c->hwel[e];
				struct sgx_hwtcl_elem per_corner;
				size_t at;

				/* The old shape, kept so one binary can be
				 * measured against itself. */
				if (no_hoist) {
					if (hwtcl_resolve_elem(c, e,
							       &per_corner))
						return -EINVAL;
					le = &per_corner;
				}
				at = le->off + (size_t)src * le->stride;
				/* The index comes from the caller's buffer, so
				 * it names any vertex it likes; without this
				 * the fetch reads outside the vertex buffer
				 * and the record it builds locks the part. */
				if (le->limit &&
				    at + le->ncomp * (le->half ? 2u :
						      le->u8n ? 1u : 4u) >
				    le->limit)
					return -EINVAL;
				/* Four floats at most, and the count is not a
				 * constant, so memcpy() here expanded to a
				 * byte-at-a-time copy - the single hottest
				 * instruction in a glmark2 frame. Copying as
				 * floats is what the part wants anyway, and
				 * an unaligned float load costs nothing on
				 * this architecture. */
				{
					const float *sv = (const float *)
						(le->base + at);
					const uint16_t *hv = (const uint16_t *)
						(le->base + at);
					const unsigned char *bv =
						(const unsigned char *)
						(le->base + at);
					float *dv = o + 4 * e;
					unsigned q;

					if (le->u8n) {
						/* The record is floats
						 * whatever the caller sent, so
						 * the byte colour is widened
						 * here rather than described
						 * to the fetch. */
						for (q = 0; q < le->ncomp; q++)
							dv[q] = bv[q] *
								(1.0f / 255.0f);
						if (le->bgra) {
							float t = dv[0];

							dv[0] = dv[2];
							dv[2] = t;
						}
					} else {
						for (q = 0; q < le->ncomp; q++)
							dv[q] = le->half ?
							  sgx_half_to_float(hv[q])
							  : sv[q];
					}
				}
				/* A three-component position still needs its
				 * w, and the program reads all four. */
				if (le->ncomp < 4)
					o[4 * e + 3] = 1.0f;
			}
		}

	if (SGX_ENVS("SGX_DUMP_HWREC")) {
		unsigned q;

		fprintf(sgx_log(), "sgx: hwrec stride %u:", stride_dw);
		for (q = 0; q < stride_dw && q < 20; q++)
			fprintf(sgx_log(), " %g", rec[q]);
		fprintf(sgx_log(), "\n");
	}
	memset(&sv, 0, sizeof sv);
	sv.data = rec;
	sv.stride = stride_dw * sizeof *rec;
	sv.size = (uint64_t)nout * sv.stride;
	/* The record is already in hardware layout, so every dword of it is
	 * one element and the whole width has to be described - the
	 * attributes, the viewport and, when they ride here, the uniforms.
	 * Describing only the first fourteen left everything above them at
	 * the defaults: the staging record was right and what reached the
	 * vertex buffer was not. */
	memset(se, 0, sizeof se);
	nel = (stride_dw + 3u) / 4u;
	if (nel > SGX_MAX_VERTEX_ELEMENTS)
		return -ENOSPC;
	for (e = 0; e < nel; e++) {
		unsigned left = stride_dw - e * 4u;

		se[e].src_offset = e * 4 * sizeof(float);
		se[e].ncomp = left > 4u ? 4u : left;
		se[e].stride = sv.stride;
		se[e].slot = e * 4;
	}
	/* SGX_HWTCL_FIXED swaps the caller's compiled program for the built-in
	 * transform, whose uniforms are a row-major matrix that has to end in
	 * window coordinates. The caller's constants are the columns of its
	 * own matrix, so this transposes them and folds the viewport in - the
	 * same arrangement sgxtri renders with. */
	if (SGX_ENVS("SGX_HWTCL_FIXED") && c->vs_const_n >= 16) {
		float r[16];
		unsigned i, j;

		for (j = 0; j < 4; j++)
			r[12 + j] = c->vs_const[4 * j + 3];
		for (i = 0; i < 3; i++)
			for (j = 0; j < 4; j++)
				r[4 * i + j] =
					c->viewport.scale[i] *
					c->vs_const[4 * j + i] +
					c->viewport.translate[i] *
					c->vs_const[4 * j + 3];
		sgx_set_vs_fixed(&c->ctx, 1);
		sgx_set_vs_constants(&c->ctx, r, 16);
	}
	/* A draw whose uniforms differ from the open record's opens its own:
	 * a record names the copy of the program those values were compiled
	 * into. */


	/* The record is in hardware layout and holds independent triangle
	 * corners whatever the caller's mode was, so it can be handed over a
	 * piece at a time: each piece is a slice of the same staging buffer
	 * and every piece is whole triangles.
	 *
	 * A frame holds a bounded number of triangles and a bounded number of
	 * vertices, and a draw past either used to be refused as a whole -
	 * the retry offered the same call again and it was refused again, so
	 * the geometry was simply lost. glmark2's refract scene draws 69666
	 * triangles in one call against a heap sized for 25600 and rendered
	 * nothing for it.
	 *
	 * Only sgx_draw() is repeated, not the record: building it again
	 * would re-run the viewport and uniform setup around it, which is not
	 * idempotent. */
	if (idxmode) {
		/* One block, indices and all: the chunking below splits by
		 * record, and an indexed chunk would still name vertices
		 * outside itself. The whole draw was checked to fit before
		 * this mode was taken. */
		ret = sgx_set_vertex_buffers(&c->ctx, &sv, 1);
		if (!ret)
			ret = sgx_set_vertex_elements(&c->ctx, se, nel);
		if (!ret) {
			c->ctx.draw_idx = c->hwidx;
			c->ctx.draw_nidx = ncorner;
			ret = sgx_draw(&c->ctx, nout);
			if (ret == -ENOSPC && c->ctx.draws) {
				sgx_perf_note("hwtcl frame vertex budget");
				if (!sgx_flush(&c->ctx)) {
					sgx_set_clear_enable(&c->ctx, 0);
					c->ctx.draw_idx = c->hwidx;
					c->ctx.draw_nidx = ncorner;
					ret = sgx_draw(&c->ctx, nout);
				}
			}
			c->ctx.draw_idx = NULL;
			c->ctx.draw_nidx = 0;
		}
		return ret;
	}
	{
		unsigned done = 0;

		ret = 0;
		while (done < nout) {
			unsigned room = sgx_draw_room(&c->ctx);
			unsigned len = nout - done;

			if (room < 3u || (room < len && !room)) {
				/* Nothing fits: the frame goes out and this
				 * draw opens the one that follows. An empty
				 * frame that still has no room cannot be made
				 * to fit and the draw is refused. */
				if (!c->ctx.draws) {
					ret = -ENOSPC;
					break;
				}
				sgx_perf_note("hwtcl frame vertex budget");
				if (sgx_flush(&c->ctx)) {
					ret = -ENOSPC;
					break;
				}
				sgx_set_clear_enable(&c->ctx, 0);
				continue;
			}
			if (len > room)
				len = room;
			len -= len % 3u;

			sv.data = rec + (size_t)done * stride_dw;
			sv.size = (uint64_t)len * sv.stride;
			ret = sgx_set_vertex_buffers(&c->ctx, &sv, 1);
			if (!ret)
				ret = sgx_set_vertex_elements(&c->ctx, se, nel);
			if (!ret)
				ret = sgx_draw(&c->ctx, len);
			if (ret == -ENOSPC && c->ctx.draws) {
				sgx_perf_note("hwtcl frame vertex budget");
				if (sgx_flush(&c->ctx))
					break;
				sgx_set_clear_enable(&c->ctx, 0);
				continue;
			}
			if (ret)
				break;
			done += len;
			if (done < nout)
				sgx_dbg("hwtcl: %u of %u corner(s) placed, the "
					"rest opens another frame\n", done,
					nout);
		}
	}
	if (sgx_debug()) {
		unsigned q;

		for (q = 0; q < 3 && q < nout; q++) {
			const float *r = rec + (size_t)q * SGX_VTX_FLOATS_HWTCL;

			fprintf(sgx_log(), "sgx: rec %u:", q);
			for (e = 0; e < stride_dw; e++)
				fprintf(sgx_log(), " %g", r[e]);
			fprintf(sgx_log(), "\n");
		}
	}
	if (sgx_hud_trace() && nout && nout <= 6u) {
		unsigned q;

		fprintf(sgx_log(), "sgx: hud: hwtcl draw %u vtx ret %d records %u "
			"vtx_floats %u | v0", nout, ret, c->ctx.nrange,
			c->ctx.vtx_floats);
		for (q = 0; q < stride_dw; q++)
			fprintf(sgx_log(), " %g", rec[q]);
		fputc('\n', stderr);
	}
	sgx_dbg("hwtcl: the part ran the vertex program, %u element(s), %d\n",
		c->velems->n, ret);
	return ret;
}

/* pipe_context::draw_vbo. Gallium batches several draws into one call, and
 * each is a separate primitive range, so each is a separate draw here. */
/* Hand the draw module the texels of every view the vertex stage samples.
 *
 * Only level zero: a vertex texture2D has no derivatives to take a level
 * from, so that is the one it reads, and mapping the level rather than the
 * object gives a linear copy of a twiddled one for free. Returns the number
 * mapped, which the caller unmaps again once the draw is through the module.
 */
static unsigned sgx_pipe_map_vtx_textures(struct sgx_pipe_context *c)
{
	unsigned i, n = 0;

	for (i = 0; i < c->nvtx_views; i++) {
		struct pipe_sampler_view *v = c->vtx_views[i];
		struct sgx_pipe_resource *r;
		uint32_t row[PIPE_MAX_TEXTURE_LEVELS] = { 0 };
		uint32_t img[PIPE_MAX_TEXTURE_LEVELS] = { 0 };
		uint32_t off[PIPE_MAX_TEXTURE_LEVELS] = { 0 };
		uint32_t stride = 0;
		void *p = NULL;

		if (!v || !v->texture)
			continue;
		r = (struct sgx_pipe_resource *)v->texture;
		/* Read-only: the draw module samples this on the CPU and
		 * writes nothing, so the staging copy is kept between draws
		 * rather than untwiddled and twiddled back on each one. */
		if (sgx_resource_map_level_ro(&r->r, c->ctx.ws, 0, &p,
					      &stride) != SGX_RESOURCE_OK || !p)
			continue;
		row[0] = stride;
		img[0] = stride * r->r.level[0].height;
		sgx_dbg("vtx tex %u: %ux%u stride %u twiddled %u fmt %d\n", i,
			r->r.level[0].width, r->r.level[0].height, stride,
			r->r.twiddled, (int)r->r.format);
		draw_set_mapped_texture(c->draw, MESA_SHADER_VERTEX, i,
						r->r.level[0].width,
						r->r.level[0].height, 1, 0, 0, 1, 0,
						p, row, img, off);
		n = i + 1u;
	}
	return n;
}

/* And put them back: a twiddled level's mapping is a staging copy. */
static void sgx_pipe_unmap_vtx_textures(struct sgx_pipe_context *c,
						unsigned n)
{
	unsigned i;

	for (i = 0; i < n; i++)
		if (c->vtx_views[i] && c->vtx_views[i]->texture)
			sgx_resource_unmap_level(
				&((struct sgx_pipe_resource *)
				  c->vtx_views[i]->texture)->r);
}

static void sgx_pipe_draw_vbo_inner(struct pipe_context *pc,
			      const struct pipe_draw_info *info,
			      unsigned drawid_offset,
			      const struct pipe_draw_indirect_info *indirect,
			      const struct pipe_draw_start_count_bias *draws,
			      unsigned num_draws);

/* Rebuild the descriptor of any unit whose resource has moved since it was
 * bound.
 *
 * A texture keeps one address for its life, except when it is also a render
 * target: taking the depth or target slot moves it there and giving the slot
 * up moves it back. glmark2's shadow scene binds its shadow map to a unit
 * while that map is still the depth attachment, so the descriptor named the
 * depth slot - and by the pass that samples it the slot held the window's own
 * depth buffer, a different surface entirely. The compare then answered the
 * same thing for every pixel and the scene came out black.
 *
 * The view itself is unchanged, so re-applying it is a rebuild at the address
 * the resource has now; nothing here flushes, because the unit's object is
 * the same one. */
static void sgx_pipe_resettle_views(struct sgx_pipe_context *c)
{
	unsigned i;

	for (i = 0; i < c->ncur_views && i < SGX_MAX_TEX_UNITS; i++) {
		struct pipe_sampler_view *pv = c->cur_views[i];
		struct sgx_pipe_resource *r;

		if (!pv || !pv->texture)
			continue;
		r = (struct sgx_pipe_resource *)pv->texture;
		if (!r->r.bo.gpu_va || r->r.bo.gpu_va == c->view_base[i])
			continue;
		sgx_dbg("view %u: resource moved 0x%llx -> 0x%llx, rebuilt\n",
			i, (unsigned long long)c->view_base[i],
			(unsigned long long)r->r.bo.gpu_va);
		sgx_pipe_set_sampler_views(&c->base, MESA_SHADER_FRAGMENT, i, 1,
					   0, &c->cur_views[i]);
	}
}

/* GL_MESA_tile_raster_order. The part walks the tiles in increasing x and y
 * and a tile reaches memory when it is done, so a draw sampling its own target
 * reads what it has not yet written as long as the source lies right of and
 * below the destination - a scroll up. Any other order samples a copy of the
 * target taken first. Returns the units swapped; had/tmp hold what to undo. */
static unsigned sgx_pipe_order_bounce(struct sgx_pipe_context *c,
				      struct pipe_sampler_view **had,
				      struct pipe_sampler_view **tmp)
{
	const struct sgx_pipe_rast *r = c->cur_rast;
	struct pipe_resource *rt = c->fb.nr_cbufs ? c->fb.cbufs[0].texture :
			       NULL, *copy = NULL;
	unsigned i, mask = 0;

	if (!r || !rt || !r->pipe.tile_raster_order_fixed ||
	    (r->pipe.tile_raster_order_increasing_x &&
	     r->pipe.tile_raster_order_increasing_y))
		return 0;
	for (i = 0; i < c->ncur_views && i < SGX_MAX_TEX_UNITS && i < 32; i++) {
		struct pipe_sampler_view *pv = c->cur_views[i];

		if (!pv || pv->texture != rt)
			continue;
		if (!copy) {
			struct pipe_resource t = { 0 };
			unsigned lv = c->fb.cbufs[0].level;
			struct pipe_box b;

			t.target = rt->target;
			t.format = rt->format;
			t.width0 = rt->width0;
			t.height0 = rt->height0;
			t.depth0 = 1;
			t.array_size = 1;
			t.last_level = rt->last_level;
			t.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET;
			copy = c->base.screen->resource_create(c->base.screen,
							       &t);
			if (!copy)
				break;
			u_box_2d(0, 0, u_minify(rt->width0, lv),
				 u_minify(rt->height0, lv), &b);
			sgx_perf_note("tile order bounce");
			sgx_pipe_resource_copy_region(&c->base, copy, lv, 0, 0,
						      0, rt, lv, &b);
		}
		tmp[i] = sgx_pipe_create_sampler_view(&c->base, copy, pv);
		if (!tmp[i])
			continue;
		had[i] = pv;
		sgx_pipe_set_sampler_views(&c->base, MESA_SHADER_FRAGMENT, i, 1,
					   0, &tmp[i]);
		mask |= 1u << i;
	}
	pipe_resource_reference(&copy, NULL);
	return mask;
}

/* Timed as a whole - the transform the draw module runs for a program the part
 * cannot take is inside here, and the report has no other way to see it. */
/* Whether a view swizzle selects a build of the program rather than
 * rebuilding it in place (SGX_NO_SWZ_BUILD, or SGX_NO_CSPEC, restore that) */
static int sgx_swz_by_build(void)
{
	static int on = -1;

	if (on < 0)
		on = !getenv("SGX_NO_SWZ_BUILD") && !getenv("SGX_NO_CSPEC");
	return on;
}

/* Rebuild the bound program in place for the views' swizzles.
 *
 * Rebuilding replaces the code the frame's records were built from, so
 * the frame ends first - the records already in it name the old
 * program, and leaving them to run against the new one stalled the
 * render on every frame of the ideas scene. */
static int sgx_fs_swz_rebuild(struct sgx_pipe_context *c)
{
	if (!sgx_shader_swz_differs((struct sgx_shader *)c->cur_fs,
				    c->swz, c->nswz))
		return 0;
	if (c->ctx.draws) {
		unsigned nd = c->ctx.draws;

		sgx_perf_note("texture swizzle rebuild");
		sgx_flush(&c->ctx);
		sgx_set_clear_enable(&c->ctx, 0);
		sgx_dbg("draw_vbo: sent %u draw(s) before rebuilding "
			"for the texture swizzles\n", nd);
	}
	if (sgx_shader_retarget_swz((struct sgx_shader *)c->cur_fs,
				    c->swz, c->nswz)) {
		sgx_dbg("draw_vbo: no program for the bound texture "
			"swizzles\n");
		return -1;
	}
	/* The context holds what the old form declared - register
	 * counts and the secondary layout among it - so the rebuilt
	 * program has to be installed again. */
	sgx_bind_fs(&c->ctx, (const struct sgx_shader *)c->cur_fs);
	return 0;
}

static void sgx_pipe_draw_vbo(struct pipe_context *pc,
			      const struct pipe_draw_info *info,
			      unsigned drawid_offset,
			      const struct pipe_draw_indirect_info *indirect,
			      const struct pipe_draw_start_count_bias *draws,
			      unsigned num_draws)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	struct pipe_sampler_view *had[SGX_MAX_TEX_UNITS], *tmp[SGX_MAX_TEX_UNITS];
	uint64_t t = sgx_perf_mark();
	unsigned bounced = sgx_pipe_order_bounce(c, had, tmp), i;

	sgx_pipe_fb_written(c);
	sgx_pipe_draw_vbo_inner(pc, info, drawid_offset, indirect, draws,
				num_draws);
	for (i = 0; bounced >> i; i++)
		if (bounced & (1u << i)) {
			sgx_pipe_set_sampler_views(pc, MESA_SHADER_FRAGMENT, i,
						   1, 0, &had[i]);
			sgx_pipe_sampler_view_destroy(pc, tmp[i]);
		}
	sgx_perf_add(5, t);
}

static void sgx_pipe_draw_vbo_inner(struct pipe_context *pc,
			      const struct pipe_draw_info *info,
			      unsigned drawid_offset,
			      const struct pipe_draw_indirect_info *indirect,
			      const struct pipe_draw_start_count_bias *draws,
			      unsigned num_draws)
{
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	unsigned i;

	sgx_dbg("draw_vbo: %u draw(s), mode %u, %u vertex buffer(s)\n",
		num_draws, info ? info->mode : 0, c->nvb);
	sgx_pipe_resettle_views(c);
	/* A sample mask that selects no sample writes no fragment. The part
	 * has no per-sample write mask to program, so it is honoured here -
	 * see sgx_pipe_set_sample_mask() for what the three cases are and why
	 * a partial mask lands here too. */
	if (sgx_sample_mask_blocks(c)) {
		sgx_dbg("draw_vbo: the sample mask 0x%x selects no sample of "
			"%u, so nothing is drawn\n", c->sample_mask,
			c->fb_samples ? c->fb_samples : 1u);
		return;
	}
	/* glCullFace(GL_FRONT_AND_BACK) rasterises no polygon - points and
	 * lines still draw. The part's cull field is three-valued and the
	 * translation reports both as the back, so this is the one place the
	 * request can be honoured at all. */
	if (info && c->cur_rast &&
	    ((const struct sgx_pipe_rast *)c->cur_rast)->pipe.cull_face ==
	    PIPE_FACE_FRONT_AND_BACK &&
	    u_reduced_prim(info->mode) == MESA_PRIM_TRIANGLES) {
		sgx_dbg("draw_vbo: both faces culled, nothing to rasterise\n");
		return;
	}
	/* A frame that fell back to the draw module gets the part's transform
	 * back here, where the frame is empty and changing the record's width
	 * throws no geometry away. */
	if (c->hwtcl_rearm && !c->hwtcl && !c->ctx.draws) {
		c->hwtcl_rearm = 0;
		c->hwtcl = 1;
		sgx_pipe_settle_hwtcl(c);
		/* And bind for it: the shader in hand was bound while the
		 * flag was down, so it is the pass-through. */
		sgx_pipe_apply_vs(c);
		sgx_dbg("draw_vbo: a new frame, so the part's transform is "
			"back on\n");
	}
	/* The box and its enable change without a program bind, which is
	 * where the transform is otherwise settled; only the draw module
	 * applies a scissor */
	if (c->hwtcl_scissor != sgx_scissor_clips(&c->ctx)) {
		sgx_pipe_settle_hwtcl(c);
		sgx_pipe_apply_vs(c);
		sgx_dbg("draw_vbo: the scissor changed, transform settled "
			"again\n");
	}
	sgx_pipe_settle_borders(c);
	/* A shadow sampler's comparison is lowered into the program ahead of
	 * everything else, from the NIR the program keeps, so a change of
	 * the bound comparison rebuilds it from there first - the keys
	 * below are then checked against the fresh build. */
	if (c->cur_fs && ((struct sgx_shader *)c->cur_fs)->src_nir &&
	    sgx_shader_cmp_differs((struct sgx_shader *)c->cur_fs,
				   c->cmp, c->ncmp)) {
		if (c->ctx.draws) {
			unsigned nd = c->ctx.draws;

			sgx_perf_note("shadow compare rebuild");
			sgx_flush(&c->ctx);
			sgx_set_clear_enable(&c->ctx, 0);
			sgx_dbg("draw_vbo: sent %u draw(s) before rebuilding "
				"for the shadow comparison\n", nd);
		}
		if (sgx_pipe_fs_rebuild_cmp(c, (struct sgx_shader *)c->cur_fs)) {
			sgx_dbg("draw_vbo: no program for the bound shadow "
				"comparison\n");
			return;
		}
		sgx_bind_fs(&c->ctx, (const struct sgx_shader *)c->cur_fs);
	}
	/* The unit's REPEAT wraps at the padded power of two, so a repeating
	 * sample of a texture that is not one has to wrap in the program.
	 * Which units those are is a property of what is bound, so it is baked
	 * into the program and rebuilt when it changes, the same way the sRGB
	 * mask is. Usually nothing is bound that needs it, and then this costs
	 * the walk over three units and a comparison. */
	if (c->cur_fs) {
		unsigned npot = sgx_npot_wrap_mask(c);

		if (((struct sgx_shader *)c->cur_fs)->npot_key != npot) {
			sgx_fs_before_rebuild(c, "npot wrap rebuild");
			if (sgx_shader_retarget_npot(
				    (struct sgx_shader *)c->cur_fs, npot)) {
				sgx_dbg("draw_vbo: no program for the wrap of "
					"units %x\n", npot);
				return;
			}
			sgx_bind_fs(&c->ctx, (const struct sgx_shader *)
				    c->cur_fs);
		}
	}
	/* The units that wrap to a border colour are settled with the build
	 * the draw runs, below. */
	/* An sRGB view has to be converted to linear as it is sampled. The
	 * texture unit does that itself under DOUTT0 GAMMA; with the program
	 * decoding instead (SGX_SRGB_SHADER) the program depends on which
	 * units carry one. Usually none, and then this costs a comparison. */
	if (c->cur_fs &&
	    ((struct sgx_shader *)c->cur_fs)->srgb_key != c->srgb_mask) {
		sgx_fs_before_rebuild(c, "sRGB rebuild");
		if (sgx_shader_retarget_srgb((struct sgx_shader *)c->cur_fs,
					     c->srgb_mask)) {
			sgx_dbg("draw_vbo: no program for sRGB units %x\n",
				c->srgb_mask);
			return;
		}
		sgx_bind_fs(&c->ctx, (const struct sgx_shader *)c->cur_fs);
	}
	/* A depth view is sampled as the four bytes the ISP stored and the
	 * depth put back together in the program, so which units carry one is
	 * baked in the same way. */
	if (c->cur_fs &&
	    ((struct sgx_shader *)c->cur_fs)->depth_key != c->depth_mask) {
		sgx_fs_before_rebuild(c, "depth view rebuild");
		if (sgx_shader_retarget_depth((struct sgx_shader *)c->cur_fs,
					      c->depth_mask)) {
			sgx_dbg("draw_vbo: no program for depth units %x\n",
				c->depth_mask);
			return;
		}
		sgx_bind_fs(&c->ctx, (const struct sgx_shader *)c->cur_fs);
	}
	/* And the same for what the views make of the channels they fetched.
	 * An alpha-only view reads (0,0,0,a), which this part cannot do in the
	 * texture unit, so the program carries it. A build per swizzle is
	 * made with the constant-specialised ones below. */
	if (c->cur_fs && !sgx_swz_by_build() &&
	    sgx_fs_swz_rebuild(c))
		return;
	/* And for the winding a program reading gl_FrontFacing was built
	 * for: glFrontFace changes it, and the answer is compiled in. */
	if (c->cur_fs && c->cur_rast &&
	    ((struct sgx_shader *)c->cur_fs)->face_in >= 0) {
		struct sgx_shader *fs = c->cur_fs;
		unsigned want = sgx_face_swap_of(
			&((const struct sgx_pipe_rast *)c->cur_rast)->hw);

		if (fs->face_key != want) {
			if (c->ctx.draws) {
				unsigned nd = c->ctx.draws;

				sgx_perf_note("front face rebuild");
				sgx_flush(&c->ctx);
				sgx_set_clear_enable(&c->ctx, 0);
				sgx_dbg("draw_vbo: sent %u draw(s) before "
					"rebuilding for the front face\n", nd);
			}
			/* Only when there is no program left to draw with:
			 * a failed compile clears the object in place. A
			 * rebuild that merely came out over budget keeps a
			 * valid program and returns 0, because dropping the
			 * one draw that triggered it - and no other - loses
			 * a quad rather than enforcing anything. */
			if (sgx_shader_retarget_face(fs, want)) {
				fprintf(sgx_log(), "sgx: the front face "
					"rebuild left no program; this draw "
					"cannot be made\n");
				return;
			}
			sgx_bind_fs(&c->ctx, fs);
		}
	}
	/* And for whether vertex colours are clamped, which a program
	 * multiplying its texel by one in 8 bits depends on: by the draw
	 * module under the rasterizer's flag, or by the program itself. */
	if (c->cur_fs && ((struct sgx_shader *)c->cur_fs)->modulate) {
		struct sgx_shader *fs = c->cur_fs;
		const struct sgx_pipe_vs *v = c->vs;
		const struct sgx_pipe_rast *r = c->cur_rast;
		unsigned want = !fs->modulate_colour ||
				(r && r->pipe.clamp_vertex_color) ||
				(v && v->colour_sat) ? 1u : 0u;
		unsigned q, k;

		/* A constant is checked as it stands. */
		for (q = 0; q < 32 && want; q++) {
			unsigned at = q * 4u;

			if (!(fs->modulate_consts & (1u << q)))
				continue;
			want = at + 4u <= c->ctx.fs_const_dwords;
			for (k = 0; want && k < 4; k++) {
				float f;

				memcpy(&f, &c->ctx.fs_const[at + k], sizeof f);
				want = f >= 0.0f && f <= 1.0f;
			}
		}

		if (SGX_ENVS("SGX_DEBUG") && fs->clamp_key != want)
			fprintf(sgx_log(), "sgx: modulate: colour %d clamped "
				"%d/%d, consts 0x%x -> %u\n",
				fs->modulate_colour,
				r ? (int)r->pipe.clamp_vertex_color : -1,
				v ? v->colour_sat : -1, fs->modulate_consts,
				want);
		if (fs->clamp_key != want) {
			if (c->ctx.draws) {
				sgx_perf_note("colour clamp rebuild");
				sgx_flush(&c->ctx);
				sgx_set_clear_enable(&c->ctx, 0);
			}
			if (sgx_shader_retarget_clamp(fs, want)) {
				fprintf(sgx_log(), "sgx: the colour clamp "
					"rebuild left no program; this draw "
					"cannot be made\n");
				return;
			}
			sgx_bind_fs(&c->ctx, fs);
		}
	}
	/* And for what the views' fetches return: a float texel is unpacked
	 * differently and a texel in planes takes a state block a plane, so
	 * the sampler layout changes with it - the frame ends first for the
	 * same reason as above. */
	if (c->cur_fs &&
	    sgx_shader_cls_differs((struct sgx_shader *)c->cur_fs,
				   c->cls, c->ncls)) {
		if (c->ctx.draws) {
			unsigned nd = c->ctx.draws;

			sgx_perf_note("texel class rebuild");
			sgx_flush(&c->ctx);
			sgx_set_clear_enable(&c->ctx, 0);
			sgx_dbg("draw_vbo: sent %u draw(s) before rebuilding "
				"for the texel formats\n", nd);
		}
		if (sgx_shader_retarget_cls((struct sgx_shader *)c->cur_fs,
					    c->cls, c->ncls)) {
			sgx_dbg("draw_vbo: no program for the bound texel "
				"formats\n");
			return;
		}
		sgx_bind_fs(&c->ctx, (const struct sgx_shader *)c->cur_fs);
	}
	/* And for the sizes of the views a size query reads: a rectangle's
	 * coordinates are scaled by them (texrect is off). */
	if (c->cur_fs && ((struct sgx_shader *)c->cur_fs)->txq_mask) {
		struct sgx_shader *fs = (struct sgx_shader *)c->cur_fs;
		float sz[SGX_MAX_TEX_UNITS * SGX_TXQ_DW];
		unsigned nsz = sgx_txq_key(c, sz);

		if (sgx_shader_txq_differs(fs, sz, nsz)) {
			if (c->ctx.draws) {
				sgx_perf_note("texture size rebuild");
				sgx_flush(&c->ctx);
				sgx_set_clear_enable(&c->ctx, 0);
			}
			if (sgx_shader_retarget_txq(fs, sz, nsz)) {
				sgx_dbg("draw_vbo: no program for the queried "
					"texture sizes\n");
				return;
			}
			sgx_bind_fs(&c->ctx, fs);
		}
	}
	/* A discard the bound constants cannot reach costs the draw hidden
	 * surface removal for nothing: run the build without it, opaque. And a
	 * colour that is white at every vertex costs its iteration for
	 * nothing: run the build that reads it as 1.0. */
	if (c->cur_fs) {
		struct sgx_shader *fs = (struct sgx_shader *)c->cur_fs;
		struct sgx_shader *want = fs, *cs = NULL;
		struct sgx_border_unit bu[SGX_MAX_TEX_UNITS];
		unsigned nb = sgx_border_key(c, bu);

		/* A rebuild in place clears the attribs, the shade model too */
		sgx_pipe_settle_flatshade(c);

		if (!SGX_ENVS("SGX_NO_CSPEC"))
			cs = sgx_fs_cspec(c, fs, bu, nb, info, draws,
					  num_draws);
		/* No build for the swizzles: the program is rebuilt for them */
		if (!cs && sgx_swz_by_build() &&
		    sgx_shader_swz_differs(fs, c->swz, c->nswz)) {
			if (sgx_fs_swz_rebuild(c))
				return;
			cs = sgx_fs_cspec(c, fs, bu, nb, info, draws,
					  num_draws);
		}
		if (cs) {
			want = cs;
		} else if (sgx_shader_border_differs(fs, bu, nb)) {
			/* The program itself runs: rebuilt for the units
			 * that wrap to a border colour. Usually none. */
			sgx_fs_before_rebuild(c, "border wrap rebuild");
			if (sgx_shader_retarget_border(fs, bu, nb)) {
				sgx_dbg("draw_vbo: no program for the border "
					"wrap\n");
				return;
			}
			sgx_pipe_settle_flatshade(c);
			sgx_bind_fs(&c->ctx, fs);
		}
		if (want->uses_kill && !SGX_ENVS("SGX_NO_KILLSPEC") &&
		    want->src_insns &&
		    !sgx_kill_possible(want->src_insns, want->src_n,
				       c->ctx.fs_const, c->ctx.fs_const_dwords)) {
			struct sgx_shader *v = sgx_fs_nokill(c, want);

			if (v)
				want = v;
		}
		if (!SGX_ENVS("SGX_NO_WHITE") && sgx_fs_colour_input(want) >= 0 &&
		    sgx_draw_colour_white(c, info, draws, num_draws)) {
			struct sgx_shader *v = sgx_fs_white(c, want);

			if (v)
				want = v;
		}
		/* Each build has its own sets, so its own flat ones */
		sgx_fs_settle_flat(c, want);
		if (c->ctx.fs != want)
			sgx_bind_fs(&c->ctx, want);
	}
	/* The vertex data has to be where the draw module can read it, which
	 * is the CPU when it is the one running the vertex shader. */
	for (i = 0; i < c->nvb; i++) {
		const struct pipe_vertex_buffer *vb = &c->vb[i];
		const void *p = NULL;

		if (vb->is_user_buffer)
			p = vb->buffer.user;
		else if (vb->buffer.resource)
			p = sgx_pipe_resource_cpu(pc, vb->buffer.resource);
		/* The size the draw module clamps its reads to. A resource
		 * knows its own extent, and saying it is unbounded let an
		 * index past the end of the buffer read off it. */
		draw_set_mapped_vertex_buffer(c->draw, i, p,
			!p ? 0 :
			(!vb->is_user_buffer && vb->buffer.resource) ?
			(size_t)vb->buffer.resource->width0 : ~(size_t)0);
	}
	if (info->index_size) {
		const void *p = info->has_user_indices ? info->index.user :
			sgx_pipe_resource_cpu(pc, info->index.resource);

		/* Likewise the index buffer: this is the only bound the
		 * draw module applies to an index read, and a count past
		 * the end of the buffer walked off it. A user pointer
		 * carries no size, so only a resource can be bounded. */
		/* A resource that would not map leaves this null, and the
		 * module then fetches every index through it. There is no
		 * meaningful draw to make without the indices. */
		if (!p) {
			sgx_dbg("draw: the index buffer would not map; the "
				"draw is dropped\n");
			return;
		}
		draw_set_indexes(c->draw, p, info->index_size,
				 (!info->has_user_indices &&
				  info->index.resource) ?
				 info->index.resource->width0 : ~0u);
	}

	/* A frame holds one fragment program, one texture and one blend, and a
	 * draw needing a different one of them cannot join it. Ending the
	 * frame here would be the answer if a frame could be made to preserve
	 * what the last one left, and it cannot yet - see the note on
	 * sgx_set_clear_enable(). Until then the draws merge and the last
	 * state wins, which is reported rather than hidden. */
	/* The fragment uniforms are in that list too. They live in one heap
	 * block the secondary PDS reads, so a draw that changes them and joins
	 * the record before it makes both draws render with the last values -
	 * two quads at different depths came out the same colour, which reads
	 * exactly like the depth test having done nothing. */
	if (c->ctx.draws &&
	    (c->cur_fs != c->frame_fs || c->cur_blend != c->frame_blend ||
	     c->cur_tex != c->frame_tex ||
	     /* Every unit, not the last one bound: ioquake3 changes the
	      * diffuse texture under an unchanged lightmap, and those draws
	      * joined the record before them with its texture */
	     memcmp(c->cur_views, c->frame_views, sizeof c->frame_views) ||
	     memcmp(c->cur_samplers, c->frame_samplers,
		    sizeof c->frame_samplers) ||
	     c->fs_const_serial != c->frame_fs_const_serial ||
	     c->cur_dsa != c->frame_dsa || c->cur_rast != c->frame_rast ||
	     memcmp(&c->stencil_ref, &c->frame_sref, sizeof c->frame_sref) ||
	     c->blend_const_serial != c->frame_blend_const_serial ||
	     /* The shape too, now that a record carries its own: draws of
	      * different shapes share their state but not their block. */
	     (c->ctx.nrange &&
	      c->ctx.range[c->ctx.nrange - 1].objtype != c->ctx.prim_objtype))) {
		sgx_dbg("draw: the state changed, so this draw gets its own "
			"record\n");
		sgx_next_draw_record(&c->ctx);
	}
	c->frame_fs = c->cur_fs;
	c->frame_fs_const_serial = c->fs_const_serial;
	c->frame_blend_const_serial = c->blend_const_serial;
	c->frame_blend = c->cur_blend;
	c->frame_tex = c->cur_tex;
	memcpy(c->frame_views, c->cur_views, sizeof c->frame_views);
	memcpy(c->frame_samplers, c->cur_samplers, sizeof c->frame_samplers);
	c->frame_dsa = c->cur_dsa;
	c->frame_rast = c->cur_rast;
	c->frame_sref = c->stencil_ref;

	/* An indirect draw takes its count from a buffer the hardware would
	 * have to read. Dropping it is better than drawing something else. */
	if (indirect) {
		sgx_dbg("draw_vbo: an indirect draw has no path here\n");
		return;
	}
	sgx_dbg("draw_vbo: mode %u, %u range(s), %u instance(s), %u buffer(s)\n",
		info->mode, num_draws, info->instance_count, c->nvb);
	if (SGX_ENVS("SGX_DEBUG")) {
		const uint32_t *h = c->ctx.bo[SGX_CTX_BO_HEAP].map;

		if (h)
			sgx_dbg("draw_vbo: fs uni serial %u: %08x %08x %08x %08x\n",
				c->fs_const_serial,
				h[SGX_FS_CONST_OFF / 4 + 0],
				h[SGX_FS_CONST_OFF / 4 + 1],
				h[SGX_FS_CONST_OFF / 4 + 2],
				h[SGX_FS_CONST_OFF / 4 + 3]);
	}

	/* SGX_SPLIT_EVERY starts a new draw record every N draws, with nothing
	 * else changing between them, so that the record count is the only
	 * variable. It is the reproducer for the multi-record failure recorded
	 * in driver/mesa/README.md, on either transform path. */
	/* The counter restarts with each frame, so the split lands on the same
	 * draw every time and the position is a variable rather than something
	 * that walks. */
	if (c->split_every && ++c->draws_seen == c->split_every)
		sgx_next_draw_record(&c->ctx);

	/* The part runs the vertex program when it can. What it cannot do -
	 * a shader whose uniforms outgrow the primary attribute bank, a
	 * primitive the draw record cannot express - goes back through the
	 * draw module, and says so rather than silently costing frames. */
	if (sgx_hwtcl_can(c, info)) {
		int ret = 0;

		for (i = 0; i < num_draws && !ret; i++) {
			struct pipe_draw_start_count_bias sub = draws[i];
			unsigned left = sub.count;

			/* A large triangle list goes as whole-triangle pieces
			 * the de-duplication takes, so each vertex is
			 * transformed once rather than once per corner. */
			if (info->mode != MESA_PRIM_TRIANGLES ||
			    c->ctx.rast.flatshade ||
			    (!info->index_size && (!c->vs ||
			      ((const struct sgx_pipe_vs *)c->vs)->reads_id))) {
				ret = sgx_hwtcl_draw(c, info, &sub);
				continue;
			}
			while (left && !ret) {
				sub.count = left > c->hwidx_max_n ?
					    c->hwidx_max_n : left;
				ret = sgx_hwtcl_draw(c, info, &sub);
				sub.start += sub.count;
				left -= sub.count;
			}
		}
		if (!ret)
			return;
		/* The draw module's path flushes and retries here; this one
		 * has never had a continuation, so the geometry is gone. */
		if (sgx_hud_trace())
			fprintf(sgx_log(), "sgx: hud: the hardware path dropped a "
				"draw of %u vertices: %d\n",
				draws[0].count, ret);
		sgx_dbg("draw_vbo: the hardware path returned %d\n", ret);
		return;
	}
	/* A frame is built for one vertex record width, so it is all hardware
	 * or all draw module: a draw that falls back into a frame the part
	 * shaped writes eleven-float records where fourteen are read, and what
	 * comes out is neither path's picture. So the first draw that cannot
	 * go to the part takes the rest of the frame back to the draw module -
	 * after the frame it already holds has gone, because changing the
	 * width rebuilds the frame and would throw that geometry away. */
	/* Only when the frame really is in hardware shape. A program pair the
	 * part cannot run has already put the context back to the narrow
	 * record at bind time, so there is nothing to flush and nothing to
	 * turn off - and flushing anyway split a frame per draw. */
	if (c->hwtcl && c->ctx.hwtcl) {
		unsigned nd = c->ctx.draws;

		/* Only geometry has to go out before the width changes. A frame
		 * holding nothing but a pending clear keeps it across the
		 * switch: flushing it rendered the clear as a pass of its own,
		 * so every frame that cleared and then drew cost two. */
		if (nd) {
			sgx_perf_note("transform fallback");
			sgx_flush(&c->ctx);
			sgx_set_clear_enable(&c->ctx, 0);
		}
		sgx_dbg("draw_vbo: mode %u cannot go to the part, so the draw "
			"module takes this frame\n", info->mode);
		c->hwtcl = 0;
		sgx_set_hwtcl(&c->ctx, 0);
		/* For this frame, not for the context: the width is what a
		 * frame cannot change, and the next frame is a new one. A
		 * scene that mixes draws the part can take with draws it
		 * cannot - ioquake3's, whose lightmapped surfaces have a
		 * fourth attribute - used to lose the transform for the life
		 * of the process on the first of them, whichever way round
		 * they came. It now costs one extra frame boundary, once per
		 * frame, because once the frame is on the draw module every
		 * later draw in it joins there. SGX_HWTCL_REARM=0 keeps the
		 * old behaviour. */
		c->hwtcl_rearm = c->hwtcl_want &&
				 !(SGX_ENVS("SGX_HWTCL_REARM") &&
				   *SGX_ENVS("SGX_HWTCL_REARM") == '0');
	}
	{
		/* The stipple stage binds its pattern texture and sampler on
		 * a unit of its own during the draw and, at its flush,
		 * restores the caller's sampler state by the count the state
		 * tracker last set (draw_pipe_pstipple.c pstip_flush) - which
		 * never reaches the unit it used, so the pattern stayed bound
		 * there for every draw after, with a program that samples
		 * nothing. What was on that unit before the draw goes back. */
		const struct sgx_pipe_rast *sr = c->cur_rast;
		int stip = sr && sr->pipe.poly_stipple_enable;
		struct pipe_sampler_view *had_view[SGX_MAX_TEX_UNITS];
		void *had_sampler[SGX_MAX_TEX_UNITS];

		if (stip) {
			memcpy(had_view, c->cur_views, sizeof had_view);
			memcpy(had_sampler, c->cur_samplers, sizeof had_sampler);
		}
		{
			unsigned nvt = sgx_pipe_map_vtx_textures(c);

			sgx_vbuf_revalidate(c->vbuf, c->vbuf_stage);
			draw_vbo(c->draw, info, drawid_offset, indirect, draws,
				 num_draws, 0);
			draw_flush(c->draw);
			sgx_pipe_unmap_vtx_textures(c, nvt);
		}
		if (stip && c->stipple_unit >= 0 &&
		    c->stipple_unit < (int)SGX_MAX_TEX_UNITS &&
		    (c->cur_views[c->stipple_unit] !=
		     had_view[c->stipple_unit] ||
		     c->cur_samplers[c->stipple_unit] !=
		     had_sampler[c->stipple_unit])) {
			unsigned u = (unsigned)c->stipple_unit;

			sgx_dbg("draw_vbo: putting unit %u back after the "
				"stipple stage\n", u);
			sgx_pipe_bind_sampler_states(pc, MESA_SHADER_FRAGMENT,
						     u, 1, &had_sampler[u]);
			sgx_pipe_set_sampler_views(pc, MESA_SHADER_FRAGMENT,
						   u, 1, 0, &had_view[u]);
		}
	}
	/* SGX_ONE_DRAW ends the frame after every draw, so a defect that only
	 * shows when several records share a frame can be told from one in the
	 * record itself. */
	if (SGX_ENVS("SGX_ONE_DRAW")) {
		sgx_perf_note("one draw (debug)");
		sgx_flush(&c->ctx);
	}
}

/* pipe_context::buffer_map and ::texture_map. */
/* A buffer mapping; wc is set when the caller writes the cached copy and
 * the buffer at wc takes it at unmap. */
struct sgx_buf_xfer {
	struct threaded_transfer tt;
	char *wc;
};

static void *sgx_pipe_buffer_map(struct pipe_context *pc,
				 struct pipe_resource *res, unsigned level,
				 unsigned usage, const struct pipe_box *box,
				 struct pipe_transfer **out)
{
	sgx_xfer_bufmap++;
	struct sgx_pipe_context *c = (struct sgx_pipe_context *)pc;
	/* The resource is the wrapper, not the driver object inside it. This
	 * used to cast pipe_resource straight to sgx_resource, which reads the
	 * wrapper's own fields as a bo - harmless only for as long as nothing
	 * called it, and glMapBufferRange calls it. */
	struct sgx_pipe_resource *r = (struct sgx_pipe_resource *)res;
	struct pipe_transfer *t;
	void *p = NULL;

	(void)level;
	(void)usage;
	if (out)
		*out = NULL;
	if (!r || !out || !box)
		return NULL;
	if (SGX_ENVS("SGX_MAP_STATS")) {
		static unsigned n, uns, disc, wr;

		n++;
		uns += (usage & PIPE_MAP_UNSYNCHRONIZED) != 0;
		disc += (usage & (PIPE_MAP_DISCARD_RANGE |
				  PIPE_MAP_DISCARD_WHOLE_RESOURCE)) != 0;
		wr += (usage & PIPE_MAP_WRITE) != 0;
		if (!(n % 500))
			fprintf(sgx_log(), "sgx: buffer_map %u: unsync %u "
				"discard %u write %u\n", n, uns, disc, wr);
	}
	/* An unsynchronized map does not wait: the caller has said the part is
	 * not reading what it is about to write, and Mesa's stream uploader
	 * says it for every client array it uploads. */
	if (sgx_resource_map_nowait(&r->r, c->ctx.ws, &p,
				    (usage & PIPE_MAP_UNSYNCHRONIZED) != 0) !=
	    SGX_RESOURCE_OK)
		return NULL;
	/* A caller that gets a pointer and no transfer has nothing to unmap
	 * with, so the mapping would be leaked and the unmap would fault. */
	/* A threaded_transfer even here: the threaded context frees every
	 * transfer through its own slab and reads the fields past
	 * pipe_transfer, so a bare one is too small. */
	{
		struct sgx_buf_xfer *x = CALLOC_STRUCT(sgx_buf_xfer);

		t = x ? &x->tt.b : NULL;
	}
	if (!t) {
		sgx_resource_unmap(&r->r);
		return NULL;
	}
	t->resource = NULL;
	pipe_resource_reference(&t->resource, res);
	t->level = level;
	t->usage = usage;
	t->box = *box;
	t->stride = 0;
	t->layer_stride = 0;
	*out = t;
	/* A write goes into the cached copy and reaches the buffer at unmap,
	 * as one sequential write: written through the mapping, the copy went
	 * stale and the next draw read the whole buffer back out of
	 * write-combined memory. Not for a mapping that outlives a draw. */
	if ((usage & PIPE_MAP_WRITE) &&
	    !(usage & (PIPE_MAP_PERSISTENT | PIPE_MAP_COHERENT)) &&
	    res->target == PIPE_BUFFER && !r->write_mapped &&
	    !SGX_ENVS("SGX_NO_SHADOW_MAP")) {
		const void *sh;

		if ((usage & PIPE_MAP_DISCARD_WHOLE_RESOURCE) && r->r.shadow &&
		    r->r.shadow_size >= res->width0)
			r->r.shadow_stale = 0;
		sh = sgx_pipe_resource_cpu_cached(pc, res);
		if (sh && sh == r->r.shadow &&
		    (uint64_t)box->x + box->width <= r->r.shadow_size) {
			((struct sgx_buf_xfer *)t)->wc = p;
			return (char *)r->r.shadow + box->x;
		}
	}
	if (usage & PIPE_MAP_WRITE) {
		r->write_mapped++;
		sgx_pipe_shadow_dirty(res);
	}
	return (char *)p + box->x;
}

static void sgx_pipe_buffer_unmap(struct pipe_context *pc,
				  struct pipe_transfer *t)
{
	struct sgx_pipe_resource *r;

	(void)pc;
	if (!t)
		return;
	r = (struct sgx_pipe_resource *)t->resource;
	if (r && ((struct sgx_buf_xfer *)t)->wc) {
		memcpy(((struct sgx_buf_xfer *)t)->wc + t->box.x,
		       (const char *)r->r.shadow + t->box.x, t->box.width);
		sgx_resource_unmap(&r->r);
	} else if (r) {
		/* Whether or not the map said write: a read-only one costs a
		 * bulk copy to re-take and a missed write costs a wrong
		 * frame. */
		if ((t->usage & PIPE_MAP_WRITE) && r->write_mapped)
			r->write_mapped--;
		sgx_pipe_shadow_dirty(t->resource);
		sgx_resource_unmap(&r->r);
	}
	pipe_resource_reference(&t->resource, NULL);
	FREE(t);
}

struct pipe_context *sgx_context_create(struct pipe_screen *screen,
					void *priv, unsigned flags);

struct pipe_context *sgx_context_create(struct pipe_screen *screen,
					void *priv, unsigned flags)
{
	struct sgx_pipe_screen *s = (struct sgx_pipe_screen *)screen;
	struct sgx_pipe_context *c;

	(void)priv;
	(void)flags;
	/* No winsys means no device. Handing back a context that cannot submit
	 * would fail at the first flush instead of here. */
	if (!s || !s->ws)
		return NULL;
	c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	c->screen = s;
	c->next = s->ctxs;
	s->ctxs = c;
	c->base.screen = screen;
	c->base.priv = priv;
	sgx_context_init(&c->ctx, s->ws);
	c->ctx.fs_pass = sgx_fs_pass_hook;

	/* Hardware transform, on by default. This only says the driver may
	 * try; sgx_pipe_settle_hwtcl() decides per program pair whether the
	 * part can actually run the transform, and anything it cannot goes
	 * back through the draw module. SGX_HWTCL=0 turns it off outright. */
	{
		const char *e;

		c->hwtcl = c->hwtcl_want = sgx_hwtcl_wanted();
		e = SGX_ENVS("SGX_SPLIT_EVERY");
		c->split_every = (e && *e) ? (unsigned)atoi(e) : 0;
	}
	c->stipple_unit = -1;
	c->draw = draw_create(&c->base);
	if (!c->draw) {
		free(c);
		return NULL;
	}
	/* The part rasterises triangles only, and a point or a line reaching
	 * the backend had no path and was dropped - which is every white thing
	 * glamor draws for PolyPoint, PolyLine, PolySegment, PolyRectangle and
	 * the text cursor. A zero threshold has the draw module expand them
	 * into triangles instead. */
	/* The draw module's own wide-point stage sizes its quad against the
	 * viewport, and by the time a vertex reaches it this driver's epilogue
	 * has already put the position in window coordinates - so a one-pixel
	 * point came out twenty-three pixels wide. The X server draws every
	 * core-font glyph as one point per lit bit of the glyph bitmap, so
	 * that turned each letter into a filled block. Points are widened here
	 * instead, in the space they are already in. */
	draw_wide_point_threshold(c->draw, 1e30f);
	/* And lines are widened here too, or by the ISP itself. A zero
	 * threshold had the draw module turn every line wider than one pixel
	 * into triangles before the backend saw a line at all, so
	 * EURASIA_ISPA_PLWIDTH - the one field the part has for a line's
	 * width, which this driver already computes - was never exercised at
	 * any setting. The field holds sixteen pixels and the line-width cap
	 * says so, so nothing should ask for more; whatever does is left to
	 * the module. sgx_vbuf_widen_lines() widens the rest on the CPU when
	 * the ISP is not rasterising the line itself, at the same width and
	 * with the band snapped to whole pixels. */
	/* Handing wide lines to the ISP costs a core recovery: measured, the
	 * linewidth and lineband cases cost three each, and three runs of a
	 * suite sweep aborted the client outright - while every line case
	 * still reported a pass. A wrong answer that looks right, which is why
	 * the recoveries and not the pixels decided this. Off until the cause
	 * is found; SGX_ISP_LINES=1 hands them to the ISP. */
	draw_wide_line_threshold(c->draw,
				 SGX_ENVS("SGX_ISP_LINES") ?
				 (float)SGX_ISP_PLWIDTH_MAX : 0.0f);
	/* And not for sprites either: the coordinates are written by the same
	 * widening, see sgx_pipe_create_rast(). */
	draw_enable_point_sprites(c->draw, false);
	c->vbuf = sgx_vbuf_create(&c->ctx, c->draw);
	if (!c->vbuf) {
		draw_destroy(c->draw);
		free(c);
		return NULL;
	}
	{
		struct draw_stage *stage = draw_vbuf_stage(c->draw, c->vbuf);

		if (!stage) {
			c->vbuf->destroy(c->vbuf);
			draw_destroy(c->draw);
			free(c);
			return NULL;
		}
		draw_set_rasterize_stage(c->draw, stage);
		c->vbuf_stage = stage;
		/* The stage and the backend are set separately; the fast path
		 * that bypasses the pipeline goes straight to the backend. */
		draw_set_render(c->draw, c->vbuf);
	}

	/* Not u_upload_create_default(): its megabyte is the whole raster
	 * geometry window, which also holds the frame's own vertex and index
	 * block, so the very first upload a GL client needed was refused and
	 * nothing could draw. A quarter of that leaves room for several live
	 * at once. */
	c->base.stream_uploader =
		u_upload_create(&c->base, 256 * 1024,
				PIPE_BIND_VERTEX_BUFFER |
				PIPE_BIND_INDEX_BUFFER |
				PIPE_BIND_CONSTANT_BUFFER,
				PIPE_USAGE_STREAM, 0);
	c->base.const_uploader = c->base.stream_uploader;

	c->base.create_depth_stencil_alpha_state = sgx_pipe_create_dsa;
	c->base.bind_depth_stencil_alpha_state = sgx_pipe_bind_dsa;
	c->base.delete_depth_stencil_alpha_state = sgx_pipe_delete_state;
	c->base.create_rasterizer_state = sgx_pipe_create_rast;
	c->base.bind_rasterizer_state = sgx_pipe_bind_rast;
	c->base.delete_rasterizer_state = sgx_pipe_delete_state;
	c->base.create_fs_state = sgx_pipe_create_fs;
	c->base.bind_fs_state = sgx_pipe_bind_fs;
	c->base.delete_fs_state = sgx_pipe_delete_fs;
	c->base.create_vs_state = sgx_pipe_create_vs;
	c->base.bind_vs_state = sgx_pipe_bind_vs;
	c->base.delete_vs_state = sgx_pipe_delete_vs;
	c->base.draw_vbo = sgx_pipe_draw_vbo;
	c->base.create_vertex_elements_state = sgx_pipe_create_velems;
	c->base.bind_vertex_elements_state = sgx_pipe_bind_velems;
	c->base.delete_vertex_elements_state = sgx_pipe_delete_velems;
	c->base.set_vertex_buffers = sgx_pipe_set_vertex_buffers;
	c->base.set_framebuffer_state = sgx_pipe_set_framebuffer;
	c->base.buffer_map = sgx_pipe_buffer_map;
	c->base.buffer_unmap = sgx_pipe_buffer_unmap;
	c->base.flush = sgx_pipe_flush;
	c->base.get_device_reset_status = sgx_pipe_get_device_reset_status;
	/* Level with the winsys: a context created after another one lost a
	 * frame has not lost anything itself, and starting at zero would have
	 * it report that earlier loss as its own. */
	c->reset_gen = sgx_winsys_lost_gen(c->ctx.ws);
	/* Every sample selected, which is where GL starts and what a state
	 * tracker that never mentions the mask leaves in force. Zero here
	 * would have drawn nothing until the first set_sample_mask arrived. */
	c->sample_mask = ~0u;
	/* The most corners a draw may have and still be de-duplicated into
	 * per-vertex records, and the piece a larger one is drawn in: whole
	 * triangles. Measured on refract and terrain, pieces past this are
	 * slower and move more edge pixels away from llvmpipe; one that
	 * outgrows an empty frame at the widest record is refused and lost. */
	c->hwidx_max_n = 6144;
	{
		const char *e = SGX_ENVS("SGX_HWIDX_MAX");
		unsigned cap = XPSB_MAX_VTX_AT(SGX_HWTCL_PA_DEPTH) / 3u * 3u;

		if (e && *e && atoi(e) >= 3)
			c->hwidx_max_n = (unsigned)atoi(e) / 3u * 3u;
		if (c->hwidx_max_n > cap)
			c->hwidx_max_n = cap;
	}
	c->fb_samples = 1;
	sgx_dbg("context create\n");
	c->base.destroy = sgx_pipe_context_destroy;
	c->base.clear = sgx_pipe_clear;
	c->base.set_viewport_states = sgx_pipe_set_viewport_states;
	c->base.set_scissor_states = sgx_pipe_set_scissor_states;
	c->base.create_blend_state = sgx_pipe_create_blend;
	c->base.bind_blend_state = sgx_pipe_bind_blend;
	c->base.delete_blend_state = sgx_pipe_delete_state;
	c->base.set_blend_color = sgx_pipe_set_blend_color;
	c->base.set_stencil_ref = sgx_pipe_set_stencil_ref;
	c->base.set_sample_mask = sgx_pipe_set_sample_mask;
	c->base.set_constant_buffer = sgx_pipe_set_constant_buffer;
	c->base.generate_mipmap = sgx_pipe_generate_mipmap;
	c->base.set_sampler_views = sgx_pipe_set_sampler_views;
	c->base.create_sampler_view = sgx_pipe_create_sampler_view;
	c->base.sampler_view_destroy = sgx_pipe_sampler_view_destroy;
	/* Not optional, whatever its absence from most drivers suggests:
	 * st_destroy_context() calls it without checking, so a context that
	 * is torn down - which is every context glamor opens, since it makes
	 * a desktop GL one first and drops it - jumps through a null pointer. */
	c->base.sampler_view_release = u_default_sampler_view_release;
	/* Mesa calls this through the context with no NULL check
	 * (pipe_resource_release(), u_inlines.h), so leaving it unset is a
	 * jump to zero the moment a client deletes a buffer - glDeleteBuffers
	 * segfaulted every time. The default just drops the reference. */
	c->base.resource_release = u_default_resource_release;
	c->base.create_sampler_state = sgx_pipe_create_sampler_state;
	c->base.bind_sampler_states = sgx_pipe_bind_sampler_states;
	c->base.delete_sampler_state = sgx_pipe_delete_state;
	c->base.texture_map = sgx_pipe_texture_map;
	c->base.texture_unmap = sgx_pipe_texture_unmap;
	c->base.buffer_subdata = sgx_pipe_buffer_subdata;
	c->base.texture_subdata = sgx_pipe_texture_subdata;
	c->base.texture_barrier = sgx_pipe_texture_barrier;
	c->base.clear_render_target = sgx_pipe_clear_render_target;
	c->base.memory_barrier = sgx_pipe_memory_barrier;
	c->base.set_polygon_stipple = sgx_pipe_set_polygon_stipple;
	c->base.set_clip_state = sgx_pipe_set_clip_state;
	c->base.set_min_samples = sgx_pipe_set_min_samples;
	c->base.set_active_query_state = sgx_pipe_set_active_query_state;
	c->base.create_query = sgx_pipe_create_query;
	c->base.destroy_query = sgx_pipe_destroy_query;
	c->base.begin_query = sgx_pipe_begin_query;
	c->base.end_query = sgx_pipe_end_query;
	c->base.get_query_result = sgx_pipe_get_query_result;
	c->base.flush_resource = sgx_pipe_flush_resource;
	c->base.invalidate_resource = sgx_pipe_invalidate_resource;
	c->base.set_debug_callback = sgx_pipe_set_debug_callback;
	c->base.resource_copy_region = sgx_pipe_resource_copy_region;
	c->base.blit = sgx_pipe_blit;
	/* glPolygonStipple: the part has no stipple, so the draw module's
	 * stage does it in the fragment program - a 32x32 A8 texture on one
	 * more sampler unit, sampled at gl_FragCoord / 32, and a discard
	 * (nir_draw_helpers.c nir_lower_pstipple_fs). It wraps the shader and
	 * sampler entries of the table above, so it goes in after them, and
	 * its variant of a program is built through sgx_pipe_create_fs()
	 * like any other - which is where one that would need a fourth unit
	 * is refused. */
	if (!draw_install_pstipple_stage(c->draw, &c->base))
		fprintf(sgx_log(), "sgx: no polygon stipple stage; "
			"glPolygonStipple will draw unstippled\n");
	/* Outermost, so the program the caller bound is known as the caller
	 * sees it. */
	c->stage_bind_fs = c->base.bind_fs_state;
	c->stage_delete_fs = c->base.delete_fs_state;
	c->base.bind_fs_state = sgx_pipe_bind_fs_outer;
	c->base.delete_fs_state = sgx_pipe_delete_fs_outer;
	/* After the stipple stage: the blitter keeps the bind and delete
	 * entries it finds here but builds its programs later through the
	 * table, so created before the stage it bound and freed the stage's
	 * wrappers as the driver's own programs - heap corruption at context
	 * destroy, and blits drawing with no program. It restores what
	 * pipe_fs names, at the same level. */
	c->blitter = util_blitter_create(&c->base);
	if (!c->blitter)
		fprintf(sgx_log(), "sgx: no blitter; copies will go through "
			"the CPU, which reads this memory slowly\n");
	/* And last, wrapped. The client is one thread saturating one core with
	 * the other idle, and this is what puts the driver's half of the frame
	 * on the second: the caller queues into a batch and a driver thread
	 * executes it, so frame N's driver work overlaps frame N+1's caller
	 * work. Off by default: it is correct (169 of 170 isolated) but it
	 * does not overlap yet, because sgx_pipe_fence_finish() waits for the
	 * part at every swap and the caller's thread waits with it. The work
	 * splits - a 33.6% driver thread against a 17.6% caller thread - and
	 * the machine is as idle as before, so it is 20% of pure overhead
	 * until the swap fence stops blocking. SGX_THREAD=1 turns it on. */
	if (SGX_ENVS("SGX_THREAD")) {
		struct pipe_screen *sc = &s->base;
		struct pipe_context *tc;

		tc = threaded_context_create(&c->base, &s->transfer_pool,
					     sgx_pipe_replace_buffer_storage,
					     NULL, NULL);
		if (tc && tc != &c->base) {
			sgx_dbg("context: threaded\n");
			(void)sc;
			return tc;
		}
	}
	return &c->base;
}

/* Exposed for the test: the context behind a pipe_context, so a test can see
 * what a draw did without a second copy of the struct layout. */
struct sgx_context *sgx_pipe_inner(struct pipe_context *pc);

struct sgx_context *sgx_pipe_inner(struct pipe_context *pc)
{
	return &((struct sgx_pipe_context *)pc)->ctx;
}

/* Exposed for the test: the hardware half of a rasterizer state object, which
 * now carries Gallium's copy as well because the draw module is handed the
 * state it was given. */
const struct sgx_rasterizer_state *sgx_pipe_rast_hw(const void *state);

const struct sgx_rasterizer_state *sgx_pipe_rast_hw(const void *state)
{
	return &((const struct sgx_pipe_rast *)state)->hw;
}

/* Exposed for the test: the conversions, which are where this file can be
 * wrong in a way nothing else would notice. */
enum sgx_format sgx_pipe_format_of(enum pipe_format f);
unsigned sgx_pipe_bind_of(unsigned b);
enum sgx_func sgx_pipe_func_of(unsigned f);
enum sgx_stencil_op sgx_pipe_stencil_op_of(unsigned op);

enum sgx_format sgx_pipe_format_of(enum pipe_format f) { return sgx_format_of(f); }
unsigned sgx_pipe_bind_of(unsigned b) { return sgx_bind_of(b); }
enum sgx_func sgx_pipe_func_of(unsigned f) { return sgx_func_of(f); }
enum sgx_stencil_op sgx_pipe_stencil_op_of(unsigned op)
{
	return sgx_stencil_op_of(op);
}
