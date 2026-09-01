/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The SGX535 2D block: command encoding, and the check a submitted stream
 * has to pass before the kernel writes it to the slave port.
 *
 * The engine takes variable-length "block header" commands as dwords through
 * PSB_SGX_2D_SLAVE_PORT, and addresses memory through the BIF as offsets from
 * BIF_TWOD_REQ_BASE. Every encoding below is transcribed from psb_reg.h of the
 * GPL psb-kernel-source (kept in this tree as driver/gma500/psb_reg.h) and
 * cross-checked against xserver-xorg-video-psb-0.32.1/src/psb_accel.c, which
 * drove this engine on this silicon, and against tools/baremetal/sgxtri.c
 * stage twod, which ran it again here (work/twod-cursor/README.md).
 *
 * Pure logic, so the module and a host test share it verbatim: the checker is
 * a security boundary - a stream it passes reaches memory through the client's
 * own page tables - and it is tested before the hardware is.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#ifndef _SGX_TWOD_H_
#define _SGX_TWOD_H_

/* Registers. psb_drv.h:63, psb_reg.h:152-161 */
#define SGX_2D_SLAVE_PORT		0x4000u
#define SGX_2D_SOCIF			0x0e18u
#define SGX_2D_SOCIF_FREE_MASK		0x000000ffu	/* dwords the FIFO takes */
#define SGX_2D_SOCIF_EMPTY		0x00000080u
#define SGX_2D_BLIT_STATUS		0x0e04u
#define SGX_2D_STATUS_BUSY		0x01000000u
#define SGX_2D_STATUS_COMPLETE_MASK	0x00ffffffu	/* FENCE and FLUSH blocks retired */
/* psb_sgx.c:160 - at most this many dwords between free-space checks. */
#define SGX_2D_FIFO_CHUNK		0x60u
/* EVENT_STATUS bit 27, psb_reg.h:74. */
#define SGX_2D_EV_COMPLETE		0x08000000u

/* Block headers, psb_reg.h:173-188: object type in bits [31:28]. */
#define SGX_2D_BH_MASK			0xf0000000u
#define SGX_2D_CLIP_BH			0x00000000u
#define SGX_2D_PAT_BH			0x10000000u
#define SGX_2D_CTRL_BH			0x20000000u
#define SGX_2D_SRC_OFF_BH		0x30000000u
#define SGX_2D_MASK_OFF_BH		0x40000000u
#define SGX_2D_FENCE_BH			0x70000000u
#define SGX_2D_BLIT_BH			0x80000000u
#define SGX_2D_SRC_SURF_BH		0x90000000u
#define SGX_2D_DST_SURF_BH		0xa0000000u
#define SGX_2D_PAT_SURF_BH		0xb0000000u
#define SGX_2D_SRC_PAL_BH		0xc0000000u
#define SGX_2D_PAT_PAL_BH		0xd0000000u
#define SGX_2D_MASK_SURF_BH		0xe0000000u
#define SGX_2D_FLUSH_BH			0xf0000000u

/* Surface words, psb_reg.h:380-408 (source) and :450-469 (destination): the
 * format in bits [18:15], the byte stride in [14:0], then one dword carrying
 * the byte offset from BIF_TWOD_REQ_BASE in bits [27:2]. The same format
 * codes serve both ends for the RGB layouts. */
#define SGX_2D_SURF_FORMAT_MASK		0x00078000u
#define SGX_2D_SURF_STRIDE_MASK		0x00007fffu
#define SGX_2D_SURF_RESERVED		0x0ff80000u
#define SGX_2D_ADDR_MASK		0x0ffffffcu
#define SGX_2D_REACH			0x10000000u	/* 28-bit offset field */
#define SGX_2D_FMT_332RGB		0x00030000u
#define SGX_2D_FMT_4444ARGB		0x00038000u
#define SGX_2D_FMT_555RGB		0x00040000u
#define SGX_2D_FMT_1555ARGB		0x00048000u
#define SGX_2D_FMT_565RGB		0x00050000u
#define SGX_2D_FMT_0888ARGB		0x00058000u
#define SGX_2D_FMT_8888ARGB		0x00060000u

