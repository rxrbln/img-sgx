/* SGX scene cookie - the macro-tile geometry and heap layout a fire needs.
 *
 * A transcription of xpsb_scene_info() and xpsb_ta_mem_info() in
 * tools/xpsb-open/xpsb_hw.c, from Xpsb_scene_info at 0x3a40 and
 * Xpsb_ta_mem_info at 0x3d70.
 *
 * Unlike sgx_kick.h and sgx_scene.h this touches no register at all: it is
 * arithmetic on the render target size, producing the sixteen dwords that
 * sgx_scene_switch_fire() consumes. That makes it exhaustively testable rather
 * than sampled, and test/sgx_cookie_test.c does sweep it exhaustively over
 * every render target size the hardware accepts.
 *
 * The two workaround flags are per core revision. SGX535 rev 1.2.1 - the only
 * part this project has - enables neither, so those paths are transcribed from
 * the binary and swept against it but have never run on silicon. They are
 * marked where they occur.
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _SGX_COOKIE_H_
#define _SGX_COOKIE_H_

#define SGX_C_ALIGN4(v)	(((v) + 3u) & ~3u)

/* The scene cookie is sixteen dwords. Twelve come from here; cookie[13],
 * cookie[14] and cookie[15] are the out-of-memory state, owned by the abort
 * handler and the fire path, and are zeroed at scene setup. */
#define SGX_C_COOKIE_DWORDS	16

struct sgx_cookie_caps {
	int large_scene;	/* vopt 18: >2047 scenes keep 2x2 macro tiles */
	int wide_mtile;		/* vopt 20: 2 tiles per macro tile, not 1/2 */
};

static inline unsigned int sgx_roundup_pow2(unsigned int v)
{
	unsigned int m, p;

	if (!v)
		return 0;
	m = v & 0x0fffffffu;
	p = 1;
	while (m > p)
		p += p;
	return p;
}

/* A macro tile is a multiple of four tiles a side at one sample, and of two
 * when that axis carries two samples: SetMT4Mode() and SetMT16Mode() in
 * sgxrender_targets.c:587-666 pick the granularity from
 * ui16MSAASamplesInX/Y. The vendor binary this file transcribes only ever
 * built one-sample scenes, so the two-sample arm comes from the DDK. */
#define SGX_C_ALIGN_MT(v, s)	((s) == 1u ? SGX_C_ALIGN4(v) : \
				 (((v) + 1u) & ~1u))

/* Xpsb_scene_info at 0x3a40, with the sample count the vendor binary had no
 * argument for. sx and sy are samples along each axis, 1 or 2: the part
 * reaches 1x1 and 2x2 and nothing else, and refusing anything here is what
 * keeps a scene from being described at a size the tiler will overrun.
 *
 * What is in sample tiles and what is in pixel tiles:
 *
 *   cookie[2], cookie[3], cookie[4] are the macro-tile registers, which stay
 *   in pixel tiles - the part scales them itself from EUR_CR_TE_AA
 *   (sgxkick_client.c:1083-1089 hands EUR_CR_TE_MTILE1/2 the unmultiplied
 *   values while :1067-1077 sets the AA bits).
 *
 *   cookie[5] and cookie[6] are the screen and pixel extents, also pixel
 *   (EUR_CR_TE_SCREEN and EUR_CR_MTE_SCREEN, sgxkick_client.c:1090-1105).
 *
 *   The tail-pointer array and the region-header array are one entry per
 *   *sample* tile, so both grow by sx*sy: sgxrender_targets.c:2408-2409
 *   multiplies tiles-per-macrotile by the sample counts before :2433-2435
 *   sizes the region array and :2465-2468 sizes the tail pointers.
 *
 * Returns the parameter-buffer size the scene needs and the page range the
 * caller has to clear before the tiler runs. */
