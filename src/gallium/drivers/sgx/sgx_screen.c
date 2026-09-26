/* The driver-side screen - see sgx_screen.h.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#include "sgx_screen.h"
#include "sgx_sampler.h"
#include "usse_ir.h"
#include "xpsb_frame.h"

/* The vertex primary-attribute bank is 32 dwords per instance, measured by
 * walking a DOUTD past the end until the frame changed. Four dwords per
 * attribute, and the transform uniforms have to fit in the same bank, which is
 * why the uniform count is what is left rather than a separate limit. */
#define SGX_PA_BANK_DWORDS	32
#define SGX_UNIFORM_DWORDS	18	/* the lit vertex program's block */

static const int sgx_caps[SGX_CAP_COUNT] = {
	/* EURASIA_RENDERSIZE_MAXX and MAXY. sgxdefs.h:389-425 gives 8192 for
	 * SGX545, 4096 for the SGX543 family and 2048 for everything else -
	 * which is the arm this part takes - and SGXAddRenderTarget() refuses
	 * anything larger outright (sgxrender_targets.c:701-708). This said
	 * 4096, which was the scene cookie's twelve-bit extent field rather
	 * than a rendering limit: the cookie could describe a target the ISP
	 * will not render. The kernel already refused past 2048
	 * (psb_sgx_render.c, the submit's size check), so the over-claim was
	 * a failed allocation somewhere above rather than a bad picture -
	 * but it was still a claim the driver could not honour. */
	[SGX_CAP_MAX_RENDER_WIDTH]	= XPSB_RENDER_SIZE_MAX,
	[SGX_CAP_MAX_RENDER_HEIGHT]	= XPSB_RENDER_SIZE_MAX,
	[SGX_CAP_MAX_TEXTURE_SIZE]	= 2048,
	/* Two: the context has a buffer for each and sgx_use_texture()
	 * refuses a third. Advertising eight let a caller bind views the
	 * driver then dropped without a word. */
	/* What the GL frontend needs, not what the frame can issue. The
	 * hardware path serves SGX_MAX_TEX_UNITS and sgx_use_texture()
	 * refuses a view above that with a diagnostic - but reporting the
	 * smaller number here drops the GL version Mesa exposes far enough
	 * that glamor picks a path this driver has no format for, and the X
	 * server does not start at all. */
	[SGX_CAP_MAX_TEXTURE_UNITS]	= 8,
	[SGX_CAP_MAX_VERTEX_ATTRIBS]	=
		(SGX_PA_BANK_DWORDS - SGX_UNIFORM_DWORDS) / 4,
	[SGX_CAP_MAX_VERTEX_UNIFORMS]	= SGX_UNIFORM_DWORDS,
	[SGX_CAP_MAX_RENDER_TARGETS]	= 1,
	[SGX_CAP_NPOT_TEXTURES]		= 1,
	[SGX_CAP_OCCLUSION_QUERY]	= 1,	/* VISTEST_RESULT, eight dwords */
	/* Four, as 2x2. SGXAddRenderTarget() takes 1x1, 2x1, 1x2 and 2x2
	 * (sgxrender_targets.c:738-753), but the two-sample forms need
	 * SGX_FEATURE_MSAA_2X_IN_X or _IN_Y and the SGX535 block of
	 * sgxfeaturedefs.h (189-232) defines neither, so two samples a pixel
	 * is not reachable on this part and is refused rather than rounded. */
	[SGX_CAP_MAX_SAMPLES]		= XPSB_MSAA_4X,
	[SGX_CAP_TILE_SIZE]		= 16,
	[SGX_CAP_CORE_CLOCK_MHZ]	= 200,
};

static const char *const sgx_cap_names[SGX_CAP_COUNT] = {
	[SGX_CAP_MAX_RENDER_WIDTH]	= "max render width",
	[SGX_CAP_MAX_RENDER_HEIGHT]	= "max render height",
	[SGX_CAP_MAX_TEXTURE_SIZE]	= "max texture size",
	[SGX_CAP_MAX_TEXTURE_UNITS]	= "max texture units",
	[SGX_CAP_MAX_VERTEX_ATTRIBS]	= "max vertex attributes",
	[SGX_CAP_MAX_VERTEX_UNIFORMS]	= "max vertex uniforms",
	[SGX_CAP_MAX_RENDER_TARGETS]	= "max render targets",
	[SGX_CAP_NPOT_TEXTURES]		= "npot textures",
	[SGX_CAP_OCCLUSION_QUERY]	= "occlusion query",
	[SGX_CAP_MAX_SAMPLES]		= "max samples",
	[SGX_CAP_TILE_SIZE]		= "tile size",
	[SGX_CAP_CORE_CLOCK_MHZ]	= "core clock MHz",
};

