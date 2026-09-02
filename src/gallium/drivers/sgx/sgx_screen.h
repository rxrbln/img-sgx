/* The driver-side screen: what the hardware can do, in plain structs.
 *
 * A pipe_screen answers two kinds of question - what are the limits, and is
 * this format supported - and both are answers this project measured rather
 * than read from a datasheet. That is what makes this worth writing before the
 * Mesa glue exists: the numbers are the reverse engineering, and getting one
 * wrong is a driver that reports a capability it does not have.
 *
 * Every limit below carries where it came from. "measured" means a hardware
 * experiment in work/; "encoding" means a field width that bounds it whatever
 * the silicon would otherwise allow.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _SGX_SCREEN_H_
#define _SGX_SCREEN_H_

#include <stdint.h>

/* Formats, in the hardware's own numbering - XPSB_FMT_* in xpsb_frame.h. A
 * driver's format table is this set and nothing else; anything absent has to
 * be refused rather than guessed at. */
enum sgx_format {
	SGX_FMT_NONE     = -1,
	SGX_FMT_A8       = 0x00,
	/* EURASIA_PDS_DOUTT1_TEXFORMAT_A4R4G4B4, sgxdefs.h:4579 - the vendor's
	 * GLES2 TexFormatARGB4444. Sampled only; the render-target word for it
	 * has not been seen on hardware. */
	SGX_FMT_A4R4G4B4 = 0x02,
	/* Two interleaved 8-bit channels, gl-re/textures.md's al88. It is
	 * here for GL_EXT_texture_rg, which mesa gives a GLES 2 context only
	 * when both the one- and the two-channel format are renderable - and
	 * without that extension the X server has no depth-eight target for
	 * its glyph atlas. */
	SGX_FMT_AL88     = 0x07,
	SGX_FMT_A1R5G5B5 = 0x04,
	SGX_FMT_R5G6B5   = 0x05,
	/* The 16-bit and float texel codes, EURASIA_PDS_DOUTT1_TEXFORMAT_*
	 * (sgxdefs.h:4586-4598): one channel a plane, or two for the 1616
	 * forms. The vendor's R16F, R16_UNORM, R16_SNORM, G16R16F, G16R16
	 * and R32F rows (sgx535pixfmts.h:1766-1830, 1670-1734, 1510) are
	 * one chunk each; RGBA16F, RGBA16 and RGBA32F are two, two and four
	 * chunks of the same codes (:1574, :1638, :1302), sampled a plane
	 * at a time. D32F, the vendor's depth texture, is the F32 code over
	 * the depth surface (:1478, TexFormatFloatDepth). Sampled only: the
	 * pixel back end's word for them is the pass-through PT1, which
	 * this driver's output packing does not produce. */
	SGX_FMT_U16      = 0x09,
	SGX_FMT_S16      = 0x0a,
	SGX_FMT_F16      = 0x0b,
	SGX_FMT_A8R8G8B8 = 0x0c,
	SGX_FMT_A8B8G8R8 = 0x0d,
	SGX_FMT_U1616    = 0x0f,
	SGX_FMT_S1616    = 0x10,
	SGX_FMT_F1616    = 0x11,
	SGX_FMT_F32      = 0x12,
	/* ETC1, the DDK's PVRTIII (sgxdefs.h:4639, the non-543 branch);
	 * the vendor's TexFormatETC1RGB over PVRSRV_PIXEL_FORMAT_PVRTCIII
	 * (opengles2/texformat.c:255). Eight bytes a 4x4 block, twiddled at
	 * block granularity, and the TAG expands it to a packed 8888 texel
	 * (usp_sample.c:4736 unpacks it as B8G8R8A8). */
	SGX_FMT_ETC1     = 0x1b,
	SGX_FMT_YUY2     = 0x1c,
	SGX_FMT_UYVY     = 0x1d,
};

/* What a format may be used for. YUV is a sampler-only format here: the
 * pixel-format field of a render target has no encoding for it. */
#define SGX_FMT_BIND_SAMPLER	(1u << 0)
#define SGX_FMT_BIND_RENDER	(1u << 1)
#define SGX_FMT_BIND_DISPLAY	(1u << 2)

/* pipe_screen::get_param, the subset with a measured answer. */
enum sgx_cap {
	SGX_CAP_MAX_RENDER_WIDTH,	/* EURASIA_RENDERSIZE_MAXX */
	SGX_CAP_MAX_RENDER_HEIGHT,	/* EURASIA_RENDERSIZE_MAXY */
	SGX_CAP_MAX_TEXTURE_SIZE,
	SGX_CAP_MAX_TEXTURE_UNITS,
	SGX_CAP_MAX_VERTEX_ATTRIBS,	/* measured: the 32-dword PA bank */
	SGX_CAP_MAX_VERTEX_UNIFORMS,	/* measured: what is left of that bank */
	SGX_CAP_MAX_RENDER_TARGETS,
	SGX_CAP_NPOT_TEXTURES,
	SGX_CAP_OCCLUSION_QUERY,
	SGX_CAP_MAX_SAMPLES,		/* 2x2, and nothing between it and one */
	SGX_CAP_TILE_SIZE,		/* measured: the extent controls step in 16s */
	SGX_CAP_CORE_CLOCK_MHZ,		/* measured: off the message bus */
	SGX_CAP_COUNT
};

int sgx_screen_cap(enum sgx_cap cap);
const char *sgx_screen_cap_name(enum sgx_cap cap);

/* Nonzero if the format can be used for every binding in mask. */
int sgx_format_supported(enum sgx_format fmt, unsigned bind_mask);

/* Bytes per pixel, or 0 for a format that has no fixed size. */
unsigned sgx_format_bytes(enum sgx_format fmt);

/* A block-compressed format's block: texels a side and bytes a block.
 * Returns 0 for a format stored a texel at a time. */
unsigned sgx_format_block(enum sgx_format fmt, unsigned *bw, unsigned *bh,
			  unsigned *bytes);

/* What the fetch returns for a format, as the compiler's UIR_TEXCLASS_*. */
unsigned sgx_format_texclass(enum sgx_format fmt);

/* The surface-descriptor word a render target of this format needs. */
uint32_t sgx_surface_format_word(enum sgx_format fmt);

/* One texel of the format from an rgba colour in [0,1], written little-endian
 * into out. Returns the texel's size in bytes, or 0 for a format with no
 * per-texel encoding (the packed YUV pair). What the border map is filled
 * with, so it packs exactly what the unit unpacks. */
unsigned sgx_format_pack(enum sgx_format fmt, const float rgba[4],
			 unsigned char *out);

#endif