/* Source offset, psb_reg.h:276-279: x in [23:12], y in [11:0]. The blit's
 * start and size words use the same split, psb_reg.h:355-371. */
#define SGX_2D_XY_MASK			0x00ffffffu
#define SGX_2D_COORD_MAX		0xfffu
#define SGX_2D_XY(x, y)			(((unsigned int)(x) << 12) | (unsigned int)(y))

/* The blit command word, psb_reg.h:297-341. */
#define SGX_2D_ROT_MASK			(3u << 25)
#define SGX_2D_ROT_NONE			(0u << 25)
#define SGX_2D_COPYORDER_MASK		(3u << 23)
#define SGX_2D_COPYORDER_TL2BR		(0u << 23)
#define SGX_2D_COPYORDER_BR2TL		(1u << 23)
#define SGX_2D_COPYORDER_TR2BL		(2u << 23)
#define SGX_2D_COPYORDER_BL2TR		(3u << 23)
#define SGX_2D_DSTCK_MASK		0x00600000u
#define SGX_2D_SRCCK_MASK		0x00180000u
#define SGX_2D_CLIP_ENABLE		0x00040000u
#define SGX_2D_ALPHA_ENABLE		0x00020000u
#define SGX_2D_USE_PAT			0x00010000u
#define SGX_2D_USE_FILL			0x00000000u
#define SGX_2D_ROP3B_SHIFT		8
#define SGX_2D_ROP3A_SHIFT		0
#define SGX_2D_BLIT_RESERVED		0x08000000u
/* work/twod-cursor/README.md: with only ROP3A set the blit is silently
 * consumed - the engine waits on a mask surface that is never bound. */
#define SGX_2D_ROP3(op)			(((unsigned int)(op) << SGX_2D_ROP3A_SHIFT) | \
					 ((unsigned int)(op) << SGX_2D_ROP3B_SHIFT))
#define SGX_2D_ROP_SRCCOPY		0xccu
#define SGX_2D_ROP_PATCOPY		0xf0u

/* One blit and its state, and the largest stream a submit may carry. Nine
 * dwords per copy - both surfaces re-described, offset, four for the blit -
 * gives a display server 1800 rectangles per ioctl. */
#define SGX_2D_MAX_DWORDS		16384u
/* What the kernel appends: a surface, a 1x1 fill of the sequence number
 * into its own page, FENCE and FLUSH. */
#define SGX_2D_TRAILER_DWORDS		8u

/* Bytes per pixel of a surface word's format, or 0 for a format the checker
 * does not let through: palettes and alpha-only need a PAL or MASK block
 * that is refused below, and the YUV layouts have no measured extent. */
static inline unsigned int sgx_2d_format_bpp(unsigned int fmt)
{
	switch (fmt & SGX_2D_SURF_FORMAT_MASK) {
	case SGX_2D_FMT_332RGB:
		return 1;
	case SGX_2D_FMT_4444ARGB:
	case SGX_2D_FMT_555RGB:
	case SGX_2D_FMT_1555ARGB:
	case SGX_2D_FMT_565RGB:
		return 2;
	case SGX_2D_FMT_0888ARGB:
	case SGX_2D_FMT_8888ARGB:
		return 4;
	default:
		return 0;
	}
}

/* Whether a ROP3 reads the source. The code's bit index is (P<<2)|(S<<1)|D
 * - SRCCOPY 0xcc sets exactly the S=1 bits - so it depends on S when the
 * S=1 half differs from the S=0 half. */
static inline int sgx_2d_rop_reads_src(unsigned int rop)
{
	return ((rop >> 2) & 0x33u) != (rop & 0x33u);
}