int sgx_screen_cap(enum sgx_cap cap)
{
	if (cap < 0 || cap >= SGX_CAP_COUNT)
		return 0;
	return sgx_caps[cap];
}

const char *sgx_screen_cap_name(enum sgx_cap cap)
{
	if (cap < 0 || cap >= SGX_CAP_COUNT)
		return "?";
	return sgx_cap_names[cap];
}

static const struct {
	enum sgx_format fmt;
	unsigned bind;
	unsigned bytes;
} sgx_formats[] = {
	/* Rendered to as well as sampled. A GLES 2 context will not take an
	 * alpha texture as a colour attachment, but it takes a red one, and
	 * this code is the single 8-bit channel that serves both - so the X
	 * server gets the depth-eight target its glyph atlas is built in.
	 * Without it glamor found its test of one incomplete, fell back, and
	 * composited no glyphs at all. */
	{ SGX_FMT_A8,       SGX_FMT_BIND_SAMPLER | SGX_FMT_BIND_RENDER, 1 },
	{ SGX_FMT_AL88,     SGX_FMT_BIND_SAMPLER | SGX_FMT_BIND_RENDER, 2 },
	{ SGX_FMT_A4R4G4B4, SGX_FMT_BIND_SAMPLER, 2 },
	{ SGX_FMT_A1R5G5B5, SGX_FMT_BIND_SAMPLER | SGX_FMT_BIND_RENDER |
			    SGX_FMT_BIND_DISPLAY, 2 },
	{ SGX_FMT_R5G6B5,   SGX_FMT_BIND_SAMPLER | SGX_FMT_BIND_RENDER |
			    SGX_FMT_BIND_DISPLAY, 2 },
	{ SGX_FMT_A8R8G8B8, SGX_FMT_BIND_SAMPLER | SGX_FMT_BIND_RENDER |
			    SGX_FMT_BIND_DISPLAY, 4 },
	{ SGX_FMT_A8B8G8R8, SGX_FMT_BIND_SAMPLER | SGX_FMT_BIND_RENDER |
			    SGX_FMT_BIND_DISPLAY, 4 },
	/* Sampler only. The render target's pixel-format field has no encoding
	 * for a subsampled format, so a driver that offers these as render
	 * targets is offering something the descriptor cannot express. */
	{ SGX_FMT_YUY2,     SGX_FMT_BIND_SAMPLER, 2 },
	{ SGX_FMT_UYVY,     SGX_FMT_BIND_SAMPLER, 2 },
	/* One plane's texel: a wider format is several of these. */
	{ SGX_FMT_U16,      SGX_FMT_BIND_SAMPLER, 2 },
	{ SGX_FMT_S16,      SGX_FMT_BIND_SAMPLER, 2 },
	{ SGX_FMT_F16,      SGX_FMT_BIND_SAMPLER, 2 },
	{ SGX_FMT_U1616,    SGX_FMT_BIND_SAMPLER, 4 },
	{ SGX_FMT_S1616,    SGX_FMT_BIND_SAMPLER, 4 },
	/* Rendered too, as the planes of a half-float target */
	{ SGX_FMT_F1616,    SGX_FMT_BIND_SAMPLER | SGX_FMT_BIND_RENDER, 4 },
	{ SGX_FMT_F32,      SGX_FMT_BIND_SAMPLER, 4 },
	/* Eight bytes a 4x4 block; no fixed size a texel. */
	{ SGX_FMT_ETC1,     SGX_FMT_BIND_SAMPLER, 0 },
};

static const unsigned sgx_format_n =
	sizeof sgx_formats / sizeof sgx_formats[0];

int sgx_format_supported(enum sgx_format fmt, unsigned bind_mask)
{
	unsigned i;

	if (!bind_mask)
		return 0;
	for (i = 0; i < sgx_format_n; i++)
		if (sgx_formats[i].fmt == fmt)
			return (sgx_formats[i].bind & bind_mask) == bind_mask;
	return 0;
}

