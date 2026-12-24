// SPDX-License-Identifier: GPL-2.0-only
/*
 * PowerVR SGX535 render node for Poulsbo.
 *
 * This is the kernel half of the interface in driver/uapi/sgx_drm.h. It is not
 * a working driver: nothing here touches the SGX yet. What it does implement is
 * the parts that have to be right before the hardware logic is worth moving in
 * - object lifetime, the address space, and the validation the old psb driver
 * never had - so that the UAPI can be exercised and argued with rather than
 * frozen on paper.
 *
 * Deliberately different from psb in three ways, each for a reason measured in
 * this project rather than assumed:
 *
 *   - Userspace assigns GPU addresses through VM_BIND and the kernel validates
 *     them. psb applied 77 TA and 16 raster relocations per frame.
 *   - Every register offset in a submitted stream is checked against a
 *     whitelist. psb submitted whatever userspace wrote.
 *   - The scene and the out-of-memory recovery stay in the kernel, so there is
 *     no oom_cmds and no scene cookie in the UAPI. That recovery drops geometry
 *     silently when it is wrong, which is not a failure mode to delegate.
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/rbtree.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include <drm/drm_drv.h>
#include "psb_drv.h"
#include "psb_irq.h"
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_cache.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include <drm/drm_auth.h>

#include "sgx_drm.h"
#include "msvdx.h"
#include "msvdx_drm.h"
#include <asm/cacheflush.h>
#include <linux/dma-fence.h>
#include <linux/dma-resv.h>
#include <linux/file.h>

#include <drm/drm_print.h>
#include <linux/sync_file.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/jiffies.h>
#include <linux/wait.h>


#include "sgx_check.h"
#include "sgx_mmu.h"
#include "sgx_kick.h"
#include "sgx_scene.h"
#include "sgx_cookie.h"
#include "sgx_fire.h"
#include "sgx_heap.h"
#include "sgx_init.h"
#include "sgx_use.h"
#include "sgx_twod.h"
#include "gem.h"

/* Where the driver's own structures live inside the scene window. These are
 * the addresses tools/baremetal/sgxtri.c uses and renders with. */
/* PDS_EXEC_BASE is the start of the PDS window's 256 MiB region, not the
 * window start: sgxtri programs PSB_MEM_PDS_START, one page below the
 * first binding at 0x20010000. */
#define SGX_PDS_EXEC_VA		0x20000000u
#define SGX_SCENE_VA		0x40800000ull
/* Scenes in a file's pool sit a slot apart. A slot has to hold the largest
 * scene the cookie can describe, which is a megabyte at 4096x4096. */
#define SGX_SCENE_SLOT_SPAN	0x00400000ull
#define SGX_SCENES_PER_FILE	2
#define SGX_DPM_PT_VA		0x41000000ull
/* The out-of-memory resume programs a page table of its own, separate from
 * both the scene and the DPM's. sgxtri puts it at the same address
 * (GPU_OOM_PT, sgxtri.c:2690) and gives it one page; the DPM writes 17
 * eight-byte region records into it. */
/* The parameter heap, owned by the device. Sixty-four megabytes mapped, of
 * which the DPM is told a quarter - the same ratio the heap was allocated at
 * when userspace still owned it, which leaves the tiler headroom to overrun
 * into. The start must not move: the DPM indexes pages from the base of the
 * 256 MiB region. */
#define SGX_PARAM_VA		0x31000000ull
#define SGX_PARAM_BYTES		(64ull << 20)

#define SGX_OOM_PT_VA		0x40700000ull
#define SGX_OOM_PT_BYTES	0x88u

/* Where the 2D block's requests are based.
 *
 * A megabyte below the surface window, which is where a client's bindings
 * start, so offset 0 of the 2D address space is a page no client can name and
 * the driver owns. It used to be the surface window's own start - the address
 * the Gallium context binds every render target at - and that was wrong in
 * both directions: the engine touches offset 0 of its window, so the driver
 * had to map something there, and the page it mapped aliased whatever the
 * client had at 0x80000000. A render aimed at a target that was not bound
 * then landed in the driver's page and was lost without a fault.
 *
 * BIF_TWOD_REQ_BASE takes an address in 1 MiB units (sgx535defs.h:3005) and
 * is the 2D requestor's alone - the 3D data masters offset through
 * BIF_3D_REQ_BASE and PDS_EXEC_BASE - so moving it cannot reach the 3D path.
 * The 28-bit offset field still covers 0x80000000 to 0x8ff00000, which is
 * every address the winsys allocates surfaces at. */
#define SGX_TWOD_BASE_VA	0x7ff00000ull

/* The DPM's page table is indexed by the heap page's index inside its 256 MiB
 * region, so it has to reach the last page the heap occupies - and not extend
 * past it. sgxtri sizes it exactly that way (frame_ta_mem_load): first index
 * plus page count, times the entry width. A table larger than the heap gives
 * the DPM entries for pages that do not exist, and the tiler then faults on a
 * page index of 0xffff. */
/* Sizing it any larger is not harmless: the table's extent is what bounds the
 * DPM, so a table with room for pages the heap does not have gets them
 * allocated, and the tiler then writes past the end of the heap with nothing
 * mapped there and no out-of-memory event - the DPM believed it had the room.
 * sgxtri's frame_ta_mem_load() sizes it the same way. */
#define SGX_DPM_PT_ENTRY_BYTES	32u
#define SGX_DPM_PT_REGION_MASK	0x0fffffffull

static u64 sgx_dpm_pt_bytes(u64 param_va, u32 mapped_pages)
{
	u64 first = (param_va & SGX_DPM_PT_REGION_MASK) >> 12;

	return PAGE_ALIGN((first + mapped_pages) * SGX_DPM_PT_ENTRY_BYTES);
}

/* What the DPM is told it has, which is not the whole bound heap.
 *
 * sgxtri maps four times its estimate and hands the DPM the estimate alone;
 * the rest is headroom the tiler can overrun into and the out-of-memory path
 * can grow into. Mapping exactly what the DPM is told means any overrun lands
 * on nothing mapped, and the tiler faults with no out-of-memory event, because
 * from the DPM's side there was room. Same constants as
 * gallium/sgx_context.h. */
#define SGX_DPM_RESERVE_PAGES	0x600u
/* Userspace maps this many times what the DPM is told, so the tiler has room
 * to overrun; the same ratio bounds what the DPM may be given here. Kept in
 * step with gallium/sgx_context.h. */
#define SGX_DPM_CAP_MULTIPLIER	4u
#define SGX_DPM_MIN_WORK_PAGES	0x41u
#define SGX_DPM_BYTES_PER_MTILE	4096u
#define SGX_DPM_BYTES_PER_PRIM	256u
#define SGX_DPM_PRIM_SPREAD	4u
#define SGX_DPM_MAX_PRIMS	4096u

/* Time the parts of a submit and report the average every 64 frames. */
/* Reset the ISP before every render. A ZLS format change needs one; doing it
 * per frame is what this measures. */
/* Map the scanout cached for the GPU, as it always was. Off-screen buffers are
 * mapped uncached, and rendering into them is an order of magnitude quicker. */
static bool sgx_scanout_cached = true;
module_param_named(sgx_scanout_cached, sgx_scanout_cached, bool, 0644);

/* Passes a register poll spins before it sleeps. Reads of these registers are
 * uncached and a render is tens of milliseconds, so a long wait spends the
 * whole of it on the bus; the default is held high because the DPM's heap load
 * is a handshake that fails if it sleeps. Tunable so a render-only workload
 * can be measured against it without a rebuild. */
static unsigned int sgx_poll_spin = SGX_POLL_SPIN_MAX;
module_param_named(sgx_poll_spin, sgx_poll_spin, uint, 0644);
MODULE_PARM_DESC(sgx_poll_spin,
		 "passes a register poll spins before it sleeps");

/* The completion waits get their own budget. A render is milliseconds long, so
 * spinning a handshake's worth of uncached reads out on the bus only takes the
 * core away from the client that is drawing the next frame. */
static unsigned int sgx_evt_spin = SGX_EVENT_SPIN_MAX;
module_param_named(sgx_evt_spin, sgx_evt_spin, uint, 0644);
MODULE_PARM_DESC(sgx_evt_spin,
		 "passes a completion wait spins before it sleeps");

/* How much graphics translation table a render node's clients may hold in
 * SGX_BO_SCANOUT objects between them. The GTT is a few megabytes the display
 * engine has to share, psb_gem_create() takes an object's share of it for the
 * object's whole life, and an unprivileged client can ask for one per call -
 * so without a bound a client can starve the display of a framebuffer. */
static unsigned int sgx_scanout_gtt_mb = 32;
module_param_named(sgx_scanout_gtt_mb, sgx_scanout_gtt_mb, uint, 0644);
MODULE_PARM_DESC(sgx_scanout_gtt_mb,
	"GTT megabytes all render clients together may hold in scanout objects (0 refuses them)");

static bool sgx_isp_reset = true;
module_param_named(sgx_isp_reset, sgx_isp_reset, bool, 0644);

/* Make an ordinary pass reuse the depth its predecessor stored instead of
 * starting every tile at the background depth. A bitmask so each half can be
 * measured on its own: 1 arms the DPM's Z load/store the way a recovery does,
 * 2 logs the region headers the tiler wrote, 4 sets
 * EURASIA_REGIONHEADER0_ZLOADENABLE in them - the hardware's only per-region
 * depth load switch, and one the command stream cannot reach because the
 * tiler writes those headers itself. */
static unsigned int sgx_zls;
module_param_named(sgx_zls, sgx_zls, uint, 0644);
MODULE_PARM_DESC(sgx_zls,
	"1 DPM Z load/store on ordinary submits, 2 log region headers, 4 set their Z load bit");

#define SGX_ZLS_DPM		1u
#define SGX_ZLS_LOG_RGN		2u
#define SGX_ZLS_MARK_RGN	4u
#define SGX_ZLS_BASE_TILED	8u
#define SGX_ZLS_BASE_LINEAR	16u

/* GPU address of the depth surface, for the two region-header ZLS base
 * layouts above. Only a probe: the address belongs in the submit, not in a
 * parameter. */
static unsigned int sgx_zls_base;
module_param_named(sgx_zls_base, sgx_zls_base, uint, 0644);

/* Mask-plane accumulation across partial renders - the vendor's SPM. A partial
 * render stores the ISP's mask plane beside the depth and stencil it already
 * stores, and every later partial render of the same macro tile, and the render
 * that finishes the scene, load it back; without it a tile the previous partial
 * render did not cover is indistinguishable from one it did.
 *
 * Off by default and refusable, because getting a partial render wrong locks
 * the part hard enough to need a power cycle. A bitmask so the store and the
 * load can be measured apart, which is the lesson of the two-level ZLS enable:
 * 1 stores the plane, 2 loads it, 4 makes the partial render process empty
 * regions the way the vendor's does. Nothing here invents a store or a load -
 * see sgx_spm_store()/sgx_spm_load() in sgx_scene.h - so a client whose ZLSCTL
 * asks for neither is unaffected whatever this is set to. */
static unsigned int sgx_spm;
module_param_named(sgx_spm, sgx_spm, uint, 0644);
MODULE_PARM_DESC(sgx_spm,
	"partial-render mask plane: 1 store it, 2 load it back, 4 process empty regions (default 0, off)");

/* Region headers are twelve bytes: dword 0 carries the position, the macro
 * tile and the load/store bits, dword 1 the control base, dword 2 the ZLS
 * base. sgx_scene_info() puts the array at cookie[7] with one entry per
 * parameter tile - four or sixteen per macro tile, by cookie[0]. */
#define SGX_RH_DWORDS		3u
#define SGX_RH_ZLOADENABLE	0x20000000u
#define SGX_RH_ZSTOREENABLE	0x40000000u

static bool sgx_timing;
module_param_named(sgx_timing, sgx_timing, bool, 0644);

static bool sgx_regdump;
module_param_named(sgx_regdump, sgx_regdump, bool, 0644);

/* Only dump for a submit of this width, so the frame under test is caught
 * rather than whichever one the server happened to fire next. */
static unsigned int sgx_regdump_w;
module_param_named(sgx_regdump_w, sgx_regdump_w, uint, 0644);

static bool sgx_bif_flush = true;
module_param_named(sgx_bif_flush, sgx_bif_flush, bool, 0644);

/* Give each client its own parameter heap and its own DPM page table, at the
 * addresses every client sees, instead of one heap shared by all of them.
 *
 * Off by default because the switch has never run on hardware: it re-issues
 * the DPM's register load without the INIT handshake, and a DPM that does not
 * take it fires a tiler at a free list that describes another client's pages,
 * which locks the core hard enough to need a power cycle. On, the isolation
 * argument in work/audit-kernel-fixes/README.md holds; off, it does not. */
static bool sgx_heap_per_client;
/* Read-only after load. A client that bound a shared heap and one that bound
 * its own cannot both be right about who owns the DPM, so the mode cannot
 * change while clients exist; each file latches it at its first bind anyway. */
module_param_named(sgx_heap_per_client, sgx_heap_per_client, bool, 0444);
MODULE_PARM_DESC(sgx_heap_per_client,
	"one parameter heap per client rather than one shared by all of them");

/* Pause the BIF and wait out its outstanding reads around an invalidate, the
 * way the vendor's microkernel does on a running core. */
static bool sgx_bif_pause = true;
module_param_named(sgx_bif_pause, sgx_bif_pause, bool, 0644);

/* Microseconds. The vendor polls to MAX_HW_TIME_US; a BIF that has not
 * retired its reads in a millisecond is not going to. */
#define SGX_BIF_DRAIN_TRIES	1000u

static bool sgx_pte_watch;
module_param_named(sgx_pte_watch, sgx_pte_watch, bool, 0644);

static bool sgx_dpm_watch;
module_param_named(sgx_dpm_watch, sgx_dpm_watch, bool, 0644);
MODULE_PARM_DESC(sgx_dpm_watch,
	"log the DPM's counters and what the frame before left in the scene");

static unsigned int sgx_dpm_prims = SGX_DPM_MAX_PRIMS;
module_param_named(sgx_dpm_prims, sgx_dpm_prims, uint, 0644);
MODULE_PARM_DESC(dpm_prims,
	"primitives the DPM heap estimate is sized for (0 uses the bound heap)");

static u32 sgx_dpm_pages(u32 mtiles, u32 bound_pages)
{
	u64 work = (u64)mtiles * SGX_DPM_BYTES_PER_MTILE +
		   (u64)sgx_dpm_prims * SGX_DPM_BYTES_PER_PRIM *
		   SGX_DPM_PRIM_SPREAD;
	u32 pages = (u32)((work + 4095u) >> 12);

	if (!sgx_dpm_prims)
		return bound_pages;

	if (pages < SGX_DPM_MIN_WORK_PAGES)
		pages = SGX_DPM_MIN_WORK_PAGES;
	pages += SGX_DPM_RESERVE_PAGES;
	return pages;
}

#undef DRIVER_NAME
#undef DRIVER_DESC
#define DRIVER_NAME	"sgx"
#define DRIVER_DESC	"PowerVR SGX535 render node"

/* The four address windows the SGX reaches through different requestors, each
 * with its own base register. They are not one flat space, so a binding says
 * which it is for and the kernel keeps them apart. Values follow the layout
 * tools/baremetal/sgxtri.c drives the hardware with. */
static const struct {
	u64 start, size;
	const char *name;
} sgx_windows[] = {
	/* Moved up to make room below it. Nothing programs this window's start
	 * into a base register - the parameter heap's address is handed to the
	 * DPM explicitly - so it is free to sit anywhere the page tables cover. */
	/* The size is not a round number and must not be trimmed to one. The
	 * DPM indexes the heap by page index inside the 256 MiB region and
	 * wraps at 0xffff, reaching that page whether the heap owns it or not.
	 * A base of 0x31000000 puts the first page at index 0x1000, so the
	 * window has to run all the way to 0x40000000 for index 0xffff to have
	 * RAM behind it. At 0x0ee00000 it stopped at index 0xfdff and every
	 * frame that reached the wrap faulted at 0x3ffff000 with no
	 * out-of-memory event, because from the DPM's side there was room.
	 * 0x40000000 is where the scene window starts, so nothing is lost. */
	[SGX_VM_PARAM]    = { 0x31000000ull, 0x0ee00000ull, "parameter heap" },
	/* Two of each: a context builds a frame into whichever set of heap and
	 * USSE buffer the part is not still reading. The region PDS_EXEC_BASE
	 * covers runs 256 MiB, so the window can grow to 32 MiB freely. */
	[SGX_VM_PDS]      = { 0x20010000ull, 0x01ff0000ull, "heap, USSE, PDS" },
	/* The fixed context objects - target, depth and the two texture units
	 * - sit at the bottom of this window and reserve eighty megabytes of
	 * it between them, so only the top forty-eight were left for
	 * everything a client allocates. Quake 3 ran out of textures there.
	 * Nothing sits above this window, and the addresses are only ever
	 * reached through BIF_TWOD_REQ_BASE, so it can simply be longer. */
	[SGX_VM_SURFACE]  = { 0x80000000ull, 0x20000000ull, "render targets" },
	/* Sixteen megabytes, which is what the 24-bit offset fields the
	 * relocations write can reach from BIF_3D_REQ_BASE. It was one, and a
	 * megabyte is also the size of a single display-list buffer, so a GL
	 * client's first allocation was refused and it could not draw. The
	 * start must not move: the hardware subtracts the base register from
	 * those offsets. */
	[SGX_VM_RASTGEOM] = { 0x30000000ull, 0x01000000ull, "raster geometry" },
	/* The scene is not in the parameter window. sgxtri puts the scene at
	 * 0x40800000, the DPM's page table at 0x41000000 and the out-of-memory
	 * resume's private table at 0x40700000, all separate from the
	 * parameter heap at 0x30100000 - and a submit needs both. Four windows
	 * could not express that. */
	[SGX_VM_SCENE]    = { 0x40000000ull, 0x02000000ull, "scene and DPM tables" },
};

/* The widest window, which is the largest object that could ever be bound. */
static u64 sgx_vm_max_object_bytes(void)
{
	u64 max = 0;
	unsigned int w;

	for (w = 0; w < ARRAY_SIZE(sgx_windows); w++)
		if (sgx_windows[w].size > max)
			max = sgx_windows[w].size;
	return max;
}

/* The address space is per *file*, not per device.
 *
 * A render node is meant to be opened by several unprivileged clients at once.
 * One address space shared between them means one client's bind can collide
 * with another's, and one client can name an address another client bound -
 * which is the whole isolation property a render node is supposed to have.
 * This was device-wide until it was noticed; nothing in the host tests could
 * see it, because they open one file.
 */
/* One scene of a file's pool. The cookie persists across frames because the
 * fire path writes back into dwords 13 to 15 - the allocation context and
 * whether headroom came back - and rebuilding it every submit threw that away,
 * so the DPM treated each frame as a fresh scene and never reused a page.
 *
 * The scene and the DPM's page table are the driver's, not the caller's: the
 * cookie is built here from the render target size, so the memory it describes
 * belongs here too, and userspace naming them would let it name two objects
 * the kernel has to trust. */
struct sgx_scene {
	u32 cookie[SGX_C_COOKIE_DWORDS];
	u32 w, h;
	u32 samples;			/* along one axis, 1 or 2 */
	u32 need, clear_start, clear_pages;
	void *cpu;		/* mapped, so the region array can be cleared */
	struct drm_gem_object *obj;
	u64 va, size;
	int ctx;			/* the context it last fired on, or -1 */
	bool cleared;			/* its region array is already zero */
};

struct sgx_file {
	/* Every open file, so a recovery can reach them all. The register
	 * reset is core-wide; the scene state it does not reach is per file,
	 * and clearing only the one whose frame failed left every other
	 * client's next frame taking the partial-render branch. */
	struct list_head node;
	struct mutex vm_lock;
	struct rb_root vm[ARRAY_SIZE(sgx_windows)];
	struct sgx_mmu mmu;

	/* A pool of scenes cycled a frame at a time, as psb_scene.c does:
	 * consecutive frames land in different scene buffers, so one is not
	 * being rebuilt while the hardware still has the other. */
	struct sgx_scene scenes[SGX_SCENES_PER_FILE];
	unsigned int cur_scene;
	/* The private table the out-of-memory resume swaps the DPM onto, and
	 * its mapping. Both were left unset, so the resume programmed a page
	 * table at address zero - which is the fault the recovery used to end
	 * in (sgxtri.c:3980-3985 records the same bug on the bare-metal
	 * side). */
	/* Whether the device's shared parameter heap and DPM page table have
	 * been bound into this client's address space yet. */
	bool shared_bound;

	/* This client's own parameter heap and DPM page table, when
	 * sgx_heap_per_client is on. Bound at the same addresses the shared
	 * pair uses, so nothing above the MMU changes; what changes is which
	 * pages are behind them. */
	struct drm_gem_object *heap_obj;
	struct drm_gem_object *heap_pt_obj;
	u32 heap_cookie[16];
	bool heap_ready;
	bool heap_private;	/* the mode this file bound under */

	/* GTT this file's SGX_BO_SCANOUT objects hold, given back at close. */
	atomic64_t scanout_gtt;

	struct drm_gem_object *oom_pt_obj;
	u64 oom_pt_va;
	void *oom_pt_cpu;

	/* The page the 2D block writes its sequence number into, one per file
	 * because it is reached through the file's own page tables. */
	struct drm_gem_object *twod_fence_obj;
	u64 twod_fence_va;
	void *twod_fence_cpu;

	struct sgx_use_regs use;

	/* The ISP's eight visibility counters, summed over every render this
	 * file has fired. The registers are cleared each time they are read,
	 * so what a caller sees here is a running total it takes differences
	 * of - the vendor's microkernel keeps the same running total in the
	 * client's own buffer (3d.asm:714-776). */
	u64 vistest[SGX_VISTEST_REGS];
};


static void sgx_core_restart(struct sgx_device *sgx);
static void sgx_dpm_reset(struct sgx_device *sgx);
static void sgx_stall_recover(struct sgx_device *sgx, struct sgx_file *sf,
			      const char *what);
static int sgx_render_wait_at(struct drm_device *dev, struct sgx_device *sgx,
			      unsigned int line);
#define sgx_render_wait(dev, sgx) sgx_render_wait_at(dev, sgx, __LINE__)
static int sgx_render_wait_only(struct drm_device *dev, struct sgx_device *sgx);
static int sgx_twod_drain(struct drm_device *dev, struct sgx_device *sgx);

static bool sgx_recover = true;
module_param_named(sgx_recover, sgx_recover, bool, 0644);

/* How many out-of-memory recoveries one frame may take. sgxtri's oom_max()
 * defaults to the same 64: a scene that has not fitted after that many partial
 * renders is not going to. */
static unsigned int sgx_max_oom = 64;
module_param_named(sgx_max_oom, sgx_max_oom, uint, 0644);
MODULE_PARM_DESC(sgx_max_oom,
		 "out-of-memory recoveries allowed within one frame");

/* How many consecutive failed frames pass before one warning is logged.
 * Nothing is refused on it: a frame that did not finish says nothing about
 * the next one, and every submit after it is still tried. */
static unsigned int sgx_max_stalls = 8;
module_param_named(sgx_max_stalls, sgx_max_stalls, uint, 0644);
MODULE_PARM_DESC(sgx_max_stalls,
		 "consecutive failed frames after which the warning is logged");
MODULE_PARM_DESC(recover, "reset the core after a frame that did not finish");

/* Whether a submit may come back once the render is fired instead of once it
 * has ended. The master switch: userspace asks per submit with
 * SGX_SUBMIT_DEFER_WAIT, and clearing this refuses every such request, so a
 * machine can be booted back onto the synchronous path without rebuilding
 * anything above the kernel. */
static bool sgx_async = true;
module_param_named(sgx_async, sgx_async, bool, 0644);
MODULE_PARM_DESC(sgx_async,
	"let a submit return once the render is fired, with the wait deferred");

/* How many of the part's two hardware scene contexts to use.
 *
 * EUR_CR_DPM_STATE_CONTEXT_ID selects one of two for each of the DPM's three
 * sides, so two is what the hardware has; one is the A/B that says whether a
 * defect follows the context rather than the frame, and is what
 * driver/kernel/sgx_drv.c does unconditionally.
 *
 * SGX_CTX_MODE_TABLES additionally points the DPM's state and control table
 * bases at the scene about to be bound, before the bind clears them. The
 * vendor's DPMStateClear "clears the state table only at the address already
 * setup" (sgx_utils.asm:2018-2019) and nothing on the ordinary path programs
 * that address, so after an out-of-memory recovery it still names the scene
 * that recovered - another client's, in another address space. Off by
 * default: it changes what the hardware is told on every frame and has not
 * run on the part.
 *
 * Refused rather than clamped if it is anything else; a value nobody meant
 * should not silently become a mode. */
#define SGX_CTX_MODE_ONE	1
#define SGX_CTX_MODE_TWO	2
#define SGX_CTX_MODE_TABLES	3
static unsigned int sgx_scene_ctx = SGX_CTX_MODE_TWO;
module_param_named(sgx_scene_ctx, sgx_scene_ctx, uint, 0444);
MODULE_PARM_DESC(sgx_scene_ctx,
	"hardware scene contexts: 1 one, 2 both (default), 3 both plus per-scene DPM tables");

/* One line a frame naming the context it took. Two clients alternating is the
 * only way to see that the second context is reached at all - the register
 * write is inside the fire and nothing else reports it. */
static bool sgx_scene_ctx_log;
module_param_named(sgx_scene_ctx_log, sgx_scene_ctx_log, bool, 0644);

/* Let a frame start while the one before it is still rendering, when the two
 * would sit in different hardware scene contexts. That is what the part's two
 * contexts are for - the DPM state and control tables, the MTE output-vertex
 * memory and the tail-pointer cache are per context, so reprogramming one does
 * not disturb a render in the other. Only within one file: a different file
 * needs the MMU rearmed, which is per device and would go out from under the
 * render. Off by default - a submit fired into state the core is still using
 * locks the part. */
static bool sgx_ctx_overlap;
module_param_named(sgx_ctx_overlap, sgx_ctx_overlap, bool, 0644);

/* The 3D phase's performance counters (DDK sgx535defs.h): EUR_CR_PERF picks
 * one of sixteen groups of nine, and the EMU block counts cycles and memory
 * traffic. Read before each render is fired and after it ends, averaged
 * beside the timing line; sgx_perf_rotate steps the group every window. */
module_param_named(sgx_temp_regs, sgx_hw_temp_regs, uint, 0444);
MODULE_PARM_DESC(sgx_temp_regs, "USE temporary store, 384 (default) or 512; userspace must agree (SGX_TEMP_STORE)");
module_param_named(sgx_dms_ctrl, sgx_hw_dms_ctrl, uint, 0444);
MODULE_PARM_DESC(sgx_dms_ctrl, "DMS control word override, 0 (default) for sgxinit.c's");
static int sgx_perf_group = -1;
module_param_named(sgx_perf_group, sgx_perf_group, int, 0644);
MODULE_PARM_DESC(sgx_perf_group, "performance counter group to sample per render, 0..15 (-1 off)");
static bool sgx_perf_rotate;
module_param_named(sgx_perf_rotate, sgx_perf_rotate, bool, 0644);
MODULE_PARM_DESC(sgx_perf_rotate, "step the counter group every timing window");
MODULE_PARM_DESC(sgx_ctx_overlap,
		 "start a frame in the free scene context while the previous render finishes (same file only)");
