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
 * Register whitelist. A submitted stream is {offset, value} pairs, which is
 * what the hardware consumes, but an unchecked one lets userspace write any
 * register on the device - the MMU directory base and the soft reset included.
 * These three ranges are what a frame legitimately touches, taken from what
 * tools/xpsb-open actually programs:
 *
 *   0x0200-0x02ff  TA: parameter base, vertex source, kick
 *   0x0400-0x04ff  ISP and the 3D core, including the ISP background object
 *   0x0600-0x06ff  DPM: page table, allocation mode, request, mode
 *
 * Everything else is refused, including the BIF at 0x0c00 and the clock and
 * reset control below 0x0200.
 */
static inline int sgx_reg_allowed(unsigned int off)
{
	if (off & 3)
		return 0;
	return (off >= 0x0200 && off <= 0x02ff) ||
	       (off >= 0x0400 && off <= 0x04ff) ||
	       (off >= 0x0600 && off <= 0x06ff);
}

/* Returns 0, or the index of the first offset that is not allowed. */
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

#endif /* _SGX_CHECK_H_ */
