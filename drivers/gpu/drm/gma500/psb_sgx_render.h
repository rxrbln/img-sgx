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

#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/ktime.h>

#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>

#include "msvdx_drm.h"
#include "sgx_init.h"
#include "sgx_scene.h"
#include "sgx_scenectx.h"
#include "sgx_use.h"

struct sgx_scene;
struct sgx_file;

struct sgx_device {
	struct drm_device *ddev;	/* gma500's, not ours */
	void __iomem *regs;	/* the mapping gma500 published; not ours */

	/* One set of hardware registers, so one submit at a time. Two frames
	 * interleaved would each program the DPM out from under the other. */
	struct mutex fire_lock;
	struct sgx_scene_env scene;
	/* Which call sites drained a pending render, per timing window */
	struct { u16 line; u32 n; } drain[16];

	u8 vopt[SGX_VOPT_N];	/* the core's errata workarounds */
	u32 use_ctrl;		/* what sgx_hw_init() settled on */
	u32 core_rev;		/* EUR_CR_CORE_REVISION, read at probe */
	bool hw_up;

	spinlock_t fence_lock;
	u64 fence_ctx;
	u64 fence_seqno;

	/* Completion events delivered by the interrupt handler instead of
	 * polled. gma_sgx_interrupt() records every bit it acknowledges here
	 * and wakes the waiter, because acknowledging one is what takes it out
	 * of EVENT_STATUS - a poll that ran afterwards would never see it.
	 * event_irq_mask is what the driver asked the hardware to raise a line
	 * for; a waiter for anything outside it still polls. */
	wait_queue_head_t event_wq;
	spinlock_t event_lock;
	u32 event_pending;
	u32 event_irq_mask;
	u64 irq_events;		/* waits ended by the interrupt */
	u64 poll_events;	/* waits ended by the status re-read */
	/* Invalidates where the BIF never retired its outstanding reads. Not
	 * zero means the drain is not doing what it is there for, and the
	 * invalidate is landing on a directory cache that is still being
	 * refilled from the directory being replaced. */
	u64 bif_drain_timeouts;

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
	/* GTT held by every client's SGX_BO_SCANOUT objects together. The GTT
	 * is the display's, an object holds its share for life, and a render
	 * client can ask for one per call - so it is budgeted. */
	atomic64_t scanout_gtt;
	u64 frames;		/* submits since the core came up */
	bool dpm_dirty;

	/* Recovering the core is itself a reset of blocks that may still be
	 * mastering, so doing it once a frame - which is what a client that
	 * exhausts parameter memory every frame provokes - locks the machine
	 * hard. Count consecutive failures and stop submitting instead. */
	unsigned int stalls;
	u64 recoveries;		/* partial renders since the core came up */
	u64 t_rec0;		/* recoveries at the start of the timing window */
	unsigned long t_ovl0;	/* overlaps at the start of the timing window */

	/* The DPM's heap load is device-wide, not per file. It is a handshake
	 * carrying SGX_H_MEM_FLAG_INIT that the hardware accepts once per
	 * power-on, so a second client re-issuing it is refused - which is
	 * what stopped a GL client from running alongside the X server's own
	 * context. One load serves every file: the page directory is re-armed
	 * per submit, so the heap the DPM holds resolves to the submitting
	 * client's own pages. */
	bool dpm_loaded;
	/* The part's two hardware scene contexts, least-recently-used the way
	 * psb_schedule.c does: a scene keeps the context it last fired on if
	 * nothing took it in the meantime, and a scene that needs one takes
	 * the least recently returned. Pinning a context per file put the
	 * server on one and every client on the other.
	 *
	 * A context whose render has been fired and not waited for belongs to
	 * that render until the wait: the DPM is still deallocating that
	 * scene's parameter pages in it. sgx_scene_ctx says how many of the
	 * two to use. */
	struct sgx_ctx_pool ctx;
	/* Every open file. A recovery resets the core for all of them, so the
	 * per-file scene state it cannot reach has to be cleared for all of
	 * them too. */
	struct list_head files;
	/* Submit timing, averaged over a run of frames. */
	u64 t_pre, t_ta, t_ras;
	s64 t_ras_min, t_ras_max;
	unsigned int t_n;

	/* A render that was fired and not waited for.
	 *
	 * The core runs one frame at a time, so there is at most one, and it
	 * belongs to the device rather than to the file that fired it: the
	 * thread that comes back for it is whichever one takes fire_lock next,
	 * and that may be another client. Everything the wait needs is here
	 * because the submit that recorded it has long returned. */
	struct {
		bool active;
		struct sgx_file *sf;
		struct sgx_scene *sc;
		int ctx;		/* the hardware scene context it holds */
		u32 rca;
		u32 w, h;
		ktime_t t_in, t_ta, t_ras;
		/* SGX_SUBMIT_VISTEST: the frame armed objects for the ISP's
		 * visibility counters, so the wait harvests them. */
		bool vistest;
		u32 seq;		/* its number among all renders fired */
		/* sgx_perf_group: the counters as the render was fired */
		u32 perf0[13];
	} pend;
	/* The counter deltas summed over the timing window, and the group
	 * EUR_CR_PERF selects */
	u64 perf_sum[13];
	int perf_sel;
	u32 perf_win;
	/* Renders fired, and the last one known to have ended - advanced by
	 * the interrupt as well as by a wait, so a display flip can ask from
	 * interrupt context whether the buffer it shows is finished. */
	u32 kick_seq;
	atomic_t done_seq;