MODULE_PARM_DESC(sgx_scene_ctx_log,
	"log the hardware scene context each frame takes");

/* The 2D block. Off refuses the blit ioctl and the parameter that advertises
 * it, so userspace falls back to the paths it has today. */
static bool sgx_twod = true;
module_param_named(sgx_twod, sgx_twod, bool, 0644);
MODULE_PARM_DESC(sgx_twod, "accept 2D blits (default on)");

/* Whether a 2D job may come back once the stream is on the engine instead of
 * once it has run. The master switch: userspace asks per job with
 * SGX_BLIT_DEFER_WAIT and clearing this refuses every such request, the same
 * way sgx_async governs a deferred render. */
static bool sgx_twod_async = true;
module_param_named(sgx_twod_async, sgx_twod_async, bool, 0644);
MODULE_PARM_DESC(sgx_twod_async,
	"let a 2D job return once the stream is on the engine (default on)");

/* How the BIF is flushed before a 2D job reads.
 *
 * sgx_mmu_invalidate() pulses INVALDC and FLUSH in one write, and its comment
 * says psb_mmu_flush() does the same - which it does not: the vendor writes
 * one bit or the other, never both (mmu.c, psb_mmu_flush()). A combination
 * the vendor never issues is not one this part is known to honour, and if
 * FLUSH is the bit that pushes the BIF's data cache out then a 2D requestor
 * reading what the 3D core just wrote is reading stale memory.
 *
 * 1 pulses FLUSH on its own and then INVALDC on its own, the vendor's shape,
 * before every job; 0 leaves the job with the combined pulse sgx_mmu_arm()
 * already does. A parameter rather than a change to sgx_mmu_invalidate(),
 * because the 3D path works as it is and this is the path that does not.
 *
 * Measured on the part and it changed nothing: the blank cells were a render
 * that faulted, not a job that read stale memory. So it is off. It stays
 * because the mismatch with the vendor is real and worth having a switch for,
 * not because it is known to matter.
 */
static unsigned int sgx_twod_bif;
module_param_named(sgx_twod_bif, sgx_twod_bif, uint, 0644);
MODULE_PARM_DESC(sgx_twod_bif,
	"flush the BIF the vendor's way before a 2D job: 1 separate pulses, 0 off (default off)");

/* Flush the CPU's caches over every extent the stream reads or writes before
 * the job is pushed. A surface written through a write-combining mapping
 * needs a store fence rather than this, and the caller now does that; a
 * surface that was ever mapped cached needs this. Off by default because it
 * costs a walk of the object's pages per job; on, it is the strongest thing
 * the kernel can do about a source that is not in memory yet. */
static bool sgx_twod_flush_src;
module_param_named(sgx_twod_flush_src, sgx_twod_flush_src, bool, 0644);
MODULE_PARM_DESC(sgx_twod_flush_src,
	"clflush every surface a 2D job names before pushing the stream");

/* Report what the CPU can see at the extents the job reads, at the moment the
 * job is pushed: the address, the page table entry it resolves through, and
 * the first dwords of that page. If the page holds the pixels and the blit
 * still comes out blank, the defect is not that the source is missing from
 * memory - and that is worth knowing in one run rather than three. */
static bool sgx_twod_probe;
module_param_named(sgx_twod_probe, sgx_twod_probe, bool, 0644);
MODULE_PARM_DESC(sgx_twod_probe,
	"log what the CPU sees at a 2D job's surfaces as it is pushed");

/* A 2D job has no progress signature - BLIT_STATUS counts fences, not
 * pixels - so this is a plain bound. A 2048x2048 copy is 16 MiB. */
static unsigned int sgx_twod_timeout_ms = 1000;
module_param_named(sgx_twod_timeout_ms, sgx_twod_timeout_ms, uint, 0644);
MODULE_PARM_DESC(sgx_twod_timeout_ms,
		 "milliseconds a 2D job may take (default 1000)");

/* Refuse a frame that names an object with no address rather than firing it
 * at one nothing backs. The winsys will not submit such a buffer, so this
 * only fires when the two have drifted - and it turns a fault the log cannot
 * attribute into a refusal that names the handle. */
static bool sgx_bind_check = true;
module_param_named(sgx_bind_check, sgx_bind_check, bool, 0644);
MODULE_PARM_DESC(sgx_bind_check,
	"refuse a submit naming an object that is not bound (default on)");

static bool sgx_reset = true;
module_param_named(sgx_reset, sgx_reset, bool, 0644);

/* Bring the BIF up the way SGXReset() does: its registers written while it is
 * still held in reset, the BIF released on its own, and the rest of the
 * pipeline last. 0 is the order this driver used before. */
static bool sgx_reset_order = true;
module_param_named(sgx_reset_order, sgx_reset_order, bool, 0644);
MODULE_PARM_DESC(reset,
	"reset the core through D3hot at probe and when the last client closes");

static const char *sgx_fence_get_name(struct dma_fence *f)
{
	return DRIVER_NAME;
}

/* A fence is signalled before it is handed out and a submit that asks for one
 * waits in line, so there is no timeline to wait on beyond the ioctl itself.
 * That is honest rather than convenient: the hardware has no completion
 * interrupt wired up here, so a fence that claimed to be pending would be a
 * fence nothing could ever signal. */
static const struct dma_fence_ops sgx_fence_ops = {
	.get_driver_name = sgx_fence_get_name,
	.get_timeline_name = sgx_fence_get_name,
};

struct sgx_binding {
	struct rb_node node;
	u64 gpu_va, size;
	struct drm_gem_object *obj;
	u32 window;
};

static __maybe_unused unsigned int sgx_reg_rd(void *priv, unsigned int off)
{
	return readl((void __iomem *)priv + off);
}

static __maybe_unused void sgx_reg_wr(void *priv, unsigned int off, unsigned int val)
{
	writel(val, (void __iomem *)priv + off);
}

static __maybe_unused unsigned long long sgx_reg_now(void *priv)
{
	(void)priv;
	return ktime_to_us(ktime_get());
}

static __maybe_unused void sgx_kick_env_init(struct sgx_kick_env *e, struct sgx_device *sgx,
			      unsigned int use_ctrl)
{
	e->priv = (void *)sgx->regs;
	e->rd = sgx_reg_rd;
	e->wr = sgx_reg_wr;
	e->now_us = sgx_reg_now;
	e->use_ctrl = use_ctrl;
	e->spin_max = sgx_poll_spin;
	e->ev_spin_max = sgx_evt_spin;
}

/* Unnamed: the page index the DPM is handing out. It is what says how close
 * the heap is to the end of its range. */
#define SGX_R_DPM_ALLOC_PTR	0x0700
#define SGX_DPM_WRAP_MARGIN	128u

/* The SGX state is a member of gma500's private data. One device, one driver,
 * so this is a lookup and not a container_of on a drm_device this code owns. */
static struct sgx_device *psb_sgx_of(struct drm_device *dev)
{
	return &to_drm_psb_private(dev)->sgx;
}

static int sgx_check_stream(const u32 *s, u32 dwords)
{
	int r = sgx_stream_bad_at(s, dwords, NULL);

	return r == 0 ? 0 : (r < 0 ? -EINVAL : -EACCES);
}

/* ---- address space ---- */

static struct sgx_binding *sgx_vm_find(struct rb_root *root, u64 va, u64 size)
{
	struct rb_node *n = root->rb_node;

	while (n) {
		struct sgx_binding *b = rb_entry(n, struct sgx_binding, node);

		if (va + size <= b->gpu_va)
			n = n->rb_left;
		else if (va >= b->gpu_va + b->size)
			n = n->rb_right;
		else
			return b;		/* overlaps */
	}
	return NULL;
}

static int sgx_vm_insert(struct rb_root *root, struct sgx_binding *ins)
{
	struct rb_node **n = &root->rb_node, *parent = NULL;

	while (*n) {
		struct sgx_binding *b = rb_entry(*n, struct sgx_binding, node);

		parent = *n;
		if (ins->gpu_va + ins->size <= b->gpu_va)
			n = &(*n)->rb_left;
		else if (ins->gpu_va >= b->gpu_va + b->size)
			n = &(*n)->rb_right;
		else
			return -EEXIST;
	}
	rb_link_node(&ins->node, parent, n);
	rb_insert_color(&ins->node, root);
	return 0;
}

/* ---- ioctls ---- */

/* Every object here is mapped write-combining, and set_pages_array_wc() can
 * only change the attributes of pages the kernel keeps in its direct map. On
 * 32-bit, anything above the lowmem boundary is highmem and has none, so as
 * soon as shmem handed out a high page the change faulted in
 * __cpa_process_fault() - a NULL dereference inside drm_gem_shmem_pin(). It
 * only showed on a full-RAM boot; mem=880M leaves no highmem to hand out.
 * Ask shmem for lowmem, the same way gem.c does for the legacy objects. */
/* Take this object's share of the scanout GTT budget, or refuse. The file's
 * own tally is what the close gives back; an object that outlives its file
 * keeps the GTT but no longer the charge, which errs towards refusing. */
static int sgx_scanout_gtt_charge(struct sgx_device *sgx, struct sgx_file *sf,
				  u64 bytes)
{
	u64 cap = (u64)sgx_scanout_gtt_mb << 20;

	if (atomic64_add_return(bytes, &sgx->scanout_gtt) > cap) {
		atomic64_sub(bytes, &sgx->scanout_gtt);
		return -ENOSPC;
	}
	atomic64_add(bytes, &sf->scanout_gtt);
	return 0;
}

static void sgx_scanout_gtt_uncharge(struct sgx_device *sgx,
				     struct sgx_file *sf, u64 bytes)
{
	atomic64_sub(bytes, &sf->scanout_gtt);
	atomic64_sub(bytes, &sgx->scanout_gtt);
}

static void sgx_shmem_lowmem(struct drm_gem_shmem_object *shmem)
{
	if (!IS_ERR_OR_NULL(shmem) && shmem->base.filp)
		mapping_set_gfp_mask(shmem->base.filp->f_mapping,
				     GFP_KERNEL | __GFP_DMA32);
}

static int sgx_ioctl_gem_new(struct drm_device *dev, void *data,
			     struct drm_file *file)
{
	struct drm_sgx_gem_new *args = data;
	struct sgx_file *sf = file->driver_priv;
	struct drm_gem_shmem_object *shmem;
	int ret;

	if (!sf)
		return -EINVAL;

	if (!args->size || (args->size & ~PAGE_MASK))
		return -EINVAL;
	/* size is a __u64 and every allocator below takes a size_t. On the
	 * 32-bit build the high half was dropped, so 0x100001000 asked for one
	 * page and the caller then had a handle it believed was four
	 * gigabytes. Nothing can be bound larger than the widest window, so
	 * refuse above that and the truncation cannot be constructed. */
	if (args->size > sgx_vm_max_object_bytes())
		return -EINVAL;
	/* drm_sgx_gem_new is fully packed - size, flags, handle - so there is
	 * no pad here to check. */
	if (!sgx_flags_ok(args->flags, SGX_BO_SCANOUT | SGX_BO_CPU_CACHED))
		return -EINVAL;

	/* SCANOUT is not a hint. The display engine reaches a framebuffer
	 * through psb_gem_pin(), which walks a struct psb_gem_object and needs
	 * the GTT resource psb_gem_create() reserves - hand it a shmem object
	 * instead and the fields after the base are reinterpreted, which ends
	 * as a BUG in psb_gtt_insert_pages() rather than a wrong picture. */
	if (args->flags & SGX_BO_SCANOUT) {
		struct sgx_device *sgx = psb_sgx_of(dev);
		struct psb_gem_object *pobj;
		u64 want = PAGE_ALIGN(args->size);

		/* The GTT this takes is held until the object is freed, and a
		 * client can ask again without limit. Charge it before the
		 * allocation, so nothing is reserved that the budget then
		 * refuses. */
		ret = sgx_scanout_gtt_charge(sgx, sf, want);
		if (ret)
			return ret;
		pobj = psb_gem_create(dev, args->size, "sgx-scanout", false,
				      PAGE_SIZE);
		if (IS_ERR(pobj)) {
			sgx_scanout_gtt_uncharge(sgx, sf, want);
			return PTR_ERR(pobj);
		}
		ret = drm_gem_handle_create(file, &pobj->base, &args->handle);
		drm_gem_object_put(&pobj->base);
		if (ret)
			sgx_scanout_gtt_uncharge(sgx, sf, want);
		return ret;
	}

	shmem = drm_gem_shmem_create(dev, args->size);
	if (IS_ERR(shmem))
		return PTR_ERR(shmem);
	sgx_shmem_lowmem(shmem);

	/* The parameter heap is read by the DPM without snooping, so a cached
	 * mapping there is a correctness bug rather than a performance choice.
	 * Uncached is the default and CPU_CACHED has to be asked for. */
	shmem->map_wc = !(args->flags & SGX_BO_CPU_CACHED);

	ret = drm_gem_handle_create(file, &shmem->base, &args->handle);
	drm_gem_object_put(&shmem->base);
	return ret;
}

static int sgx_ioctl_gem_map(struct drm_device *dev, void *data,
			     struct drm_file *file)
{
	struct drm_sgx_gem_map *args = data;
	struct drm_gem_object *obj;
	int ret;

	if (!sgx_pad_ok(args->pad))
		return -EINVAL;
	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;
	ret = drm_gem_create_mmap_offset(obj);
	if (!ret)
		args->offset = drm_vma_node_offset_addr(&obj->vma_node);
	drm_gem_object_put(obj);
	return ret;
}

static int sgx_ioctl_gem_wait(struct drm_device *dev, void *data,
			      struct drm_file *file)
{
	struct drm_sgx_gem_wait *args = data;
	struct drm_gem_object *obj;
	unsigned long timeout;
	long ret;

	/* No flag has a meaning yet, and one accepted now cannot be given one
	 * later: the caller would ask an old kernel for behaviour it silently
	 * did not have. */
	if (!sgx_flags_ok(args->flags, 0))
		return -EINVAL;
	/* nsecs_to_jiffies() returns an unsigned long, so on the 32-bit build
	 * a timeout beyond about 49 days wrapped and a long wait returned at
	 * once. Anything that large is the infinite wait the caller meant. */
	if (args->timeout_ns < 0)
		timeout = MAX_SCHEDULE_TIMEOUT;
	else {
		u64 j = nsecs_to_jiffies64(args->timeout_ns);

		timeout = j >= MAX_SCHEDULE_TIMEOUT ? MAX_SCHEDULE_TIMEOUT
						    : (unsigned long)j;
	}
	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;
	/* A deferred render is the one thing on this device that can still be
	 * reading the object, and it hangs off no reservation - so waiting on
	 * the reservation alone would report an object idle while the core has
	 * it. */
	{
		struct sgx_device *sgx = psb_sgx_of(dev);

		mutex_lock(&sgx->fire_lock);
		(void)sgx_render_wait(dev, sgx);
		mutex_unlock(&sgx->fire_lock);
	}
	ret = dma_resv_wait_timeout(obj->resv, DMA_RESV_USAGE_READ, true,
				    timeout);
	drm_gem_object_put(obj);
	if (ret == 0)
		return -ETIMEDOUT;
	return ret < 0 ? ret : 0;
}

/* The page directory and its tables are ordinary pages the hardware walks by
 * physical address, so they must be lowmem and they must be flushed out of the
 * CPU's caches after every write - psb_mmu.c clflushes each line it touches
 * and so does the bare-metal implementation. Skipping that leaves the SGX
 * walking a stale directory, which faults at an address that looks nothing
 * like the one that was mapped. */
static void sgx_mmu_flush_range(void *p, size_t n)
{
	clflush_cache_range(p, n);
}

static int sgx_mmu_init(struct sgx_mmu *m)
{
	memset(m, 0, sizeof(*m));
	m->pd = (u32 *)get_zeroed_page(GFP_KERNEL);
	if (!m->pd)
		return -ENOMEM;
	m->pd_phys = virt_to_phys(m->pd);
	sgx_mmu_flush_range(m->pd, PAGE_SIZE);
	return 0;
}

static void sgx_mmu_fini(struct sgx_mmu *m)
{
	unsigned int i;

	for (i = 0; i < SGX_MMU_PDES; i++)
		if (m->pt[i])
			free_page((unsigned long)m->pt[i]);
	if (m->pd)
		free_page((unsigned long)m->pd);
	memset(m, 0, sizeof(*m));
}

static u32 *sgx_mmu_table(struct sgx_mmu *m, u64 va)
{
	unsigned int pde = sgx_mmu_pde_of(va);
	u32 *pt;

	if (m->pt[pde])
		return m->pt[pde];
	pt = (u32 *)get_zeroed_page(GFP_KERNEL);
	if (!pt)
		return NULL;
	sgx_mmu_flush_range(pt, PAGE_SIZE);
	m->pt[pde] = pt;
	m->pd[pde] = (u32)(virt_to_phys(pt) & ~0xfffUL) | SGX_PTE_VALID;
	sgx_mmu_flush_range(&m->pd[pde], sizeof(m->pd[pde]));
	return pt;
}

/* Map an object's pages at its GPU address, or clear them again. */
/* Stolen memory is one contiguous physical range, so there is no page array to
 * walk - the frame numbers run on from the base. */
static int sgx_mmu_bind_phys(struct sgx_mmu *m, u64 gpu_va, phys_addr_t phys,
			     u64 size)
{
	u64 i, n = size >> SGX_PTE_SHIFT;

	for (i = 0; i < n; i++) {
		u64 va = gpu_va + (i << SGX_PTE_SHIFT);
		u32 *pt = sgx_mmu_table(m, va);
		unsigned int idx = sgx_mmu_pte_of(va);

		if (!pt)
			return -ENOMEM;
		/* The PSB_MMU_* type encoding, not the entry bits: cached is
		 * bit 0 there and SGX_PTE_CACHED is 0x8, so passing the entry
		 * bits set cached unconditionally - through SGX_PTE_VALID,
		 * which is bit 0 - and discarded the flag the parameter was
		 * meant to carry. sgx_scanout_cached produced the same page
		 * table either way. */
		pt[idx] = sgx_mmu_pte((u32)((phys >> SGX_PTE_SHIFT) + i),
				      sgx_scanout_cached ? 1 : 0);
		sgx_mmu_flush_range(&pt[idx], sizeof(pt[idx]));
	}
	return 0;
}

/* Two kinds of object reach these paths: what the SGX allocates for itself is
 * a shmem object, and what has to be scanned out is one of gma500's, because
 * only those carry the GTT resource the display engine pins. */
static int sgx_obj_pin(struct drm_gem_object *obj)
{
	if (psb_gem_is_psb_object(obj))
		return psb_gem_pin(to_psb_gem_object(obj));
	return drm_gem_shmem_pin(to_drm_gem_shmem_obj(obj));
}

static void sgx_obj_unpin(struct drm_gem_object *obj)
{
	if (psb_gem_is_psb_object(obj))
		psb_gem_unpin(to_psb_gem_object(obj));
	else
		drm_gem_shmem_unpin(to_drm_gem_shmem_obj(obj));
}

static struct page **sgx_obj_pages(struct drm_gem_object *obj)
{
	if (psb_gem_is_psb_object(obj))
		return to_psb_gem_object(obj)->pages;
	return to_drm_gem_shmem_obj(obj)->pages;
}

/* Pages whose cache lines the bind path has flushed, which is what a menu
 * draw was spending its time on. */
static unsigned int sgx_clflush_pages;
module_param_named(sgx_clflush_pages, sgx_clflush_pages, uint, 0444);

static int sgx_mmu_bind(struct sgx_mmu *m, struct drm_gem_object *obj,
			u64 gpu_va, u64 offset, u64 size, bool unbind)
{
	struct page **pages;
	u64 i, n = size >> SGX_PTE_SHIFT;

	pages = sgx_obj_pages(obj);
	if (!unbind && !pages)
		return -EINVAL;

	/* These pages are mapped write-combining for userspace, but they are
	 * still cached in the kernel's direct map from whatever they were
	 * before. A dirty line surviving there can be written back over what
	 * the GPU is reading, which is a frame that fails for no reason the
	 * hardware can report - and it gets likelier the more memory the
	 * session has cycled through. The bare-metal reference never sees it:
	 * its pool is one region, mapped once. */
	/* Once per set of pages, not once per bind. The dirty lines this is
	 * guarding against are whatever the pages held before they became
	 * this object's; nothing puts new ones there afterwards, because the
	 * only cached writes to them are the few sites that flush their own
	 * range. Flushing on every bind cost half of the X server's time
	 * drawing a menu - drm_clflush_page was 45% of it - because glamor
	 * binds its destination again for every operation. */
	if (!unbind && !to_psb_gem_object(obj)->pages_flushed) {
		sgx_clflush_pages += n;
		drm_clflush_pages(&pages[offset >> SGX_PTE_SHIFT], n);
		if (!offset && (n << SGX_PTE_SHIFT) >= obj->size)
			to_psb_gem_object(obj)->pages_flushed = true;
	}

	/* How scattered this object is, physically. The bare-metal reference
	 * hands the DPM one contiguous, megabyte-aligned block; a GEM object
	 * is whatever the page allocator had. If that matters to the DPM this
	 * is the number that will track the failures. */
	if (!unbind && n > 1) {
		u64 runs = 1;

		for (i = 1; i < n; i++)
			if (page_to_pfn(pages[(offset >> SGX_PTE_SHIFT) + i]) !=
			    page_to_pfn(pages[(offset >> SGX_PTE_SHIFT) + i - 1]) + 1)
				runs++;
		pr_debug("sgx: bind 0x%08llx: %llu pages in %llu run(s)\n",
			 gpu_va, n, runs);
	}

	for (i = 0; i < n; i++) {
		u64 va = gpu_va + (i << SGX_PTE_SHIFT);
		u32 *pt = sgx_mmu_table(m, va);
		unsigned int idx = sgx_mmu_pte_of(va);

		if (!pt)
			return -ENOMEM;
		if (unbind)
			pt[idx] = 0;
		else
			pt[idx] = sgx_mmu_pte(
				page_to_pfn(pages[(offset >> SGX_PTE_SHIFT) + i]),
				0);
		sgx_mmu_flush_range(&pt[idx], sizeof(pt[idx]));
	}
	return 0;
}

/* psb_mmu.c:144-150 - the TLB invalidate is a pulse, not a one-shot. */
/* psb_reset.c:81 - INT_STAT is write-1-to-clear and the fault address latches
 * until BIF_CTRL's CLEAR_FAULT is pulsed. Without this a report names a fault
 * that already happened, possibly from before this module was even loaded. */
static void sgx_fault_clear(struct sgx_device *sgx)
{
	u32 ctrl;
	u32 was = readl(sgx->regs + SGX_CR_BIF_INT_STAT);

	/* Unconditional, and a short pulse. Skipping it when no fault is
	 * latched measured worse - the pulse evidently does more for the BIF
	 * than clear the status - and the long hold gma500 uses belongs in
	 * sgx_spank() on the recovery path, not in front of every kick. */
	writel(was, sgx->regs + SGX_CR_BIF_INT_STAT);
	ctrl = readl(sgx->regs + SGX_CR_BIF_CTRL);
	writel(ctrl | SGX_CB_CTRL_CLEAR_FAULT, sgx->regs + SGX_CR_BIF_CTRL);
	(void)readl(sgx->regs + SGX_CR_BIF_CTRL);
	writel(ctrl & ~SGX_CB_CTRL_CLEAR_FAULT, sgx->regs + SGX_CR_BIF_CTRL);
	(void)readl(sgx->regs + SGX_CR_BIF_CTRL);
}

/* Xpsb_sgx_check_lockup: eleven progress registers XORed into a signature.
 * If it moves, the core is working, however slowly; if three samples agree
 * with each other and with an earlier one, nothing is advancing. This is what
 * tells a timeout that is too short from a core that is stuck. */
#define SGX_R_TA_SIG_BASE	0x0308
#define SGX_R_ISP_SIG_BASE	0x04cc
#define SGX_R_MISC_SIG		0x0b08

/* The ISP's visibility counters: EUR_CR_ISP_VISTEST_CTRL, whose low eight bits
 * are CLEAR0..CLEAR7, and EUR_CR_ISP_VISTEST_VISIBLE0..7 four bytes apart
 * (sgx535defs.h:1352-1415). Read-only from here; the only write is the clear.
 */
#define SGX_R_ISP_VISTEST_CTRL		0x0494
#define SGX_R_ISP_VISTEST_VISIBLE0	0x0498
#define SGX_R_ISP_VISTEST_CLEAR_ALL	0xffu

/* What the vendor's microkernel does once a render has ended: read all eight,
 * add them into the running total, then clear all eight in one write
 * (3d.asm:714-776, the read-add-write followed by the CLEAR0..7 store at
 * :767). Accumulating rather than replacing is what makes a query that spans a
 * frame split count every part of itself - the vendor accumulates "after every
 * render including SPM partial renders" (3d.asm:1170-1191) and on this core
 * cannot be told not to (sgxkick_client.c:2344-2351). */
static void sgx_vistest_harvest(struct sgx_device *sgx, struct sgx_file *sf)
{
	unsigned int i;

	if (!sgx->regs)
		return;
	for (i = 0; sf && i < SGX_VISTEST_REGS; i++)
		sf->vistest[i] += readl(sgx->regs + SGX_R_ISP_VISTEST_VISIBLE0 +
					4 * i);
	writel(SGX_R_ISP_VISTEST_CLEAR_ALL, sgx->regs + SGX_R_ISP_VISTEST_CTRL);
	(void)readl(sgx->regs + SGX_R_ISP_VISTEST_CTRL);
}

static u32 sgx_progress_sig(struct sgx_device *sgx)
{
	return readl(sgx->regs + SGX_R_ISP_SIG_BASE + 0x18) ^
	       readl(sgx->regs + SGX_R_ISP_SIG_BASE + 0x14) ^
	       readl(sgx->regs + SGX_R_ISP_SIG_BASE + 0x00) ^
	       readl(sgx->regs + SGX_R_ISP_SIG_BASE + 0x04) ^
	       readl(sgx->regs + SGX_R_ISP_SIG_BASE + 0x08) ^
	       readl(sgx->regs + SGX_R_ISP_SIG_BASE + 0x0c) ^
	       readl(sgx->regs + SGX_R_TA_SIG_BASE + 0x00) ^
	       readl(sgx->regs + SGX_R_TA_SIG_BASE + 0x04) ^
	       readl(sgx->regs + SGX_R_TA_SIG_BASE + 0x08) ^
	       readl(sgx->regs + SGX_R_TA_SIG_BASE + 0x0c) ^
	       (readl(sgx->regs + SGX_R_MISC_SIG) & 0xffff);
}

