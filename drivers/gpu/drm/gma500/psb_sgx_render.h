/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The 3D core's render interface, inside gma500.
 *
 * gma500 owns the PCI device, the register mapping and the drm_device; this is
 * the part of it that drives the SGX and exposes a render node. Keeping the two
 * in one driver is what lets a machine run the display and the 3D core at the
 * same time - two modules cannot both bind the device.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#ifndef _PSB_SGX_RENDER_H_
#define _PSB_SGX_RENDER_H_

#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>

#include "sgx_init.h"
#include "sgx_scene.h"
#include "sgx_use.h"

struct sgx_device {
	struct drm_device *ddev;	/* gma500's, not ours */
	void __iomem *regs;	/* the mapping gma500 published; not ours */

	/* One set of hardware registers, so one submit at a time. Two frames
	 * interleaved would each program the DPM out from under the other. */
	struct mutex fire_lock;
	struct sgx_scene_env scene;

	u8 vopt[SGX_VOPT_N];	/* the core's errata workarounds */
	u32 use_ctrl;		/* what sgx_hw_init() settled on */
	bool hw_up;

	spinlock_t fence_lock;
	u64 fence_ctx;
	u64 fence_seqno;

	/* The DPM's heap load is a handshake with no matching teardown, so the
	 * state it leaves outlives the client that made it and accumulates:
	 * eight or so clients in and the tiler stops finishing. Resetting the
	 * core once the last one has gone is what keeps that from being the
	 * caller's problem. */
	/* What a clean cold init leaves behind, so a recovery can put it back:
	 * the DPM's allocation mode and the ISP control bit a partial render
	 * clears. sgxtri keeps the same two as alloc_mode0 and isp_ctrl0. */
	u32 alloc_mode0, isp_ctrl0;

	struct pci_dev *pdev;		/* NULL on the auxiliary path */
	unsigned int open_count;
	u64 frames;		/* submits since the core came up */
	bool dpm_dirty;
};

int psb_sgx_init(struct drm_device *dev);
void psb_sgx_fini(struct drm_device *dev);
/* The render node's interface; nothing in it touches the display, so every
 * entry is DRM_RENDER_ALLOW. */
extern const struct drm_ioctl_desc psb_sgx_ioctls[];

/* drm_driver is const, so the count has to be a constant too. The definition
 * carries a BUILD_BUG_ON against ARRAY_SIZE, so the two cannot drift. */
#define PSB_SGX_NUM_IOCTLS	8
int psb_sgx_open(struct drm_device *dev, struct drm_file *file);
void psb_sgx_postclose(struct drm_device *dev, struct drm_file *file);

#endif