static inline unsigned int sgx_2d_surf_word(unsigned int bh, unsigned int fmt,
					    unsigned int stride)
{
	return bh | (fmt & SGX_2D_SURF_FORMAT_MASK) |
	       (stride & SGX_2D_SURF_STRIDE_MASK);
}

/*
 * A binding lookup the checker asks for every extent a blit touches: nonzero
 * if [va, va + size) lies wholly inside memory the caller may reach. The kernel
 * answers from the file's surface bindings; a test answers from a table.
 */
typedef int (*sgx_2d_range_fn)(void *priv, unsigned long long va,
			       unsigned long long size);

struct sgx_2d_report {
	unsigned int at;		/* dword index of the offending word */
	const char *why;
};

struct sgx_2d_surf_state {
	unsigned int fmt, bpp, stride;
	unsigned long long va;		/* base + offset, once set */
	int set;
};

/* The rectangle a blit walks, in pixels: for a copy order that runs backwards
 * the start names the far corner (pvr_copy() in xf86-video-gma500,
 * psbExaSuperCopy() at psb_accel.c:1000-1005). Returns 0 if it does not fit
 * the surface's rows or the 12-bit field. */
static inline int sgx_2d_rect(unsigned int order, unsigned int x,
			      unsigned int y, unsigned int w, unsigned int h,
			      unsigned int *x0, unsigned int *y0,
			      unsigned int *x1, unsigned int *y1)
{
	int xback = order == SGX_2D_COPYORDER_BR2TL ||
		    order == SGX_2D_COPYORDER_TR2BL;
	int yback = order == SGX_2D_COPYORDER_BR2TL ||
		    order == SGX_2D_COPYORDER_BL2TR;

	if (!w || !h || w > SGX_2D_COORD_MAX + 1u || h > SGX_2D_COORD_MAX + 1u)
		return 0;
	if (xback) {
		if (x < w - 1u)
			return 0;
		*x0 = x - (w - 1u);
		*x1 = x;
	} else {
		if (x + (w - 1u) > SGX_2D_COORD_MAX)
			return 0;
		*x0 = x;
		*x1 = x + (w - 1u);
	}
	if (yback) {
		if (y < h - 1u)
			return 0;
		*y0 = y - (h - 1u);
		*y1 = y;
	} else {
		if (y + (h - 1u) > SGX_2D_COORD_MAX)
			return 0;
		*y0 = y;
		*y1 = y + (h - 1u);
	}
	return 1;
}

/* The rows a rectangle spans, whole, held against the caller's bindings. Whole
 * rows rather than the pixels alone, because what the engine prefetches along
 * a row is not documented; every surface this driver allocates is a whole
 * number of rows. */
static inline int sgx_2d_extent_ok(const struct sgx_2d_surf_state *s,
				   unsigned int x1, unsigned int y0,
				   unsigned int y1, sgx_2d_range_fn ok,
				   void *priv)
{
	unsigned long long lo, hi;

	if ((unsigned long long)(x1 + 1u) * s->bpp > s->stride)
		return 0;
	lo = s->va + (unsigned long long)y0 * s->stride;
	hi = s->va + (unsigned long long)(y1 + 1u) * s->stride;
	return ok(priv, lo, hi - lo);
}

static inline int sgx_2d_refuse(struct sgx_2d_report *rep, unsigned int at,
				const char *why, int code)
{
	if (rep) {
		rep->at = at;
		rep->why = why;
	}
	return code;
}

/*
 * Check a stream. Zero means acceptable, -1 malformed (a block cut short, a
 * reserved bit set, a size of zero), 1 refused (a block the kernel does not
 * let userspace emit, a surface outside the caller's bindings, a blit that
 * reads a source that was never bound).
 *
 * Only blocks whose length is certain are parsed: DST_SURF and SRC_SURF (two
 * dwords), SRC_OFF, FENCE and FLUSH (one), and BLIT with USE_PAT clear (four:
 * command, fill colour, start, size). Every other block is refused, because a
 * block whose length is misjudged puts the parser out of step with the engine
 * - the fill colour of the next blit is then an address, which is exactly
 * what work/twod-cursor/README.md saw fault at 0x8eadb000. CLIP_BH in
 * particular does not take the two data words psb_reg.h suggests.
 *
 * base is the GPU address BIF_TWOD_REQ_BASE holds; a surface word carries
 * an offset from it. The sequence-number page the kernel appends is not the
 * stream's to name: the caller's range function refuses it.
 */