/* psb_reset.c:66-100 decodes these two registers. Reported when something
 * times out, because "did not finish" on its own says nothing about why - and
 * an MMU fault names the address and the requestor that asked for it. */
/* What the file's own address space says about an address, which is the
 * question a fault asks and the registers cannot answer: is it inside a
 * binding this client made, and does its page table entry resolve?
 *
 * A render that faults inside its own render target's slot has had that
 * target unbound out from under it, and nothing in the register dump says so -
 * "MMU fault at 0x80002000" reads like a stray address until this line says
 * that nothing is bound within a megabyte of it. */
static void sgx_report_address(struct sgx_device *sgx, struct sgx_file *sf,
			       u32 addr)
{
	unsigned int w, pde = sgx_mmu_pde_of(addr);
	u32 *pt;
	u32 pte;

	if (!sf)
		return;
	pt = sf->mmu.pt[pde];
	pte = pt ? pt[sgx_mmu_pte_of(addr)] : 0;
	for (w = 0; w < SGX_VM_COUNT; w++) {
		struct sgx_binding *b;

		if (!sgx_in_window(addr, 1, sgx_windows[w].start,
				   sgx_windows[w].size))
			continue;
		b = sgx_vm_find(&sf->vm[w], addr, 1);
		if (b)
			drm_err(sgx->ddev,
				"  0x%08x is %llu byte(s) into the %s binding at 0x%08llx (%llu bytes), pte 0x%08x\n",
				addr, (u64)addr - b->gpu_va, sgx_windows[w].name,
				b->gpu_va, b->size, pte);
		else
			drm_err(sgx->ddev,
				"  0x%08x is in the %s window and NOTHING IS BOUND THERE, pte 0x%08x\n",
				addr, sgx_windows[w].name, pte);
		return;
	}
	drm_err(sgx->ddev, "  0x%08x is outside every window, pte 0x%08x\n",
		addr, pte);
}

static void sgx_report_faults_for(struct sgx_device *sgx, struct sgx_file *sf,
				  const char *where)
{
	static const char * const req[] = {
		NULL, "cache", "TA", "VDM", "2D", "PBE", "TSP", "ISP",
		"USSE/PDS", "host"
	};
	u32 stat = readl(sgx->regs + SGX_CR_BIF_INT_STAT);
	u32 addr = readl(sgx->regs + SGX_CR_BIF_FAULT);
	char who[64] = "";
	unsigned int i;

	if (!stat) {
		drm_err(sgx->ddev, "%s: no MMU fault (BIF_INT_STAT 0)\n",
			where);
		return;
	}
	for (i = 1; i < ARRAY_SIZE(req); i++)
		if (stat & (1u << i))
			strlcat(who, req[i], sizeof(who)),
			strlcat(who, " ", sizeof(who));
	drm_err(sgx->ddev,
		"%s: MMU fault at 0x%08x, requestors: %s(BIF_INT_STAT 0x%08x)\n",
		where, addr & ~0xfffu, who, stat);
	sgx_report_address(sgx, sf, addr & ~0xfffu);
	/* Whether the 2D block has run at all, and how recently: a fault that
	 * only appears with the engine enabled wants that number beside it. */
	drm_err(sgx->ddev,
		"  2D: %llu call(s), %llu refused, %llu job(s) run, %llu blit dword(s), %llu stall(s)\n",
		sgx->twod_calls, sgx->twod_refused, sgx->twod_jobs,
		sgx->twod_dwords, sgx->twod_stalls);
	/* The status latches: leaving it set made every later stall report
	 * this same fault again, so a count of reports was not a count of
	 * faults. BRN 23944 also wants the page fault cleared before the BIF
	 * is reset, and recovery follows this. */
	{
		u32 ctrl = readl(sgx->regs + SGX_CR_BIF_CTRL);

		writel(ctrl | SGX_CB_CTRL_CLEAR_FAULT,
		       sgx->regs + SGX_CR_BIF_CTRL);
		wmb();
		writel(ctrl & ~SGX_CB_CTRL_CLEAR_FAULT,
		       sgx->regs + SGX_CR_BIF_CTRL);
		(void)readl(sgx->regs + SGX_CR_BIF_CTRL);
	}
}

static void sgx_report_faults(struct sgx_device *sgx, const char *where)
{
	sgx_report_faults_for(sgx, NULL, where);
}

/* Wait for the reads the BIF has already issued to retire.
 *
 * An invalidate is a pulse, and a read that was in flight when it happened
 * comes back afterwards carrying a translation made from the *old* directory -
 * which is then what the cache holds. The vendor's own invalidate on a running
 * core pauses the BIF, waits for BIF_MEM_REQ_STAT's read count to reach zero
 * and only then pulses the bit (usedefs.h:1791-1810); its reset path polls the
 * same register after the pulse (sgxreset.c:303-325). Neither is compiled for
 * this part in the vendor build, because the vendor never re-points one
 * directory: SGX535 has sixteen BIF_DIR_LIST_BASE registers and gives each
 * memory context its own. This driver has one and re-points it per submit, so
 * it is in the position the guarded code was written for. */
static void sgx_bif_drain(struct sgx_device *sgx)
{
	unsigned int i;

	for (i = 0; i < SGX_BIF_DRAIN_TRIES; i++) {
		if (!(readl(sgx->regs + SGX_CR_BIF_MEM_REQ_STAT) &
		      SGX_CB_MEM_REQ_READS))
			return;
		udelay(1);
	}
	sgx->bif_drain_timeouts++;
	drm_warn_once(sgx->ddev,
		      "the BIF still had reads outstanding %u us after a pause; MEM_REQ_STAT 0x%08x\n",
		      SGX_BIF_DRAIN_TRIES,
		      readl(sgx->regs + SGX_CR_BIF_MEM_REQ_STAT));
}

static void sgx_mmu_invalidate(struct sgx_device *sgx)
{
	u32 ctrl = readl(sgx->regs + SGX_CR_BIF_CTRL);
	u32 base = ctrl;

	/* INVALDC is the page-directory invalidate and FLUSH the page-table
	 * one (sgx535defs.h:2714-2720); BRN 27251 says this core's FLUSH is
	 * not to be relied on, and the vendor's microkernel issues INVALDC for
	 * both cases (usedefs.h:1823-1829). Dropping only the directory left a
	 * client translating through the page tables of whichever file
	 * submitted before it - which the drain below is the explanation for,
	 * so FLUSH stays only as something to take back out. */
	u32 bits = SGX_CB_CTRL_INVALDC |
		   (sgx_bif_flush ? SGX_CB_CTRL_FLUSH : 0u);

	if (sgx_bif_pause) {
		base = ctrl | SGX_CB_CTRL_PAUSE;
		writel(base, sgx->regs + SGX_CR_BIF_CTRL);
		(void)readl(sgx->regs + SGX_CR_BIF_CTRL);
		sgx_bif_drain(sgx);
	}
	writel(base | bits, sgx->regs + SGX_CR_BIF_CTRL);
	wmb();
	writel(base & ~bits, sgx->regs + SGX_CR_BIF_CTRL);
	(void)readl(sgx->regs + SGX_CR_BIF_CTRL);
	if (sgx_bif_pause) {
		writel(ctrl & ~SGX_CB_CTRL_PAUSE, sgx->regs + SGX_CR_BIF_CTRL);
		(void)readl(sgx->regs + SGX_CR_BIF_CTRL);
	}
}

/* Point the BIF at a directory. Both hardware contexts get the same one. The
 * bank field layout is not documented anywhere, so whichever context a
 * requestor picks is then correct - which is what psb_drv.c:637-639 does. */
static void sgx_mmu_point(struct sgx_device *sgx, unsigned long pd_phys)
{
	writel((u32)pd_phys, sgx->regs + SGX_CR_BIF_DIR_LIST_BASE0);
	writel((u32)pd_phys, sgx->regs + SGX_CR_BIF_DIR_LIST_BASE1 + 4);
	wmb();
	/* Read the bases back before the invalidate. wmb() orders the writes
	 * as the CPU issues them; it does not wait for the device to take
	 * them, and a posted write still in flight when the pulse arrives
	 * means the cache is invalidated and then refilled from the directory
	 * that is being replaced. The vendor's microkernel reads the register
	 * back for the same reason (sgx_utils.asm:3525-3539). */
	(void)readl(sgx->regs + SGX_CR_BIF_DIR_LIST_BASE0);
	(void)readl(sgx->regs + SGX_CR_BIF_DIR_LIST_BASE1 + 4);
	sgx_mmu_invalidate(sgx);
}

static void sgx_mmu_arm(struct sgx_device *sgx, struct sgx_mmu *m)
{
	sgx_mmu_point(sgx, m->pd_phys);

	/* Read the directory back once. If the hardware did not take it,
	 * every translation fails and the first requestor to try reports a
	 * fault at whatever it asked for - which says nothing about the real
	 * cause unless this is checked. */
	if (!m->verified) {
		u32 back = readl(sgx->regs + SGX_CR_BIF_DIR_LIST_BASE0);
		u32 ctrl = readl(sgx->regs + SGX_CR_BIF_CTRL);

		/* The tiler's addresses and the render's: the target, the
		 * depth buffer and the two texture units sit at fixed
		 * addresses the frame names in every relocation, so a render
		 * that faults is most often one of them not being mapped. */
		static const u32 probe[] = { 0x20010000, 0x20800000, 0x30000000,
					     0x30100000, 0x40000000, 0x40800000,
					     0x80000000, 0x81200000, 0x82400000,
					     0x83a00000 };
		unsigned int q;

		drm_info(sgx->ddev,
			 "page directory 0x%08lx, reads back 0x%08x, BIF_CTRL 0x%08x\n",
			 m->pd_phys, back, ctrl);
		for (q = 0; q < ARRAY_SIZE(probe); q++) {
			unsigned int pde = sgx_mmu_pde_of(probe[q]);
			u32 *pt = m->pt[pde];

			drm_info(sgx->ddev, "  va 0x%08x: pde=0x%08x pte=0x%08x\n",
				 probe[q], m->pd[pde],
				 pt ? pt[sgx_mmu_pte_of(probe[q])] : 0xdeadbeef);
		}
		m->verified = true;
	}
}

/* Let the SGX's requestors translate. The field is inverted, so this clears
 * bits. Nothing did it, and an untranslated tiler kicks and never finishes. */
static void sgx_mmu_enable_requestors(struct sgx_device *sgx)
{
	u32 ctrl = readl(sgx->regs + SGX_CR_BIF_CTRL);

	writel(ctrl & ~SGX_MMU_ER_MASK, sgx->regs + SGX_CR_BIF_CTRL);
	(void)readl(sgx->regs + SGX_CR_BIF_CTRL);
}

/* Allocate one driver-owned object and map it into a window at a fixed
 * address. Fixed rather than allocated because these are the addresses the
 * bare-metal implementation uses, and the DPM's own tables sit at known
 * offsets from them. */
/* Record a range the driver owns, so a client cannot bind over it.
 *
 * The overlap test consults sf->vm[] alone, and the scene, the DPM's page
 * table, the parameter heap and the scanout were bound straight through the
 * MMU without ever appearing there - so a VM_BIND at any of their addresses
 * was accepted and replaced their entries, which the uapi header says is
 * refused. A reservation carries no object; the unbind path refuses to drop
 * one and the teardown does not put it.
 *
 * The caller holds vm_lock. Every caller is under fire_lock as well, and
 * VM_BIND takes vm_lock before fire_lock, so taking vm_lock here was the
 * other half of a deadlock. */
static int sgx_vm_reserve(struct sgx_file *sf, u64 va, u64 size)
{
	struct sgx_binding *b;
	unsigned int w;

	lockdep_assert_held(&sf->vm_lock);
	for (w = 0; w < SGX_VM_COUNT; w++)
		if (sgx_in_window(va, size, sgx_windows[w].start,
				  sgx_windows[w].size))
			break;
	/* Outside every window there is nothing a client could bind. */
	if (w == SGX_VM_COUNT)
		return 0;
	if (sgx_vm_find(&sf->vm[w], va, size))
		return 0;		/* already reserved */
	b = kzalloc(sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	b->gpu_va = va;
	b->size = size;
	b->obj = NULL;
	b->window = w;
	if (sgx_vm_insert(&sf->vm[w], b)) {
		kfree(b);
		return -EBUSY;
	}
	return 0;
}

static int sgx_own_object(struct drm_device *dev, struct sgx_file *sf,
			  u64 va, u64 size, struct drm_gem_object **out,
			  u64 *out_va)
{
	struct drm_gem_shmem_object *shmem;
	int ret;

	shmem = drm_gem_shmem_create(dev, size);
	if (IS_ERR(shmem))
		return PTR_ERR(shmem);
	sgx_shmem_lowmem(shmem);
	ret = drm_gem_shmem_pin(shmem);
	if (ret) {
		drm_gem_object_put(&shmem->base);
		return ret;
	}
	ret = sgx_mmu_bind(&sf->mmu, &shmem->base, va, 0, size, false);
	if (ret) {
		drm_gem_shmem_unpin(shmem);
		drm_gem_object_put(&shmem->base);
		return ret;
	}
	*out = &shmem->base;
	*out_va = va;
	return sgx_vm_reserve(sf, va, size);
}

static void sgx_drop_object(struct sgx_file *sf, struct drm_gem_object **obj,
			    u64 va, u64 size)
{
	if (!*obj)
		return;
	sgx_mmu_bind(&sf->mmu, *obj, va, 0, size, true);
	sgx_obj_unpin(*obj);
	drm_gem_object_put(*obj);
	*obj = NULL;
}

/* The shmem helper's vmap and vunmap are the _locked variants: they assert the
 * object's reservation and count uses under it. Every object mapped here is
 * the driver's own and reached under fire_lock, so nothing has raced - but the
 * contract is the reservation, and lockdep says so on the first map. */
static int sgx_obj_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	int ret;

	ret = dma_resv_lock(obj->resv, NULL);
	if (ret)
		return ret;
	ret = drm_gem_shmem_vmap_locked(to_drm_gem_shmem_obj(obj), map);
	dma_resv_unlock(obj->resv);
	return ret;
}

static void sgx_obj_vunmap(struct drm_gem_object *obj, void *vaddr)
{
	struct iosys_map map;

	iosys_map_set_vaddr(&map, vaddr);
	dma_resv_lock(obj->resv, NULL);
	drm_gem_shmem_vunmap_locked(to_drm_gem_shmem_obj(obj), &map);
	dma_resv_unlock(obj->resv);
}

/* The scene has to be at least as large as the cookie says, and it grows with
 * the render target, so it is allocated on the first submit that needs it and
 * reallocated if a later one needs more. */
/* The scene's mapping is held for as long as the object is, so it has to go
 * back before the object does or the shmem helper warns and the pages stay
 * pinned. */
static void sgx_scene_unmap(struct sgx_scene *sc)
{
	if (!sc->cpu || !sc->obj)
		return;
	sgx_obj_vunmap(sc->obj, sc->cpu);
	sc->cpu = NULL;
}

/* One client's own parameter heap and DPM page table, bound at the addresses
 * every client uses.
 *
 * The pages behind them are this client's alone, so the binned geometry the
 * tiler writes is not in any other client's address space - which is what the
 * vendor gets from putting the parameter buffer in a DEVICE_MEMORY_HEAP_PERCONTEXT
 * heap (sgxinit.c:1837-1846, devicemem.c:200), its default build.
 *
 * The DPM page table is seeded from the one the single INIT handshake filled.
 * That table is a free list the vendor's host builds in software rather than
 * anything the hardware writes (InitialisePBBlockPageTable, sgxpb.c:260-308),
 * so a copy of it is a valid starting state for a heap of the same size at the
 * same address - and copying is what the earlier attempt at a per-client heap
 * lacked, which is why its tiler walked into an empty table. */
static int sgx_heap_private(struct drm_device *dev, struct sgx_device *sgx,
			    struct sgx_file *sf, u64 pt_size)
{
	struct drm_gem_shmem_object *shmem;
	struct iosys_map map;
	int ret;

	if (!sf->heap_obj) {
		shmem = drm_gem_shmem_create(dev, SGX_PARAM_BYTES);
		if (IS_ERR(shmem))
			return PTR_ERR(shmem);
		sgx_shmem_lowmem(shmem);
		ret = drm_gem_shmem_pin(shmem);
		if (ret) {
			drm_gem_object_put(&shmem->base);
			return ret;
		}
		sf->heap_obj = &shmem->base;
	}
	if (!sf->heap_pt_obj) {
		shmem = drm_gem_shmem_create(dev, pt_size);
		if (IS_ERR(shmem))
			return PTR_ERR(shmem);
		sgx_shmem_lowmem(shmem);
		ret = drm_gem_shmem_pin(shmem);
		if (ret) {
			drm_gem_object_put(&shmem->base);
			return ret;
		}
		sf->heap_pt_obj = &shmem->base;
	}
	ret = sgx_mmu_bind(&sf->mmu, sf->heap_obj, SGX_PARAM_VA, 0,
			   SGX_PARAM_BYTES, false);
	if (ret)
		return ret;
	ret = sgx_mmu_bind(&sf->mmu, sf->heap_pt_obj, SGX_DPM_PT_VA, 0,
			   pt_size, false);
	if (ret)
		return ret;

	/* Nothing to seed from until the one INIT load has run; the client
	 * that runs it seeds from its own table afterwards. */
	if (!sgx->dpm_pt_seed || sf->heap_ready)
		return 0;
	ret = sgx_obj_vmap(sf->heap_pt_obj, &map);
	if (ret)
		return ret;
	memcpy(map.vaddr, sgx->dpm_pt_seed, sgx->dpm_pt_seed_size);
	/* The DPM reads this without snooping. */
	drm_clflush_virt_range(map.vaddr, sgx->dpm_pt_seed_size);
	sgx_obj_vunmap(sf->heap_pt_obj, map.vaddr);
	memcpy(sf->heap_cookie, sgx->dpm_cookie, sizeof(sf->heap_cookie));
	sf->heap_ready = true;
	return 0;
}

/* Create the device's parameter heap and DPM page table if they do not exist,
 * and bind them into this client's address space.
 *
 * Every client sees them at the same addresses, so the one heap load the
 * hardware accepts per boot describes memory that every later client can
 * reach. The objects belong to the device and outlive any file. */
static int sgx_shared_bind(struct drm_device *dev, struct sgx_device *sgx,
			   struct sgx_file *sf)
{
	struct drm_gem_shmem_object *shmem;
	u64 pt_size;
	int ret;

	/* The addresses are the same either way; only the pages behind them
	 * differ, so everything above the MMU is unchanged. */
	pt_size = sgx_dpm_pt_bytes(SGX_PARAM_VA,
				   (u32)(SGX_PARAM_BYTES >> 12));
	sgx->param_va = SGX_PARAM_VA;
	sgx->param_size = SGX_PARAM_BYTES;
	sgx->dpm_pt_va = SGX_DPM_PT_VA;
	sgx->dpm_pt_size = pt_size;

	if (!sgx_heap_per_client && !sgx->param_obj) {
		shmem = drm_gem_shmem_create(dev, SGX_PARAM_BYTES);
		if (IS_ERR(shmem))
			return PTR_ERR(shmem);
		sgx_shmem_lowmem(shmem);
		ret = drm_gem_shmem_pin(shmem);
		if (ret) {
			drm_gem_object_put(&shmem->base);
			return ret;
		}
		sgx->param_obj = &shmem->base;
	}
	if (!sgx_heap_per_client && !sgx->dpm_pt_obj) {
		shmem = drm_gem_shmem_create(dev, pt_size);
		if (IS_ERR(shmem))
			return PTR_ERR(shmem);
		sgx_shmem_lowmem(shmem);
		ret = drm_gem_shmem_pin(shmem);
		if (ret) {
			drm_gem_object_put(&shmem->base);
			return ret;
		}
		sgx->dpm_pt_obj = &shmem->base;
	}
	if (sf->shared_bound)
		return 0;
	sf->heap_private = sgx_heap_per_client;
	if (sf->heap_private) {
		ret = sgx_heap_private(dev, sgx, sf, pt_size);
		if (ret)
			return ret;
	} else {
		ret = sgx_mmu_bind(&sf->mmu, sgx->param_obj, SGX_PARAM_VA, 0,
				   sgx->param_size, false);
		if (ret)
			return ret;
		ret = sgx_mmu_bind(&sf->mmu, sgx->dpm_pt_obj, SGX_DPM_PT_VA, 0,
				   sgx->dpm_pt_size, false);
		if (ret)
			return ret;
	}
	ret = sgx_vm_reserve(sf, SGX_PARAM_VA, sgx->param_size);
	if (ret)
		return ret;
	ret = sgx_vm_reserve(sf, SGX_DPM_PT_VA, sgx->dpm_pt_size);
	if (ret)
		return ret;
	sf->shared_bound = true;
	return 0;
}

static void sgx_oom_pt_unmap(struct sgx_file *sf)
{
	if (!sf->oom_pt_cpu || !sf->oom_pt_obj)
		return;
	sgx_obj_vunmap(sf->oom_pt_obj, sf->oom_pt_cpu);
	sf->oom_pt_cpu = NULL;
}

/* psb_validate_scene_pool() drops a scene whose size changed and allocates a
 * new one rather than keeping the buffer and re-describing it, so the macro
 * tile array a smaller cookie now points into is never the larger scene's
 * leftovers. */
static int sgx_scene_ensure(struct drm_device *dev, struct sgx_file *sf,
			    struct sgx_scene *sc, u32 scene_size)
{
	u64 va = SGX_SCENE_VA +
		 (u64)(sc - sf->scenes) * SGX_SCENE_SLOT_SPAN;
	int ret = 0;

	if (scene_size > SGX_SCENE_SLOT_SPAN) {
		drm_err(dev, "a %u byte scene does not fit a slot\n",
			scene_size);
		return -ENOSPC;
	}
	/* Kept while it is large enough: a client that renders to targets of
	 * several sizes - ioquake3 opengl2's shadow and post passes - freed
	 * and allocated the scene on every submit, 78 ms of setup each. */
	if (!sc->obj || sc->size < PAGE_ALIGN(scene_size)) {
		sgx_scene_unmap(sc);
		sgx_drop_object(sf, &sc->obj, sc->va, sc->size);
		ret = sgx_own_object(dev, sf, va, PAGE_ALIGN(scene_size),
				     &sc->obj, &sc->va);
		if (ret)
			return ret;
		sc->size = PAGE_ALIGN(scene_size);
		sc->cpu = NULL;
		sc->cleared = false;
	}

	return ret;
}

/* The recovery's private page table, allocated the first time a recovery needs
 * one rather than with the scene. Every frame paid for it otherwise, and doing
 * it on the ordinary path is what stopped the DPM taking the heap at all. */
static int sgx_oom_pt_ensure(struct drm_device *dev, struct sgx_file *sf)
{
	struct iosys_map map;
	int ret;

	if (sf->oom_pt_cpu)
		return 0;
	ret = sgx_own_object(dev, sf, SGX_OOM_PT_VA, PAGE_SIZE,
			     &sf->oom_pt_obj, &sf->oom_pt_va);
	if (ret)
		return ret;
	ret = sgx_obj_vmap(sf->oom_pt_obj, &map);
	if (ret) {
		drm_err(dev, "cannot map the recovery page table: %d\n", ret);
		return ret;
	}
	sf->oom_pt_cpu = map.vaddr;
	memset(sf->oom_pt_cpu, 0, SGX_OOM_PT_BYTES);
	return 0;
}

/* Drop every binding and reservation a file holds. */
static void sgx_vm_release(struct sgx_file *sf)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(sf->vm); i++) {
		struct rb_node *n = rb_first(&sf->vm[i]);

		while (n) {
			struct sgx_binding *b =
				rb_entry(n, struct sgx_binding, node);

			n = rb_next(n);
			/* A reservation carries no object: the driver's own
			 * mapping is torn down with the objects it owns. */
			if (b->obj) {
				sgx_mmu_bind(&sf->mmu, b->obj, b->gpu_va, 0,
					     b->size, true);
				sgx_obj_unpin(b->obj);
			}
			rb_erase(&b->node, &sf->vm[i]);
			if (b->obj)
				drm_gem_object_put(b->obj);
			kfree(b);
		}
	}
}

/* The addresses the driver's own objects sit at are the file's from the
 * start: the shared parameter heap and the DPM's table, the recovery's page
 * table and both scene slots. Reserved at the first submit instead, a client
 * could bind there first; the driver's bind then replaced the client's
 * entries while the client's record stayed in the tree, and its later unbind
 * cleared the driver's mapping. Now such a bind is refused outright. */
static int sgx_vm_reserve_fixed(struct sgx_file *sf)
{
	unsigned int i;
	int ret;

	mutex_lock(&sf->vm_lock);
	ret = sgx_vm_reserve(sf, SGX_PARAM_VA, SGX_PARAM_BYTES);
	if (!ret)
		ret = sgx_vm_reserve(sf, SGX_DPM_PT_VA,
				     sgx_dpm_pt_bytes(SGX_PARAM_VA,
						      (u32)(SGX_PARAM_BYTES >> 12)));
	if (!ret)
		ret = sgx_vm_reserve(sf, SGX_OOM_PT_VA, PAGE_SIZE);
	for (i = 0; !ret && i < SGX_SCENES_PER_FILE; i++)
		ret = sgx_vm_reserve(sf, SGX_SCENE_VA + i * SGX_SCENE_SLOT_SPAN,
				     SGX_SCENE_SLOT_SPAN);
	mutex_unlock(&sf->vm_lock);
	return ret;
}

static int sgx_open(struct drm_device *dev, struct drm_file *file)
{
	struct sgx_file *sf = kzalloc(sizeof(*sf), GFP_KERNEL);
	struct sgx_device *sgx = psb_sgx_of(dev);
	unsigned int i;
	int ret;

	if (!sf)
		return -ENOMEM;
	mutex_init(&sf->vm_lock);
	for (i = 0; i < ARRAY_SIZE(sf->vm); i++)
		sf->vm[i] = RB_ROOT;
	for (i = 0; i < SGX_SCENES_PER_FILE; i++)
		sf->scenes[i].ctx = -1;
	if (sgx_mmu_init(&sf->mmu)) {
		mutex_destroy(&sf->vm_lock);
		kfree(sf);
		return -ENOMEM;
	}
	ret = sgx_vm_reserve_fixed(sf);
	if (ret) {
		sgx_vm_release(sf);
		sgx_mmu_fini(&sf->mmu);
		mutex_destroy(&sf->vm_lock);
		kfree(sf);
		return ret;
	}
	/* Published only once it is whole. It was on sgx->files and counted in
	 * open_count before the page tables existed, and the failure path then
	 * freed it while it was still linked and without dropping the count -
	 * and DRM does not call postclose for an open that failed. A later
	 * client that stalls walks sgx->files and reads the freed file, and
	 * the leaked count defeats the last-client reset for good. */
	mutex_lock(&sgx->fire_lock);
	sgx->open_count++;
	list_add_tail(&sf->node, &sgx->files);
	mutex_unlock(&sgx->fire_lock);
	file->driver_priv = sf;
	return 0;
}

