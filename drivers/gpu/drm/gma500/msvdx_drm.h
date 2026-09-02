/* SPDX-License-Identifier: MIT */
/*
 * UAPI for the MSVDX/VXD video decoder on Poulsbo, on the same render node as
 * the SGX.
 *
 * The decoder is a firmware-driven block: the host allocates the buffers a
 * picture needs, maps them into the decoder's address space, and posts one
 * FW_VA_RENDER message per slice. There is no register stream, so there is no
 * register whitelist here; what has to be validated instead is that every
 * device address the message hands the firmware falls inside a binding this
 * file made, because the firmware dereferences all of them.
 *
 * The decoder has its own page directory, not the SGX's: the two blocks have
 * separate MMUs and the page-directory address travels in the message rather
 * than in a register the host owns. So this carries its own VM_BIND, and GEM
 * handles - which are per file, not per engine - come from DRM_IOCTL_SGX_GEM_NEW.
 *
 * DECODE refuses anything it cannot honestly program. That is deliberate and
 * is the whole shape of this interface: a wrong picture and a refusal are not
 * equally good outcomes, and the fields whose encoding is not established for
 * this revision are named in work/feat-msvdx/README.md rather than filled with
 * a captured constant.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#ifndef _UAPI_MSVDX_DRM_H_
#define _UAPI_MSVDX_DRM_H_

#ifdef __KERNEL__
#include <drm/drm.h>
#else
#include "drm.h"
#endif

#if defined(__cplusplus)
extern "C" {
#endif

/* Numbered above the SGX's 0x00..0x09 so the two engines share one table
 * without either having to renumber. */
#define DRM_MSVDX_GET_PARAM		0x10
#define DRM_MSVDX_VM_BIND		0x11
#define DRM_MSVDX_PING			0x12
#define DRM_MSVDX_DECODE		0x13

/*
 * Bind a GEM object into the decoder's address space at an address userspace
 * picks, the same relocation-free contract the SGX side uses.
 */
struct drm_msvdx_vm_bind {
	__u32 handle;
	__u32 flags;
#define MSVDX_BIND_UNBIND	(1 << 0)
/* The firmware only reads it - slice data, the LLDMA chain, reference
 * pictures. Without this the mapping is writable, which the output surface and
 * the macroblock-parameter buffer need. */
#define MSVDX_BIND_READ_ONLY	(1 << 1)
	__u64 gpu_va;
	__u64 offset;
	__u64 size;
};

/*
 * Ask the firmware to answer. Sends FW_VA_TEST1 and returns the id of the
 * message that came back.
 *
 * This exists because every part of the path below a decode - the firmware
 * being alive, both rings, the write-index kick, the MTX interrupt, the
 * message pump - can be proved without programming a single decode field, and
 * proving them separately is what keeps a silent decoder from being three
 * possible faults at once.
 */
struct drm_msvdx_ping {
	__u32 timeout_ms;
	__u32 reply_id;			/* out: MSVDX_MSGID_* */
	__u32 flags;			/* must be 0 */
	__u32 pad;
};

/*
 * One slice.
 *
 * A picture is one or more of these; the firmware accumulates them and signals
 * completion on the one whose last_mb_in_frame it has reached. Every address
 * is a device address in this file's decoder address space.
 */
struct drm_msvdx_decode {
	__u64 bo_handles;		/* every object the slice touches */
	__u32 bo_count;
	__u32 flags;			/* must be 0 */

	/* The linked-list DMA chain the firmware walks to fetch this slice's
	 * command and bitstream data, and its length in 32-bit words. Both
	 * fields are established - offset 0x08 and the twelve-bit field at
	 * 0x02 of FW_VA_RENDER - but the layout of what lldma_gpu_va points at
	 * is not, for this revision, in any source in this tree. The kernel
	 * therefore checks it is bound and passes it through; it cannot check
	 * that it is well formed. */
	__u64 lldma_gpu_va;
	__u32 lldma_words;

	/* FW_VA_RENDER's OPERATING_MODE word, which selects the standard and
	 * the VEC/VDMC configuration. Its encoding is not established here.
	 * Zero is refused: a decode with no operating mode is not a decode. */
	__u32 operating_mode;

	__u32 first_mb_in_slice;
	__u32 last_mb_in_frame;
	/* The firmware's stream context. It appears in FW_VA_RENDER at 0x0c
	 * and comes back in FW_VA_DEBLOCK_REQUIRED; nothing establishes how a
	 * host is meant to allocate one, so the kernel treats it as opaque and
	 * only requires that it stay constant across a picture. */
	__u32 context;
	__u32 timeout_ms;

	/* Which standard this slice is, so the kernel can refuse one it has no
	 * established programming for rather than handing the firmware a mode
	 * word nobody has justified. */
	__u32 standard;
#define MSVDX_STD_MPEG2		0
#define MSVDX_STD_MPEG4		1
#define MSVDX_STD_H264		2
#define MSVDX_STD_VC1		3
	__u32 pad;

	__u32 status;			/* out: MSVDX_DECODE_* */
#define MSVDX_DECODE_COMPLETED	0
#define MSVDX_DECODE_FAILED	1	/* VA_MSGID_CMD_FAILED */
#define MSVDX_DECODE_PANIC	2	/* VA_MSGID_CMD_HW_PANIC */
#define MSVDX_DECODE_TIMEOUT	3
	__u32 fw_msg_id;		/* out: the message that came back */
	__u32 irq_status;		/* out: on failure, the firmware's copy */
	__u32 pad2;
};

struct drm_msvdx_get_param {
	__u32 param;
/* The PCI revision, which decides the device-node flag set the firmware is
 * started with: 0x5 is D0, 0x6 and up D1. */
#define MSVDX_PARAM_REVISION	0
#define MSVDX_PARAM_FW_LOADED	1
/* A bitmask of 1 << MSVDX_STD_*: the standards this driver will accept in a
 * DECODE. It is not what the silicon can do - it is what has been established
 * well enough to program without guessing, and it is currently empty. A
 * userspace that decides what to offer by asking cannot promise a decode this
 * kernel would refuse. */
#define MSVDX_PARAM_STANDARDS	2
#define MSVDX_PARAM_VM_START	3
#define MSVDX_PARAM_VM_SIZE	4
	__u32 pad;
	__u64 value;			/* out */
};

#define DRM_IOCTL_MSVDX_GET_PARAM DRM_IOWR(DRM_COMMAND_BASE + DRM_MSVDX_GET_PARAM, struct drm_msvdx_get_param)
#define DRM_IOCTL_MSVDX_VM_BIND	  DRM_IOW (DRM_COMMAND_BASE + DRM_MSVDX_VM_BIND,   struct drm_msvdx_vm_bind)
#define DRM_IOCTL_MSVDX_PING	  DRM_IOWR(DRM_COMMAND_BASE + DRM_MSVDX_PING,      struct drm_msvdx_ping)
#define DRM_IOCTL_MSVDX_DECODE	  DRM_IOWR(DRM_COMMAND_BASE + DRM_MSVDX_DECODE,    struct drm_msvdx_decode)

#if defined(__cplusplus)
}
#endif

#endif /* _UAPI_MSVDX_DRM_H_ */
