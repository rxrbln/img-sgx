/* The host/firmware message ring on MSVDX, and the messages that go over it.
 *
 * The host never programs a decode register directly. It writes fixed-layout
 * messages into a circular buffer in the VEC's local RAM - which is mapped
 * into the MSVDX MMIO window, so a "register" write at 0x2cc0..0x2fff is a
 * write into that RAM - bumps a write index, and kicks the MTX. The firmware
 * answers on a second buffer in the same area and raises the MTX interrupt.
 *
 * This is pure arithmetic and byte layout, so it lives in a header the module
 * and a host test share verbatim, the way sgx_check.h does. Every offset,
 * mask and message id is transcribed from the Poulsbo-era GPL driver,
 * upstream/src/psb-kernel-source_4.42.0-0ubuntu2~1010um5/psb-kernel-source/
 * psb_msvdx.h - the release that shipped against this machine's msvdx_fw.bin.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _MSVDX_MSG_H_
#define _MSVDX_MSG_H_

/* The communication area (psb_msvdx.h:194-218). Both rings hold 100 words;
 * the area ends at 0x3000 and the vendor header has a #error on it. */
#define MSVDX_COMMS_SIGNATURE_VALUE	0xa5a5a5a5u
#define MSVDX_NUM_WORDS_HOST_BUF	100
#define MSVDX_NUM_WORDS_MTX_BUF		100

#define MSVDX_COMMS_AREA_ADDR		0x02cc0

#define MSVDX_COMMS_FW_STATUS		(MSVDX_COMMS_AREA_ADDR - 0x10)
#define MSVDX_COMMS_SCRATCH		(MSVDX_COMMS_AREA_ADDR - 0x08)
#define MSVDX_COMMS_MSG_COUNTER		(MSVDX_COMMS_AREA_ADDR - 0x04)
#define MSVDX_COMMS_SIGNATURE		(MSVDX_COMMS_AREA_ADDR + 0x00)
#define MSVDX_COMMS_TO_HOST_BUF_SIZE	(MSVDX_COMMS_AREA_ADDR + 0x04)
#define MSVDX_COMMS_TO_HOST_RD_INDEX	(MSVDX_COMMS_AREA_ADDR + 0x08)
#define MSVDX_COMMS_TO_HOST_WRT_INDEX	(MSVDX_COMMS_AREA_ADDR + 0x0c)
#define MSVDX_COMMS_TO_MTX_BUF_SIZE	(MSVDX_COMMS_AREA_ADDR + 0x10)
#define MSVDX_COMMS_TO_MTX_RD_INDEX	(MSVDX_COMMS_AREA_ADDR + 0x14)
#define MSVDX_COMMS_OFFSET_FLAGS	(MSVDX_COMMS_AREA_ADDR + 0x18)
#define MSVDX_COMMS_TO_MTX_WRT_INDEX	(MSVDX_COMMS_AREA_ADDR + 0x1c)
#define MSVDX_COMMS_TO_HOST_BUF		(MSVDX_COMMS_AREA_ADDR + 0x20)
#define MSVDX_COMMS_TO_MTX_BUF		(MSVDX_COMMS_TO_HOST_BUF +	\
					 (MSVDX_NUM_WORDS_HOST_BUF << 2))
#define MSVDX_COMMS_AREA_END		(MSVDX_COMMS_TO_MTX_BUF +	\
					 (MSVDX_NUM_WORDS_MTX_BUF << 2))

/* MSVDX_COMMS_FW_STATUS: the firmware says nothing is on the hardware
 * (psb_msvdx.h:74). Only meaningful together with an empty to-MTX ring. */
#define MSVDX_FW_STATUS_HW_IDLE		0x00000001u

/* Message ids (psb_msvdx.h:280-326, enum at 298-326). 0x80 starts host->MTX, 0xc0 MTX->host. */
#define MSVDX_MSGID_PADDING		0x00
#define MSVDX_MSGID_INIT		0x80
#define MSVDX_MSGID_RENDER		0x81
#define MSVDX_MSGID_DEBLOCK		0x82
#define MSVDX_MSGID_OOLD		0x83
#define MSVDX_MSGID_TEST1		0x84
#define MSVDX_MSGID_TEST2		0x85
#define MSVDX_MSGID_RENDER_MC_INTERRUPT	0x86
#define MSVDX_MSGID_CMD_COMPLETED	0xc0
#define MSVDX_MSGID_CMD_COMPLETED_BATCH	0xc1
#define MSVDX_MSGID_DEBLOCK_REQUIRED	0xc2
#define MSVDX_MSGID_TEST_RESPONCE	0xc3
#define MSVDX_MSGID_ACK			0xc4
#define MSVDX_MSGID_CMD_FAILED		0xc5
#define MSVDX_MSGID_CMD_UNSUPPORTED	0xc6
#define MSVDX_MSGID_CMD_HW_PANIC	0xc7