/* A client that exits without unbinding leaves its bindings behind, and each
 * one holds a reference on its object. Without this they live until the module
 * is unloaded - and the addresses stay occupied, so the next client cannot use
 * them either. */
static void sgx_postclose(struct drm_device *dev, struct drm_file *file)
{
	struct sgx_file *sf = file->driver_priv;
	unsigned int i;

	if (!sf)
		return;
	{
		struct sgx_device *sgx = psb_sgx_of(dev);

		mutex_lock(&sgx->fire_lock);
		/* A render still on the core reads this file's page tables and
		 * the objects below, and both go away here - and so does a 2D
		 * job, whose sequence page is one of them. */
		(void)sgx_render_wait(dev, sgx);
		/* A hardware context still naming one of this file's scenes
		 * would match a later scene that reused the address. Under
		 * fire_lock, which is what the pool is protected by. */
		for (i = 0; i < SGX_SCENES_PER_FILE; i++)
			sgx_ctx_forget(&sgx->ctx, &sf->scenes[i]);
		if (sgx->twod_pend.sf == sf)
			sgx->twod_pend.active = false;
		list_del(&sf->node);
		/* The directory the BIF holds is this file's, and it is freed
		 * below. Until the next submit re-arms, anything the core
		 * translates would walk a recycled page; give it an empty
		 * directory instead, which faults. */
		if (sgx->regs)
			sgx_mmu_point(sgx, sgx->null_pd_phys);
		/* The DPM's registers describe this file's heap, and its pages
		 * go away below. Left named, the next client's submit would
		 * skip the handover and bin into a free list for memory that
		 * is no longer mapped. */
		if (sgx->dpm_owner == sf)
			sgx->dpm_owner = NULL;
		mutex_unlock(&sgx->fire_lock);
	}
	sgx_vm_release(sf);
	for (i = 0; i < SGX_SCENES_PER_FILE; i++) {
		struct sgx_scene *sc = &sf->scenes[i];

		sgx_scene_unmap(sc);
		sgx_drop_object(sf, &sc->obj, sc->va, sc->size);
	}
	sgx_oom_pt_unmap(sf);
	sgx_drop_object(sf, &sf->oom_pt_obj, sf->oom_pt_va, PAGE_SIZE);
	/* This client's heap and the free list that described it. The
	 * ownership was dropped above, under fire_lock. */
	if (sf->heap_obj) {
		sgx_mmu_bind(&sf->mmu, sf->heap_obj, SGX_PARAM_VA, 0,
			     SGX_PARAM_BYTES, true);
		drm_gem_shmem_unpin(to_drm_gem_shmem_obj(sf->heap_obj));
		drm_gem_object_put(sf->heap_obj);
		sf->heap_obj = NULL;
	}
	if (sf->heap_pt_obj) {
		sgx_mmu_bind(&sf->mmu, sf->heap_pt_obj, SGX_DPM_PT_VA, 0,
			     psb_sgx_of(dev)->dpm_pt_size, true);
		drm_gem_shmem_unpin(to_drm_gem_shmem_obj(sf->heap_pt_obj));
		drm_gem_object_put(sf->heap_pt_obj);
		sf->heap_pt_obj = NULL;
	}
	if (sf->twod_fence_cpu && sf->twod_fence_obj)
		sgx_obj_vunmap(sf->twod_fence_obj, sf->twod_fence_cpu);
	sf->twod_fence_cpu = NULL;
	sgx_drop_object(sf, &sf->twod_fence_obj, SGX_TWOD_BASE_VA, PAGE_SIZE);
	sgx_mmu_fini(&sf->mmu);
	atomic64_sub(atomic64_read(&sf->scanout_gtt),
		     &psb_sgx_of(dev)->scanout_gtt);
	mutex_destroy(&sf->vm_lock);
	kfree(sf);
	file->driver_priv = NULL;

	/* Last one out puts the core back the way probe found it. */
	{
		struct sgx_device *sgx = psb_sgx_of(dev);
		bool last;

		mutex_lock(&sgx->fire_lock);
		if (sgx->open_count)
			sgx->open_count--;
		last = !sgx->open_count && sgx->dpm_dirty;
		if (last)
			sgx->dpm_dirty = false;
		mutex_unlock(&sgx->fire_lock);
		if (last && sgx_reset)
			sgx_core_restart(sgx);
	}
}

static int sgx_ioctl_vm_bind(struct drm_device *dev, void *data,
			     struct drm_file *file)
{
	struct drm_sgx_vm_bind *args = data;
	struct sgx_file *sf = file->driver_priv;
	struct sgx_device *sgx = psb_sgx_of(dev);
	struct drm_gem_object *obj;
	struct sgx_binding *b;
	int ret = 0;

	if (args->window >= ARRAY_SIZE(sgx_windows))
		return -EINVAL;
	if (!sgx_flags_ok(args->flags, SGX_BIND_UNBIND))
		return -EINVAL;
	if (!sgx_pad_ok(args->pad))
		return -EINVAL;
	if (!args->size || (args->size & ~PAGE_MASK) ||
	    (args->gpu_va & ~PAGE_MASK) || (args->offset & ~PAGE_MASK))
		return -EINVAL;
	if (!sgx_in_window(args->gpu_va, args->size,
			   sgx_windows[args->window].start,
			   sgx_windows[args->window].size))
		return -ERANGE;

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;
	/* By subtraction: both are u64 from userspace and only the alignment
	 * of the offset is checked, so the sum wraps and a range far past the
	 * object passes. sgx_mmu_bind() then walks the page array from that
	 * offset. */
	if (args->offset > obj->size ||
	    args->size > obj->size - args->offset) {
		drm_gem_object_put(obj);
		return -EINVAL;
	}

	if (!sf) {
		drm_gem_object_put(obj);
		return -EINVAL;
	}

	/* Against the fire, not only against other binds.
	 *
	 * A bind rewrites page-table entries and pulses the BIF's invalidate,
	 * and the submit holds fire_lock across the whole tiler-and-render
	 * sequence without taking vm_lock - so a client rebinding a texture
	 * at the fixed address the frame names could move the translation
	 * out from under a render already reading it. Ordinary for a client
	 * that changes texture between frames, which is why the one that does
	 * it constantly is the one whose renders did not finish. The submit
	 * takes the two in this order as well; nothing takes them the other
	 * way round. */
	mutex_lock(&sf->vm_lock);
	mutex_lock(&sgx->fire_lock);
	/* And against a render that was fired and not waited for: holding
	 * fire_lock no longer means the core is idle, so the translation this
	 * is about to change could still be one a render is walking. */
	(void)sgx_render_wait(dev, sgx);
	if (args->flags & SGX_BIND_UNBIND) {
		b = sgx_vm_find(&sf->vm[args->window], args->gpu_va, args->size);
		if (!b || b->obj != obj) {
			/* Naming an address a different object holds is a
			 * userspace bookkeeping error, and refusing it
			 * silently drops the frame that follows. */
			drm_err(dev,
				"unbind: win %u va 0x%llx size %llu handle %u: %s\n",
				args->window,
				(unsigned long long)args->gpu_va,
				(unsigned long long)args->size, args->handle,
				b ? "another object is bound there" :
				    "nothing is bound there");
			ret = -ENOENT;
		} else {
			sgx_mmu_bind(&sf->mmu, b->obj, b->gpu_va, 0, b->size,
				     true);
			sgx_obj_unpin(b->obj);
			rb_erase(&b->node, &sf->vm[args->window]);
			drm_gem_object_put(b->obj);
			kfree(b);
		}
	} else {
		b = kzalloc(sizeof(*b), GFP_KERNEL);
		if (!b) {
			ret = -ENOMEM;
		} else {
			b->gpu_va = args->gpu_va;
			b->size = args->size;
			b->obj = obj;
			b->window = args->window;
			ret = sgx_vm_insert(&sf->vm[args->window], b);
			if (!ret) {
				/* The pages have to exist before they can be
				 * mapped; a shmem object allocates them
				 * lazily. On failure the binding comes back
				 * out of the tree, so there is exactly one
				 * kfree on every path. */
				ret = sgx_obj_pin(obj);
				if (!ret)
					ret = sgx_mmu_bind(&sf->mmu, obj,
							   args->gpu_va,
							   args->offset,
							   args->size, false);
				if (ret)
					rb_erase(&b->node,
						 &sf->vm[args->window]);
			}
			if (ret)
				kfree(b);
			else
				drm_gem_object_get(obj);
		}
	}
	/* The BIF caches translations, and the invalidate was only being
	 * pulsed when the directory is installed. Binding a different object
	 * at an address something was already bound at then left the old
	 * translation in place: the render target and the texture both live at
	 * addresses the frame's relocations name, so rebinding at them is
	 * ordinary rather than exceptional, and what came back was the object
	 * that used to be there. */
	if (!ret)
		sgx_mmu_invalidate(sgx);
	mutex_unlock(&sgx->fire_lock);
	mutex_unlock(&sf->vm_lock);
	drm_gem_object_put(obj);
	return ret;
}

/* Does any single binding in the parameter window cover scene_size bytes? The
 * scene is one contiguous allocation - cookie[7] through cookie[11] are offsets
 * into it - so a submit whose heap is too small points the DPM's page and state
 * tables past the end of the object, which faults rather than renders. */
/* The first binding in a window, and its size. Used to find the scene and the
 * parameter heap without userspace naming them again in the submit. */
static u64 __maybe_unused sgx_window_va(struct sgx_file *sf,
					unsigned int window, u64 *size)
{
	struct rb_node *n;
	u64 va = 0;

	if (!sf)
		return 0;
	mutex_lock(&sf->vm_lock);
	n = rb_first(&sf->vm[window]);
	if (n) {
		struct sgx_binding *b = rb_entry(n, struct sgx_binding, node);

		va = b->gpu_va;
		if (size)
			*size = b->size;
	}
	mutex_unlock(&sf->vm_lock);
	return va;
}


/* How long a fire may take before the core is declared stuck. sgxtri waits
 * two seconds, which is what this was; a glmark2 scene of several thousand
 * triangles at this part's fill rate needs longer, and gave up mid-render with
 * the progress signature still changing - "core still working". The wait only
 * bounds how quickly a genuinely locked core is noticed, so it is cheap to be
 * generous, and tunable for a caller that wants it tighter. */
/* A second. Nothing this part renders correctly takes that long, so a fire
 * that does is a frame that failed - waiting ten seconds on it only delayed
 * the recovery and left the client blocked in the ioctl meanwhile. */
static unsigned int sgx_fire_timeout_ms = 1000;
module_param_named(sgx_fire_timeout_ms, sgx_fire_timeout_ms, uint, 0644);
MODULE_PARM_DESC(sgx_fire_timeout_ms,
		 "milliseconds a tiler or render fire may take (default 1000)");

#define SGX_FIRE_TIMEOUT_US	(sgx_fire_timeout_ms * 1000u)

/* How many further waits a render may have while it is visibly still
 * advancing. A locked core is still noticed in one timeout, because its
 * progress signature does not move; a slow one is no longer destroyed. */
/* One wait slice, and how many consecutive frozen checks declare the core
 * stopped. A stall is then noticed in about a tenth of a second rather than at
 * the whole timeout, and a slow render is never cut off while it advances. */
#define SGX_FIRE_SLICE_US	20000u
#define SGX_FIRE_FROZEN_MAX	3u

/* The same figure, as a parameter, so a suspected false freeze can be told
 * from a real one without a rebuild: raise it and see whether the frame comes
 * back. */
static unsigned int sgx_frozen_max = SGX_FIRE_FROZEN_MAX;
module_param_named(sgx_frozen_max, sgx_frozen_max, uint, 0644);
MODULE_PARM_DESC(sgx_frozen_max,
		 "consecutive frozen checks that declare the core stopped "
		 "(default 3, one per 20 ms slice)");

static unsigned int sgx_fire_extensions = 16;
module_param_named(sgx_fire_extensions, sgx_fire_extensions, uint, 0644);
MODULE_PARM_DESC(sgx_fire_extensions,
		 "further timeouts a render that is still advancing may have "
		 "(default 16)");

/* Whether the core is getting anywhere: the progress signature sampled three
 * times over 400 us. Identical three times is a core that has stopped. */
static bool sgx_making_progress(struct sgx_device *sgx)
{
	u32 a = sgx_progress_sig(sgx), b, c;

	udelay(200);
	b = sgx_progress_sig(sgx);
	udelay(200);
	c = sgx_progress_sig(sgx);
	return !(a == b && b == c);
}

/* Whether a render sleeps on the interrupt or spins on EVENT_STATUS.
 *
 * Spinning out a 5.4 ms render costs the whole 5.4 ms of a core, and the
 * vertex path this part runs is software on that same core: a perf profile of
 * ioquake3 put 23.9% of all CPU time inside this module, nearly all of it
 * under sgx_poll_reg(). The parameter is live - it is re-read once a frame and
 * the hardware enable mask follows it - so the old behaviour is one write to
 * sysfs away on a running machine. */
static bool sgx_irq_wait = true;
module_param_named(sgx_irq_wait, sgx_irq_wait, bool, 0644);
MODULE_PARM_DESC(sgx_irq_wait,
		 "sleep on the render-complete interrupt instead of polling "
		 "for it (default on)");

/* How often a sleeping wait re-reads EVENT_STATUS regardless. The interrupt is
 * what normally ends the wait; this bounds the damage if one is lost, or if
 * this part turns out not to raise the line for END_RENDER at all - the wait
 * then degrades to a sleeping poll at this period instead of failing. */
static unsigned int sgx_irq_recheck_us = 2000;
module_param_named(sgx_irq_recheck_us, sgx_irq_recheck_us, uint, 0644);
MODULE_PARM_DESC(sgx_irq_recheck_us,
		 "how often a sleeping wait re-reads the status register "
		 "(default 2000)");

/* What the driver asks the interrupt line for. Only the render's completion:
 * an event added here can no longer be polled for anywhere in the driver,
 * because gma_sgx_interrupt() acknowledges it out of EVENT_STATUS before any
 * poll can see it. TA_FINISHED, TA_TERMINATE, the DPM handshakes and the two
 * out-of-memory bits stay polled and stay visible. */
#define SGX_IRQ_EVENTS		(SGX_F_EV_END_RENDER | SGX_2D_EV_COMPLETE)

/* Line the hardware enable mask up with the parameter. Called under fire_lock
 * from the arm, so it cannot race a wait of its own.
 *
 * The two orders are not interchangeable. Enabling publishes the software mask
 * first, disabling takes the hardware down first, so the only state the window
 * can be caught in is "hardware quiet, driver expecting an interrupt" - which
 * the status re-read covers. The reverse, the handler acknowledging an event
 * the driver has stopped listening for, would lose it outright. */
static void sgx_irq_sync(struct sgx_device *sgx)
{
	u32 want = sgx_irq_wait ? SGX_IRQ_EVENTS : 0;

	if (READ_ONCE(sgx->event_irq_mask) == want)
		return;
	if (want) {
		WRITE_ONCE(sgx->event_irq_mask, want);
		gma_sgx_irq_enable(sgx->ddev, want);
	} else {
		gma_sgx_irq_enable(sgx->ddev, 0);
		WRITE_ONCE(sgx->event_irq_mask, 0);
	}
}

/* Drop any record of the event before the fire that will raise it, and pick up
 * a change to the parameter while there. The handler records every event it
 * acknowledges, including ones nothing was waiting for, so a bit left here
 * from an earlier frame would end the coming wait before it started. */
static void sgx_event_arm(struct sgx_device *sgx, u32 ev)
{
	unsigned long flags;

	sgx_irq_sync(sgx);
	spin_lock_irqsave(&sgx->event_lock, flags);
	sgx->event_pending &= ~ev;
	spin_unlock_irqrestore(&sgx->event_lock, flags);
}

static bool sgx_event_take(struct sgx_device *sgx, u32 ev)
{
	unsigned long flags;
	bool got;

	spin_lock_irqsave(&sgx->event_lock, flags);
	got = (sgx->event_pending & ev) == ev;
	sgx->event_pending &= ~ev;
	spin_unlock_irqrestore(&sgx->event_lock, flags);
	return got;
}

/* The sleeping form of sgx_wait_event()/sgx_wait_event_oom(): give the core up
 * until the interrupt handler records the event, waking every
 * sgx_irq_recheck_us to read the status register as well.
 *
 * The race a sleeping wait has to survive is the event arriving before the
 * sleeper is on the queue - between the fire and this call, or between two
 * passes of the loop. It cannot be lost. The handler stores into event_pending
 * under event_lock and only then wakes; wait_event_timeout() queues the task
 * before it evaluates the condition. A record that lands before the queueing
 * is read by the condition, one that lands after it delivers a wakeup, and one
 * that landed for an earlier frame was dropped by sgx_event_arm(). The status
 * re-read at the top of every pass covers the remaining case, an interrupt
 * that never comes at all.
 *
 * oom_ok mirrors sgx_wait_event_oom(): report an exhausted parameter heap
 * rather than waiting the timeout out on a tiler that is not going to finish.
 */
static int sgx_wait_event_sleep(struct sgx_device *sgx, u32 ev,
				unsigned int timeout_us, bool oom_ok)
{
	const struct sgx_kick_env *e = &sgx->scene.k;
	u64 start = ktime_to_us(ktime_get());

	for (;;) {
		bool irq = sgx_event_take(sgx, ev);
		u32 st = e->rd(e->priv, SGX_K_EVENT_STATUS);
		u64 waited;
		unsigned int rest;
		unsigned long tick;

		if (irq || (st & ev) == ev) {
			/* The handler acknowledged the event itself, so this
			 * write is usually a no-op on a bit that is already
			 * clear; the out-of-memory bits are not on the
			 * interrupt line and are still latched, and they are
			 * dropped here exactly as sgx_wait_event() does. */
			e->wr(e->priv, SGX_K_EVENT_HOST_CLEAR,
			      ev | (st & SGX_F_EV_OOM_MASK));
			if (irq)
				sgx->irq_events++;
			else
				sgx->poll_events++;
			return 0;
		}
		if (oom_ok) {
			if (st & SGX_F_EV_OOM_HARD) {
				e->wr(e->priv, SGX_K_EVENT_HOST_CLEAR,
				      st & SGX_F_EV_OOM_MASK);
				return 1;
			}
			if (st & SGX_F_EV_DPM_MEM_THRESH)
				e->wr(e->priv, SGX_K_EVENT_HOST_CLEAR,
				      SGX_F_EV_DPM_MEM_THRESH);
		}
		waited = ktime_to_us(ktime_get()) - start;
		if (waited >= timeout_us)
			return -EBUSY;
		rest = (unsigned int)(timeout_us - waited);
		if (sgx_irq_recheck_us && sgx_irq_recheck_us < rest)
			rest = sgx_irq_recheck_us;
		/* At least one tick, so a sub-jiffy remainder still sleeps
		 * rather than turning the loop back into a spin. The recheck
		 * period is therefore a jiffy at best; that only bounds the
		 * fallback, since the interrupt is what normally ends the
		 * wait and does not wait for a tick. */
		tick = usecs_to_jiffies(rest);
		if (!tick)
			tick = 1;
		wait_event_timeout(sgx->event_wq,
				   (READ_ONCE(sgx->event_pending) & ev) == ev,
				   tick);
	}
}

/* One wait for an event, sleeping when it is on the interrupt line and the
 * parameter allows it and spinning as before when it is not. */
static int sgx_wait_render(struct sgx_device *sgx, u32 ev,
			   unsigned int timeout_us)
{
	if ((READ_ONCE(sgx->event_irq_mask) & ev) == ev)
		return sgx_wait_event_sleep(sgx, ev, timeout_us, false);
	return sgx_wait_event(&sgx->scene.k, ev, timeout_us);
}

/* sgx_wait_event_no_oom() with the same choice of wait: inside a recovery
 * there is no tiler task to report an out-of-memory against, so it is re-armed
 * a bounded number of times rather than answered. */
static int sgx_wait_render_no_oom(struct sgx_device *sgx, u32 ev,
				  unsigned int timeout_us)
{
	unsigned int tries;

	if ((READ_ONCE(sgx->event_irq_mask) & ev) != ev)
		return sgx_wait_event_no_oom(&sgx->scene.k, ev, timeout_us);

	for (tries = 0; tries < SGX_F_NO_OOM_RETRIES; tries++) {
		int ret = sgx_wait_event_sleep(sgx, ev, timeout_us, true);

		if (ret <= 0)
			return ret;
	}
	return -EBUSY;
}

/* One out-of-memory recovery: a partial render, then the tiler resumed.
 *
 * Transcribed from frame_oom_cycle() in tools/baremetal/sgxtri.c:4522-4609,
 * which is what recovers every scene the bare-metal side renders. The phases,
 * in the order the hardware needs them:
 *
 *   1  stop the tiler and pick the mode        sgx_oom_abort()
 *   2  wait for it to acknowledge              TA_TERMINATE
 *   3  raster what is already binned           answers RASTER
 *   4  drain the DPM across a context swap     answers TA
 *   5  resume the tiler                        sgx_oom_partial(), via XHW_OOM
 *
 * A first out-of-memory takes both raster passes; a later one only the second,
 * because cookie[13] bit 31 is already set by then. The flags carry
 * XHW_OOM from here to the end of the frame, which is what routes the closing
 * fire into the resume rather than into an ordinary bind.
 *
 * SGX_TA_ZLS_BASE is programmed first. The resume enables the DPM's Z
 * load/store, but the only place that register is written is the clean-bind
 * branch, which every recovery fire skips - so it would otherwise carry
 * whatever the last clean bind left. sgxtri:4529-4540 does the same and
 * records that on hardware it made no measurable difference; it is transcribed
 * because leaving it out is a divergence, not because it is known to matter.
 */
/* The tiler writes the region headers, so a depth load can only be asked for
 * between the tiler finishing and the render firing. Returns 0 if the array is
 * not reachable. */
static u32 *sgx_scene_regions(struct sgx_scene *sc, const u32 *cookie, u32 *n)
{
	/* One header per sample tile, so a 2x2 render has four times as many
	 * as the macro-tile geometry alone would say. */
	u32 count = (cookie[0] ? 16u : 4u) * cookie[1] *
		    (sc->samples ? sc->samples * sc->samples : 1u);

	if (!sc->cpu || !count ||
	    (u64)cookie[7] + (u64)count * SGX_RH_DWORDS * 4u > sc->size)
		return NULL;
	*n = count;
	return (u32 *)((char *)sc->cpu + cookie[7]);
}

static int sgx_oom_cycle(struct drm_device *dev, struct sgx_device *sgx,
			 struct sgx_file *sf, struct sgx_scene *sc,
			 const u32 *ras, u32 ras_dwords,
			 const u32 *oom, u32 oom_dwords, u32 heap_va,
			 u32 *fire_flags, unsigned int n)
{
	u32 *cookie = sc->cookie;
	u32 bca = 0, rca = 0, oflags = 0;
	unsigned int pass;
	int ret;

	ret = sgx_oom_pt_ensure(dev, sf);
	if (ret)
		return ret;
	/* Per file, so it follows the address space rather than probe. */
	sgx->scene.oom_page_table = (u32)sf->oom_pt_va;
	sgx->scene.regions = sf->oom_pt_cpu;

	writel(heap_va + cookie[9], sgx->regs + SGX_S_TA_ZLS_BASE);

	sgx_oom_abort(&sgx->scene, cookie, &bca, &rca, &oflags);
	*fire_flags |= oflags;
	if (bca != SGX_S_RASTER_BLOCK || rca != SGX_S_TA) {
		drm_err(dev, "the abort asked for %u/%u, not a partial render\n",
			bca, rca);
		return -EIO;
	}

	if (sgx_wait_event_no_oom(&sgx->scene.k, SGX_F_EV_TA_TERMINATE,
				  SGX_FIRE_TIMEOUT_US)) {
		drm_err(dev, "the tiler never acknowledged the abort\n");
		return -EBUSY;
	}

	for (pass = 0; pass < 2; pass++) {
		sgx_event_arm(sgx, SGX_F_EV_END_RENDER);
		ret = sgx_fire_raster(&sgx->scene, (unsigned int)sc->ctx,
				      ras, ras_dwords,
				      cookie, heap_va, oom, oom_dwords,
				      *fire_flags, &rca);
		if (ret)
			return ret;
		if (sgx_wait_render_no_oom(sgx, SGX_F_EV_END_RENDER,
					   SGX_FIRE_TIMEOUT_US)) {
			drm_err(dev, "the partial render did not finish\n");
			return -EBUSY;
		}
		/* A pass that answered RASTER freed nothing, so there is no
		 * handback to wait for; anything else has to drain before the
		 * tiler is let go, or it bins into pages still being
		 * reclaimed. */
		if (rca != SGX_S_RASTER &&
		    sgx_wait_event_no_oom(&sgx->scene.k,
					  SGX_F_EV_DPM_3D_MEM_FREE,
					  SGX_FIRE_TIMEOUT_US)) {
			drm_err(dev, "the partial render never freed its pages\n");
			return -EBUSY;
		}
		if (rca == SGX_S_TA)
			break;
		if (rca != SGX_S_RASTER) {
			drm_err(dev, "the partial render answered %u\n", rca);
			return -EIO;
		}
	}
	if (rca != SGX_S_TA) {
		drm_err(dev, "the partial render never handed the tiler back\n");
		return -EIO;
	}

	/* The resume, reached because fire_flags still carries XHW_OOM. There
	 * is no TA kick on this path - the tiler is let go by the closing
	 * DPM_MODE write inside sgx_oom_partial(). */
	ret = sgx_scene_switch_fire(&sgx->scene, *fire_flags,
				    (unsigned int)sc->ctx, cookie,
				    heap_va, SGX_S_SCENE_ENGINE_TA,
				    SGX_S_SCENE_FLAG_SETUP |
				    SGX_S_SCENE_FLAG_SETUP_ONLY |
				    SGX_S_SCENE_FLAG_DIRTY |
				    SGX_S_SCENE_FLAG_COMPLETE, NULL, 0, &rca);
	if (ret)
		return ret;
	if (sgx_dpm_watch)
		drm_info(dev, "recovery %u: %s, ZLSCTL %08x\n", n,
			 (cookie[13] & 0x40000000u) ?
			 "came back with under 32 pages" : "headroom recovered",
			 readl(sgx->regs + SGX_S_DPM_STATE));
	return 0;
}

/* Hand back a fence for the frame just fired. It is created signalled, which
 * is only true because asking for one makes the submit wait in line for the
 * render however SGX_SUBMIT_DEFER_WAIT was set - see the fire path. */
static int sgx_signalled_fence_fd(struct sgx_device *sgx, __s32 *out)
{
	struct dma_fence *f;
	struct sync_file *sf;
	int fd;

	*out = -1;
	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	dma_fence_init(f, &sgx_fence_ops, &sgx->fence_lock, sgx->fence_ctx,
		       ++sgx->fence_seqno);
	dma_fence_signal(f);

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		dma_fence_put(f);
		return fd;
	}
	sf = sync_file_create(f);
	dma_fence_put(f);
	if (!sf) {
		put_unused_fd(fd);
		return -ENOMEM;
	}
	fd_install(fd, sf->file);
	*out = fd;
	return 0;
}