static inline int sgx_2d_check(const unsigned int *s, unsigned int n,
			       unsigned long long base, sgx_2d_range_fn ok,
			       void *priv, struct sgx_2d_report *rep)
{
	struct sgx_2d_surf_state dst = { 0, 0, 0, 0, 0 };
	struct sgx_2d_surf_state src = { 0, 0, 0, 0, 0 };
	unsigned int sx = 0, sy = 0;
	int src_off = 0;
	unsigned int i = 0;

	if (!s || !n || n > SGX_2D_MAX_DWORDS)
		return sgx_2d_refuse(rep, 0, "empty or oversized stream", -1);
	while (i < n) {
		unsigned int w = s[i];

		switch (w & SGX_2D_BH_MASK) {
		case SGX_2D_DST_SURF_BH:
		case SGX_2D_SRC_SURF_BH: {
			struct sgx_2d_surf_state *st =
				(w & SGX_2D_BH_MASK) == SGX_2D_DST_SURF_BH ?
				&dst : &src;
			unsigned int bpp = sgx_2d_format_bpp(w);
			unsigned int stride = w & SGX_2D_SURF_STRIDE_MASK;
			unsigned int addr;

			if (i + 2 > n)
				return sgx_2d_refuse(rep, i, "surface block cut short", -1);
			if (w & SGX_2D_SURF_RESERVED)
				return sgx_2d_refuse(rep, i, "reserved surface bits", -1);
			if (!bpp)
				return sgx_2d_refuse(rep, i, "surface format", 1);
			if (!stride || (stride & 3u) || stride < bpp)
				return sgx_2d_refuse(rep, i, "surface stride", -1);
			addr = s[i + 1];
			if (addr & ~SGX_2D_ADDR_MASK)
				return sgx_2d_refuse(rep, i + 1, "surface address bits", -1);
			st->fmt = w & SGX_2D_SURF_FORMAT_MASK;
			st->bpp = bpp;
			st->stride = stride;
			st->va = base + addr;
			st->set = 1;
			if (st == &src)
				src_off = 0;	/* a new source wants its offset */
			i += 2;
			break;
		}
		case SGX_2D_SRC_OFF_BH:
			if (w & ~(SGX_2D_BH_MASK | SGX_2D_XY_MASK))
				return sgx_2d_refuse(rep, i, "reserved offset bits", -1);
			sx = (w >> 12) & SGX_2D_COORD_MAX;
			sy = w & SGX_2D_COORD_MAX;
			src_off = 1;
			i += 1;
			break;
		case SGX_2D_FENCE_BH:
		case SGX_2D_FLUSH_BH:
			/* psb_reg.h:290: the low 28 bits are ignored, so they
			 * are required clear rather than left to mean something
			 * on another revision. */
			if (w & ~SGX_2D_BH_MASK)
				return sgx_2d_refuse(rep, i, "fence or flush data bits", -1);
			i += 1;
			break;
		case SGX_2D_BLIT_BH: {
			unsigned int rop = w & 0xffu;
			unsigned int order = w & SGX_2D_COPYORDER_MASK;
			unsigned int xy, wh, x0, y0, x1, y1;

			if (i + 4 > n)
				return sgx_2d_refuse(rep, i, "blit block cut short", -1);
			if (w & SGX_2D_BLIT_RESERVED)
				return sgx_2d_refuse(rep, i, "reserved blit bits", -1);
			/* Rotation swaps the source's extent; keying and
			 * blending need a CTRL block; clipping needs CLIP; a
			 * pattern needs PAT_SURF. None are let through, so the
			 * extent below is the whole of what the engine reads. */
			if (w & SGX_2D_ROT_MASK)
				return sgx_2d_refuse(rep, i, "rotation", 1);
			if (w & (SGX_2D_DSTCK_MASK | SGX_2D_SRCCK_MASK))
				return sgx_2d_refuse(rep, i, "colour key", 1);
			if (w & (SGX_2D_CLIP_ENABLE | SGX_2D_ALPHA_ENABLE))
				return sgx_2d_refuse(rep, i, "clip or alpha enable", 1);
			if (w & SGX_2D_USE_PAT)
				return sgx_2d_refuse(rep, i, "pattern surface", 1);
			if (((w >> SGX_2D_ROP3B_SHIFT) & 0xffu) != rop)
				return sgx_2d_refuse(rep, i, "rop halves differ", 1);
			xy = s[i + 2];
			wh = s[i + 3];
			if ((xy | wh) & ~SGX_2D_XY_MASK)
				return sgx_2d_refuse(rep, i + 2, "reserved rectangle bits", -1);
			if (!dst.set)
				return sgx_2d_refuse(rep, i, "blit before a destination", 1);
			if (!sgx_2d_rect(order, (xy >> 12) & SGX_2D_COORD_MAX,
					 xy & SGX_2D_COORD_MAX,
					 (wh >> 12) & SGX_2D_COORD_MAX,
					 wh & SGX_2D_COORD_MAX,
					 &x0, &y0, &x1, &y1))
				return sgx_2d_refuse(rep, i + 3, "rectangle", -1);
			if (!sgx_2d_extent_ok(&dst, x1, y0, y1, ok, priv))
				return sgx_2d_refuse(rep, i, "destination outside the caller's bindings", 1);
			if (sgx_2d_rop_reads_src(rop)) {
				if (!src.set || !src_off)
					return sgx_2d_refuse(rep, i, "source rop without a source and offset", 1);
				if (!sgx_2d_rect(order, sx, sy,
						 (wh >> 12) & SGX_2D_COORD_MAX,
						 wh & SGX_2D_COORD_MAX,
						 &x0, &y0, &x1, &y1))
					return sgx_2d_refuse(rep, i, "source rectangle", -1);
				if (!sgx_2d_extent_ok(&src, x1, y0, y1, ok, priv))
					return sgx_2d_refuse(rep, i, "source outside the caller's bindings", 1);
			}
			i += 4;
			break;
		}
		default:
			return sgx_2d_refuse(rep, i, "block type not accepted from userspace", 1);
		}
	}
	return 0;
}

/* The trailer the kernel appends: bind its own page as a 4-byte-stride
 * 8888 surface and fill one pixel with the sequence number, then FENCE and
 * FLUSH in the order pvr_copy() emits them. psb_blit_sequence() in the old
 * driver's psb_sgx.c:198 wrote its fence the same way. */
static inline void sgx_2d_trailer(unsigned int *w, unsigned int page_off,
				  unsigned int seq)
{
	w[0] = sgx_2d_surf_word(SGX_2D_DST_SURF_BH, SGX_2D_FMT_8888ARGB, 4u);
	w[1] = page_off & SGX_2D_ADDR_MASK;
	w[2] = SGX_2D_BLIT_BH | SGX_2D_ROT_NONE | SGX_2D_COPYORDER_TL2BR |
	       SGX_2D_USE_FILL | SGX_2D_ROP3(SGX_2D_ROP_PATCOPY);
	w[3] = seq;
	w[4] = SGX_2D_XY(0, 0);
	w[5] = SGX_2D_XY(1, 1);
	w[6] = SGX_2D_FENCE_BH;
	w[7] = SGX_2D_FLUSH_BH;
}

#endif /* _SGX_TWOD_H_ */