	u32 dpm_pages;
	u32 dpm_cookie[16];

	/* The parameter heap and the DPM's page table, owned by the device
	 * rather than by a client.
	 *
	 * They have to be: the load is one handshake per boot, and what it
	 * hands the DPM is one heap described by one table. A per-client heap
	 * meant the second client had different pages behind the same address
	 * and a page table the load never filled, so its tiler walked into
	 * nothing - which is why a run only ever meant anything on a freshly
	 * booted machine. One heap, bound into every client's address space at
	 * the same place, is what makes the single load serve them all. */
	struct drm_gem_object *param_obj;
	u64 param_va, param_size;
	struct drm_gem_object *dpm_pt_obj;
	u64 dpm_pt_va, dpm_pt_size;

	/* With sgx_heap_per_client the two above are unused and each file
	 * carries its own pair. The registers are still device-wide, so the
	 * device tracks whose heap they currently describe and the submit
	 * re-loads them when that is not the submitting client's.
	 *
	 * dpm_pt_seed is a copy of the DPM page table as the one INIT
	 * handshake left it. The hardware takes that handshake once per
	 * power-on, so a later client's table cannot be filled by repeating
	 * it - it is seeded from this instead. */
	struct sgx_file *dpm_owner;
	void *dpm_pt_seed;
	size_t dpm_pt_seed_size;

	/* An empty page directory, installed when a file closes so the BIF
	 * never holds one that has been freed. */
	u32 *null_pd;
	unsigned long null_pd_phys;

	/* The 2D block: the sequence number its last job wrote, and counts. */
	u32 twod_seq;
	/* Calls counts every entry into the ioctl, jobs only the ones the
	 * engine ran. The two were one number, and a report of "0 jobs" then
	 * meant either that nothing had asked or that everything asked had
	 * been refused - which are opposite diagnoses. */
	u64 twod_calls, twod_refused;
	u64 twod_jobs, twod_dwords, twod_us, twod_stalls;
	/* A job that was pushed and not waited for. One record, because the
	 * engine consumes streams in order: waiting for the newest sequence
	 * is waiting for every job behind it. The file is here because the
	 * page the sequence lands in is that file's. */
	struct {
		bool active;
		struct sgx_file *sf;
		u32 seq;
		ktime_t t0;
	} twod_pend;
};

int psb_sgx_init(struct drm_device *dev);
void psb_sgx_fini(struct drm_device *dev);
/* A system resume: the island lost power, so the core is brought back up and
 * the DPM marked unloaded. Without it dpm_loaded stays true over a suspend and
 * every frame afterwards faults. */
void psb_sgx_resume(struct sgx_device *sgx);
/* A system suspend: wait out a render the last submit left on the core. */
void psb_sgx_suspend(struct sgx_device *sgx);
/* Wait out the render and 2D work still in flight; renders publish no
 * pending fence, so this is what a scanout of their output must wait on. */
void psb_sgx_wait_rendered(struct sgx_device *sgx);
/* The number of the last render fired, and whether the render of that number
 * has ended; the second is safe in interrupt context. */
u32 psb_sgx_kick_seq(struct sgx_device *sgx);
bool psb_sgx_render_done(struct sgx_device *sgx, u32 seq);
/* From the SGX interrupt: the events it acknowledged. */
void psb_sgx_irq_events(struct sgx_device *sgx, u32 ack);
/* The render node's interface; nothing in it touches the display, so every
 * entry is DRM_RENDER_ALLOW. */
extern const struct drm_ioctl_desc psb_sgx_ioctls[];

/* drm_driver is const, so the count has to be a constant too. The definition
 * carries a BUILD_BUG_ON against ARRAY_SIZE, so the two cannot drift.
 *
 * DRM_IOCTL_DEF_DRV indexes by command number, so this is one past the highest
 * one defined, not the number of entries: the SGX's own run to the visibility
 * test at 0x0a, the video decoder's start at 0x10, and the slots between are
 * NULL, which drm_ioctl() refuses with -EINVAL. */
#define PSB_SGX_NUM_IOCTLS	(DRM_MSVDX_DECODE + 1)
int psb_sgx_open(struct drm_device *dev, struct drm_file *file);
void psb_sgx_postclose(struct drm_device *dev, struct drm_file *file);

#endif