/* Wait out a render the submit fired but did not stay for.
 *
 * Everything that has to follow the fire is here: the progress-checked wait
 * for END_RENDER, the fault report and the recovery when it never arrives, the
 * timing, and the dealloc handshake the next frame's tiler depends on.
 * Splitting it from the fire is what lets the ioctl come back once the work is
 * queued.
 *
 * Called with fire_lock held, and with no other lock: the recovery inside it
 * takes the same ones the fire path does. Every path that can touch what the
 * render is still reading goes through here first - the next submit before it
 * reprograms anything, a rebind, the wait ioctl, close. */
/* Drain the device: a 2D job that was fired and not waited for, then a render
 * that was. Every path that has to see memory settled goes through here.
 *
 * The 2D job first, and not because the two can both be outstanding - they
 * cannot, since a submit drains both before it fires and a job drains the
 * render before it pushes - but because it is the cheaper test. */
static int sgx_render_wait_at(struct drm_device *dev, struct sgx_device *sgx,
			      unsigned int line)
{
	unsigned int i;
	int t;

	/* Counted only when there was a render to drain: that is the wait
	 * which keeps the next frame's tiler off the running render */
	for (i = 0; sgx->pend.active && i < ARRAY_SIZE(sgx->drain); i++)
		if (!sgx->drain[i].line || sgx->drain[i].line == line) {
			sgx->drain[i].line = (u16)line;
			sgx->drain[i].n++;
			break;
		}
	t = sgx_twod_drain(dev, sgx);
	int r = sgx_render_wait_only(dev, sgx);

	return r ? r : t;
}

#define SGX_CR_PERF		0x0040
#define SGX_CR_PERF_COUNTER0	0x0044
/* EMU_3D_CYCLE, TA_OR_3D_CYCLE, MEM_READ, MEM_WRITE */
static const u16 sgx_perf_emu[4] = { 0x0e90, 0x0eb8, 0x0eb4, 0x0ebc };

static void sgx_perf_read(struct sgx_device *sgx, u32 *v)
{
	unsigned int i;

	for (i = 0; i < 9; i++)
		v[i] = readl(sgx->regs + SGX_CR_PERF_COUNTER0 + 4u * i);
	for (i = 0; i < 4; i++)
		v[9 + i] = readl(sgx->regs + sgx_perf_emu[i]);
}

/* Select the group with a clear, as the vendor's UpdateHWPerfRegs does */
static void sgx_perf_select(struct sgx_device *sgx)
{
	int g = sgx_perf_rotate ? (int)(sgx->perf_win % 16u) : sgx_perf_group;

	if (g == sgx->perf_sel)
		return;
	writel(((u32)g << 9) | 0x1ffu, sgx->regs + SGX_CR_PERF);
	writel((u32)g << 9, sgx->regs + SGX_CR_PERF);
	sgx->perf_sel = g;
	memset(sgx->perf_sum, 0, sizeof(sgx->perf_sum));
}

static int sgx_render_wait_only(struct drm_device *dev, struct sgx_device *sgx)
{
	struct sgx_file *sf = sgx->pend.sf;
	struct sgx_scene *sc = sgx->pend.sc;
	ktime_t t_in = sgx->pend.t_in;
	ktime_t t_ta = sgx->pend.t_ta;
	ktime_t t_ras = sgx->pend.t_ras;
	u32 rca = sgx->pend.rca;
	u32 width = sgx->pend.w, height = sgx->pend.h;
	bool vistest = sgx->pend.vistest;
	int ret;

	if (!sgx->pend.active)
		return 0;
	/* The mapping can go away while a frame is outstanding, and the wait
	 * is nothing but register reads. Nothing is recoverable from here, so
	 * the frame is dropped rather than polled at an unmapped address. */
	if (!sgx->regs) {
		sgx_ctx_put(&sgx->ctx, sgx->pend.ctx);
		sgx->pend.ctx = -1;
		atomic_set(&sgx->done_seq, sgx->pend.seq);
		WRITE_ONCE(sgx->pend.active, false);
		return -ENODEV;
	}
	sgx_kick_env_init(&sgx->scene.k, sgx, sgx->use_ctrl);

	ret = sgx_wait_render(sgx, SGX_F_EV_END_RENDER,
			     SGX_FIRE_SLICE_US);
	/* A render that is still advancing is slow, not stuck. It used
	 * to be recovered anyway, which aborts the sweep part way: the
	 * tiles that had finished kept their pixels and the rest kept
	 * what was loaded back, so the frame came out split down the
	 * middle with the far side wrong. That is what ioquake3's
	 * heaviest frames looked like - and they need several seconds
	 * at this part's fill rate. Ten seconds outright was tried
	 * before and reverted because it delays noticing a core that
	 * really is stuck; extending only while the signature moves
	 * keeps that notice at one timeout. */
	if (ret) {
		unsigned int waited = SGX_FIRE_SLICE_US;
		unsigned int cap = SGX_FIRE_TIMEOUT_US *
				   (1u + sgx_fire_extensions);
		unsigned int frozen = 0;

		/* Short slices with a progress check between them.
		 * A core that has stopped is then noticed in tens of
		 * milliseconds instead of at the timeout - there is no
		 * interrupt for a stall, only the BIF fault has one -
		 * while a render that is merely slow is left alone for
		 * as long as its signature keeps moving. */
		while (ret && waited < cap) {
			if (sgx_making_progress(sgx))
				frozen = 0;
			else if (++frozen >= (sgx_frozen_max ? sgx_frozen_max :
							       SGX_FIRE_FROZEN_MAX))
				break;
			ret = sgx_wait_render(sgx,
					     SGX_F_EV_END_RENDER,
					     SGX_FIRE_SLICE_US);
			waited += SGX_FIRE_SLICE_US;
		}
		if (sgx_timing)
			drm_info(dev, "render %s after %u us\n",
				 ret ? (frozen >= (sgx_frozen_max ?
						   sgx_frozen_max :
						   SGX_FIRE_FROZEN_MAX) ?
					"stopped" : "timed out") :
				       "finished", waited);
	}
	/* Before anything below can take a lock or recover: the counters are
	 * this render's and the next fire has to start from zero. A render
	 * that did not finish is harvested too - the count is then partial,
	 * which the caller learns from the lost-render report, but leaving the
	 * registers loaded would add this frame to the next one's.
	 *
	 * Nothing clears the counters during a partial render, so a query that
	 * spans one keeps its count. The vendor loses it: without
	 * SGX_FEATURE_VISTEST_IN_MEMORY its partial render clears all eight
	 * (spm.asm:2276-2287). Do not copy that here. */
	if (vistest)
		sgx_vistest_harvest(sgx, sf);
	if (sgx_timing) {
		ktime_t now = ktime_get();

		s64 r = ktime_us_delta(now, t_ras);

		sgx->t_pre += ktime_us_delta(t_ta, t_in);
		sgx->t_ta += ktime_us_delta(t_ras, t_ta);
		sgx->t_ras += r;
		if (sgx->perf_sel >= 0 && (sgx_perf_group >= 0 || sgx_perf_rotate)) {
			u32 v[13];
			unsigned int i;

			sgx_perf_read(sgx, v);
			for (i = 0; i < 13; i++)
				sgx->perf_sum[i] += v[i] - sgx->pend.perf0[i];
		}
		/* An average over submits of two different jobs - a
		 * client's scene and the server's composite of it -
		 * hides which one costs. */
		if (!sgx->t_n || r < sgx->t_ras_min)
			sgx->t_ras_min = r;
		if (!sgx->t_n || r > sgx->t_ras_max)
			sgx->t_ras_max = r;
		if (++sgx->t_n >= 64) {
			/* Named, because a deferred wait does not measure the
			 * render: it measures the fire to whenever something
			 * came back for it, and the caller's own CPU work is
			 * inside that. */
			drm_info(dev,
				 "timing over %u frames: setup %llu us, tiler %llu us, render %llu us (min %lld max %lld, %ux%u, %s wait), %llu partial render(s), %llu overlapped\n",
				 sgx->t_n, div_u64(sgx->t_pre, sgx->t_n),
				 div_u64(sgx->t_ta, sgx->t_n),
				 div_u64(sgx->t_ras, sgx->t_n),
				 sgx->t_ras_min, sgx->t_ras_max,
				 width, height,
				 sgx_async ? "deferred" : "in-line",
				 (unsigned long long)(sgx->recoveries - sgx->t_rec0),
				 (unsigned long long)(sgx->ctx.overlaps - sgx->t_ovl0));
			{
				char d[160] = "";
				unsigned int i, o = 0;

				for (i = 0; i < ARRAY_SIZE(sgx->drain) &&
					    sgx->drain[i].line; i++)
					o += scnprintf(d + o, sizeof(d) - o,
						       " %u:%u", sgx->drain[i].line,
						       sgx->drain[i].n);
				if (o)
					drm_info(dev, "renders drained by line:%s\n", d);
				memset(sgx->drain, 0, sizeof(sgx->drain));
			}
			if (sgx->perf_sel >= 0 &&
			    (sgx_perf_group >= 0 || sgx_perf_rotate)) {
				char d[256] = "";
				unsigned int i, o = 0;
				u64 px = (u64)width * height;

				/* per render, and per thousand pixels */
				for (i = 0; i < 13; i++)
					o += scnprintf(d + o, sizeof(d) - o,
						" %llu/%llu",
						div_u64(sgx->perf_sum[i], sgx->t_n),
						px ? div64_u64(sgx->perf_sum[i] *
							       1000u,
							       px * sgx->t_n) :
						0ull);
				drm_info(dev, "perf group %d (c0..c8, emu 3d ta|3d rd wr):%s\n",
					 sgx->perf_sel, d);
				memset(sgx->perf_sum, 0, sizeof(sgx->perf_sum));
				sgx->perf_win++;
			}
			/* Per window: both counters run for the life of the device. */
			sgx->t_rec0 = sgx->recoveries;
			sgx->t_ovl0 = sgx->ctx.overlaps;
			sgx->t_pre = sgx->t_ta = sgx->t_ras = 0;
			sgx->t_n = 0;
		}
	}
	if (sgx_regdump &&
	    (!sgx_regdump_w || width == sgx_regdump_w) &&
	    sc->cpu) {
		const u32 *p = (const u32 *)((char *)sc->cpu +
					     ((size_t)sc->clear_start << 12));
		size_t k, dw = (size_t)sc->clear_pages << 10;
		struct iosys_map pm;
		const u32 *heap = NULL;
		unsigned int shown = 0;

		struct drm_gem_object *po = sf->heap_private ? sf->heap_obj
							     : sgx->param_obj;

		if (po && !sgx_obj_vmap(po, &pm))
			heap = pm.vaddr;

		for (k = 0; k < dw; k++) {
			if (!p[k])
				continue;
			drm_info(dev, "rgn %u %08x\n",
				 (unsigned)k, p[k]);
			/* The record's low 24 bits name parameter
			 * memory in 32-byte units; show what the ISP
			 * reads from the block. */
			if (heap && shown < 3) {
				u64 at = (u64)(p[k] & 0x00ffffffu) << 5;
				unsigned int q;

				shown++;
				if (at + 64 > sgx->param_size)
					continue;
				for (q = 0; q < 16; q++)
					drm_info(dev,
						 "par %llu+%u %08x\n",
						 at, q * 4,
						 heap[(at >> 2) + q]);
			}
		}
		if (heap)
			sgx_obj_vunmap(po, (void *)heap);
	}
	if (sgx_regdump &&
	    (!sgx_regdump_w || width == sgx_regdump_w)) {
		static const struct { u32 first, last; } blk[] = {
			{ 0x0000, 0x00fc }, { 0x0150, 0x03fc },
			{ 0x0400, 0x0bfc }, { 0x0c00, 0x0ffc },
		};
		unsigned int b, o;

		for (b = 0; b < ARRAY_SIZE(blk); b++)
			for (o = blk[b].first; o <= blk[b].last; o += 4)
				drm_info(dev, "pre %04x %08x\n", o,
					 readl(sgx->regs + o));
		sgx_regdump = false;
	}

	if (ret) {
		u32 ev = readl(sgx->regs + SGX_K_EVENT_STATUS);
		u32 s1 = sgx_progress_sig(sgx), s2, s3;

		udelay(200);
		s2 = sgx_progress_sig(sgx);
		udelay(200);
		s3 = sgx_progress_sig(sgx);

		if (ev & SGX_F_EV_OOM_MASK)
			drm_err(dev,
				"render ran out of parameter memory (events 0x%08x)\n",
				ev);
		else
			drm_err(dev,
				"render did not finish (events 0x%08x), core %s: 0x%08x 0x%08x 0x%08x\n",
				ev,
				(s1 == s2 && s2 == s3) ?
				"stalled" : "still working",
				s1, s2, s3);
		drm_err(dev,
			"  frame %llu for %s[%d]; DPM free 0x%08x state 0x%08x, TA state 0x%08x, ISP ctrl 0x%08x\n",
			sgx->frames, current->comm, current->pid,
			readl(sgx->regs + SGX_S_DPM_FREE),
			readl(sgx->regs + SGX_S_DPM_STATE),
			readl(sgx->regs + SGX_S_TA_STATE),
			readl(sgx->regs + SGX_S_ISP_CTRL));
		drm_err(dev, "  events2 0x%08x events3 0x%08x\n",
			readl(sgx->regs + SGX_CR_EVENT_STATUS2),
			readl(sgx->regs + 0x0138));
		/* CLKGATESTATUS names the block that still has work,
		 * which is what tells a stalled unit from an idle
		 * core; the rest say what it is waiting on. */
		drm_err(dev,
			"  clkgate 0x%08x (isp %u tsp %u ta %u dpm %u use %u), bif req 0x%08x bank 0x%08x, pds pc 0x%08x, 3d 0x%08x, 2d 0x%08x\n",
			readl(sgx->regs + SGX_CR_CLKGATESTATUS),
			!!(readl(sgx->regs + SGX_CR_CLKGATESTATUS) & SGX_CR_CLKGATE_ISP),
			!!(readl(sgx->regs + SGX_CR_CLKGATESTATUS) & SGX_CR_CLKGATE_TSP),
			!!(readl(sgx->regs + SGX_CR_CLKGATESTATUS) & SGX_CR_CLKGATE_TA),
			!!(readl(sgx->regs + SGX_CR_CLKGATESTATUS) & SGX_CR_CLKGATE_DPM),
			!!(readl(sgx->regs + SGX_CR_CLKGATESTATUS) & SGX_CR_CLKGATE_USE),
			readl(sgx->regs + SGX_CR_BIF_MEM_REQ_STAT),
			readl(sgx->regs + SGX_CR_BIF_BANK_STATUS),
			readl(sgx->regs + SGX_CR_PDS_PC_BASE),
			readl(sgx->regs + SGX_S_3D_STATUS),
			readl(sgx->regs + SGX_CR_2D_BLIT_STATUS));
		sgx_report_faults_for(sgx, sf, "render");
		sgx_stall_recover(sgx, sf,
				  "a render that did not finish");
		goto done;
	}

	/* The render ending is only half of a frame. psb_raster_done()
	 * runs when RASTER_DONE and DEALLOC have both arrived, and
	 * DEALLOC is DPM_3D_MEM_FREE: the 3D core telling the DPM it
	 * has finished handing parameter pages back. Without this wait
	 * the next frame's tiler bins into pages still being reclaimed
	 * underneath it. A fire that answered RASTER frees nothing, so
	 * that case is skipped - psb_schedule.c:718-720 synthesises it
	 * rather than waiting. */
	if (sgx_dpm_watch)
		drm_info(dev,
			 "frame %llu ended: DPM free 0x%08x state 0x%08x\n",
			 sgx->frames,
			 readl(sgx->regs + SGX_S_DPM_FREE),
			 readl(sgx->regs + SGX_S_DPM_STATE));
	if (rca != SGX_S_RASTER) {
		ret = sgx_wait_event(&sgx->scene.k,
				     SGX_F_EV_DPM_3D_MEM_FREE,
				     SGX_FIRE_TIMEOUT_US);
		if (ret) {
			drm_err(dev,
				"the 3D core never freed its parameter memory\n");
			sgx_report_faults_for(sgx, sf, "dealloc");
			sgx_stall_recover(sgx, sf,
					  "a deallocation that did not finish");
			goto done;
		}
	}

	sgx->stalls = 0;
done:
	/* The render is over however it ended, so the context it held is free.
	 * Left held, the next submit would be refused a context rather than
	 * given the one nothing is using. */
	sgx_ctx_put(&sgx->ctx, sgx->pend.ctx);
	sgx->pend.ctx = -1;
	atomic_set(&sgx->done_seq, sgx->pend.seq);
	WRITE_ONCE(sgx->pend.active, false);
	return ret;
}

/* Keep a copy of the DPM page table the one INIT handshake filled, so a later
 * client's own table can start from it. Taken before the first frame runs,
 * because the first frame is what changes it. */
static int sgx_dpm_seed_capture(struct sgx_device *sgx, struct sgx_file *sf)
{
	struct drm_gem_object *obj = sf->heap_private ? sf->heap_pt_obj
						     : sgx->dpm_pt_obj;
	struct iosys_map map;
	int ret;

	if (!sf->heap_private || sgx->dpm_pt_seed || !obj)
		return 0;
	sgx->dpm_pt_seed = vmalloc(sgx->dpm_pt_size);
	if (!sgx->dpm_pt_seed)
		return -ENOMEM;
	ret = sgx_obj_vmap(obj, &map);
	if (ret) {
		vfree(sgx->dpm_pt_seed);
		sgx->dpm_pt_seed = NULL;
		return ret;
	}
	memcpy(sgx->dpm_pt_seed, map.vaddr, sgx->dpm_pt_size);
	sgx_obj_vunmap(obj, map.vaddr);
	sgx->dpm_pt_seed_size = sgx->dpm_pt_size;
	memcpy(sf->heap_cookie, sgx->dpm_cookie, sizeof(sf->heap_cookie));
	sf->heap_ready = true;
	return 0;
}

/* Hand the DPM to this client's heap.
 *
 * The registers are device-wide and the pages behind them are not: the base,
 * span and tail the load writes are addresses in the submitting file's own
 * page tables, and the free list they describe is in that file's own DPM page
 * table. Re-issuing the register load - without INIT, which the hardware takes
 * once per power-on - is what makes them describe this client's heap. It is
 * the same save and restore the vendor's microkernel does on a pointer compare
 * against the loaded HWPBDesc (sgx_utils.asm:978-1097, 3d.asm:2554-2610).
 *
 * Safe only between frames, which is where it runs: the caller holds
 * fire_lock and has already waited out any deferred render, including the
 * DPM_3D_MEM_FREE that hands the parameter pages back - so the free list is
 * whole and its initial head and tail are the state, not a stale copy of it.
 * That is why there is no read-back of the DPM's counters to match the
 * vendor's Store half. */
static int sgx_dpm_take(struct drm_device *dev, struct sgx_device *sgx,
			struct sgx_file *sf)
{
	int ret;

	if (!sf->heap_private || sgx->dpm_owner == sf)
		return 0;
	/* Nothing to hand over yet: the INIT load has not run, or this client
	 * bound its heap before there was a table to seed it from. */
	if (!sf->heap_ready) {
		drm_err(dev, "the client's parameter heap was never seeded\n");
		return -EIO;
	}
	ret = sgx_ta_mem_load(&sgx->scene.k, (u32)SGX_DPM_PT_VA,
			      (u32)SGX_PARAM_VA,
			      SGX_H_MEM_FLAG_TA | SGX_H_MEM_FLAG_RASTER |
			      SGX_H_MEM_FLAG_HOSTA | SGX_H_MEM_FLAG_HOSTD,
			      sf->heap_cookie);
	if (ret) {
		drm_err(dev, "the DPM did not take this client's heap\n");
		sgx_stall_recover(sgx, sf, "a heap handover the DPM refused");
		return ret;
	}
	sgx->dpm_owner = sf;
	return 0;
}

/* Is this object bound anywhere in the file's address space? */
static bool sgx_obj_is_bound(struct sgx_file *sf, struct drm_gem_object *obj)
{
	unsigned int w;

	for (w = 0; w < SGX_VM_COUNT; w++) {
		struct rb_node *n;

		for (n = rb_first(&sf->vm[w]); n; n = rb_next(n)) {
			struct sgx_binding *b =
				rb_entry(n, struct sgx_binding, node);

			if (b->obj == obj)
				return true;
		}
	}
	return false;
}

/* Every handle the caller names has to be one it holds - and, for a frame,
 * one it has an address for.
 *
 * A submit carries absolute addresses and no relocations, so userspace and
 * the kernel have to agree about where each object is. When they do not, the
 * frame fires at an address nothing backs and the part reports an MMU fault
 * from whichever unit asked - which is a page number and a requestor, and
 * says nothing about whose buffer it was or that a binding had gone. The
 * winsys refuses to submit a buffer it thinks is unbound, so a handle that
 * arrives here with no binding is exactly that disagreement, and naming it is
 * worth an ioctl's return.
 *
 * bound is false for the handle checks that are not a frame's. */
static int sgx_check_handles(struct drm_device *dev, struct drm_file *file,
			     struct sgx_file *sf, u64 uptr, u32 count,
			     bool bound)
{
	u32 *handles;
	u32 k;

	if (!count)
		return 0;
	/* A sanity bound on what userspace may name, not a hardware one - the
	 * list is copied with memdup_user() and nothing downstream is sized by
	 * it. Sixty-four was costing ioquake3 a whole frame per swap: the
	 * driver's own texture budget is set below it, and a frame that samples
	 * more distinct textures than fit ends there. At four bytes a handle
	 * this is a kilobyte. */
	if (count > SGX_SUBMIT_MAX_HANDLES)
		return -EINVAL;
	handles = memdup_user(u64_to_user_ptr(uptr), count * sizeof(u32));
	if (IS_ERR(handles))
		return PTR_ERR(handles);
	for (k = 0; k < count; k++) {
		struct drm_gem_object *o = drm_gem_object_lookup(file, handles[k]);

		if (!o) {
			kfree(handles);
			return -ENOENT;
		}
		if (bound && sgx_bind_check && sf &&
		    !sgx_obj_is_bound(sf, o)) {
			drm_err(dev,
				"submit: object %u (handle %u of %u) is not bound in this address space; the frame would fault at whatever address it names\n",
				handles[k], k + 1, count);
			drm_gem_object_put(o);
			kfree(handles);
			return -EINVAL;
		}
		drm_gem_object_put(o);
	}
	kfree(handles);
	return 0;
}

static int sgx_ioctl_submit(struct drm_device *dev, void *data,
			    struct drm_file *file)
{
	struct drm_sgx_submit *args = data;
	struct sgx_device *sgx = psb_sgx_of(dev);
	struct sgx_file *sf = file->driver_priv;
	struct sgx_cookie_caps caps = { 0, 0 };	/* SGX535 rev 1.2.1 */
	struct sgx_scene *sc;
	ktime_t t_in = ktime_get(), t_ta = 0;
	u32 *cookie;
	/* Samples along each axis, 1 or 2 - the part has no other mode. */
	u32 samples = (args->flags & SGX_SUBMIT_MSAA_2X2) ? 2u : 1u;
	u32 *ta = NULL, *ras = NULL, *oom = NULL;
	u32 fire_flags = SGX_S_FIRE_FLAG_RASTER_DEALLOC;
	unsigned int noom = 0;
	u32 rca = 0;
	u64 heap_va;
	bool overlapped = false;
	int ret;

	if (!sgx_flags_ok(args->flags, SGX_SUBMIT_NO_PRESENT |
				       SGX_SUBMIT_FENCE_OUT |
				       SGX_SUBMIT_DEFER_WAIT |
				       SGX_SUBMIT_VISTEST |
				       SGX_SUBMIT_MSAA_2X2))
		return -EINVAL;
	/* Nothing here waits on a fence, so a caller handing one over would be
	 * told its ordering was honoured when it was not. Refused instead. */
	if (args->in_sync_fd >= 0)
		return -EINVAL;
	if (!args->width || !args->height ||
	    args->width > 2048 || args->height > 2048)
		return -EINVAL;
	if (!args->ta_stream_count || args->ta_stream_count > 4096 ||
	    args->raster_stream_count > 4096 ||
	    args->oom_stream_count > 4096)
		return -EINVAL;
	if (!sgx_pad_ok(args->oom_pad))
		return -EINVAL;

	/* The object list. Userspace names every object the frame touches, and
	 * until now the kernel carried the field and ignored it - which made
	 * the winsys filling it in, and the tests asserting it arrived,
	 * assertions about nothing.
	 *
	 * Checking it is cheap and it is the difference between a submit that
	 * references an object this client bound and one that references a
	 * handle it made up. */
	ret = sgx_check_handles(dev, file, sf, args->bo_handles,
				args->bo_count, true);
	if (ret)
		return ret;

	ta = memdup_user(u64_to_user_ptr(args->ta_stream),
			 args->ta_stream_count * sizeof(u32));
	if (IS_ERR(ta))
		return PTR_ERR(ta);
	ret = sgx_check_stream(ta, args->ta_stream_count);
	if (ret)
		goto out;

	if (args->raster_stream_count) {
		ras = memdup_user(u64_to_user_ptr(args->raster_stream),
				  args->raster_stream_count * sizeof(u32));
		if (IS_ERR(ras)) {
			ret = PTR_ERR(ras);
			ras = NULL;
			goto out;
		}
		ret = sgx_check_stream(ras, args->raster_stream_count);
		if (ret)
			goto out;
	}

	if (args->oom_stream_count) {
		oom = memdup_user(u64_to_user_ptr(args->oom_stream),
				  args->oom_stream_count * sizeof(u32));
		if (IS_ERR(oom)) {
			ret = PTR_ERR(oom);
			oom = NULL;
			goto out;
		}
		ret = sgx_check_stream(oom, args->oom_stream_count);
		if (ret)
			goto out;
	}