/* Message sizes in bytes (psb_msvdx.h:292, 330, 420, 454, 496, 522). A generic
 * message's first byte is its own size and its second its id, which is how the
 * ring is walked without knowing the message. */
#define MSVDX_PADMSG_SIZE		2
#define MSVDX_RENDER_MSG_SIZE		32
#define MSVDX_CMD_COMPLETED_SIZE	12
#define MSVDX_CMD_FAILED_SIZE		12
#define MSVDX_DEBLOCK_REQUIRED_SIZE	8
#define MSVDX_HW_PANIC_SIZE		12

/* FW_VA_RENDER, flags word: ask the firmware to raise the host interrupt when
 * this command completes. It comes back in the completion's flags, and the
 * vendor driver treats its presence there as "the hardware is free again"
 * (psb_msvdx.h:59, psb_msvdx.c:530-535). */
#define MSVDX_RENDER_HOST_INT		0x00004000u

/* The MMU page-directory word carries a request in its low bit: the address is
 * 4 KiB aligned, so bit 0 is free, and setting it asks the firmware to
 * invalidate the decoder's translation cache before it starts
 * (psb_msvdx.c:131-141). */
#define MSVDX_MMUPTD_INVALIDATE		0x00000001u

/* BUFFER_SIZE is twelve bits (psb_msvdx.h:348-354). */
#define MSVDX_RENDER_BUFFER_SIZE_MAX	0x0fffu

/*
 * The render message, as the caller describes it.
 *
 * Everything here is established as a field: its offset, width and mask are in
 * the vendor header. What is *not* established for this revision is what two
 * of them have to contain - operating_mode's codec encoding, and the layout of
 * the linked-list DMA chain lldma_va points at. Those are the caller's
 * problem, and driver/gma500/msvdx.c refuses a message whose lldma_va does not
 * fall inside a binding rather than letting the decoder walk into a fault.
 */
struct msvdx_render_params {
	unsigned int	buffer_size;	/* words of LLDMA payload; 12 bits */
	unsigned int	mmu_ptd;	/* page directory, bit 0 = invalidate */
	unsigned int	lldma_va;	/* device VA of the LLDMA chain */
	unsigned int	context;	/* firmware-side stream context id */
	unsigned int	fence;		/* echoed in the completion */
	unsigned int	operating_mode;	/* VEC/VDMC mode word */
	unsigned int	first_mb_in_slice;
	unsigned int	last_mb_in_frame;
	unsigned int	flags;
};

/* Generic header accessors. The ring is words, the header is bytes, and the
 * device is little-endian as the host is. */
static inline unsigned int msvdx_msg_size(const unsigned int *msg)
{
	return msg[0] & 0xffu;
}

static inline unsigned int msvdx_msg_id(const unsigned int *msg)
{
	return (msg[0] >> 8) & 0xffu;
}

static inline unsigned int msvdx_msg_words(unsigned int bytes)
{
	return (bytes + 3) / 4;
}

/* Build a padding message that fills the tail of the ring. The vendor sends
 * one whenever a real message would wrap (psb_msvdx.c:358-377). */
static inline void msvdx_pad_msg_build(unsigned int *msg, unsigned int bytes)
{
	msg[0] = (bytes & 0xffu) | (MSVDX_MSGID_PADDING << 8);
	msg[1] = 0;
}

/*
 * Build FW_VA_RENDER into eight words.
 *
 * Returns 0, or -1 if a field does not fit the width the hardware gives it -
 * a truncated macroblock count or buffer size decodes the wrong picture, so it
 * is refused here rather than masked.
 */