unsigned sgx_format_bytes(enum sgx_format fmt)
{
	unsigned i;

	for (i = 0; i < sgx_format_n; i++)
		if (sgx_formats[i].fmt == fmt)
			return sgx_formats[i].bytes;
	return 0;
}

unsigned sgx_format_block(enum sgx_format fmt, unsigned *bw, unsigned *bh,
			  unsigned *bytes)
{
	if (fmt != SGX_FMT_ETC1)
		return 0;
	if (bw) *bw = 4;
	if (bh) *bh = 4;
	if (bytes) *bytes = 8;
	return 1;
}

unsigned sgx_format_texclass(enum sgx_format fmt)
{
	switch (fmt) {
	case SGX_FMT_U16:	return UIR_TEXCLASS_U16;
	case SGX_FMT_S16:	return UIR_TEXCLASS_S16;
	case SGX_FMT_F16:	return UIR_TEXCLASS_F16;
	case SGX_FMT_U1616:	return UIR_TEXCLASS_U1616;
	case SGX_FMT_S1616:	return UIR_TEXCLASS_S1616;
	case SGX_FMT_F1616:	return UIR_TEXCLASS_F1616;
	case SGX_FMT_F32:	return UIR_TEXCLASS_F32;
	default:		return UIR_TEXCLASS_U8888;
	}
}

/* XPSB_SURF_FMT() in xpsb_frame.h: the format sits at [31:24] under a fixed
 * 0x60 tag, which is why an unsupported format cannot simply be passed
 * through - it would produce a valid-looking word for a format the ISP does
 * not decode. */
uint32_t sgx_surface_format_word(enum sgx_format fmt)
{
	if (!sgx_format_supported(fmt, SGX_FMT_BIND_RENDER))
		return 0;
	return 0x60000000u | ((uint32_t)fmt << 24);
}

static unsigned pack_chan(float v, unsigned bits)
{
	unsigned top = (1u << bits) - 1u;

	if (!(v > 0.0f))		/* also NaN */
		return 0;
	if (v >= 1.0f)
		return top;
	return (unsigned)(v * (float)top + 0.5f);
}

/* The byte orders are gl-re/textures.md section 10.1, measured: 0xAARRGGBB
 * for A8R8G8B8, 0xAABBGGRR for A8B8G8R8, and the 16-bit forms as their
 * names read from the top bit down. AL88 is luminance in the low byte. */
unsigned sgx_format_pack(enum sgx_format fmt, const float rgba[4],
			 unsigned char *out)
{
	uint32_t v;
	unsigned n;

	switch (fmt) {
	case SGX_FMT_A8:
		v = pack_chan(rgba[3], 8);
		n = 1;
		break;
	case SGX_FMT_AL88:
		v = pack_chan(rgba[0], 8) | (pack_chan(rgba[3], 8) << 8);
		n = 2;
		break;
	case SGX_FMT_A4R4G4B4:
		v = (pack_chan(rgba[3], 4) << 12) | (pack_chan(rgba[0], 4) << 8) |
		    (pack_chan(rgba[1], 4) << 4) | pack_chan(rgba[2], 4);
		n = 2;
		break;
	case SGX_FMT_A1R5G5B5:
		v = (pack_chan(rgba[3], 1) << 15) | (pack_chan(rgba[0], 5) << 10) |
		    (pack_chan(rgba[1], 5) << 5) | pack_chan(rgba[2], 5);
		n = 2;
		break;
	case SGX_FMT_R5G6B5:
		v = (pack_chan(rgba[0], 5) << 11) | (pack_chan(rgba[1], 6) << 5) |
		    pack_chan(rgba[2], 5);
		n = 2;
		break;
	case SGX_FMT_A8R8G8B8:
		v = (pack_chan(rgba[3], 8) << 24) | (pack_chan(rgba[0], 8) << 16) |
		    (pack_chan(rgba[1], 8) << 8) | pack_chan(rgba[2], 8);
		n = 4;
		break;
	case SGX_FMT_A8B8G8R8:
		v = (pack_chan(rgba[3], 8) << 24) | (pack_chan(rgba[2], 8) << 16) |
		    (pack_chan(rgba[1], 8) << 8) | pack_chan(rgba[0], 8);
		n = 4;
		break;
	default:
		return 0;
	}
	for (unsigned i = 0; i < n; i++)
		out[i] = (unsigned char)(v >> (8u * i));
	return n;
}