	/* Everything above is validation. Below is the frame.
	 *
	 * The scene lives at the parameter heap's GPU address: cookie[7]
	 * through cookie[11] are offsets into it, so the fire path needs the
	 * base and the cookie together or it programs the DPM at nothing. */
	/* The fire path's offset is the *scene*, not the parameter heap:
	 * cookie[7] through cookie[11] are offsets into the scene, and on this
	 * hardware the two live in different windows. */
	/* Both locks, in the order VM_BIND and SCANOUT take them. The shared
	 * heap, the scene and the recovery's page table are all reserved in
	 * sf->vm[] from under fire_lock, so the address-space lock has to be
	 * held before it - taken inside, it waited on a VM_BIND that was
	 * holding it and waiting for fire_lock. */
	mutex_lock(&sf->vm_lock);
	mutex_lock(&sgx->fire_lock);
	/* Checked inside the lock, not before it: the mapping can go away
	 * between the test and the first register write otherwise. */
	if (!sgx->regs) {
		ret = -ENODEV;
		goto unlock_early;
	}
	/* The frame before this one may still be on the core. Everything below
	 * rearms the MMU, clears a scene and reprograms the DPM out from under
	 * it, so it is drained here - before the first of that, and not at the
	 * "unlock" label, which is only reachable once this frame owns a
	 * hardware scene.
	 *
	 * A failure is the *previous* frame's, and its recovery has already
	 * reset the core; this frame is refused rather than fired into the
	 * middle of that, which is what a failed submit has always meant here -
	 * the caller drops it and builds the next one from scratch. */
	/* Skipped only when the incoming frame can take the context the render
	 * is not in, and belongs to the same file, so nothing per device moves
	 * under it. sgx_ctx_take() below still refuses if no context is free,
	 * and the wait then happens where it always did. */
	/* Only the tiler may overlap: the render this frame fires waits for
	 * the one in flight below, as psb_schedule_raster() does. The DPM
	 * table registers of SGX_CTX_MODE_TABLES are not per context. */
	if (!(sgx_ctx_overlap && sgx_scene_ctx == SGX_CTX_MODE_TWO &&
	      sgx->pend.active && sgx->pend.sf == sf &&
	      sgx_ctx_free_other(&sgx->ctx, sgx->pend.ctx))) {
		ret = sgx_render_wait(dev, sgx);
		if (ret)
			goto unlock_early;
	} else {
		/* psb_schedule.c:298-300 holds the tiler while 2D is busy */
		ret = sgx_twod_drain(dev, sgx);
		if (ret)
			goto unlock_early;
		overlapped = true;
		sgx->ctx.overlaps++;
	}

	/* The scene cookie: macro-tile geometry and the heap layout the fire
	 * path reads. Userspace does not supply it and must not - the recovery
	 * path depends on the sizes matching what the DPM was programmed with.
	 *
	 * Built once per geometry and kept: the fire writes scene state back
	 * into it, and handing it a fresh one every frame is what made the DPM
	 * allocate new parameter pages for each and never reuse any.
	 *
	 * Under both locks and after the drain: a size change drops the scene
	 * object and allocates another, and two threads of one process
	 * submitting at once raced here, one freeing what the other had just
	 * taken and both writing the same page tables. */
	sc = &sf->scenes[sf->cur_scene];
	cookie = sc->cookie;
	/* The sample count belongs in the key: a scene built for one sample
	 * has a quarter of the region headers a 2x2 render indexes, and
	 * reusing it would have the tiler write past the array. */
	if (sc->w != args->width || sc->h != args->height ||
	    sc->samples != samples) {
		ret = sgx_scene_info_ms(&caps, args->width, args->height,
					samples, samples, cookie, &sc->need,
					&sc->clear_start, &sc->clear_pages);
		if (ret)
			goto unlock_early;
		sc->w = args->width;
		sc->h = args->height;
		sc->samples = samples;
		sc->cleared = false;
	}
	ret = sgx_scene_ensure(dev, sf, sc, sc->need);
	if (ret)
		goto unlock_early;
	heap_va = sc->va;
	/* psb_schedule.c:150-188: a scene keeps the hardware context it last
	 * fired on if nothing has taken it since, otherwise it takes the least
	 * recently returned one, so two busy clients alternate rather than one
	 * of them owning a context for the life of the file.
	 *
	 * A refusal here means every context still belongs to a render that
	 * was never waited for, which the drain above should have settled. It
	 * is an error rather than a context taken anyway: firing a second
	 * scene into the DPM context a running render is deallocating from
	 * locks the part. */
	ret = sgx_ctx_take(&sgx->ctx, sc);
	if (ret < 0) {
		drm_err(dev, "no free hardware scene context\n");
		goto unlock_early;
	}
	sc->ctx = ret;
	ret = 0;
	if (sgx_scene_ctx_log)
		drm_info(dev,
			 "frame %llu: file %p scene %u on context %d (%lu kept, %lu switched, %lu refused, %lu overlapped)\n",
			 sgx->frames, sf, sf->cur_scene, sc->ctx,
			 sgx->ctx.reuses, sgx->ctx.switches,
			 sgx->ctx.refusals, sgx->ctx.overlaps);

	/* Set before anything is programmed, not after it has worked: a submit
	 * that fails is exactly the one that leaves the core needing a restart,
	 * and marking it only on success meant the next client inherited the
	 * wreckage. */
	/* The scene's region array is cleared at the start of every frame.
	 * sgxtri does it in frame_scene_clear() and nothing here did: the
	 * records from the frame before were still in place, and the DPM
	 * tracks its pages through them, so it never took any back. */
	if (sc->obj && sc->clear_pages && !sc->cleared) {
		if (!sc->cpu) {
			struct iosys_map map;

			ret = sgx_obj_vmap(sc->obj, &map);
			if (ret) {
				drm_err(dev, "cannot map the scene: %d\n", ret);
				goto unlock;
			}
			sc->cpu = map.vaddr;
		}
		{
			size_t at = (size_t)sc->clear_start << 12;
			size_t n = (size_t)sc->clear_pages << 12;

			if (at + n > sc->size) {
				drm_err(dev,
					"scene clear %zu+%zu past a %llu byte scene\n",
					at, n, sc->size);
				ret = -EINVAL;
				goto unlock;
			}
			/* What the frame before left in the range about to be
			 * cleared. If a frame with two draw records leaves
			 * more behind than one with a single record, and it
			 * grows, that is the accumulation the failure looks
			 * like - and if it does not, the scene is not where
			 * whatever runs out is kept. */
			if (sgx_dpm_watch) {
				const u32 *p = (const u32 *)
					((char *)sc->cpu + at);
				size_t i, nz = 0, dw = n / 4;
				u32 last = 0;

				for (i = 0; i < dw; i++)
					if (p[i]) {
						nz++;
						last = (u32)i;
					}
				drm_info(dev,
					 "scene: %zu of %zu dwords live, highest at %u\n",
					 nz, dw, last);
			}
			memset((char *)sc->cpu + at, 0, n);
			/* The scene is ordinary cached memory and the GPU
			 * reads it without snooping, so the zeroes have to be
			 * out of the CPU's cache before the tiler looks. */
			drm_clflush_virt_range((char *)sc->cpu + at, n);
		}
	}

	sgx->dpm_dirty = true;
	sgx->frames++;

	/* A frame that stalls is recovered and tried again. The core comes back
	 * from sgx_stall_recover() in the state a fresh one is in, so a retry
	 * is a first attempt rather than a second one on damaged hardware, and
	 * a transient stall costs latency instead of a frame. It is bounded:
	 * a frame the hardware will never finish must fail, not spin. */
	ret = 0;
	sgx_kick_env_init(&sgx->scene.k, sgx, sgx->use_ctrl);
	sgx->scene.isp_reset = sgx_isp_reset;
	sgx->scene.zls = (sgx_zls & SGX_ZLS_DPM) != 0;
	/* Re-read per submit, so the parameter can be turned off under a client
	 * that is already running rather than only at load. */
	sgx->scene.spm = sgx_spm;
	/* Point the hardware at this file's address space. Every submit does
	 * it: another file may have run in between, and its directory is not
	 * this one. */
	/* The device's parameter heap and DPM page table go into this client's
	 * address space before its directory is armed, so the addresses the
	 * single heap load named resolve for every client that submits. */
	ret = sgx_shared_bind(dev, sgx, sf);
	if (ret) {
		drm_err(dev, "cannot bind the shared parameter heap: %d\n",
			ret);
		goto unlock;
	}
	/* Overlapped, the BIF already holds this file's directory and VM_BIND
	 * invalidated for its own changes; no BIF pause under a live render. */
	if (!overlapped)
		sgx_mmu_arm(sgx, &sf->mmu);
	if (sgx_pte_watch) {
		u64 tva = sgx_windows[SGX_VM_SURFACE].start;
		unsigned int pde = sgx_mmu_pde_of(tva);
		u32 *pt = sf->mmu.pt[pde];

		drm_info(dev,
			 "file %p ctx %u pd 0x%08lx target va 0x%08llx -> pte 0x%08x\n",
			 sf, sc->ctx, sf->mmu.pd_phys, tva,
			 pt ? pt[sgx_mmu_pte_of(tva)] : 0xdeadbeefu);
	}
	/* and this file's USE base registers, for the same reason */
	sgx_use_arm(&sgx->scene.k, &sf->use);


	/* The DPM has to know where the parameter heap is before a scene can
	 * be tiled into it. Once per *device*, not per file: the hardware
	 * takes the handshake a single time per boot, and the heap it is given
	 * is the device's, bound into every client at the same address. */
	if (!sgx->dpm_loaded) {
		u64 param_sz = sgx->param_size;
		u64 param_va = sgx->param_va;
		u64 pt_va = sgx->dpm_pt_va;
		u32 sz;

		if (!param_va || !pt_va) {
			ret = -ENOSPC;
			goto unlock;
		}
		{
			u32 have = (u32)(param_sz >> 12);
			/* Sized for the whole mapped heap, not for this
			 * frame. The load happens once per boot - the
			 * hardware refuses a second INIT handshake - so
			 * whatever it is told has to serve every client that
			 * follows, including ones with much larger render
			 * targets. Sizing it from the first frame's cookie
			 * meant a 128x128 test set the budget and the next
			 * client ran the tiler off the end of it. */
			u32 dp = sgx_dpm_pages(cookie[1], have);

			/* A quarter of the mapped heap, which is exactly the
			 * ratio the heap is allocated at: userspace maps four
			 * times what the DPM is told so the tiler has room to
			 * overrun into. Telling it the whole heap removed that
			 * headroom and the tiler faulted off the end; telling
			 * it the first frame's estimate let a 128x128 client
			 * set the budget for every client after it. */
			if (dp < have / SGX_DPM_CAP_MULTIPLIER)
				dp = have / SGX_DPM_CAP_MULTIPLIER;
			drm_info(dev, "DPM load: cookie[1] %u, have %u, dp %u (quarter %u)\n",
				 cookie[1], have, dp,
				 have / SGX_DPM_CAP_MULTIPLIER);

			/* Refuse rather than trim. Handing the DPM fewer pages
			 * than the scene needs does not make it bin less: the
			 * tiler runs off the end of the heap, faults, and the
			 * core is then wedged until the machine is power
			 * cycled - no soft reset, D3hot or fault clear brings
			 * it back. An error the caller can act on is worth
			 * more than a frame it will not get anyway. */
			if (dp > have) {
				drm_err(dev,
					"parameter heap too small for %ux%u: %u pages needed, %u bound\n",
					args->width, args->height, dp, have);
				ret = -ENOSPC;
				goto unlock;
			}
			ret = sgx_ta_mem_info(dp, sgx->dpm_cookie, &sz);
			if (ret)
				goto unlock;
			drm_dbg(dev,
				"DPM: heap 0x%08llx %llu pages mapped, %u given; pt 0x%08llx %llu bytes\n",
				 param_va, param_sz >> 12, dp, pt_va,
				 sgx->dpm_pt_size);
			drm_dbg(dev,
				"DPM cookie: pages %u avail %u tail %u, mtiles %u\n",
				 sgx->dpm_cookie[2], sgx->dpm_cookie[3],
				 sgx->dpm_cookie[6], cookie[1]);
		}
		ret = sgx_ta_mem_load(&sgx->scene.k, (u32)pt_va, (u32)param_va,
				      SGX_H_MEM_FLAG_TA |
				      SGX_H_MEM_FLAG_RASTER |
				      SGX_H_MEM_FLAG_HOSTA |
				      SGX_H_MEM_FLAG_HOSTD |
				      SGX_H_MEM_FLAG_INIT, sgx->dpm_cookie);
		/* Once this starts it does not stop: a client that stalled the
		 * render and went away leaves the DPM holding the heap, and
		 * every later load is refused. Measured 2026-09-04: a module
		 * reload does not clear it even though both resets do run -
		 * the device reaches D3hot (PMCSR 0x0003, No_Soft_Reset clear)
		 * and SGX_CS_RESET_DPM is in the mask. A warm reboot does
		 * clear it, so the power cycle this asks for elsewhere is
		 * more than it needs. */
		if (ret) {
			drm_err(dev, "the DPM did not take the heap\n");
			sgx_stall_recover(sgx, sf, "a heap the DPM refused");
			goto unlock;
		}
		sgx->dpm_loaded = true;
		sgx->dpm_pages = sgx->dpm_cookie[2];
		sgx->dpm_owner = sf;
		ret = sgx_dpm_seed_capture(sgx, sf);
		if (ret)
			goto unlock;
		/* What the DPM ended up with, to hold against sgxtri's. */
		drm_dbg(dev,
			"DPM regs: base 0x%08x span 0x%08x tail 0x%08x global 0x%08x\n",
			 readl(sgx->regs + SGX_H_DPM_TA_BASE),
			 readl(sgx->regs + SGX_H_DPM_TA_BASE + 4),
			 readl(sgx->regs + SGX_H_DPM_TA_TAIL_2),
			 readl(sgx->regs + SGX_H_DPM_TA_GLOBAL));
		drm_dbg(dev,
			"DPM regs: localA 0x%08x localB 0x%08x localC 0x%08x tailreg 0x%08x\n",
			 readl(sgx->regs + SGX_H_DPM_TA_LOCAL_A),
			 readl(sgx->regs + SGX_H_DPM_TA_LOCAL_B),
			 readl(sgx->regs + SGX_H_DPM_TA_LOCAL_C),
			 readl(sgx->regs + SGX_H_DPM_TA_TAIL));
	}

	ret = sgx_dpm_take(dev, sgx, sf);
	if (ret)
		goto unlock;

	/* What the DPM has left, per submit. A frame with more than one draw
	 * record does not get all its parameter pages back and the third such
	 * frame in a file fails; which of these counters walks says where the
	 * pages are being recorded, and that is a measurement rather than
	 * another guess. */
	if (sgx_dpm_watch)
		drm_info(dev,
			 "DPM: tail 0x%08x global 0x%08x A 0x%08x B 0x%08x C 0x%08x tailreg 0x%08x\n",
			 readl(sgx->regs + SGX_H_DPM_TA_TAIL_2),
			 readl(sgx->regs + SGX_H_DPM_TA_GLOBAL),
			 readl(sgx->regs + SGX_H_DPM_TA_LOCAL_A),
			 readl(sgx->regs + SGX_H_DPM_TA_LOCAL_B),
			 readl(sgx->regs + SGX_H_DPM_TA_LOCAL_C),
			 readl(sgx->regs + SGX_H_DPM_TA_TAIL));

	/* Everything the frame reads - the state heap, the shader code, the
	 * draw records, the geometry - was written by userspace through
	 * write-combining mappings, and a syscall does not drain the write
	 * combining buffers. Without a fence here the tiler can read what was
	 * in memory before the frame was built, which faults nowhere and shows
	 * up as a frame that simply never finishes. */
	wmb();
	/* A fault the running render latched stays for its own wait to report */
	if (!overlapped)
		sgx_fault_clear(sgx);
	/* The clean bind about to run clears the DPM's state and control
	 * tables for this context at the addresses the registers already hold,
	 * and the only path that ever programs them is an out-of-memory
	 * recovery - so they name whichever scene recovered last, in whichever
	 * address space it belonged to. Naming this scene's own is what makes
	 * the clear land inside the scene it is clearing. */
	if (sgx_scene_ctx == SGX_CTX_MODE_TABLES) {
		writel((u32)heap_va + cookie[10],
		       sgx->regs + SGX_S_DPM_PAGE_TABLE);
		writel((u32)heap_va + cookie[11],
		       sgx->regs + SGX_S_DPM_STATE_TABLE);
	}
	t_ta = ktime_get();
	ret = sgx_fire_ta(&sgx->scene, (unsigned int)sc->ctx, ta,
			  args->ta_stream_count,
			  cookie,
			  (u32)heap_va, oom, args->oom_stream_count,
			  fire_flags, &rca);
	if (ret)
		goto unlock;
	/* A scene bigger than the parameter heap is not an error: the tiler
	 * says so, the scene is rendered as far as it got, the pages that
	 * frees are handed back and the tiler carries on into them. Without
	 * this loop that report was indistinguishable from a tiler that hung,
	 * and the frame was thrown away. */
	for (;;) {
		ret = sgx_wait_event_oom(&sgx->scene.k, SGX_F_EV_TA_FINISHED,
					 SGX_FIRE_TIMEOUT_US);
		if (ret <= 0)
			break;
		if (!args->raster_stream_count || !args->oom_stream_count) {
			drm_err(dev,
				"out of parameter memory with no way to recover: %u raster, %u out-of-memory dword(s)\n",
				args->raster_stream_count,
				args->oom_stream_count);
			ret = -ENOSPC;
			break;
		}
		if (++noom > sgx_max_oom) {
			drm_err(dev,
				"the scene did not fit after %u recoveries\n",
				noom - 1);
			ret = -ENOSPC;
			break;
		}
		/* The partial render needs the 3D core the overlapped render
		 * still holds: psb_ta_done() queues it behind that raster. */
		if (overlapped && sgx->pend.active) {
			ret = sgx_render_wait_only(dev, sgx);
			if (ret)
				goto unlock;
		}
		ret = sgx_oom_cycle(dev, sgx, sf, sc, ras,
				    args->raster_stream_count, oom,
				    args->oom_stream_count, (u32)heap_va,
				    &fire_flags, noom);
		if (ret)
			break;
	}
	if (noom && !ret)
		sgx->recoveries += noom;
	/* After the tiler, not before it. Reading these at the top of a submit
	 * shows the same values whether or not the frame before consumed
	 * anything and gave it back, which is the flaw in the first pass of
	 * this measurement: what a frame costs is only visible once its own
	 * tiling is done. */
	/* And the DPM's page table, which is a buffer object this driver owns
	 * rather than a register it cannot see. If a frame with two draw
	 * records leaves more of it written than one with a single record,
	 * that is the per-block cost the failure has the shape of. */
	if (sgx_dpm_watch && !ret) {
		struct drm_gem_object *pt = sf->heap_private ? sf->heap_pt_obj
							     : sgx->dpm_pt_obj;
		struct iosys_map m;

		if (pt && !sgx_obj_vmap(pt, &m)) {
			const u32 *p = m.vaddr;
			size_t i, nz = 0, dw = sgx->dpm_pt_size / 4;
			u32 hi = 0;

			for (i = 0; i < dw; i++)
				if (p[i]) {
					nz++;
					hi = (u32)i;
				}
			drm_info(dev, "DPM pt: %zu of %zu dwords set, highest %u\n",
				 nz, dw, hi);
			sgx_obj_vunmap(pt, m.vaddr);
		}
	}
	if (sgx_dpm_watch && !ret)
		drm_info(dev,
			 "after TA: tail 0x%08x global 0x%08x A 0x%08x B 0x%08x C 0x%08x tailreg 0x%08x\n",
			 readl(sgx->regs + SGX_H_DPM_TA_TAIL_2),
			 readl(sgx->regs + SGX_H_DPM_TA_GLOBAL),
			 readl(sgx->regs + SGX_H_DPM_TA_LOCAL_A),
			 readl(sgx->regs + SGX_H_DPM_TA_LOCAL_B),
			 readl(sgx->regs + SGX_H_DPM_TA_LOCAL_C),
			 readl(sgx->regs + SGX_H_DPM_TA_TAIL));
	if (ret) {
		u32 ev = readl(sgx->regs + SGX_K_EVENT_STATUS);

		if (ev & SGX_F_EV_OOM_MASK)
			drm_err(dev,
				"tiler ran out of parameter memory (events 0x%08x)\n",
				ev);
		else
			drm_err(dev, "tiler did not finish (events 0x%08x)\n",
				ev);
		sgx_report_faults_for(sgx, sf, "tiler");
		sgx_stall_recover(sgx, sf, "a tiler that did not finish");
		goto unlock;
	}

	if (sgx_zls & (SGX_ZLS_LOG_RGN | SGX_ZLS_MARK_RGN)) {
		u32 nrgn = 0, *rh = sgx_scene_regions(sc, cookie, &nrgn);
		u32 i;

		for (i = 0; rh && i < nrgn; i++) {
			u32 *r = rh + i * SGX_RH_DWORDS;

			if ((sgx_zls & SGX_ZLS_LOG_RGN) &&
			    (r[0] | r[1] | r[2]))
				drm_info(dev, "region %u: %08x %08x %08x\n",
					 i, r[0], r[1], r[2]);
			if (sgx_zls & SGX_ZLS_MARK_RGN)
				r[0] |= SGX_RH_ZLOADENABLE;
			/* Region header 2 names where this region's Z lives,
			 * as (addr >> 4) in 24 bits under the BIF's ZLS
			 * window. The tiler leaves it zero. */
			if (sgx_zls & SGX_ZLS_BASE_TILED)
				r[2] = ((sgx_zls_base + i * 1024u) >> 4) &
				       0x00ffffffu;
			else if (sgx_zls & SGX_ZLS_BASE_LINEAR) {
				u32 x = (r[0] >> 16) & 0xffu, y = r[0] & 0xffu;
				u32 at = sgx_zls_base +
					 (y << 3) * args->width * 4u +
					 ((x << 3) << 2);

				r[2] = (at >> 4) & 0x00ffffffu;
			}
		}
		/* The scene is cached and the GPU does not snoop. */
		if (rh && (sgx_zls & SGX_ZLS_MARK_RGN))
			drm_clflush_virt_range(rh,
					       nrgn * SGX_RH_DWORDS * 4u);
	}

	if (args->raster_stream_count) {
		/* One render at a time, started once the last has ended and
		 * freed its pages (psb_schedule.c:345, 848); its END_RENDER is
		 * taken before the arm below can drop it. */
		if (overlapped && sgx->pend.active) {
			ret = sgx_render_wait_only(dev, sgx);
			if (ret)
				goto unlock;
		}
		wmb();
		/* The fault register latches, and the tiler phase above may
		 * have left one in it - so without this the render's fault
		 * report names an address the render never asked for. */
		sgx_fault_clear(sgx);
		/* Before the fire, not after it: the record the interrupt
		 * handler leaves has to be empty when the event that fills it
		 * is raised, and a render can finish inside the fire. */
		sgx_event_arm(sgx, SGX_F_EV_END_RENDER);
		if (sgx_timing && (sgx_perf_group >= 0 || sgx_perf_rotate)) {
			sgx_perf_select(sgx);
			sgx_perf_read(sgx, sgx->pend.perf0);
		}
		ret = sgx_fire_raster(&sgx->scene, (unsigned int)sc->ctx, ras,
				      args->raster_stream_count, cookie,
				      (u32)heap_va, oom,
				      args->oom_stream_count, fire_flags,
				      &rca);
		if (ret)
			goto unlock;
		/* The render is on the core. What the wait needs goes with it,
		 * because the thread that comes back for it is whichever one
		 * takes fire_lock next and that may be another client's. */
		WRITE_ONCE(sgx->pend.seq, sgx->kick_seq + 1u);
		WRITE_ONCE(sgx->kick_seq, sgx->kick_seq + 1u);
		/* The number before the flag: the interrupt reads them in the
		 * other order. */
		smp_wmb();
		WRITE_ONCE(sgx->pend.active, true);
		sgx->pend.sf = sf;
		sgx->pend.sc = sc;
		sgx->pend.ctx = sc->ctx;
		sgx->pend.rca = rca;
		sgx->pend.w = args->width;
		sgx->pend.h = args->height;
		sgx->pend.t_in = t_in;
		sgx->pend.t_ta = t_ta;
		sgx->pend.t_ras = ktime_get();
		sgx->pend.vistest = (args->flags & SGX_SUBMIT_VISTEST) != 0;
		/* Deferred only when the caller asked for it and nothing in
		 * this submit needs the answer now. A fence handed out before
		 * the render has ended would be a lie, and everything that
		 * reads one takes it for done. */
		if (!sgx_async || !(args->flags & SGX_SUBMIT_DEFER_WAIT) ||
		    (args->flags & SGX_SUBMIT_FENCE_OUT)) {
			ret = sgx_render_wait(dev, sgx);
			if (ret)
				goto unlock;
		}
	} else {
		sgx->stalls = 0;
	}

unlock:
	/* Least recently used again, and the pool moves on so the next frame
	 * does not rebuild the scene this one just rendered from -
	 * psb_scene.c:281 advances cur_scene on the final pass the same way.
	 * The scene keeps its region array only if the frame got that far.
	 *
	 * A render left on the core keeps its context instead: it is still
	 * deallocating that scene's parameter pages in it, and the thread that
	 * waits releases it. */
	if (sc->ctx >= 0) {
		if (sgx->pend.active && sgx->pend.sc == sc)
			sgx_ctx_hold(&sgx->ctx, sc->ctx, sc);
		else
			sgx_ctx_put(&sgx->ctx, sc->ctx);
	}
	sc->cleared = false;
	sf->cur_scene = (sf->cur_scene + 1) % SGX_SCENES_PER_FILE;
unlock_early:
	mutex_unlock(&sgx->fire_lock);
	mutex_unlock(&sf->vm_lock);
	if (ret)
		goto out;

	if (!(args->flags & SGX_SUBMIT_FENCE_OUT)) {
		args->out_sync_fd = -1;
		goto out;
	}
	ret = sgx_signalled_fence_fd(sgx, &args->out_sync_fd);
out:
	kfree(ta);
	kfree(ras);
	kfree(oom);
	return ret;
}

static int sgx_ioctl_use_base(struct drm_device *dev, void *data,
			      struct drm_file *file)
{
	struct drm_sgx_use_base *args = data;
	struct sgx_file *sf = file->driver_priv;
	u32 reg = 0, off = 0;
	int ret;

	(void)dev;
	if (!sf)
		return -EINVAL;
	if (args->data_master > SGX_USE_DM_PIXEL)
		return -EINVAL;
	if (!args->size || args->gpu_va > 0xffffffffull)
		return -EINVAL;

	mutex_lock(&sf->vm_lock);
	ret = sgx_use_grab(&sf->use, (u32)args->gpu_va, args->size,
			   args->data_master, &reg, &off);
	mutex_unlock(&sf->vm_lock);
	if (ret)
		return ret;
	args->reg = reg;
	args->offset = off;
	return 0;
}

/* Drain the device: come back once the render the last submit fired has ended.
 *
 * This is the other half of SGX_SUBMIT_DEFER_WAIT. The submit no longer waits,
 * so userspace has to say where it needs the result - before it reads a
 * surface back, before it overwrites the state, the shader code or a texture
 * the render is still reading, and before it hands a buffer to anything else.
 * Cheap when nothing is outstanding: the wait returns on the first test. */
static int sgx_ioctl_wait(struct drm_device *dev, void *data,
			  struct drm_file *file)
{
	struct drm_sgx_wait *args = data;
	struct sgx_device *sgx = psb_sgx_of(dev);
	int ret;

	(void)file;
	if (!sgx_flags_ok(args->flags, 0) || !sgx_pad_ok(args->pad))
		return -EINVAL;
	mutex_lock(&sgx->fire_lock);
	ret = sgx_render_wait(dev, sgx);
	mutex_unlock(&sgx->fire_lock);
	return ret;
}