static inline int sgx_scene_info_ms(const struct sgx_cookie_caps *caps,
				    unsigned int w, unsigned int h,
				    unsigned int sx, unsigned int sy,
				    unsigned int *cookie, unsigned int *size,
				    unsigned int *clear_p_start,
				    unsigned int *clear_num_pages)
{
	unsigned int tx = (w + 15u) >> 4, ty = (h + 15u) >> 4;
	unsigned int mx, my, ex, ey, upt, px, py, pow2, base;

	if ((sx != 1u && sx != 2u) || (sy != 1u && sy != 2u))
		return -22;	/* -EINVAL */
	mx = SGX_C_ALIGN_MT((tx + 1u) >> 1, sx);
	my = SGX_C_ALIGN_MT((ty + 1u) >> 1, sy);

	if ((w > 0x7ff || h > 0x7ff) && !caps->large_scene) {
		/* 4x4 macro tiles. Reachable on this part - a render target
		 * wider or taller than 2047 takes it. */
		cookie[0] = 0x80000000;
		upt = 4;
		mx = SGX_C_ALIGN_MT((tx + 3u) >> 2, sx);
		my = SGX_C_ALIGN_MT((ty + 3u) >> 2, sy);
		ex = mx;
		ey = my;
		cookie[2] = 0x80000000u | (mx << 22) | (mx << 13) | (mx * 3u);
		cookie[3] = (my << 22) | (my << 13) | (my * 3u);
	} else {
		cookie[0] = 0;
		upt = 2;
		if (caps->wide_mtile) {
			/* never taken on SGX535 rev 1.2.1 */
			ex = SGX_C_ALIGN4(tx * 2u);
			ey = SGX_C_ALIGN4(ty * 2u);
			if (ex > 0xff)
				ex = 0xff;
			if (ey > 0xff)
				ey = 0xff;
		} else {
			ex = mx;
			ey = my;
		}
		cookie[2] = (ex << 22) | (ex << 12) | ex;
		cookie[3] = (ey << 22) | (ey << 12) | ey;
	}

	cookie[1] = mx * my;
	cookie[4] = ex * ey;
	cookie[5] = ((ty - 1u) << 12) | (tx - 1u);
	cookie[6] = ((h - 1u) << 12) | (w - 1u);
	cookie[8] = 0;

	px = upt * mx * sx;
	py = upt * my * sy;
	pow2 = sgx_roundup_pow2(px);
	if (sgx_roundup_pow2(py) > pow2)
		pow2 = sgx_roundup_pow2(py);
	cookie[7] = ((pow2 * pow2 * 4u) + 0xfffu) & ~0xfffu;

	base = cookie[7] + px * py * 12u;
	cookie[9] = base;
	cookie[10] = base + 0x50;
	cookie[11] = base + 0x50 + 0x90;
	cookie[12] = 0;
	cookie[13] = 0;
	cookie[14] = 0;

	*size = base + 0x50 + 0x90 + 0x40;
	*clear_p_start = cookie[8] >> 12;
	*clear_num_pages = ((cookie[7] + 0xfffu) >> 12) - *clear_p_start;
	return 0;
}

/* One sample a pixel, which is what everything but a multisampled render
 * asks for. */
static inline int sgx_scene_info(const struct sgx_cookie_caps *caps,
				 unsigned int w, unsigned int h,
				 unsigned int *cookie, unsigned int *size,
				 unsigned int *clear_p_start,
				 unsigned int *clear_num_pages)
{
	return sgx_scene_info_ms(caps, w, h, 1u, 1u, cookie, size,
				 clear_p_start, clear_num_pages);
}

/* Xpsb_ta_mem_info at 0x3d70. This only validates: psb discards the size and
 * allocates its own parameter heap, so the responder sets a floor rather than
 * choosing the heap, and an undersized request is the one thing it refuses. */
static inline int sgx_ta_mem_info(unsigned int pages, unsigned int *cookie,
				  unsigned int *size)
{
	unsigned int avail, i;

	*size = 0x620000;
	if (pages <= 0x61f)
		return -12;	/* -ENOMEM */

	avail = pages - 0x600;
	cookie[2] = pages;
	cookie[3] = avail;
	cookie[4] = avail;
	cookie[5] = avail;
	cookie[6] = (avail >= 0x41) ? (pages - 0x640) : 0;
	for (i = 7; i < 13; i++)
		cookie[i] = 0;
	return 0;
}

#endif