static inline int msvdx_render_msg_build(unsigned int *msg,
					 const struct msvdx_render_params *p)
{
	if (p->buffer_size > MSVDX_RENDER_BUFFER_SIZE_MAX)
		return -1;
	if (p->first_mb_in_slice > 0xffffu || p->last_mb_in_frame > 0xffffu)
		return -1;
	if (p->lldma_va & 3u)			/* ALIGNMENT (4) */
		return -1;

	msg[0] = (MSVDX_RENDER_MSG_SIZE & 0xffu) |
		 (MSVDX_MSGID_RENDER << 8) |
		 ((p->buffer_size & MSVDX_RENDER_BUFFER_SIZE_MAX) << 16);
	msg[1] = p->mmu_ptd;
	msg[2] = p->lldma_va;
	msg[3] = p->context;
	msg[4] = p->fence;
	msg[5] = p->operating_mode;
	msg[6] = (p->first_mb_in_slice & 0xffffu) |
		 ((p->last_mb_in_frame & 0xffffu) << 16);
	msg[7] = p->flags;
	return 0;
}

/* Build FW_VA_TEST1: header only. The firmware answers, which is the cheapest
 * proof that both rings, the kick and the interrupt all work. */
static inline void msvdx_test_msg_build(unsigned int *msg)
{
	msg[0] = (4u & 0xffu) | (MSVDX_MSGID_TEST1 << 8);
}

/* Completion and failure readers (psb_msvdx.h:420-520). */
static inline unsigned int msvdx_completed_fence(const unsigned int *msg)
{
	return msg[1];
}

static inline unsigned int msvdx_completed_flags(const unsigned int *msg)
{
	return msg[2];
}

static inline unsigned int msvdx_failed_fence(const unsigned int *msg)
{
	return msg[1];
}

static inline unsigned int msvdx_failed_irqstatus(const unsigned int *msg)
{
	return msg[2];
}

static inline unsigned int msvdx_deblock_required_context(const unsigned int *msg)
{
	return msg[1];
}

/*
 * Ring arithmetic, from psb_mtx_send() (psb_msvdx.c:329-404).
 *
 * words_free is the vendor's formula. The strict comparison in
 * msvdx_ring_fits() is not: the vendor lets a message fill the ring exactly,
 * after which the write index equals the read index and the firmware cannot
 * tell a full ring from an empty one. One word is left unused instead.
 */
static inline unsigned int msvdx_ring_words_free(unsigned int rd,
						 unsigned int wr,
						 unsigned int size)
{
	return wr >= rd ? size - (wr - rd) : rd - wr;
}

static inline int msvdx_ring_fits(unsigned int rd, unsigned int wr,
				  unsigned int size, unsigned int words)
{
	return words < msvdx_ring_words_free(rd, wr, size);
}

/* Words of padding needed before a message of this length may be written, or
 * zero when it does not wrap. */
static inline unsigned int msvdx_ring_pad_words(unsigned int wr,
						unsigned int size,
						unsigned int words)
{
	return wr + words > size ? size - wr : 0;
}

/*
 * The firmware image.
 *
 * msvdx_fw.bin is four header words followed by text and data, both counted in
 * 32-bit words (psb_msvdxinit.c:41-47, 237-276). This machine's copy is
 * version 2, 0xb19 text words and 0x416 data words linked at 0x82882c80, which
 * is 15564 bytes - the size recorded in BINARY-STACK-INVENTORY.md.
 */
struct msvdx_fw_header {
	unsigned int ver;
	unsigned int text_size;
	unsigned int data_size;
	unsigned int data_location;
};

#define MSVDX_FW_VERSION	0x02
/* The MTX data window's base; the image's link address must be inside it. Same
 * number as msvdx_reg.h's, repeated so this header stands alone for the host
 * test (psb_msvdx.h:104). */
#define MSVDX_MTX_DATA_BASE_CHECK	0x82880000u

/* Nonzero if the image is not one this driver may upload. Size is checked
 * against the header's own counts, which is what stops a truncated or
 * substituted file from being written into the MTX. */
static inline int msvdx_fw_header_bad(const struct msvdx_fw_header *h,
				      unsigned long size)
{
	unsigned long want;

	if (size < sizeof(*h))
		return 1;
	if (h->ver != MSVDX_FW_VERSION)
		return 1;
	/* Both counts are word counts and the sum must not overflow the
	 * unsigned long the caller measured the file with. */
	if (h->text_size > (1u << 24) || h->data_size > (1u << 24))
		return 1;
	want = sizeof(*h) + 4ul * h->text_size + 4ul * h->data_size;
	if (want != size)
		return 1;
	if (h->data_location < MSVDX_MTX_DATA_BASE_CHECK)
		return 1;
	return 0;
}

#endif /* _MSVDX_MSG_H_ */