/* The ISP's visibility counters, as running totals for this file.
 *
 * The counters are device registers on this core - SGX535 has no
 * SGX_FEATURE_VISTEST_IN_MEMORY (sgxfeaturedefs.h:189-232) - and a submitted
 * stream is register writes, so userspace has no way to read one. This is that
 * way. What it returns is not the register: it is what the harvest above has
 * summed, so the difference between two reads is what the renders between them
 * counted, however many frame splits that was.
 *
 * The totals are per file, and the harvest attributes each render to the file
 * that fired it, so two clients counting into the same register index do not
 * mix. Two contexts on one file share the totals, which is why the register
 * pool userspace allocates from is per file as well. */
static int sgx_ioctl_vistest(struct drm_device *dev, void *data,
			     struct drm_file *file)
{
	struct drm_sgx_vistest *args = data;
	struct sgx_device *sgx = psb_sgx_of(dev);
	struct sgx_file *sf = file->driver_priv;
	unsigned int i;
	int ret = 0;

	if (!sgx_flags_ok(args->flags, SGX_VISTEST_WAIT))
		return -EINVAL;
	mutex_lock(&sgx->fire_lock);
	if (args->flags & SGX_VISTEST_WAIT)
		ret = sgx_render_wait(dev, sgx);
	/* Only this file's own render matters: another client's outstanding
	 * frame cannot add to these totals, and reporting it as pending would
	 * make a caller poll for something that will never change. */
	args->pending = (sgx->pend.active && sgx->pend.sf == sf) ? 1 : 0;
	for (i = 0; i < SGX_VISTEST_REGS; i++)
		args->count[i] = sf->vistest[i];
	mutex_unlock(&sgx->fire_lock);
	return ret;
}

/* ---- the 2D block ----
 *
 * A separate engine from the 3D pipeline: no scene, no PDS, no shaders. It
 * takes block-header commands through a slave port in the register window and
 * addresses memory through the BIF as offsets from BIF_TWOD_REQ_BASE, which
 * sgx_cold_init() points at the surface window's start. The BIF translates
 * those through whatever directory DIR_LIST_BASE0 holds, so a 2D job runs on
 * the same page tables as a render, and it runs behind the same lock.
 *
 * Ordering is by construction rather than by fence: a job drains the render
 * the last submit left on the core before it touches the page-directory
 * register - the render may be another file's, and re-arming under it faults
 * - and it does not return until its own sequence number has landed in
 * memory. A blit into a target a deferred render writes therefore waits for
 * it, and a render sampling a blit's destination is submitted after the blit
 * has ended. The DDK's ukernel keeps the same rule under
 * USE_SUPPORT_NO_TA2D_OVERLAP, 2d.asm:449-458: no 2D while a tiler runs.
 *
 * Completion is memory-visible, the way psb_blit_sequence() made it: the
 * kernel appends a 1x1 fill of the sequence number into the page at the
 * request base - its own, and the one the engine's offset-0 touch lands on -
 * then FENCE and FLUSH. The FLUSH raises EVENT_STATUS bit 27 - "flush 2d
 * blits and generate interrupt", sgxdefs.h:8865 - which ends the sleep; the
 * word in the page is what says the job is done, because BLIT_STATUS[23:0]
 * counts FENCE and FLUSH blocks and says nothing about the blits between
 * them (work/twod-cursor/README.md).
 */

/* The sequence page is the page at the request base: outside every window, so
 * no client can bind it and no user offset resolves to it - a surface word of
 * zero names it and the binding lookup below refuses it. The pixel sits away
 * from offset 0, which is what the engine touches of its own accord. */
#define SGX_TWOD_FENCE_PIXEL	0x800u

static int sgx_twod_fence_ensure(struct drm_device *dev, struct sgx_file *sf)
{
	struct iosys_map map;
	int ret;

	if (sf->twod_fence_cpu)
		return 0;
	ret = sgx_own_object(dev, sf, SGX_TWOD_BASE_VA, PAGE_SIZE,
			     &sf->twod_fence_obj, &sf->twod_fence_va);
	if (ret)
		return ret;
	ret = sgx_obj_vmap(sf->twod_fence_obj, &map);
	if (ret) {
		drm_err(dev, "cannot map the 2D sequence page: %d\n", ret);
		return ret;
	}
	sf->twod_fence_cpu = map.vaddr;
	memset(sf->twod_fence_cpu, 0, PAGE_SIZE);
	drm_clflush_virt_range(sf->twod_fence_cpu, PAGE_SIZE);
	return 0;
}

/* The engine writes the page and the CPU reads it: through the cache would
 * read what was there before. */
static u32 sgx_twod_fence_read(struct sgx_file *sf)
{
	u32 *p = (u32 *)((char *)sf->twod_fence_cpu + SGX_TWOD_FENCE_PIXEL);

	drm_clflush_virt_range(p, sizeof(*p));
	return READ_ONCE(*p);
}

/* What the checker asks: does this file have [va, va + size) bound in the
 * surface window, whole and inside one binding? The sequence page is the
 * kernel's and is refused whatever the tree says. */
/* The extents the checker approved, which are exactly the ones the engine
 * will touch: the range callback sees every one of them. Kept so the flush
 * and the probe below can act on them without parsing the stream again. */
#define SGX_TWOD_MAX_RANGES	16u

struct sgx_twod_ranges {
	struct sgx_file *sf;
	u64 fence_va;
	struct { u64 va, size; } r[SGX_TWOD_MAX_RANGES];
	unsigned int n;
};

static int sgx_twod_range_ok(void *priv, unsigned long long va,
			     unsigned long long size)
{
	struct sgx_twod_ranges *r = priv;
	struct sgx_binding *b;

	if (!size || va + size < va)
		return 0;
	if (sgx_overlaps(va, size, r->fence_va, PAGE_SIZE))
		return 0;
	b = sgx_vm_find(&r->sf->vm[SGX_VM_SURFACE], va, size);
	if (!b || b->gpu_va > va || va + size > b->gpu_va + b->size)
		return 0;
	if (r->n < SGX_TWOD_MAX_RANGES) {
		r->r[r->n].va = va;
		r->r[r->n].size = size;
		r->n++;
	}
	return 1;
}

/* Push whatever the CPU holds for an extent out to memory. The pages are the
 * object's, found through the binding the checker already matched. */
static void sgx_twod_flush_range(struct sgx_file *sf, u64 va, u64 size)
{
	struct sgx_binding *b = sgx_vm_find(&sf->vm[SGX_VM_SURFACE], va, size);
	struct page **pages;
	u64 first, n;

	if (!b || !b->obj)
		return;
	pages = sgx_obj_pages(b->obj);
	if (!pages)
		return;
	first = (va - b->gpu_va) >> SGX_PTE_SHIFT;
	n = (((va - b->gpu_va) & ~PAGE_MASK) + size + PAGE_SIZE - 1) >>
	    SGX_PTE_SHIFT;
	if ((first + n) << SGX_PTE_SHIFT > b->size)
		return;
	drm_clflush_pages(&pages[first], n);
}

/* What the CPU can read at an address the engine is about to read, through
 * the file's own page tables - so a page the engine cannot reach reports as
 * much rather than reporting the object's. */
static void sgx_twod_probe_at(struct drm_device *dev, struct sgx_file *sf,
			      u64 va)
{
	unsigned int pde = sgx_mmu_pde_of(va);
	u32 *pt = sf->mmu.pt[pde];
	u32 pte = pt ? pt[sgx_mmu_pte_of(va)] : 0;
	u32 w[4] = { 0, 0, 0, 0 };
	void *k;

	if (!(pte & SGX_PTE_VALID)) {
		drm_info(dev,
			 "2D probe: va 0x%08llx pde 0x%08x pte 0x%08x - not mapped\n",
			 va, sf->mmu.pd[pde], pte);
		return;
	}
	k = kmap_local_page(pfn_to_page(pte >> SGX_PTE_SHIFT));
	if (k) {
		char *at = (char *)k + (va & ~PAGE_MASK);

		clflush_cache_range(at, sizeof w);
		memcpy(w, at, sizeof w);
		kunmap_local(k);
	}
	drm_info(dev,
		 "2D probe: va 0x%08llx pte 0x%08x -> %08x %08x %08x %08x\n",
		 va, pte, w[0], w[1], w[2], w[3]);
}

/* The BIF, the vendor's way: one bit per pulse. psb_mmu_flush() writes FLUSH
 * or INVALDC and never both, and the combined write sgx_mmu_invalidate()
 * makes is a shape no vendor code issues. */
static void sgx_twod_bif_flush(struct sgx_device *sgx)
{
	u32 ctrl = readl(sgx->regs + SGX_CR_BIF_CTRL);

	writel(ctrl | SGX_CB_CTRL_FLUSH, sgx->regs + SGX_CR_BIF_CTRL);
	wmb();
	writel(ctrl & ~SGX_CB_CTRL_FLUSH, sgx->regs + SGX_CR_BIF_CTRL);
	(void)readl(sgx->regs + SGX_CR_BIF_CTRL);

	writel(ctrl | SGX_CB_CTRL_INVALDC, sgx->regs + SGX_CR_BIF_CTRL);
	wmb();
	writel(ctrl & ~SGX_CB_CTRL_INVALDC, sgx->regs + SGX_CR_BIF_CTRL);
	(void)readl(sgx->regs + SGX_CR_BIF_CTRL);
}

/* psb_sgx.c:130-191: wait for the input FIFO to have room for a chunk, write
 * it a dword per slave-port address, and read the last one back to push the
 * writes out of the posting buffer. The DDK's ukernel writes with no space
 * check at all (2d.asm:829-848); the vendor kernel checked, and so does this. */
static int sgx_twod_push(struct sgx_device *sgx, const u32 *w, unsigned int n)
{
	u64 start = ktime_to_us(ktime_get());

	while (n) {
		unsigned int chunk = min(n, SGX_2D_FIFO_CHUNK), i;

		while ((readl(sgx->regs + SGX_2D_SOCIF) &
			SGX_2D_SOCIF_FREE_MASK) < chunk) {
			if (ktime_to_us(ktime_get()) - start >
			    (u64)sgx_twod_timeout_ms * 1000u)
				return -EBUSY;
			usleep_range(20, 50);
		}
		for (i = 0; i < chunk; i++)
			writel(w[i], sgx->regs + SGX_2D_SLAVE_PORT + i * 4);
		(void)readl(sgx->regs + SGX_2D_SLAVE_PORT + (chunk - 1) * 4);
		w += chunk;
		n -= chunk;
	}
	return 0;
}

static bool sgx_twod_idle(struct sgx_device *sgx)
{
	return !(readl(sgx->regs + SGX_2D_BLIT_STATUS) & SGX_2D_STATUS_BUSY) &&
	       (readl(sgx->regs + SGX_2D_SOCIF) & SGX_2D_SOCIF_FREE_MASK) ==
	       SGX_2D_SOCIF_EMPTY;
}

static void sgx_twod_report(struct sgx_device *sgx, const char *what)
{
	drm_err(sgx->ddev,
		"2D %s: BLIT_STATUS 0x%08x, SOCIF 0x%08x, events 0x%08x, BIF_CTRL 0x%08x, TWOD_REQ_BASE 0x%08x\n",
		what, readl(sgx->regs + SGX_2D_BLIT_STATUS),
		readl(sgx->regs + SGX_2D_SOCIF),
		readl(sgx->regs + SGX_K_EVENT_STATUS),
		readl(sgx->regs + SGX_CR_BIF_CTRL),
		readl(sgx->regs + SGX_CR_BIF_TWOD_REQ_BASE));
	sgx_report_faults(sgx, what);
}

/* One wait for the completion event, sleeping when it is on the interrupt
 * line and spinning when it is not - the same choice sgx_wait_render() makes. */
static int sgx_twod_wait_event(struct sgx_device *sgx, unsigned int timeout_us)
{
	if ((READ_ONCE(sgx->event_irq_mask) & SGX_2D_EV_COMPLETE) ==
	    SGX_2D_EV_COMPLETE)
		return sgx_wait_event_sleep(sgx, SGX_2D_EV_COMPLETE, timeout_us,
					    false);
	return sgx_wait_event(&sgx->scene.k, SGX_2D_EV_COMPLETE, timeout_us);
}

/* Until the sequence number is in the page. An engine that has gone idle
 * without writing it consumed the stream and did nothing - the shape a
 * mis-sized block has - and is reported as that rather than as a timeout. */
static int sgx_twod_wait(struct drm_device *dev, struct sgx_device *sgx,
			 struct sgx_file *sf, u32 seq)
{
	unsigned int waited = 0, idle = 0;

	for (;;) {
		if (sgx_twod_fence_read(sf) == seq)
			return 0;
		(void)sgx_twod_wait_event(sgx, SGX_FIRE_SLICE_US);
		if (sgx_twod_fence_read(sf) == seq)
			return 0;
		waited += SGX_FIRE_SLICE_US;
		if (sgx_twod_idle(sgx)) {
			if (++idle >= 2) {
				drm_err(dev,
					"2D job %u: engine idle after %u us, sequence never written (page holds %u)\n",
					seq, waited, sgx_twod_fence_read(sf));
				return -EIO;
			}
		} else {
			idle = 0;
		}
		if (waited >= sgx_twod_timeout_ms * 1000u) {
			drm_err(dev, "2D job %u did not finish in %u us\n", seq,
				waited);
			return -EBUSY;
		}
	}
}

/* Wait out a job the ioctl pushed and did not stay for. Nothing but register
 * and memory reads, so it is safe from any of the drain sites; a job that
 * never lands is reported and recovered the way a render that does not finish
 * is. Called with fire_lock held. */
static int sgx_twod_drain(struct drm_device *dev, struct sgx_device *sgx)
{
	struct sgx_file *sf = sgx->twod_pend.sf;
	u32 seq = sgx->twod_pend.seq;
	int ret;

	if (!sgx->twod_pend.active)
		return 0;
	sgx->twod_pend.active = false;
	if (!sgx->regs || !sf || !sf->twod_fence_cpu)
		return -ENODEV;
	ret = sgx_twod_wait(dev, sgx, sf, seq);
	if (sgx_timing)
		sgx->twod_us += ktime_us_delta(ktime_get(), sgx->twod_pend.t0);
	if (ret) {
		sgx_twod_report(sgx, "deferred job failed");
		sgx->twod_stalls++;
		sgx_stall_recover(sgx, sf, "a 2D job that did not finish");
		drm_err(dev, "2D block after recovery: %s\n",
			sgx_twod_idle(sgx) ? "idle" : "still busy");
		return -EIO;
	}
	return 0;
}

static int sgx_ioctl_blit(struct drm_device *dev, void *data,
			  struct drm_file *file)
{
	struct drm_sgx_blit *args = data;
	struct sgx_device *sgx = psb_sgx_of(dev);
	struct sgx_file *sf = file->driver_priv;
	struct sgx_2d_report rep = { 0, NULL };
	struct sgx_twod_ranges ranges;
	u64 base = SGX_TWOD_BASE_VA;
	ktime_t t0;
	u32 *stream;
	u32 seq, n = args->stream_count;
	int ret, chk;

	sgx->twod_calls++;
	if (!sgx_twod) {
		sgx->twod_refused++;
		return -ENODEV;
	}
	if (!sf) {
		sgx->twod_refused++;
		return -EINVAL;
	}
	if (!sgx_flags_ok(args->flags, SGX_BLIT_FENCE_OUT |
				       SGX_BLIT_DEFER_WAIT) ||
	    !sgx_pad_ok(args->pad))
		return -EINVAL;
	/* The fence is created signalled, so a job that hands one out has to
	 * have run. Asking for both is a caller that has misunderstood. */
	if ((args->flags & SGX_BLIT_DEFER_WAIT) &&
	    (args->flags & SGX_BLIT_FENCE_OUT))
		return -EINVAL;
	if (args->in_sync_fd >= 0)
		return -EINVAL;
	if (!n || n > SGX_2D_MAX_DWORDS)
		return -EINVAL;
	ret = sgx_check_handles(dev, file, sf, args->bo_handles,
				args->bo_count, false);
	if (ret) {
		sgx->twod_refused++;
		return ret;
	}
	stream = kmalloc_array(n + SGX_2D_TRAILER_DWORDS, sizeof(u32),
			       GFP_KERNEL);
	if (!stream)
		return -ENOMEM;
	if (copy_from_user(stream, u64_to_user_ptr(args->stream),
			   n * sizeof(u32))) {
		kfree(stream);
		return -EFAULT;
	}

	/* Both locks in the submit's order. The bindings the stream is checked
	 * against must not move until the engine has finished with them. */
	mutex_lock(&sf->vm_lock);
	mutex_lock(&sgx->fire_lock);
	if (!sgx->regs) {
		ret = -ENODEV;
		goto unlock;
	}
	/* The render, not a job of our own: the engine consumes streams in
	 * the order they are pushed, so a job still running is a job this one
	 * follows. What may not run under it is a render, which shares the
	 * page-directory register this is about to arm. */
	ret = sgx_render_wait_only(dev, sgx);
	if (ret)
		goto unlock;
	ret = sgx_twod_fence_ensure(dev, sf);
	if (ret)
		goto unlock;
	memset(&ranges, 0, sizeof ranges);
	ranges.sf = sf;
	ranges.fence_va = sf->twod_fence_va;
	chk = sgx_2d_check(stream, n, base, sgx_twod_range_ok, &ranges, &rep);
	if (chk) {
		drm_err(dev, "2D stream refused at dword %u (0x%08x): %s\n",
			rep.at, rep.at < n ? stream[rep.at] : 0, rep.why);
		sgx->twod_refused++;
		ret = chk < 0 ? -EINVAL : -EACCES;
		goto unlock;
	}
	/* Zero is what a fresh page holds, so it is never a sequence. */
	seq = ++sgx->twod_seq;
	if (!seq)
		seq = ++sgx->twod_seq;
	sgx_2d_trailer(stream + n,
		       (u32)(sf->twod_fence_va - base) + SGX_TWOD_FENCE_PIXEL,
		       seq);

	sgx_kick_env_init(&sgx->scene.k, sgx, sgx->use_ctrl);
	sgx_mmu_arm(sgx, &sf->mmu);
	/* sgx535defs.h:2735 - BIF_CTRL bit 11 bypasses the MMU for the 2D
	 * requestor, and an untranslated offset is a physical address: that
	 * is how a bare-metal run wrote into kernel memory. Cleared at init;
	 * confirmed here, because nothing else is worth a wrong answer. */
	if (readl(sgx->regs + SGX_CR_BIF_CTRL) & SGX_MMU_ER_MASK) {
		drm_warn(dev, "2D: BIF requestors were bypassing the MMU\n");
		sgx_mmu_enable_requestors(sgx);
	}
	if (readl(sgx->regs + SGX_CR_BIF_TWOD_REQ_BASE) != (u32)base) {
		drm_warn(dev, "2D: request base was 0x%08x\n",
			 readl(sgx->regs + SGX_CR_BIF_TWOD_REQ_BASE));
		writel((u32)base, sgx->regs + SGX_CR_BIF_TWOD_REQ_BASE);
		(void)readl(sgx->regs + SGX_CR_BIF_TWOD_REQ_BASE);
	}
	/* A job is synchronous, so the engine is idle here unless a stall
	 * left it otherwise - and the block does not recover on its own. */
	if (!sgx_twod_idle(sgx)) {
		sgx_twod_report(sgx, "block busy before a job");
		sgx_stall_recover(sgx, sf, "a 2D block that was still busy");
		if (!sgx_twod_idle(sgx)) {
			ret = -EBUSY;
			goto unlock;
		}
	}

	/* The stream and the surfaces were written through write-combining
	 * mappings; the fault register latches; the event record must be
	 * empty before the event that fills it can be raised.
	 *
	 * This fence drains this CPU's write-combining buffers, which is not
	 * the whole of it: a buffer filled by a thread that has since been
	 * scheduled elsewhere is drained by a fence on the CPU it left, and
	 * only the caller can issue that. sgx_twod_flush() does, the way
	 * sgx_flush() does before a frame. */
	wmb();
	{
		unsigned int i;

		if (sgx_twod_flush_src)
			for (i = 0; i < ranges.n; i++)
				sgx_twod_flush_range(sf, ranges.r[i].va,
						     ranges.r[i].size);
		if (sgx_twod_probe)
			for (i = 0; i < ranges.n && i < 2u; i++)
				sgx_twod_probe_at(dev, sf, ranges.r[i].va);
	}
	/* Between the render's writes and the engine's reads. The two go
	 * through the same BIF but not through the same requestor, and a job
	 * that reads what a render wrote is what all four of the display
	 * server's blank copies had in common. */
	if (sgx_twod_bif)
		sgx_twod_bif_flush(sgx);
	sgx_fault_clear(sgx);
	sgx_event_arm(sgx, SGX_2D_EV_COMPLETE);
	t0 = ktime_get();
	ret = sgx_twod_push(sgx, stream, n + SGX_2D_TRAILER_DWORDS);
	if (ret) {
		drm_err(dev, "2D job %u: the input FIFO never drained\n", seq);
	} else if (sgx_twod_async && (args->flags & SGX_BLIT_DEFER_WAIT)) {
		/* On the engine. What the wait needs goes with it, because
		 * whoever comes back for it is whichever thread takes
		 * fire_lock next - and that may be another client. */
		sgx->twod_pend.active = true;
		sgx->twod_pend.sf = sf;
		sgx->twod_pend.seq = seq;
		sgx->twod_pend.t0 = t0;
		sgx->twod_jobs++;
		sgx->twod_dwords += n;
		goto unlock;
	} else {
		ret = sgx_twod_wait(dev, sgx, sf, seq);
	}
	if (ret) {
		sgx_twod_report(sgx, "job failed");
		sgx->twod_stalls++;
		/* The vendor has no 2D-only recovery: SGXReset() resets every
		 * block, TWOD included, and programs the request base inside
		 * the reset (sgxreset.c:190-510). sgx_spank() is that. */
		sgx_stall_recover(sgx, sf, "a 2D job that did not finish");
		drm_err(dev, "2D block after recovery: %s\n",
			sgx_twod_idle(sgx) ? "idle" : "still busy");
		ret = -EIO;
		goto unlock;
	}
	sgx->twod_jobs++;
	sgx->twod_dwords += n;
	if (sgx_timing) {
		sgx->twod_us += ktime_us_delta(ktime_get(), t0);
		if ((sgx->twod_jobs & 255) == 0)
			drm_info(dev,
				 "2D: %llu call(s), %llu refused, %llu job(s), %llu dwords, %llu us on the engine\n",
				 sgx->twod_calls, sgx->twod_refused,
				 sgx->twod_jobs, sgx->twod_dwords, sgx->twod_us);
	}
unlock:
	mutex_unlock(&sgx->fire_lock);
	mutex_unlock(&sf->vm_lock);
	kfree(stream);
	if (ret)
		return ret;
	if (!(args->flags & SGX_BLIT_FENCE_OUT)) {
		args->out_sync_fd = -1;
		return 0;
	}
	return sgx_signalled_fence_fd(sgx, &args->out_sync_fd);
}

static int sgx_ioctl_get_param(struct drm_device *dev, void *data,
			       struct drm_file *file)
{
	struct drm_sgx_get_param *args = data;

	switch (args->param) {
	case SGX_PARAM_CORE_ID:
		/* The register, not a constant: the old 0x01130000 did not
		 * match its layout and would have read as revision 1.19.0. */
		args->value = psb_sgx_of(dev)->core_rev;
		return 0;
	case SGX_PARAM_CORE_CLOCK:
		args->value = 200000000;	/* measured on the message bus */
		return 0;
	case SGX_PARAM_VM_START:
		if (args->index >= ARRAY_SIZE(sgx_windows))
			return -EINVAL;
		args->value = sgx_windows[args->index].start;
		return 0;
	case SGX_PARAM_VM_SIZE:
		if (args->index >= ARRAY_SIZE(sgx_windows))
			return -EINVAL;
		args->value = sgx_windows[args->index].size;
		return 0;
	case SGX_PARAM_TWOD_BASE:
		if (!sgx_twod)
			return -EINVAL;
		args->value = SGX_TWOD_BASE_VA;
		return 0;
	default:
		return -EINVAL;
	}
}

/* Who may take the console framebuffer as a render target.
 *
 * The mapping is read-write and it is the memory the display is scanning out,
 * so whoever holds it can read every pixel on the screen and write any pixel
 * on it. That is not a render-node privilege: a render node exists to be
 * opened by any local process, and it was DRM_RENDER_ALLOW.
 *
 *   0  nobody - the ioctl is refused and no caller can reach the framebuffer
 *   1  the DRM master alone, which is the display server that owns the screen
 *   2  an authenticated client of the master (default). This is the bar the
 *      X server already sets for reading the screen through XGetImage, so it
 *      grants nothing the session did not already have
 *   3  any render-node client, which is what this used to be
 *
 * It fails closed: an unknown value is treated as 0. */
static unsigned int sgx_scanout_policy = 2;
module_param_named(sgx_scanout_policy, sgx_scanout_policy, uint, 0644);
MODULE_PARM_DESC(sgx_scanout_policy,
	"who may map the console framebuffer: 0 nobody, 1 the DRM master, 2 an authenticated client (default), 3 any render client");

static int sgx_scanout_permitted(struct drm_file *file)
{
	switch (sgx_scanout_policy) {
	case 3:
		return 0;
	case 2:
		if (!drm_is_render_client(file))
			return 0;	/* DRM_AUTH already checked by the core */
		return -EACCES;
	case 1:
		return drm_is_current_master(file) ? 0 : -EACCES;
	default:
		return -EACCES;
	}
}

/* Hand the caller the console framebuffer as a render target.
 *
 * The buffer is gma500's and stays gma500's: this maps it into the caller's
 * GPU address space at the render-target window and nothing more. Rendering
 * into it is then rendering into what the display is scanning out, with no
 * copy anywhere. */
static int sgx_ioctl_scanout(struct drm_device *dev, void *data,
			     struct drm_file *file)
{
	struct drm_sgx_scanout *args = data;
	struct drm_psb_private *dev_priv = to_drm_psb_private(dev);
	struct sgx_file *sf = file->driver_priv;
	u64 va = sgx_windows[SGX_VM_SURFACE].start;
	phys_addr_t phys;
	u64 size;
	int ret;

	ret = sgx_scanout_permitted(file);
	if (ret)
		return ret;
	if (!sf || !sgx_pad_ok(args->pad))
		return -EINVAL;
	if (!dev_priv->scanout.valid)
		return -ENODEV;

	phys = dev_priv->stolen_base + dev_priv->scanout.offset;
	size = PAGE_ALIGN(dev_priv->scanout.size);
	if (!sgx_in_window(va, size, sgx_windows[SGX_VM_SURFACE].start,
			   sgx_windows[SGX_VM_SURFACE].size))
		return -ENOSPC;

