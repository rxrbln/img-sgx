/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The MSVDX/VXD video decoder, inside gma500.
 *
 * gma500 owns the PCI device and the register windows; this drives the third
 * one. The decoder is not a command-stream engine - the host loads firmware
 * onto an MTX core and then only ever posts messages to it - so almost all of
 * this file is bring-up, a ring, and validation of the addresses a message
 * hands the firmware.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#ifndef _MSVDX_H_
#define _MSVDX_H_

#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/wait.h>

#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>

#include "sgx_mmu.h"

/*
 * The decoder's address space.
 *
 * Its own, not the SGX's: the two blocks have separate MMUs and the page
 * directory travels in the message. The layout keeps clear of every SGX window
 * (0x30000000, 0x40000000, 0x80000000) so that a later driver which does share
 * one directory between the two engines is a change of owner, not of address.
 *
 * The RENDEC buffers are the driver's and sit below the user window, because
 * their addresses go into device registers once and must therefore mean the
 * same thing in every directory the firmware is ever pointed at.
 */
#define MSVDX_VM_RENDEC_A	0x4f000000ull
#define MSVDX_VM_RENDEC_B	0x4f400000ull
#define MSVDX_VM_USER_START	0x50000000ull
#define MSVDX_VM_USER_SIZE	0x10000000ull

/*
 * Which standards DECODE will accept, as 1 << MSVDX_STD_*.
 *
 * Empty. The message layer is established for every standard the block can do
 * - it is the same message - but the per-slice command stream the message
 * points at is not, for any of them, in any source in this tree. Filling this
 * in means establishing that stream, not relaxing this constant.
 */
#define MSVDX_STANDARDS_SUPPORTED	0u

struct msvdx_binding {
	struct list_head head;
	struct drm_gem_object *obj;
	u64 gpu_va;
	u64 offset;
	u64 size;
	bool read_only;
};

/* One address space, per file, for the same reason the SGX's is: a render node
 * is opened by several unprivileged clients and one of them must not be able
 * to name another's picture. */
struct msvdx_file {
	struct list_head head;
	struct drm_file *file;
	struct mutex lock;
	struct sgx_mmu mmu;
	struct list_head bindings;
	bool rendec_bound;
};

struct msvdx_device {
	struct drm_device *ddev;
	void __iomem *regs;

	struct mutex lock;		/* one message at a time on the ring */
	bool hw_up;
	bool fw_loaded;
	u8 rev;

	/* RENDEC command-expansion buffers. The block writes them itself; the
	 * host only says where they are and how big. */
	struct drm_gem_object *ccb0;
	struct drm_gem_object *ccb1;

	u32 fence_next;

	struct mutex files_lock;
	struct list_head files;
};

int msvdx_init(struct drm_device *dev);
void msvdx_fini(struct drm_device *dev);
void msvdx_file_release(struct drm_device *dev, struct drm_file *file);

int msvdx_ioctl_get_param(struct drm_device *dev, void *data,
			  struct drm_file *file);
int msvdx_ioctl_vm_bind(struct drm_device *dev, void *data,
			struct drm_file *file);
int msvdx_ioctl_ping(struct drm_device *dev, void *data,
		     struct drm_file *file);
int msvdx_ioctl_decode(struct drm_device *dev, void *data,
		       struct drm_file *file);

#endif /* _MSVDX_H_ */
