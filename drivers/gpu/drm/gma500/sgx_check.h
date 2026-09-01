/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The two pieces of sgx_drv.c that are pure logic: which registers a submitted
 * stream may write, and where a binding is allowed to land. They live in a
 * header so the module and a host test can share them verbatim - the whitelist
 * is a security boundary, and testing it only once the hardware is wired up
 * would be leaving it untested for as long as that takes.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#ifndef _SGX_CHECK_H_
#define _SGX_CHECK_H_

/*
 * Register whitelist.
 *
 * A submitted stream is {offset, value} pairs, which is what the hardware
 * consumes, but an unchecked one lets userspace write any register on the
 * device. These ranges are not guessed: they are every register the frame
 * generators in tools/xpsb-open actually emit, enumerated and checked by
 * test/sgx_realframe_test.c so the list cannot quietly stop matching what a
 * working frame needs.
 *
 * An earlier version of this was three round ranges and was wrong in both
 * directions - it refused 0x0800, 0x0a5c-0x0a64 and 0x0cb0, which a real
 * raster stream writes, and it allowed the whole DPM block. That second part
 * mattered more: 0x062c is DPM_PAGE_TABLE, and pointing it somewhere wrong is
 * exactly the fault the out-of-memory work spent days on. The DPM belongs to
 * the kernel's scene logic and no submitted stream has any business there.
 */
static const struct { unsigned int first, last; } sgx_reg_ok[] = {
	{ 0x0204, 0x0250 },	/* TA: parameter base, vertex source, kick   */
	/* ISP and 3D, including the background object. Split around 0x0428,
	 * EUR_CR_ISP_START_RENDER: a stream that pulses it starts the render
	 * itself, before the scene is bound, and no real frame writes it -
	 * the kernel's kick sequence is the only place it belongs. */
	{ 0x0400, 0x0424 },
	{ 0x042c, 0x04dc },
	{ 0x0800, 0x0800 },
	{ 0x0a5c, 0x0a64 },
	{ 0x0cb0, 0x0cb0 },	/* BIF 3D flush, which the raster stream emits */
};

static inline int sgx_reg_allowed(unsigned int off)
{
	unsigned int i;

	if (off & 3)
		return 0;
	for (i = 0; i < sizeof sgx_reg_ok / sizeof sgx_reg_ok[0]; i++)
		if (off >= sgx_reg_ok[i].first && off <= sgx_reg_ok[i].last)
			return 1;
	return 0;
}

/* Nonzero if the stream is not acceptable: -1 if it is not whole {offset,value}
 * pairs, 1 if an offset is outside the whitelist, in which case *bad - when
 * given - is the dword index of that offset. Zero means acceptable. */
static inline int sgx_stream_bad_at(const unsigned int *s, unsigned int dwords,
				    unsigned int *bad)
{
	unsigned int i;

	if (dwords & 1)
		return -1;			/* not whole pairs */
	for (i = 0; i < dwords; i += 2)
		if (!sgx_reg_allowed(s[i])) {
			if (bad)
				*bad = i;
			return 1;
		}
	return 0;
}

/* Does [va, va+size) sit inside the window? */
static inline int sgx_in_window(unsigned long long va, unsigned long long size,
				unsigned long long start,
				unsigned long long wsize)
{
	if (!size)
		return 0;
	if (va < start)
		return 0;
	if (va + size < va)			/* wrap */
		return 0;
	return va + size <= start + wsize;
}

/* Do two bindings overlap? */
static inline int sgx_overlaps(unsigned long long a, unsigned long long alen,
			       unsigned long long b, unsigned long long blen)
{
	return a < b + blen && b < a + alen;
}

/* Reserved fields must be zero and unknown flags must be refused.
 *
 * Not a style rule. A field that is ignored today cannot be given a meaning
 * tomorrow: an old kernel accepts a new flag, ignores it, and does something
 * other than what the caller asked - silently. Refusing what is not understood
 * is what makes the interface extensible at all, and it is the first thing
 * asked of a new UAPI.
 */
static inline int sgx_flags_ok(unsigned int flags, unsigned int known)
{
	return (flags & ~known) == 0;
}

static inline int sgx_pad_ok(unsigned int pad)
{
	return pad == 0;
}

#endif /* _SGX_CHECK_H_ */