	mutex_lock(&sf->vm_lock);
	mutex_lock(&psb_sgx_of(dev)->fire_lock);
	(void)sgx_render_wait(dev, psb_sgx_of(dev));
	ret = sgx_mmu_bind_phys(&sf->mmu, va, phys, size);
	mutex_unlock(&psb_sgx_of(dev)->fire_lock);
	if (!ret)
		ret = sgx_vm_reserve(sf, va, size);
	mutex_unlock(&sf->vm_lock);
	if (ret)
		return ret;

	args->gpu_va = va;
	args->pitch = dev_priv->scanout.pitch;
	args->width = dev_priv->scanout.width;
	args->height = dev_priv->scanout.height;
	args->size = dev_priv->scanout.size;
	drm_dbg(dev, "scanout at phys 0x%llx mapped at 0x%08llx, %ux%u pitch %u\n",
		(u64)phys, va, args->width, args->height, args->pitch);
	return 0;
}

const struct drm_ioctl_desc psb_sgx_ioctls[] = {
	DRM_IOCTL_DEF_DRV(SGX_GEM_NEW,   sgx_ioctl_gem_new,   DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(SGX_GEM_MAP,   sgx_ioctl_gem_map,   DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(SGX_GEM_WAIT,  sgx_ioctl_gem_wait,  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(SGX_VM_BIND,   sgx_ioctl_vm_bind,   DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(SGX_SUBMIT,    sgx_ioctl_submit,    DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(SGX_GET_PARAM, sgx_ioctl_get_param, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(SGX_USE_BASE,  sgx_ioctl_use_base,  DRM_RENDER_ALLOW),
	/* DRM_AUTH is what makes policy 2 mean anything: the core checks it
	 * for a primary-node caller and skips it for a render-node one, which
	 * sgx_scanout_permitted() then refuses. */
	DRM_IOCTL_DEF_DRV(SGX_SCANOUT,   sgx_ioctl_scanout,
			  DRM_RENDER_ALLOW | DRM_AUTH),
	DRM_IOCTL_DEF_DRV(SGX_WAIT,      sgx_ioctl_wait,      DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(SGX_BLIT,      sgx_ioctl_blit,      DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(SGX_VISTEST,   sgx_ioctl_vistest,   DRM_RENDER_ALLOW),
	/* The video decoder shares the render node; nothing in msvdx.c touches
	 * the display either. */
	DRM_IOCTL_DEF_DRV(MSVDX_GET_PARAM, msvdx_ioctl_get_param, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(MSVDX_VM_BIND,   msvdx_ioctl_vm_bind,   DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(MSVDX_PING,      msvdx_ioctl_ping,      DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(MSVDX_DECODE,    msvdx_ioctl_decode,    DRM_RENDER_ALLOW),
};

DEFINE_DRM_GEM_FOPS(sgx_fops);

/* A true reset, so a bad state does not cost a reboot.
 *
 * The block soft reset in sgx_cold_init() does not recover a DPM left
 * mid-operation by a failed submit: the next heap load times out, and so does
 * every one after it. The device's PCI power management capability does
 * recover it. Its No_Soft_Reset bit is clear, which means a D3hot to D0
 * transition performs an internal reset and does not preserve state - which is
 * the whole point here - and the kernel already picks that method for this
 * device ("pm" in its reset_method).
 *
 * The punit route gma500 uses on Cedarview is not available: the message bus
 * on this host bridge answers 0x80000000 to every port and offset, so the
 * graphics island's APM base cannot be read and the island cannot be gated
 * directly.
 */
static void sgx_hw_reset(struct pci_dev *pdev)
{
	if (!sgx_reset)
		return;
	/* The transition is done by hand rather than through
	 * pci_reset_function(), which takes the device lock - and probe is
	 * already called holding it, so asking for it here deadlocks insmod in
	 * pci_dev_lock with no way out but a power cycle. */
	pci_save_state(pdev);
	if (pci_set_power_state(pdev, PCI_D3hot)) {
		dev_warn(&pdev->dev, "could not enter D3hot; not reset\n");
		pci_restore_state(pdev);
		return;
	}
	msleep(20);
	{
		/* current_state is what the core believes; PMCSR is what the
		 * device reports. A transition the device did not make is a
		 * reset that did not happen. */
		u16 pmcsr = 0;
		int pm = pdev->pm_cap;

		if (pm)
			pci_read_config_word(pdev, pm + PCI_PM_CTRL, &pmcsr);
		dev_info(&pdev->dev, "in D3hot: core says D%d, PMCSR 0x%04x\n",
			 pdev->current_state, pmcsr);
	}
	if (pci_set_power_state(pdev, PCI_D0))
		dev_warn(&pdev->dev, "could not return to D0\n");
	else
		dev_info(&pdev->dev, "reset through D3hot (No_Soft_Reset is clear)\n");
	pci_restore_state(pdev);
	msleep(20);
}

#define SGX_R_ISP_CTRL		0x0414
#define SGX_S_TA_STATE		0x0274
#define SGX_S_DPM_STATE		0x0480
#define SGX_R_DPM_ALLOC_MODE	0x0630
#define SGX_R_DPM_CONTEXT	0x063c
#define SGX_R_DPM_PARTIAL	0x0658
#define SGX_R_DPM_ZLS_ENABLE	0x065c

/* sgxtri's frame_dpm_reset(). A frame that did not finish leaves the DPM's
 * allocation mode walked into another context, DPM_PARTIAL and DPM_CONTEXT set
 * for a partial render, two bits stuck in DPM_STATE and ISP_CTRL missing bit 8
 * - none of which the next frame's clean-scene bind undoes. Rendering on top
 * of that produces a wrong frame, or none, even when nothing was ever short of
 * memory. The list was established by diffing every register the recovery
 * touches between a clean frame's end and a recovered one's; see the comment
 * on frame_dpm_reset() in tools/baremetal/sgxtri.c.
 *
 * The allocation mode is written even when it matches, because the DPM acts on
 * the write and the cached copy is no longer what the hardware holds - which
 * is also why this belongs only on the recovery path. sgxtri calls it when a
 * frame came back out of memory and nowhere else; calling it before every load
 * issues a spurious DPM action per frame, and measured 0 renders in 10 where
 * leaving it out gave 9. */
static void sgx_dpm_reset(struct sgx_device *sgx)
{
	writel(0, sgx->regs + SGX_R_DPM_ZLS_ENABLE);
	writel(0, sgx->regs + SGX_R_DPM_PARTIAL);
	writel(0, sgx->regs + SGX_R_DPM_CONTEXT);
	sgx->scene.alloc_mode = sgx->alloc_mode0;
	writel(sgx->alloc_mode0, sgx->regs + SGX_R_DPM_ALLOC_MODE);
	/* The mask plane goes with the depth load it rides on. Left latched it
	 * would have the next clean frame read back a plane no partial render
	 * stored, which is worse than not accumulating one. */
	writel(readl(sgx->regs + SGX_S_DPM_STATE) &
	       ~(6u | SGX_S_ZLS_LOADMASK | SGX_S_ZLS_STOREMASK),
	       sgx->regs + SGX_S_DPM_STATE);
	writel((readl(sgx->regs + SGX_R_ISP_CTRL) & ~0x100u) |
	       (sgx->isp_ctrl0 & 0x100u), sgx->regs + SGX_R_ISP_CTRL);
}

/* gma500's psb_spank(): reset every block, then hold CLEAR_FAULT long enough
 * for the BIF to actually drop the fault. The timing is theirs - a read-back
 * between assert and deassert is not enough. */
static void sgx_spank(struct sgx_device *sgx)
{
	u32 ctrl;

	writel(SGX_CS_RESET_BIF | SGX_CS_RESET_DPM | SGX_CS_RESET_TA |
	       SGX_CS_RESET_USE | SGX_CS_RESET_ISP | SGX_CS_RESET_TSP |
	       SGX_CS_RESET_TWOD, sgx->regs + SGX_CR_SOFT_RESET);
	(void)readl(sgx->regs + SGX_CR_SOFT_RESET);
	msleep(1);
	writel(0, sgx->regs + SGX_CR_SOFT_RESET);
	wmb();

	ctrl = readl(sgx->regs + SGX_CR_BIF_CTRL);
	writel(ctrl | SGX_CB_CTRL_CLEAR_FAULT, sgx->regs + SGX_CR_BIF_CTRL);
	wmb();
	(void)readl(sgx->regs + SGX_CR_BIF_CTRL);
	msleep(1);
	writel(ctrl & ~SGX_CB_CTRL_CLEAR_FAULT, sgx->regs + SGX_CR_BIF_CTRL);
	(void)readl(sgx->regs + SGX_CR_BIF_CTRL);
	writel((u32)SGX_TWOD_BASE_VA, sgx->regs + SGX_CR_BIF_TWOD_REQ_BASE);
}

/* sgxtri's sgx_cold_init(). The module used to program only the vopt/USE side
 * and leave the rest as found, which worked only because a bare-metal run had
 * cold-initialised the core first; from a clean boot the ISP faulted at
 * 0x00101000, its 0x30101000 fetch missing BIF_3D_REQ_BASE. */
static void sgx_cold_init(struct sgx_device *sgx)
{
	unsigned int i;
	u32 val;

	if (readl(sgx->regs + SGX_CR_CLKGATECTL) != SGX_CLKGATE_ALL_ON) {
		writel(SGX_CLKGATE_ALL_ON, sgx->regs + SGX_CR_CLKGATECTL);
		(void)readl(sgx->regs + SGX_CR_CLKGATECTL);
	}

	/* psb_regman.c:133-166 - every managed USE base starts at 0, DM PIXEL. */
	for (i = 0; i < SGX_USE_REG_NUM; i++)
		writel((u32)SGX_CUC_DM_PIXEL << SGX_CUC_BASE_DM_SHIFT,
		       sgx->regs + SGX_CR_USE_CODE_BASE(SGX_USE_REG_FIRST + i));

	val = SGX_CS_RESET_BIF | SGX_CS_RESET_DPM | SGX_CS_RESET_TA |
	      SGX_CS_RESET_USE | SGX_CS_RESET_ISP | SGX_CS_RESET_TSP |
	      SGX_CS_RESET_TWOD;
	writel(val, sgx->regs + SGX_CR_SOFT_RESET);
	(void)readl(sgx->regs + SGX_CR_SOFT_RESET);
	usleep_range(1000, 2000);

	/* SGXReset()'s order, which is not the one this had. The vendor holds
	 * the BIF in reset while it clears BIF_CTRL, the bank registers and
	 * every directory-list base (sgxreset.c:374-386, :58-98), releases the
	 * BIF alone (:493), then writes the real bases (:500-511) and
	 * invalidates (:514) before letting the rest of the pipeline go
	 * (:519). Here everything came out of reset first and the bases were
	 * written to a BIF that was already arbitrating - so a request in
	 * flight could be answered from the base it was about to be given, and
	 * the state that answered it was whatever the last frame left.
	 *
	 * sgx_reset_order=0 restores the old sequence, which is the way to
	 * tell a bring-up failure caused by this from one that is not. */
	if (sgx_reset_order) {
		writel(0, sgx->regs + SGX_CR_BIF_BANK0);
		writel(0, sgx->regs + SGX_CR_BIF_BANK1);
		writel(0, sgx->regs + SGX_CR_BIF_DIR_LIST_BASE0);
		writel(0, sgx->regs + SGX_CR_BIF_DIR_LIST_BASE1 + 4);
		(void)readl(sgx->regs + SGX_CR_BIF_BANK1);

		/* Release the BIF and nothing else. */
		writel(val & ~SGX_CS_RESET_BIF, sgx->regs + SGX_CR_SOFT_RESET);
		(void)readl(sgx->regs + SGX_CR_SOFT_RESET);
		usleep_range(100, 200);
	}

	/* psb_sgx.c:306-307, psb_drv.c:665-666 - the 2D, PDS and 3D data
	 * masters each offset their requests by one of these. */
	writel((u32)SGX_TWOD_BASE_VA, sgx->regs + SGX_CR_BIF_TWOD_REQ_BASE);
	writel(SGX_PDS_EXEC_VA, sgx->regs + SGX_CR_PDS_EXEC_BASE);
	writel((u32)sgx_windows[SGX_VM_RASTGEOM].start,
	       sgx->regs + SGX_CR_BIF_3D_REQ_BASE);
	(void)readl(sgx->regs + SGX_CR_BIF_3D_REQ_BASE);

	/* Everything out of reset, and only now. */
	writel(0, sgx->regs + SGX_CR_SOFT_RESET);
	(void)readl(sgx->regs + SGX_CR_SOFT_RESET);
	sgx_fault_clear(sgx);

	if (!sgx_reset_order) {
		writel(0, sgx->regs + SGX_CR_BIF_BANK0);
		writel(0, sgx->regs + SGX_CR_BIF_BANK1);
		(void)readl(sgx->regs + SGX_CR_BIF_BANK1);
	}

	/* The visibility counters survive the block reset above, and nothing
	 * else zeroes them, so the first armed render would carry whatever the
	 * firmware or the previous driver left. */
	writel(SGX_R_ISP_VISTEST_CLEAR_ALL, sgx->regs + SGX_R_ISP_VISTEST_CTRL);
	(void)readl(sgx->regs + SGX_R_ISP_VISTEST_CTRL);

	writel(0, sgx->regs + SGX_CR_EVENT_HOST_ENABLE);
	writel(0, sgx->regs + SGX_CR_EVENT_HOST_ENABLE2);
	writel(readl(sgx->regs + SGX_CR_EVENT_STATUS),
	       sgx->regs + SGX_CR_EVENT_HOST_CLEAR);
	writel(readl(sgx->regs + SGX_CR_EVENT_STATUS2),
	       sgx->regs + SGX_CR_EVENT_HOST_CLEAR2);
	(void)readl(sgx->regs + SGX_CR_EVENT_STATUS);

	/* The two writes above take the interrupt line down with them, and
	 * this runs after gma_irq_postinstall() and again after every
	 * recovery - which is why the SGX has had no interrupts at all since
	 * the module started asking for them. Put back what the render wait
	 * needs. The record goes with it: the status word was just wiped, so
	 * anything still pending here has no hardware event behind it. */
	{
		unsigned long flags;

		spin_lock_irqsave(&sgx->event_lock, flags);
		sgx->event_pending = 0;
		sgx->event_irq_mask = 0;
		spin_unlock_irqrestore(&sgx->event_lock, flags);
	}
	sgx_irq_sync(sgx);
}

/* A frame that did not finish leaves the core mid-scene: the TA still holds
 * the parameter heap, the ISP still holds the render, and the next client
 * inherits both. Reset the blocks the way gma500 does, clear the fault it
 * left, and bring the core back up so the next submit starts from a known
 * state instead of the wreckage of this one.
 *
 * The DPM has to be reloaded afterwards, so the per-file flag is dropped: the
 * heap this client had is no longer what the hardware holds. */
/* Everything the core needs to come back to a known state, with no policy of
 * its own: the register bring-up, the DPM, and the per-file scene state the
 * reset invalidates. Shared by a stalled frame and a system resume, which want
 * exactly the same work for different reasons. */
static void sgx_core_reinit(struct sgx_device *sgx)
{
	unsigned int i;
	struct sgx_kick_env e;

	sgx_spank(sgx);
	sgx_kick_env_init(&e, sgx, 0);
	sgx_cold_init(sgx);
	sgx_mmu_enable_requestors(sgx);
	sgx_set_vopt(&e, sgx->vopt);
	sgx->use_ctrl = sgx_hw_init(&e, sgx->vopt);
	/* sgx_hw_init() has just written the DPM's context id register to
	 * zero. The shadow has to follow it: sgx_dpm_reset() below writes
	 * alloc_mode0 back to the register, and taking that from a shadow the
	 * failed frame left put the DPM's allocation, deallocation and
	 * store/load sides on whichever context that frame used - including
	 * for the heap load that follows, which is once per power-on. */
	sgx->scene.alloc_mode = 0;
	sgx->alloc_mode0 = 0;
	sgx->isp_ctrl0 = readl(sgx->regs + SGX_R_ISP_CTRL);
	sgx_dpm_reset(sgx);
	sgx->dpm_loaded = false;
	/* Both contexts' DPM state tables went with the reset, so no scene may
	 * take one back expecting to find its own, and no client still owns
	 * the heap the reset cleared. */
	sgx_ctx_pool_reset(&sgx->ctx);
	sgx->dpm_owner = NULL;
	/* The recovery's own state, which the register reset does not reach:
	 * left set, the next frame's raster fire takes the partial-render
	 * branch instead of the plain one.
	 *
	 * Every file, not only the one whose frame failed. The reset above is
	 * core-wide, so it invalidates what every client has on the hardware -
	 * and clearing one client's scenes left the next frame of every other
	 * client stalling too. One bad frame from a game took the X server
	 * down with it, which is why the screen stayed black rather than
	 * losing a frame. */
	{
		struct sgx_file *f;

		list_for_each_entry(f, &sgx->files, node)
			for (i = 0; i < SGX_SCENES_PER_FILE; i++) {
				f->scenes[i].cookie[13] = 0;
				f->scenes[i].cookie[14] = 0;
				f->scenes[i].cleared = false;
			}
	}
	sgx->dpm_dirty = false;
}

/* A system resume. The graphics island lost power, so every register is back
 * at its reset value and the heap the DPM held is gone - while dpm_loaded
 * still says it is there, the load is skipped and every frame faults until the
 * module is reloaded. Nothing else reaches this state, because the load is
 * once per power-on. */
void psb_sgx_resume(struct sgx_device *sgx)
{
	if (!sgx->regs)
		return;
	mutex_lock(&sgx->fire_lock);
	sgx_core_reinit(sgx);
	mutex_unlock(&sgx->fire_lock);
}

/* A system suspend. A submit may have come back with its render still on the
 * core, and nothing else drains it before the island loses power: the frame
 * is lost either way, but pend stays armed across the resume, and the next
 * thing to take fire_lock then waits a full timeout on a core that was reset
 * underneath it and recovers a stall that never happened. Before the interrupt
 * is uninstalled, because the wait sleeps on it. */
void psb_sgx_wait_rendered(struct sgx_device *sgx)
{
	if (!sgx->regs)
		return;
	mutex_lock(&sgx->fire_lock);
	(void)sgx_render_wait(sgx->ddev, sgx);
	mutex_unlock(&sgx->fire_lock);
}

u32 psb_sgx_kick_seq(struct sgx_device *sgx)
{
	return READ_ONCE(sgx->kick_seq);
}

/* A render has ended once a wait retired it or the interrupt saw its end.
 * With the end-of-render interrupt masked (sgx_irq_wait=0) nothing takes the
 * bit out of EVENT_STATUS until a wait does, so the status word says it. */
bool psb_sgx_render_done(struct sgx_device *sgx, u32 seq)
{
	if ((s32)(atomic_read(&sgx->done_seq) - seq) >= 0)
		return true;
	if (!READ_ONCE(sgx->pend.active))
		return false;
	smp_rmb();
	return READ_ONCE(sgx->pend.seq) == seq && sgx->regs &&
	       (readl(sgx->regs + SGX_CR_EVENT_STATUS) & SGX_F_EV_END_RENDER);
}

void psb_sgx_irq_events(struct sgx_device *sgx, u32 ack)
{
	/* One render on the core at a time, and a 2D job is only started once
	 * it has been drained - so an end of render here is the pending one's. */
	if ((ack & SGX_F_EV_END_RENDER) && READ_ONCE(sgx->pend.active) &&
	    !READ_ONCE(sgx->twod_pend.active)) {
		smp_rmb();
		atomic_set(&sgx->done_seq, READ_ONCE(sgx->pend.seq));
	}
}

void psb_sgx_suspend(struct sgx_device *sgx)
{
	psb_sgx_wait_rendered(sgx);
}

static void sgx_stall_recover(struct sgx_device *sgx, struct sgx_file *sf,
			      const char *what)
{
	if (!sgx_recover)
		return;
	/* Counted and reported, not acted on: one frame that did not finish
	 * says nothing about the next one, and refusing every submit after it
	 * left a client rendering nothing for the rest of its life over a
	 * single bad frame. The core is recovered each time instead. */
	if (++sgx->stalls > sgx_max_stalls)
		drm_warn_once(sgx->ddev,
			      "%u frames in a row did not finish; the core is recovered each time\n",
			      sgx->stalls - 1);
	drm_warn(sgx->ddev, "recovering the core after %s\n", what);
	sgx_core_reinit(sgx);
	(void)sf;
}

/* Put the core back to just-probed state: the PCI reset that actually clears
 * the DPM, then the same bring-up probe does. Called when the last client has
 * gone, so nothing is mid-frame. */
static void sgx_core_restart(struct sgx_device *sgx)
{
	struct sgx_kick_env e;

	if (!sgx->regs)
		return;
	if (sgx->pdev)
		sgx_hw_reset(sgx->pdev);
	sgx_kick_env_init(&e, sgx, 0);
	sgx_cold_init(sgx);
	sgx_mmu_enable_requestors(sgx);
	sgx_set_vopt(&e, sgx->vopt);
	sgx->use_ctrl = sgx_hw_init(&e, sgx->vopt);
	sgx->scene.alloc_mode = 0;
	sgx->alloc_mode0 = 0;
	sgx->isp_ctrl0 = readl(sgx->regs + SGX_R_ISP_CTRL);
	sgx->stalls = 0;
	sgx_ctx_pool_reset(&sgx->ctx);
}

/* Bring the 3D core up. Called from psb_driver_load() once gma500 has mapped
 * the SGX window, so this neither claims a device nor registers a drm_device:
 * there is one of each already. */
int psb_sgx_init(struct drm_device *dev)
{
	struct sgx_device *sgx = psb_sgx_of(dev);
	void __iomem *regs = to_drm_psb_private(dev)->sgx_reg;
	int ret;

	/* Before anything is allocated, so a refusal has nothing to undo. */
	if (sgx_scene_ctx < SGX_CTX_MODE_ONE ||
	    sgx_scene_ctx > SGX_CTX_MODE_TABLES) {
		drm_err(dev, "sgx_scene_ctx=%u is not 1, 2 or 3\n",
			sgx_scene_ctx);
		return -EINVAL;
	}

	sgx->ddev = dev;
	/* Without this the reset below, and the one when the last client
	 * closes, are both skipped - sgx_core_restart() guards on it. The DPM
	 * then keeps the heap it was handed across a module reload, refuses
	 * the next one with "the DPM did not take the heap", and every frame
	 * after that renders nothing. Only a power cycle cleared it. */
	sgx->pdev = dev_is_pci(dev->dev) ? to_pci_dev(dev->dev) : NULL;

	ret = drmm_mutex_init(sgx->ddev, &sgx->fire_lock);
	if (ret)
		return ret;
	sgx->null_pd = (u32 *)get_zeroed_page(GFP_KERNEL);
	if (!sgx->null_pd)
		return -ENOMEM;
	sgx->null_pd_phys = virt_to_phys(sgx->null_pd);
	sgx_mmu_flush_range(sgx->null_pd, PAGE_SIZE);
	spin_lock_init(&sgx->fence_lock);
	spin_lock_init(&sgx->event_lock);
	init_waitqueue_head(&sgx->event_wq);
	sgx->fence_ctx = dma_fence_context_alloc(1);
	sgx->regs = regs;

	/* The hardware scene contexts, all free, as psb_scheduler_init() does. */
	INIT_LIST_HEAD(&sgx->files);
	sgx->pend.ctx = -1;
	sgx->perf_sel = -1;
	if (WARN_ON(sgx_ctx_pool_init(&sgx->ctx,
				      sgx_scene_ctx == SGX_CTX_MODE_ONE ?
				      1u : SGX_CTX_COUNT)))
		return -EINVAL;

	/* Bring the core up before anything can submit to it. Nothing did this
	 * until now, and a tiler kicked on an uninitialised core simply never
	 * finishes. */
	{
		struct sgx_kick_env e;

		/* What sgx_reset has always promised and never did: the DPM's
		 * heap load is a handshake with no teardown, so a core that
		 * comes up still holding the last load refuses the next one. */
		if (sgx->pdev)
			sgx_hw_reset(sgx->pdev);
		sgx_kick_env_init(&e, sgx, 0);
		sgx_cold_init(sgx);
		sgx_mmu_enable_requestors(sgx);
		sgx_set_vopt(&e, sgx->vopt);
		sgx->use_ctrl = sgx_hw_init(&e, sgx->vopt);
		sgx->scene.alloc_mode = 0;
		sgx->alloc_mode0 = 0;
		sgx->isp_ctrl0 = readl(sgx->regs + SGX_R_ISP_CTRL);
		sgx->core_rev = readl(sgx->regs + SGX_I_CORE_REVISION);
		sgx->hw_up = true;
		drm_info(sgx->ddev, "core up, revision 0x%08x, USE_CTRL 0x%08x\n",
			 sgx->core_rev, sgx->use_ctrl);
	}

	return 0;
}

/* gma500 owns the mapping and the drm_device, so there is nothing to undo here
 * beyond leaving the core somewhere the next load can bring it up from. */
void psb_sgx_fini(struct drm_device *dev)
{
	struct sgx_device *sgx = psb_sgx_of(dev);

	/* The register mapping goes away below, and a deferred render is
	 * waited for by reading registers. On ddev, because a probe that
	 * failed before psb_sgx_init() got to drmm_mutex_init() still comes
	 * through here and that mutex is then only zeroes. */
	if (sgx->ddev) {
		mutex_lock(&sgx->fire_lock);
		(void)sgx_render_wait(dev, sgx);
		mutex_unlock(&sgx->fire_lock);
	}
	if (sgx->regs && sgx->hw_up)
		sgx_spank(sgx);
	sgx->hw_up = false;
	sgx->regs = NULL;
	/* The parameter heap and the DPM's page table belong to the device and
	 * outlive every client, so this is where they go. */
	vfree(sgx->dpm_pt_seed);
	sgx->dpm_pt_seed = NULL;
	sgx->dpm_pt_seed_size = 0;
	if (sgx->dpm_pt_obj) {
		drm_gem_shmem_unpin(to_drm_gem_shmem_obj(sgx->dpm_pt_obj));
		drm_gem_object_put(sgx->dpm_pt_obj);
		sgx->dpm_pt_obj = NULL;
	}
	if (sgx->param_obj) {
		drm_gem_shmem_unpin(to_drm_gem_shmem_obj(sgx->param_obj));
		drm_gem_object_put(sgx->param_obj);
		sgx->param_obj = NULL;
	}
	if (sgx->null_pd) {
		free_page((unsigned long)sgx->null_pd);
		sgx->null_pd = NULL;
	}
	sgx->dpm_loaded = false;
}


/* The header hands gma500 a constant; this is what keeps it honest. */
static void __maybe_unused psb_sgx_ioctl_count_check(void)
{
	BUILD_BUG_ON(ARRAY_SIZE(psb_sgx_ioctls) != PSB_SGX_NUM_IOCTLS);
}

int psb_sgx_open(struct drm_device *dev, struct drm_file *file)
{
	return sgx_open(dev, file);
}

void psb_sgx_postclose(struct drm_device *dev, struct drm_file *file)
{
	sgx_postclose(dev, file);
	msvdx_file_release(dev, file);
}
