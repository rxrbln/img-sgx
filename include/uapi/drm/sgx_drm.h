/* SPDX-License-Identifier: MIT */
/*
 * UAPI for a PowerVR SGX535 render node on Poulsbo, as a render side of the
 * existing gma500 display driver.
 *
 * This is a proposal, not a shipped interface. It is written against what the
 * hardware was measured to need - see MESA-DRI-GAPS.md and GL-IMPLEMENTATION.md
 * - and deliberately against what the 2008 psb driver did, in three places:
 *
 *   - No xhw round trip. psb pushed scene management into userspace and had
 *     the kernel ask it questions over a mailbox. The responder is open C now
 *     (tools/xpsb-open/xpsb_hw.c, ~900 lines), so it belongs in the kernel and
 *     userspace never sees a scene cookie.
 *
 *   - No relocations. A frame currently applies 77 TA and 16 raster
 *     relocations; userspace assigns GPU addresses itself here and the kernel
 *     only validates that a named object is mapped where the stream says.
 *     Relocation-based submit is an argument upstream would not accept.
 *
 *   - Real fences. dma_fence out of SUBMIT rather than the sequence numbers
 *     and psb_fence_wait of the old driver.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#ifndef _UAPI_SGX_DRM_H_
#define _UAPI_SGX_DRM_H_

/* One header, two contexts: the kernel has the real <drm/drm.h>, the host
 * tests have a stub. There used to be two copies of this file for that reason
 * and they had already drifted - SGX_VM_SCENE existed in one and not the
 * other. kernel/sgx_drm.h is a symlink to this now, so they cannot. */
#ifdef __KERNEL__
#include <drm/drm.h>
#else
#include "drm.h"
#endif

#if defined(__cplusplus)
extern "C" {
#endif

#define DRM_SGX_GEM_NEW			0x00
#define DRM_SGX_GEM_MAP			0x01
#define DRM_SGX_GEM_WAIT		0x02
#define DRM_SGX_VM_BIND			0x03
#define DRM_SGX_SUBMIT			0x04
#define DRM_SGX_GET_PARAM		0x05
#define DRM_SGX_USE_BASE		0x06
#define DRM_SGX_SCANOUT			0x07
#define DRM_SGX_WAIT			0x08
#define DRM_SGX_BLIT			0x09
#define DRM_SGX_VISTEST			0x0a

/*
 * A buffer object. Nothing here is SGX specific except the flags: the display
 * side of gma500 already has GEM, and a render node has to share it so a
 * scanout buffer can be rendered into without a copy.
 */
struct drm_sgx_gem_new {
	__u64 size;
	__u32 flags;
#define SGX_BO_SCANOUT		(1 << 0)	/* must satisfy the display stride */
#define SGX_BO_CPU_CACHED	(1 << 1)	/* the parameter heap is uncached */
	__u32 handle;				/* out */
};

struct drm_sgx_gem_map {
	__u32 handle;
	__u32 pad;
	__u64 offset;				/* out: mmap cookie */
};

struct drm_sgx_gem_wait {
	__u32 handle;
	__u32 flags;
	__s64 timeout_ns;
};

/*
 * Explicit address binding. Userspace picks the GPU address, which is what
 * lets the submit path be relocation free; the kernel programs the SGX MMU
 * (gma500 already has mmu.c) and refuses overlaps.
 *
 * The address space is not flat: the SGX takes its parameter heap, its render
 * targets and its PDS window through different requestors with different base
 * registers, so a binding names which one it is for.
 */
struct drm_sgx_vm_bind {
	__u32 handle;
	__u32 flags;
#define SGX_BIND_UNBIND		(1 << 0)
	__u64 gpu_va;
	__u64 offset;
	__u64 size;
	__u32 window;
#define SGX_VM_PARAM		0	/* the DPM parameter heap */
#define SGX_VM_PDS		1	/* heap, USSE and PDS programs */
#define SGX_VM_SURFACE		2	/* render targets, depth, textures */
#define SGX_VM_RASTGEOM		3
#define SGX_VM_SCENE		4	/* the scene and the DPM's own tables */
#define SGX_VM_COUNT		5	/* windows, so nothing hardcodes four */
	__u32 pad;
};

/*
 * One frame.
 *
 * The two register streams are what the hardware actually consumes: a TA
 * stream that binds the vertex source and starts the tiler, and a raster
 * stream that runs the 3D core over what the tiler binned. They are arrays of
 * {register offset, value} pairs, the same shape psb_reg_submit() took, and
 * the kernel validates every offset against a whitelist rather than trusting
 * them - that check does not exist in the old driver and is the reason its
 * submit path could not be upstreamed.
 *
 * There is no oom_cmds member. The out-of-memory recovery is the kernel's
 * business now: it owns the scene, and work/heap-probe plus the recovery in
 * xpsb_hw.c showed that getting it wrong loses geometry silently. Userspace
 * cannot be trusted with a path whose failure mode is a slightly wrong frame.
 */
struct drm_sgx_submit {
	__u64 ta_stream;			/* __u32 pairs */
	__u64 raster_stream;
	__u32 ta_stream_count;			/* in dwords, so 2 per pair */
	__u32 raster_stream_count;

	/* The out-of-memory command stream. The fire path branches on whether
	 * it was given one - scene_fire_common() sets the cookie's bit 31 only
	 * when num_oom_cmds is non-zero - so this is not optional decoration
	 * for a frame that never runs out: without it the DPM does not recycle
	 * parameter pages and an animation walks off the end of the heap. */
	__u64 oom_stream;
	__u32 oom_stream_count;
	__u32 oom_pad;

	__u64 bo_handles;			/* every object the frame touches */
	__u32 bo_count;
	__u32 flags;
/* The most handles one submit may name. A sanity bound rather than a hardware
 * one: the kernel copies the list with memdup_user() and nothing downstream is
 * sized by it. It was 64, which put the driver's texture budget at 48 and cost
 * ioquake3 a whole frame per swap when a scene sampled more than that. */
#define SGX_SUBMIT_MAX_HANDLES	256u
#define SGX_SUBMIT_NO_PRESENT	(1 << 0)
/* Ask for out_sync_fd. Without this no descriptor is created: the fire is
 * synchronous and the fence is signalled before it is handed out, so a caller
 * that does not wait on one was only leaking it. */
#define SGX_SUBMIT_FENCE_OUT	(1 << 1)
/* Come back once the render is fired rather than once it has ended, so the
 * caller can build the next frame while this one is on the core. Nothing about
 * the frame changes; what changes is who waits for it and when.
 *
 * The wait is not skipped, it is moved: the next submit drains it before it
 * reprograms anything, and DRM_IOCTL_SGX_WAIT is where userspace drains it
 * before it reads a surface back or overwrites state the render is still
 * reading. A caller that sets this and then writes into its heap, its shader
 * code or a bound texture without waiting is racing the core, and the
 * corruption that follows is its own. */
#define SGX_SUBMIT_DEFER_WAIT	(1 << 2)
/* This frame has objects armed for the ISP's visibility counters, so the
 * kernel has to harvest them when the render ends. The vendor's microkernel
 * takes the same flag through the kick - SGXMKIF_RENDERFLAGS_GETVISRESULTS,
 * "setting this flag will cause the uKernel to collect the visibility
 * results" (services4/include/sgx_mkif_client.h:54-57), set from
 * SGX_KICKTA_FLAGS_GETVISRESULTS in sgxkick_client.c:2338-2354 - and only
 * then runs the accumulate-and-clear at 3d.asm:714-776. A frame without it
 * arms no object, so the counters do not move and there is nothing to read.
 */
#define SGX_SUBMIT_VISTEST	(1 << 3)

/* Two samples a pixel in each axis - four in all, the only multisample mode
 * this core has. SGX_FEATURE_MSAA_2X_IN_X and SGX_FEATURE_MSAA_2X_IN_Y are
 * what would make a two-sample render target legal and the SGX535 block of
 * the vendor's sgxfeaturedefs.h defines neither, so there is no flag for one.
 *
 * The kernel needs this because it, not userspace, builds the scene: the
 * tail-pointer and region-header arrays hold one entry per sample tile, so a
 * multisampled scene needs four times as many of each. A frame that programs
 * EUR_CR_TE_AA without this flag would have the tiler write past the end of
 * the region array. */
#define SGX_SUBMIT_MSAA_2X2	(1 << 4)

	/* The render target's geometry, which the kernel needs to size the
	 * scene and the parameter heap - xpsb_scene_info() and
	 * dpm_param_pages(). Userspace does not get to pick the heap size:
	 * that estimate is what the recovery path depends on. */
	__u32 width, height;

	/* Must be -1. No path here waits on a fence before it fires, so a
	 * submit carrying one is refused rather than run out of the order the
	 * caller asked for. */
	__s32 in_sync_fd;
	/* Out, and only when SGX_SUBMIT_FENCE_OUT asked for one; -1 otherwise.
	 */
	__s32 out_sync_fd;
};

/*
 * USE base registers.
 *
 * A shader is fetched through one of thirteen base registers, and a PDS
 * program names the register and an offset within it rather than an address.
 * Those registers are a global hardware resource: a client that could write
 * them could redirect another client's code fetch, so they are not in the
 * submit whitelist and userspace cannot set them.
 *
 * Instead it asks. Given the address and size of some code and which data
 * master will run it, the kernel allocates or reuses a base register and
 * returns the register number and the offset within it - which is exactly what
 * a PDS program needs to encode. The assignment lasts for the file.
 */
struct drm_sgx_use_base {
	__u64 gpu_va;			/* where the code is */
	__u32 size;
	__u32 data_master;
/* The hardware's own encoding, which is not the obvious order: psb_regman.c
 * defaults every managed register to PIXEL by writing 1 into the field. The
 * kernel passes this value straight through to CR_USE_CODE_BASE, so naming
 * PIXEL 0 here would have selected VERTEX on the device. */
#define SGX_USE_DM_VERTEX	0
#define SGX_USE_DM_PIXEL	1
	__u32 reg;			/* out: 3..15 */
	__u32 offset;			/* out: gpu_va - the register's base */
};

/*
 * The console framebuffer, as a render target.
 *
 * The 3D core renders into the memory the display is already scanning out, so
 * a frame becomes visible without anything copying it. The kernel maps that
 * memory into the caller's address space at the render-target window and says
 * where and how big it is; there is no handle, because the buffer is the
 * driver's and userspace never gets to own it.
 */
struct drm_sgx_scanout {
	__u64 gpu_va;			/* out: where it was mapped */
	__u32 pitch;			/* out: bytes per row */
	__u32 width, height;		/* out */
	__u32 size;			/* out */
	__u32 pad;
};

/*
 * Drain the device: return once the render the last submit fired has ended.
 *
 * Only meaningful with SGX_SUBMIT_DEFER_WAIT, and cheap when nothing is
 * outstanding. There is no handle: the core runs one frame at a time, so
 * "the pending frame" is unambiguous and waiting for it is waiting for all of
 * it - the tiler, the render and the parameter-memory dealloc.
 */
struct drm_sgx_wait {
	__u32 flags;
	__u32 pad;
};

/*
 * The ISP's visibility counters, which are what an occlusion query counts.
 *
 * Eight of them, EUR_CR_ISP_VISTEST_VISIBLE0..7 (sgx535defs.h:1378-1415), and
 * on this core they are device registers and nothing else: the SGX535 feature
 * block does not define SGX_FEATURE_VISTEST_IN_MEMORY (sgxfeaturedefs.h:
 * 189-232), so there is no in-memory result the way later cores have. A
 * submitted stream is register writes and userspace cannot read a register, so
 * the counter has to be read on this side and handed back - which is why this
 * is an ioctl of its own rather than a field somewhere. It cannot be a field
 * in DRM_IOCTL_SGX_WAIT either: that one is DRM_IOW and giving it an output
 * changes its command number, which would break every existing caller.
 *
 * What comes back is an accumulator per counter, not the register. The kernel
 * reads all eight when a render armed with SGX_SUBMIT_VISTEST ends, adds them
 * into these, and clears the registers - which is exactly what the vendor's
 * microkernel does per render (3d.asm:714-776, the read-add-write into the
 * client's eight-dword buffer followed by the all-eight CLEAR write at :767).
 * Accumulating is not optional there and is not optional here: on SGX535 the
 * client's SGX_KICKTA_FLAGS_DISABLE_ACCUMVISRESULTS is ignored and the flag is
 * always set (sgxkick_client.c:2344-2351), and the accumulate runs "after
 * every render including SPM partial renders" (3d.asm:1170-1191). A query that
 * spans a frame split therefore still counts every part of itself.
 *
 * The accumulators are per open file and never reset. A caller reads them
 * before it arms a query and again after, and the difference is that query's
 * count - which is also what lets several queries share one file without a
 * reset racing between them.
 */
#define SGX_VISTEST_REGS	8

struct drm_sgx_vistest {
	__u32 flags;
/* Drain a deferred render before reading, so the counts include the frame the
 * last submit fired. Without it the read is a snapshot of what has landed. */
#define SGX_VISTEST_WAIT	(1 << 0)
	/* Out: this file still has a render outstanding, so a count that has
	 * not landed yet is missing from what follows. Always zero when
	 * SGX_VISTEST_WAIT was asked for and the drain succeeded. */
	__u32 pending;
	__u64 count[SGX_VISTEST_REGS];		/* out */
};

/*
 * A 2D job: copies and solid fills on the SGX535's 2D block, which is a
 * separate engine from the 3D pipeline - no scene, no shaders, no tiler.
 *
 * The stream is the engine's own command format, block headers as __u32
 * dwords (driver/gma500/sgx_twod.h), and the kernel checks every block before
 * it writes one to the slave port: only surfaces, a source offset, blits,
 * fences and flushes are accepted, and every surface address - an offset from
 * BIF_TWOD_REQ_BASE, which is the surface window's start - has to fall inside
 * a binding this file made. A stream is not a register write: nothing in it
 * can reach a register, so the whitelist in sgx_check.h does not grow.
 *
 * Synchronous. The engine runs behind the same lock as the 3D core and shares
 * its page-directory register, so a blit drains any render still on the core
 * first and has finished when the ioctl returns; the next submit therefore
 * sees what it wrote, and it saw what the render before it wrote. A fence is
 * handed out already signalled, like the submit's.
 */
struct drm_sgx_blit {
	__u64 stream;				/* __u32 dwords */
	__u32 stream_count;			/* in dwords */
	__u32 flags;
#define SGX_BLIT_FENCE_OUT	(1 << 0)
/* Come back once the stream is on the engine rather than once the engine has
 * run it, so the caller can carry on while it works. The wait is not skipped,
 * it is moved: the kernel drains it wherever it drains a deferred render - at
 * the head of the next submit, in VM_BIND before an address can change under
 * the engine, in GEM_WAIT and in DRM_IOCTL_SGX_WAIT, which is where userspace
 * drains it before reading a surface. A caller that sets this and then reads
 * or rebinds without waiting is racing the engine. Refused together with
 * SGX_BLIT_FENCE_OUT: that fence is handed out signalled. */
#define SGX_BLIT_DEFER_WAIT	(1 << 1)
	__u64 bo_handles;			/* every object the stream touches */
	__u32 bo_count;
	__u32 pad;
	__s32 in_sync_fd;			/* must be -1 */
	__s32 out_sync_fd;			/* out, with SGX_BLIT_FENCE_OUT */
};

/*
 * Parameters. Kept small on purpose: anything userspace can derive, it should.
 */
struct drm_sgx_get_param {
	__u32 param;
/* EUR_CR_CORE_REVISION as the hardware reports it: designer in bits 31:24,
 * major 23:16, minor 15:8, maintenance 7:0. SGX535 rev 1.2.1 is 0x00010201. */
#define SGX_PARAM_CORE_ID	0
#define SGX_PARAM_CORE_CLOCK	1	/* 200 MHz, from the message bus */
#define SGX_PARAM_VM_START	2	/* per-window, index in value */
#define SGX_PARAM_VM_SIZE	3
/* The GPU address BIF_TWOD_REQ_BASE holds; a 2D surface word carries an
 * offset from it, 28 bits wide. Refused by a kernel without the 2D path,
 * which is how userspace learns it has none. */
#define SGX_PARAM_TWOD_BASE	4
	__u32 index;
	__u64 value;				/* in for index, out for value */
};

#define DRM_IOCTL_SGX_GEM_NEW	 DRM_IOWR(DRM_COMMAND_BASE + DRM_SGX_GEM_NEW,   struct drm_sgx_gem_new)
#define DRM_IOCTL_SGX_GEM_MAP	 DRM_IOWR(DRM_COMMAND_BASE + DRM_SGX_GEM_MAP,   struct drm_sgx_gem_map)
#define DRM_IOCTL_SGX_GEM_WAIT	 DRM_IOW (DRM_COMMAND_BASE + DRM_SGX_GEM_WAIT,  struct drm_sgx_gem_wait)
#define DRM_IOCTL_SGX_VM_BIND	 DRM_IOW (DRM_COMMAND_BASE + DRM_SGX_VM_BIND,   struct drm_sgx_vm_bind)
#define DRM_IOCTL_SGX_SUBMIT	 DRM_IOWR(DRM_COMMAND_BASE + DRM_SGX_SUBMIT,    struct drm_sgx_submit)
#define DRM_IOCTL_SGX_GET_PARAM	 DRM_IOWR(DRM_COMMAND_BASE + DRM_SGX_GET_PARAM, struct drm_sgx_get_param)
#define DRM_IOCTL_SGX_USE_BASE	 DRM_IOWR(DRM_COMMAND_BASE + DRM_SGX_USE_BASE,  struct drm_sgx_use_base)
#define DRM_IOCTL_SGX_SCANOUT	 DRM_IOWR(DRM_COMMAND_BASE + DRM_SGX_SCANOUT,   struct drm_sgx_scanout)
#define DRM_IOCTL_SGX_WAIT	 DRM_IOW (DRM_COMMAND_BASE + DRM_SGX_WAIT,      struct drm_sgx_wait)
#define DRM_IOCTL_SGX_BLIT	 DRM_IOWR(DRM_COMMAND_BASE + DRM_SGX_BLIT,      struct drm_sgx_blit)
#define DRM_IOCTL_SGX_VISTEST	 DRM_IOWR(DRM_COMMAND_BASE + DRM_SGX_VISTEST,   struct drm_sgx_vistest)

#if defined(__cplusplus)
}
#endif

#endif /* _UAPI_SGX_DRM_H_ */
