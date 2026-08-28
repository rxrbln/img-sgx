# Scene and parameter memory at scale, and synchronisation

Copyright (C) 2026 Rene Rebe <rene@exactco.de>

What a full OpenGL driver has to do about parameter memory, scenes, render
targets, fences and lockups on the SGX535 — and where this project's existing
XHW responder does not yet match it.

Two sources, and they are not equally trustworthy:

- The **GPL kernel driver**,
  `upstream/src/psb-kernel-source_4.42.0-0ubuntu2~1004um2+karmic/psb-kernel-source-4.42.0/`.
  This is source, it is the authority on the protocol, and every claim taken
  from it is quoted with `file:line`.
- The **closed GL driver**,
  `upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/dri/psb_dri.so`
  (ELF32 i386, 2.8 MB, local symbols stripped). Read with
  `objdump -d --no-show-raw-insn`. Everything attributed to it below is
  transcribed from machine code at a named address.

`psb_dri.so` turned out to be far more readable than expected: it was built
with `assert()` live, so 845 `__assert_fail` call sites carry the *function
name, source file and line number* as literal strings. Resolving the three
string arguments (PIC, `%ebx = _GLOBAL_OFFSET_TABLE_ = 0x2baff4`, so a
`lea -0xNNN(%ebx)` names `0x2baff4 - 0xNNN` in `.rodata`) recovers a partial
symbol table for the closed backend for free. The 39 source files it names are
the driver's own structure:

```
psb_scene.c  psb_scene_bufs.c  psb_scene_draw.c  psb_scene_heap.c
psb_scene_result.c  psb_scene_state.c  psb_scene_terminate.c  psb_scene_zclear.c
psb_render.c  psb_ta.c  psb_swapbuffers.c  psb_query.c  psb_ioctl.c
psb_outbuf.c  psb_vb.c  psb_vs.c  psb_paramblock.c  psb_background_object.c
psb_batchpool.c  psb_drmpool.c  psb_bufmgr.c  psb_twiddling.c  psb_tex_layout.c
psb_use*.c  psb_state_*.c  psb_ps_*.c  psb_cb_program.c
```

Prerequisite reading: `tools/xpsb-open/README.md` (the fourteen responder
handlers), `tools/xpsb-open/disasm/flush-paths.md` (why `Xpsb.so`'s own
submissions are raster-only), `test/DRM-3D.md` (the command streams).


## 1. The two memories, and which one is "the parameter buffer"

The most important thing to get straight before anything else is that there are
**two** distinct GPU allocations behind a scene, they are sized by two
different mechanisms, and only one of them is what "runs out" at OOM.

| | scene buffer | TA / parameter memory |
| --- | --- | --- |
| kernel object | `struct psb_scene::hw_data` | `struct psb_ta_mem::ta_memory` + `::hw_data` |
| allocated in | `psb_alloc_scene`, `psb_scene.c:136` | `psb_alloc_ta_mem`, `psb_scene.c:464` |
| memory class | `DRM_PSB_FLAG_MEM_MMU`, cached, `PSB_BO_FLAG_SCENE` | `ta_memory`: `DRM_PSB_FLAG_MEM_RASTGEOM`; `hw_data`: `DRM_PSB_FLAG_MEM_MMU` |
| size decided by | `PSB_XHW_SCENE_INFO`, from w and h | the `ta_mem_size` module parameter |
| how many | up to `PSB_MAX_NUM_SCENES` = 8 per pool, one pool per GL context | exactly **one per device**, `dev_priv->ta_mem` |
| lifetime | per scene, recreated on resize | created lazily on first 3D use, destroyed at driver takedown |

The scene buffer holds the per-scene fixed structures — the region/macro-tile
array, the tile pointer table, the DPM state table, the ZLS control block.
`Xpsb_scene_info` lays all of that out and returns the total in `si.size`
(`tools/xpsb-open/xpsb_hw.c:230`). It scales with the *resolution*, not with
the geometry.

The parameter memory is the pool the DPM (display-list / parameter manager)
hands 4 KB pages out of while the tiler bins primitives. It scales with the
*geometry*. It is the thing a scene runs out of. It is **global**: one buffer
object for the whole device, shared by every GL context and by X, bound to the
four DPM clients once by `PSB_XHW_TA_MEM_LOAD`.


## 2. Parameter buffer sizing and growth policy

**Answer: fixed at first 3D use, never grown, and not negotiated per scene.**

The chain is entirely in the kernel and entirely readable:

```
psb_drv.c:42    static int drm_psb_ta_mem_size = 32 * 1024;      /* kiB */
psb_drv.c:65    MODULE_PARM_DESC(ta_mem_size, "TA memory size in kiB");
psb_drv.c:77    module_param_named(ta_mem_size, drm_psb_ta_mem_size, int, 0600);
psb_drv.c:268   dev_priv->ta_mem_pages =
                    PSB_ALIGN_TO(drm_psb_ta_mem_size * 1024, PAGE_SIZE) >> PAGE_SHIFT;
```

so 32 MB, 8192 pages, by default. It is consumed exactly once:

```
psb_scene.c:172  if (unlikely(!dev_priv->ta_mem)) {
psb_scene.c:173          dev_priv->ta_mem = psb_alloc_ta_mem(dev, dev_priv->ta_mem_pages);
```

`psb_validate_scene_pool` is the only caller, the allocation is lazy on the
first TA submission, and the only release is at driver takedown
(`psb_drv.c:153`). Nothing anywhere reallocates it, and nothing reads a
per-scene size hint. **There is no growth path.**

The responder is asked to *validate* the size, not to choose it:

```
psb_scene.c:448  ret = psb_xhw_ta_mem_info(dev_priv, &buf, pages,
                                           ta_mem->hw_cookie, &bo_size);
psb_scene.c:450  if (ret == -ENOMEM) {
                     DRM_ERROR("Parameter memory size is too small.\n");
                     ... "The Xpsb driver thinks this is too small and"
                     ... "suggests %u kiB. Check the psb DRM \"ta_mem_size\""
```

`Xpsb_ta_mem_info` at `Xpsb.so:0x3d70` answers `size = 0x620000` (6.125 MB) and
returns `-ENOMEM` if `pages <= 0x61f`, i.e. it refuses anything under 1568
pages. That is a floor, not a size: on success the kernel throws the answer
away one line later —

```
psb_scene.c:462  bo_size = pages * PAGE_SIZE;
```

— and allocates `ta_memory` at `pages << PAGE_SHIFT` and `hw_data` at the same
`bo_size`. **At the default setting that is 32 MB of RASTGEOM plus 32 MB of MMU
memory, 64 MB of system pages, for the DPM alone.** `hw_data` is only the DPM
page table; 8192 parameter pages need on the order of 32 KB of page table, so
this second 32 MB is very nearly all waste. It is not a bug we can fix from
userspace — it is in the GPL kernel — but it is the single largest fixed cost
in the stack and it is worth knowing before choosing `ta_mem_size`.

The split of those pages is the responder's business, and it is a fixed
partition, not an allocator:

```c
/* xpsb_hw.c:294, from Xpsb_ta_mem_info at 0x3d70 */
avail     = pages - 0x600;          /* 1536 pages = 6 MB held back */
cookie[2] = pages;                  /* total */
cookie[3] = cookie[4] = cookie[5] = avail;    /* the three DPM local limits */
cookie[6] = (avail >= 0x41) ? (pages - 0x640) : 0;   /* tail */
```

With the default 8192 pages that is 6656 pages (26 MB) of parameter list per
DPM client and 1536 pages reserved. `Xpsb_ta_mem_load` then writes those into
`CR_DPM_TA_LOCAL_{A,B,C}` / `CR_DPM_TA_TAIL` and the corresponding raster,
HOSTA and HOSTD register banks (`xpsb_hw.c:314`).

Three consequences for a real driver:

1. **Parameter memory is a system-wide resource, not a context resource.** Two
   GL contexts and the X server's compositing all bin into the same heap. A
   driver cannot reason about headroom locally.
2. **The only lever is a module parameter**, changeable at runtime through
   `/sys/module/psb/parameters/ta_mem_size` — but only *before* the first 3D
   submission, because the allocation is latched on first use.
3. **Therefore OOM is not avoidable by sizing.** A scene with more geometry
   than 26 MB of parameter list simply must survive the partial-render path.
   That path is not an optional optimisation; it is the correctness path.

`psb_dri.so` has no say in this and no driconf option for it — the whole
option list in the binary is `allow_large_textures`, `bo_reuse`,
`force_s3tc_enable`, `fthrottle_mode`, `no_rast`, `vblank_mode`, plus the two
environment variables `INTEL_NO_HWTNL` and `INTEL_NO_RAST`.

**`psb_scene_heap.c` is a red herring.** The name suggests a parameter heap; it
is not one. `psb_scene_new_heap` at `psb_dri.so:0x28301` is a plain CPU
`malloc` arena: a 12-byte chunk descriptor `{u32 remaining; void *base;
struct chunk *next;}` allocated at `0x2833a`, head pointer at `scene+0x5c8`,
new chunks of `MAX(size, 0x10000)` (the constant is at `0x28351`), carved from
the top at `0x283b4`, chained rather than grown, and freed wholesale at scene
destruction (`0x282b0`). Its only consumers (`0x28415`, `0x284a3`, `0x28c5e`,
`0x29a9e`) are the MTE-state comparison cache in `psb_scene_state.c`. No GPU
memory is involved. Nothing in userspace sizes GPU parameter memory.

What the GL driver *does* size is a different thing again: its own per-context
buffer pools, created in `intelCreateContext` at `psb_dri.so:0x48592`. Each is
a `drmBOCreate` of `count * bufsize` with the name passed as the last argument
(`0x4297b` is the pool constructor; `drmBOCreate` is at `0x42a83`):

| name | address of the call | flags | bufsize | count | total |
| --- | --- | --- | --- | --- | --- |
| `geom` | `0x486b8` | `MEM_PRIV4\|READ` = RASTGEOM, read | 0x1000 | 24 | 96 KB |
| `pds` | `0x48726` | `MEM_PRIV2\|READ` = PDS, read | 0x40000 | 30 | 7.5 MB |
| `usse` | `0x48794` | PDS, read, `PSB_BO_FLAG_USSE` (1<<51) | 0x2000 | 16 | 128 KB |
| `local` | `0x48802` | `MEM_LOCAL\|CACHED\|EXE` | 0x20000 | 16 | 2 MB |
| `mmu` | `0x48870` | `MEM_PRIV1\|READ` = MMU, `PSB_BO_FLAG_TA` (1<<48) | 0x45800 | 16 | 4.35 MB |
| `feedback` | `0x488cd` | `MEM_LOCAL\|CACHED\|WRITE`, `PSB_BO_FLAG_FEEDBACK` (1<<50) | 0x400 | 16 | 16 KB |
| `cmdBuf` | `0x4893b` | `MEM_LOCAL\|CACHED\|EXE` | 0xe8000 | 1 | 928 KB |

Five of the seven sizes are conditional on the global at `%ebx+0x28c`
(`0x2bb280`, initial value 1), which `INTEL_NO_HWTNL` clears at `0x485b8`;
software TNL shrinks `pds`, `usse` and `mmu` and grows `local` and `cmdBuf`.
`psb_scene_bufs_create` at `0x27a1e` sub-allocates one buffer per scene out of
five of these pools, with the same conditional sizing repeated per scene
(`0x27a84` vs `0x27c07`): a reg/value command buffer from `local`, vertex and
index data from `pds`, USSE/PDS code from `usse`, one 4 KB buffer from `geom`,
and the 0x45800 TA stream from `mmu` — the last carrying flags hi = `0x10000`,
i.e. `PSB_BO_FLAG_TA`.

That last point is load-bearing and is picked up again in §7: `PSB_BO_FLAG_TA`
makes the kernel fence the buffer with `_PSB_FENCE_TYPE_TA_DONE` only and *not*
`_PSB_FENCE_TYPE_RASTER_DONE` (`psb_buffer.c:46`), so the TA command stream is
recycled as soon as the tiler is done with it rather than waiting for the
render. `geom` is RASTGEOM because vertex and index data must live in the
window the TA fetches from.

**These pool sizes identify the captured frame this project builds on.**
`test/frame.h`'s eight validated buffers are not eight ad-hoc allocations —
five of them are these pools in their entirety, byte for byte:

| `frame_bufs[]` | size | create flags | pool |
| --- | --- | --- | --- |
| 0 | 7 864 320 | `0x20000021` PDS, mappable, read | `pds`, 30 × 0x40000 |
| 2 | 131 072 | `0x0008000020000021` PDS + `USSE` | `usse`, 16 × 0x2000 |
| 3 | 98 304 | `0x80000021` RASTGEOM, mappable, read | `geom`, 24 × 0x1000 |
| 4 | 2 097 152 | `0x010000a4` LOCAL, cached, EXE | `local`, 16 × 0x20000 |
| 5 | 4 554 752 | `0x0001000010000021` MMU + `TA` | `mmu`, 16 × 0x45800 |
| 1, 6, 7 | 65 536 / 65 536 / 16 384 | `0x04000023` VRAM, read, write | render targets |

Five exact matches out of five is not coincidence. It settles two things that
were previously open. First, the captured frame is a **`psb_dri.so` frame**, so
`test/frame.h`'s `TA_ENGINE 3`, `TA_TAFLAGS 3`, `TA_OOM_SIZE 6` and
`SCENE_NB 4` are the GL driver's own values, and the raster-only shape of
`Xpsb.so` described in `disasm/flush-paths.md` really is specific to the X
module. Second, a GL submission validates **whole pools**, not individual
objects — which is why the relocations in `test/reloc_tables.h` carry large
`pre_add` values such as 0x45800, 0x44c4 and 0x4560: those are offsets of
sub-allocations inside a pool buffer.


## 3. Scenes, hardware contexts and pipelining

Three separate counts, easy to conflate:

**Hardware scene contexts: two, fixed in silicon.**
`psb_reg.h:550  #define PSB_NUM_HW_SCENES 2`. The scheduler keeps them on a
free list (`psb_schedule.c:1101`) and `psb_set_scene_fire`
(`psb_schedule.c:141`) binds one to a scene at fire time, passing
`hw_scene->context_number` as `sb.hw_context`. If the same hardware context
already holds this scene it is reused and, when the scene is `DIRTY`, the
`PSB_SCENE_FLAG_SETUP_ONLY` bit is added so the responder skips re-emitting
the context (`psb_schedule.c:161-168`). `psb_schedule_ta` refuses to start a
tiler job at all when the free list is empty (`psb_schedule.c:295`).

**Software scenes per pool: chosen by userspace, capped at 8.**
`psb_scene.h:31  #define PSB_MAX_NUM_SCENES 8`. The count arrives in
`struct drm_psb_scene::num_buffers` through `arg->scene_arg`, and the pool is
created on the first submission that presents an invalid handle:

```
psb_sgx.c:1364  if (!user_scene.handle_valid) {
psb_sgx.c:1365          pool = psb_scene_pool_alloc(file_priv, 0,
                                                    user_scene.num_buffers,
                                                    user_scene.w, user_scene.h);
psb_sgx.c:1373          user_scene.handle = psb_scene_pool_handle(pool);
psb_sgx.c:1374          user_scene.handle_valid = 1;
psb_sgx.c:1375          ret = copy_to_user(... arg->scene_arg ..., &user_scene, ...);
```

so the kernel writes the handle back into the caller's `drm_psb_scene` and
every later submission looks the pool up instead. Note the pool is created
`shareable = 0`.

`num_buffers` is **not validated anywhere**. `psb_scene_pool_alloc` stores it
straight into `pool->num_scenes` (`psb_scene.c:377`) next to a fixed
`struct psb_scene *scenes[PSB_MAX_NUM_SCENES]` of 8, and nothing between
`copy_from_user` and that assignment bounds it. A value above 8 indexes past
the array in `psb_validate_scene_pool` and `psb_scene_pool_destroy_devlocked`;
a value of 0 divides by zero at `psb_scene.c:281`. That is a kernel bug, not
something userspace can fix, but it is a reason for an open driver to keep
`num_buffers` in 1..8 and to say so at the call site.

**Which scene of the pool is used: round-robin, advanced by `PSB_TA_FLAG_LASTPASS`.**

```
psb_scene.c:163  struct psb_scene *scene = pool->scenes[pool->cur_scene];
psb_scene.c:272  if (final_pass) {
psb_scene.c:279          scene->flags &= ~PSB_SCENE_FLAG_CLEARED;
psb_scene.c:281          pool->cur_scene = (pool->cur_scene + 1) % pool->num_scenes;
```

with `final_pass = arg->ta_flags & PSB_TA_FLAG_LASTPASS` (`psb_sgx.c:1397`).
`PSB_TA_FLAG_FIRSTPASS` is defined and never read by this kernel — a grep over
the whole tree finds it only in `psb_drm.h:187`. Likewise
`psb_ta_midscene_task` and `psb_freescene_task` in `psb_schedule.h:32,35` are
declared and never constructed. Multi-pass scenes were designed for and are
not implemented; every submission is a whole scene.

So the depth of the pipeline is `num_buffers`, bounded above by two hardware
contexts and, in this kernel build, by the scheduler's serialisation:
`psb_schedule_raster` refuses to start while the TA is busy
(`psb_schedule.c:350-355`, an unconditional `#if 1`), and `psb_schedule_ta`
refuses while `ta_state` is set. In practice TA and raster do not overlap in
this build. A larger pool buys the *software* the ability to build frame N+1
while frame N is in flight; it does not buy hardware overlap.

**There is a priority channel, and it is the only preemption the kernel has.**
The scheduler keeps *three* task lists, not two: `ta_queue`, `raster_queue` and
`hp_raster_queue` (`psb_schedule.c:1095`). `psb_schedule_raster` drains the
high-priority list first and unconditionally —

```
psb_schedule.c:357   if (!list_empty(&scheduler->hp_raster_queue))
psb_schedule.c:358           list = scheduler->hp_raster_queue.next;
```

— and the idle wait at `psb_schedule.c:589` will not report the engine idle
while anything is on it. That is the whole of it: **there is no preemption of a
task already running.** A tiler or raster job runs to completion, or to a
lockup that the reset path handles (§5). What the priority queue buys is
queue-jumping ahead of pending normal-priority raster work, which is what the
2D/blit and partial-render paths need in order to make progress while a long
frame is queued behind them.

For an open driver the consequence is that scheduling fairness has to be
managed by *not submitting* oversized jobs, not by expecting the kernel to
interrupt one. A single client can monopolise the tiler for as long as its
scene takes.

**The GL driver uses four, and mirrors the kernel's round robin in userspace.**
`psb_scene_create` (`psb_dri.so:0x27060`) calls the scene-argument cache at
`0x276a5` with `(mgr, w = dst->0xc, h = dst->0x10, num_buffers = 4)`; the
constant `$0x4` is stored at `0x27100`. That cache is a four-entry array of
`struct drm_psb_scene` at `mgr+0x80`, stride 0x14, searched at
`0x276b7`-`0x276d6` on `(w, h, num_buffers)` with the loop bound
`cmp $0x4,%edx` at `0x276e4`; a miss takes the next slot,
`idx = (mgr->0xd0 + 1) % 4` (`0x276e9`), and rewrites only `w`, `h` and
`num_buffers`, leaving `handle_valid` and `handle` for the kernel to fill in.

So the driver keeps four `drm_psb_scene` records, and therefore four kernel
scene pools of four scenes each, keyed by geometry. `test/frame.h:25` and
`tools/xpsb-open/xpsb_frame.h:215` both carry `SCENE_NB = 4` from the capture;
that is the same 4.

The scene descriptor's `w` and `h` come straight off the colour renderbuffer
(`dst->0xc`, `dst->0x10`) with no alignment applied, and are checked against the
surface three ways (`psb_dri.so:0x2717d`, `0x271b2`, `0x2720a`):

```
assert(align(w, 32) <= color->pitch);
assert(h <= bufsize / (cpp * pitch));      /* "region_height" */
assert((pitch & 0x1f) == 0);
```

i.e. the scene may be no wider than the pitch rounds to and no taller than the
buffer holds, and the pitch must be a multiple of 32 bytes.

The pool handle is released explicitly: `drmCommandWriteRead(fd,
DRM_PSB_SCENE_UNREF = 3, drm_psb_scene *, 20)` at `0x37529`, guarded on
`handle_valid != 0` at `0x3750a`, called for all four slots from the
scene-buffers destructor at `0x27735`.

**Scene clearing.** A fresh scene must be zeroed before first use, and the
responder decides how much: `si.clear_p_start` / `si.clear_num_pages`. The
kernel zeroes exactly that range (`psb_clear_scene`, `psb_scene.c:53`) and
tracks it with `PSB_SCENE_FLAG_CLEARED`, clearing the flag when the scene is
handed out (`psb_scene.c:279`) and re-zeroing on the next use after waiting for
the buffer to go idle (`psb_scene.c:217-232`). Our responder derives the range
from the region-array size:
`clear_p_start = cookie[8] >> 12` (0), `clear_num_pages = (cookie[7]+0xfff)>>12`
(`xpsb_hw.c:287`), i.e. zero the tile pointer array and nothing else.


## 4. The out-of-memory / partial render sequence, end to end

This is the sequence the existing README describes only as "raster what exists,
then resume the tiler". The full choreography is a four-phase state machine
carried in `cookie[13]` and `cookie[14]`, driven by the kernel scheduler, and
every step of it is legible.

Precondition: a TA task is running with `scene->flags` containing
`PSB_SCENE_FLAG_DIRTY`, `task->flags == PSB_FIRE_FLAG_RASTER_DEALLOC`,
`ta_complete_action = PSB_RASTER`, `raster_complete_action = PSB_RETURN`
(`psb_schedule.c:1256,1271,1272`).

**Phase 0 — the interrupt.** The DPM raises any of
`_PSB_CE_DPM_REACHED_MEM_THRESH` (1<<3), `_PSB_CE_DPM_OUT_OF_MEMORY_GBL`
(1<<2), `_PSB_CE_DPM_OUT_OF_MEMORY_MT` (1<<1). All three funnel to the same
place:

```
psb_schedule.c:873  if (status & (_PSB_CE_DPM_REACHED_MEM_THRESH |
                                  _PSB_CE_DPM_OUT_OF_MEMORY_GBL |
                                  _PSB_CE_DPM_OUT_OF_MEMORY_MT))
psb_schedule.c:876          psb_dispatch_ta(dev_priv, scheduler, PSB_RF_OOM);
```

`psb_ta_oom` (`psb_schedule.c:594`) guards re-entry with `task->aborting`,
prints "Info: TA out of parameter memory." and issues `PSB_XHW_OOM` with
`issue_irq = 1`, `irq_op = PSB_UIRQ_OOM_REPLY` (`psb_xhw.c:336`).

**Phase 1 — the responder aborts the tiler.** `Xpsb_oom_abort` at
`Xpsb.so:0x3cf0`, our `xpsb_oom_abort` (`xpsb_hw.c:684`). Read off the binary:

```
3cfc: lea  0x10(%esi),%ecx          ; ecx = xa->cookie
3cff: testb $0x40,0x37(%ecx)        ; cookie[13] bit 30
3d03: mov  0x720(%eax),%edx         ; CR_DPM_STATUS
3d09: mov  %edx,0x3c(%ecx)          ; cookie[15] = status
3d13: movl $0x10,0x3c(%ecx)         ; ...forced to 0x10 on the retry path
3d1a: movl $0x4,0x69c(%eax)         ; CR_DPM_MODE = 4      (or 2 at 3d2d)
3d3f: movl $0x0,0x50(%esi)          ; oom.bca   = PSB_RASTER_BLOCK
3d46: movl $0x3,0x54(%esi)          ; oom.rca   = PSB_TA
3d4d: movl $0x1000000,0x58(%esi)    ; oom.flags = PSB_FIRE_FLAG_XHW_OOM
3d54: movl $0x1,0x38(%ecx)          ; cookie[14] = 1
```

Two things follow. It never asks for more memory — there is nowhere to ask.
And `CR_DPM_MODE` is what makes the hardware stop: writing 2 or 4 there is the
abort that provokes `_PSB_CE_TA_TERMINATE`. Mode 4 is selected when the status
already says 0x10, or unconditionally when `cookie[13]` bit 30 records that the
previous partial render recovered no headroom.

**Phase 2 — the scheduler turns the task into a raster job.**
`psb_ta_oom_reply` (`psb_schedule.c:611`) copies `bca`/`rca` into
`task->ta_complete_action` / `task->raster_complete_action`, ORs
`PSB_FIRE_FLAG_XHW_OOM` into `task->flags` permanently, clears `aborting`, and
dispatches `PSB_RF_OOM_REPLY`. `psb_dispatch_ta` waits for *both*
`PSB_RF_OOM_REPLY` and `PSB_RF_TERMINATE` (`psb_schedule.c:811-815`) — that is,
for the reply and the hardware's terminate event — before calling
`psb_ta_done`. With `ta_complete_action == PSB_RASTER_BLOCK`:

```
psb_schedule.c:430  case PSB_RASTER_BLOCK:
psb_schedule.c:431          scheduler->ta_state = 1;
psb_schedule.c:432          scene->flags |= (PSB_SCENE_FLAG_DIRTY | PSB_SCENE_FLAG_COMPLETE);
psb_schedule.c:434          list_add_tail(&task->head, &scheduler->raster_queue);
```

`ta_state = 1` blocks any other tiler job (`psb_schedule.c:241`) for the whole
recovery. No `_PSB_FENCE_TYPE_TA_DONE` is reported here
(`psb_schedule.c:455`) — a fence waiter sees nothing yet.

From now on every fire is a *round trip*: because `task->flags` carries
`PSB_FIRE_FLAG_XHW_OOM`, `psb_xhw_scene_bind_fire` sets `copy_back = 1` and
`issue_irq = 1` (`psb_xhw.c:157-162`), so the responder's `sb.rca` is read back
and becomes the next completion action. That is the whole control channel.

**Phase 3 — first raster fire: render what has been binned.**
`psb_schedule_raster` replays `task->raster_cmds` through `psb_reg_submit` and
calls `psb_set_scene_fire(..., PSB_SCENE_ENGINE_RASTER, task)`. The responder
lands in the raster branch of `Xpsb_scene_switch_fire`
(`xpsb_hw.c:410 scene_fire_common`, `is_raster = 1`), where `cookie[14] == 1`
and `cookie[13]` bit 31 is clear:

```c
if (!(cookie[13] & 0x80000000u) && num_oom_cmds != 0) {
        cookie[13] |= 0x80000000u;
        wr(SGX_DPM_PARTIAL, 0);
        wr(SGX_DPM_CONTEXT, 0);
        *rca = PSB_RASTER;
        wr(SGX_3D_STATUS, 3);
}
```

`rca = PSB_RASTER` makes `psb_raster_fire_reply` add `PSB_RF_DEALLOC`
(`psb_schedule.c:719-720`), and on completion `psb_raster_done` re-queues the
*same* task for another raster pass (`psb_schedule.c:515-518`).

**Phase 4 — second raster fire: drain the DPM and hand the task back to the
tiler.** The scene is still `DIRTY`, the hardware context is still bound, so
`psb_set_scene_fire` adds `PSB_SCENE_FLAG_SETUP_ONLY` and the responder skips
the page-table rebind. `cookie[13]` bit 31 is now set, so the long branch runs:
`CR_DPM_STATE` is read, a BIF 3D flush is issued if bits 16-17 are both set,
`ISP_CTRL` bit 8 is cleared, then the three DPM phases are drained across an
allocation-context swap (`DPM_REQUEST = 1`, `= 2`, context flip, `= 4`, each
waited for on its own event). Then

```c
*rca = PSB_TA;
cookie[14] = 2;
... wr(SGX_DPM_STATE, dpm_state | 0x90);
    wr(SGX_DPM_CONTEXT, ctx_val);
    wr(SGX_DPM_PARTIAL, 1);
```

`raster_complete_action == PSB_TA` sends the task back to the TA queue and
releases the tiler:

```
psb_schedule.c:520  case PSB_TA:
psb_schedule.c:521          list_add(&task->head, &scheduler->ta_queue);
psb_schedule.c:522          scheduler->ta_state = 0;
psb_schedule.c:523          task->raster_complete_action = PSB_RETURN;
psb_schedule.c:524          task->ta_complete_action = PSB_RASTER;
```

**Phase 5 — the tiler resumes.** `psb_schedule_ta` replays `task->ta_cmds` and
fires the TA engine, still with `PSB_FIRE_FLAG_XHW_OOM` set, so
`Xpsb_scene_switch_fire` takes its OOM branch at `0x47b8`
(`45a6: testl $0x1000000,0xc(%ebp) ; jne 47b8`), our `xpsb_oom_partial`
(`xpsb_hw.c:560`). That routine saves the high halves of the per-context tile
counters out of the region array, drains and swaps the allocation context,
restores them, and ends with `CR_DPM_MODE = 1` — the resume. It records in
`cookie[13]` bit 30 whether any headroom was actually recovered:

```c
if (((rd(SGX_DPM_TA_LOCAL_B) & 0xffff) - (rd(SGX_DPM_FREE) >> 16)) <= 0x1f)
        cookie[13] |= 0x40000000u;   /* fewer than 32 pages back: hopeless */
```

which is exactly what `Xpsb_oom_abort` tests on the next OOM to escalate
`CR_DPM_MODE` from 2 to 4. That is the anti-livelock: a second OOM that
recovered nothing takes the harder abort.

**Phase 6 — final raster fire.** When the tiler finishes normally,
`ta_complete_action == PSB_RASTER` puts the task on the raster queue with the
scene marked `DIRTY|COMPLETE`, and this time the responder sees
`cookie[14] == 2`:

```c
if (cookie[14] == 2) {
        if ((cookie[13] & 0xffff) != 0) {
                dpm_state |= 6; wr(SGX_DPM_STATE, dpm_state);
                for (i = 0; i < num_oom_cmds/2; i++)
                        wr(oom_cmds[2*i], oom_cmds[2*i+1]);     /* <-- */
        }
        cookie[14] = 0; cookie[13] = 0; *rca = PSB_RETURN;
}
```

`PSB_RETURN` ends the task: scene flags cleared, hardware context returned to
the free list, `_PSB_FENCE_TYPE_SCENE_DONE` reported, and
`scheduler->ta_state = 0` because of the OOM flag (`psb_schedule.c:503-513`).

### How the render target survives the partial render

This is the part the OOM commands exist for, and it is answerable from
`test/reloc_tables.h` without disassembling anything else.

`arg->oom_handle/oom_offset/oom_size` reach the kernel, are copied into
`task->oom_cmds[PSB_MAX_OOM_CMDS]` (six dwords, `psb_schedule.h:40`,
`psb_schedule.c:1196-1203`) and are handed verbatim to the responder as
`sb.oom_cmds` (`psb_xhw.c:170-174`). Three register/value pairs, and the
captured stream is:

```
0x04c4 = <relocated>   0x04bc = 0x00000200   0x04b8 = 0x3f800000
```

`0x4c4` is the ISP background-object pointer,
`((gpu + pre_add) >> 4) & 0x00ffffff | (numCoord << 25)`. The main TA-raster
stream and the OOM stream relocate it against the *same* buffer with different
`pre_add`:

```
reloc_tables.h:41  { OFFSET, where 0x31, buf 3, mask 0x00ffffff, shift 0x40000,
                     pre_add 0x0,  background 0x2000000, dst 4 }   /* raster */
reloc_tables.h:43  { OFFSET, where 0x43, buf 3, mask 0x00ffffff, shift 0x40000,
                     pre_add 0x50, background 0x2000000, dst 4 }   /* OOM    */
```

So the OOM commands **re-point the ISP at a second background object 0x50 bytes
further into the same buffer**, with `0x4bc` changed from 0x300 to 0x200 and
`0x4b8` (a float, 1.0f) unchanged.

The GL driver builds those six dwords in `psb_dri.so:0x2b140`, which allocates
exactly `$0x18` = 24 bytes (`0x2b16e`), commits 0x18 (`0x2b237`), and writes:

| dw | value | address |
| --- | --- | --- |
| 0 | `0x000004c4` | `0x2b19d` |
| 1 | `(gpu(background_object) >> 4) \| 0x02000000` | reloc at `0x2b203` |
| 2 | `0x000004bc` | `0x2b21a` |
| 3 | `(ctx->Stencil.Clear & 0xff) \| 0x00000200` | `0x2b220` |
| 4 | `0x000004b8` | `0x2b22a` |
| 5 | IEEE-754 bits of `(float)ctx->Depth.Clear` | `0x2b231` |

Six dwords is `PSB_MAX_OOM_CMDS` exactly (`psb_schedule.h:40`) — the OOM chunk
is *defined* to be these three registers and cannot be extended. The same three
registers are emitted with the same encodings in the ordinary rasteriser chunk
at `0x2af9e`, `0x2b01b`, `0x2b02b`, which is how they are identified: `0x4c4` is
the ISP background-object pointer, `0x4bc` the background stencil value, `0x4b8`
the background depth value.

**And this is the whole render-target-preservation mechanism.**
`psb_scene_create` builds *two* background objects:

- `scene+0x1c`, used by the normal rasteriser chunk. When the colour buffer is
  being cleared (`dst->0x24 == 1`, tested at `0x272cd`) this is a
  `psb_emit_ps_clear` shader (`0x39ac4`, fed to `0x2f042`); otherwise it is a
  `psb_emit_ps_texreplace` load-back object (`0x39c5c` via `0x2f317`).
- `scene+0x28`, built **only** in the clear case (`0x274e3`-`0x27517`), and
  always the `psb_emit_ps_texreplace` load-back object.

`psb_scene_preterminate` hands `scene+0x28` to `0x2b140`. So the OOM commands
do exactly one thing: **swap the ISP's background object from "clear the tile"
to "load the tile back from the colour buffer"**, leaving the depth and stencil
background values alone. The first partial render clears and writes; every
later one loads what is already there and composites onto it.

The corollary explains the `num_oom_cmds != 0` guard in phase 3, which looked
like a trap and is not: when the colour buffer is *not* being cleared,
`0x2b140` is never called, `scene->0x578` stays zero, `oom_ref` is NULL
(`0x2a4a5`), `oom_size` is 0 and the responder skips the extra pass — correctly,
because the normal background object is already the load-back one. **OOM
commands are required exactly when, and only when, the scene begins with a
colour clear.**

That also confirms the reading of `test/`'s captured heap. Record 0's state
block at heap byte 0x0c0 is a two-instruction USSE program (heap dwords 0x30,
0x38, 0x3c, 0x3d) with no texture descriptor; record 1's at heap byte 0x120 is
longer (dwords 0x48-0x57) and contains `0x804ca000` — the same word as the
render-target surface descriptor at heap dword 1 — followed by a four-word
program of the same shape as the textured draw's at 0x00dc-0x00e0. That is the
texreplace object sampling the render target, already present in this project's
own data.

**The biggest thing still not established is what happens to depth across a
partial render.** Depth and stencil do **not** change across one. The
OOM chunk carries the same `0x4b8`/`0x4bc` values as the main chunk, and the
depth surface registers (`0x480`, `0x484`, `0x488`, `0x48c`, `0x490`, `0xcb0`,
programmed at `0x2ad38`-`0x2af81`) are not in it at all. Preserving on-chip tile
Z between partial renders is the hardware's and the responder's problem, not the
command stream's. There is no hardware fast Z clear either: `psb_scene_zclear`
(`0x2a794`) draws a full-screen two-triangle quad at `Z = depth->0x14` with the
index list `{0,1,2,3,2,1}` as the first geometry of every scene that has a depth
buffer with `depth->0x24 == 1`.

That leaves a real question. Colour is preserved by the background-object swap
above; nothing in the command stream preserves the on-chip tile Z between the
first partial render and the resumed tiling. Either the DPM spills and reloads
it by itself as part of the `DPM_REQUEST` drain sequence in phase 4 — the
`SGX_DPM_ZLS_ENABLE` writes in `scene_fire_common` and `xpsb_oom_partial`
(`xpsb_hw.c:485`, `:565`, both `((cookie[15] >> 4) ^ 1) & 1`) are the obvious
candidate, and the ZLS control block is one of the structures `SCENE_INFO`
sizes into the scene buffer — or depth is simply wrong after an OOM on a scene
with a depth buffer, and the vendor stack lives with it. Nothing read here
distinguishes those. It is settled by rendering a depth-tested scene large
enough to OOM and comparing against the same scene with a heap large enough not
to; that is a test this project can run today with `ta_mem_size` turned down.

The one other loose end on this path is the `0x004000d0` that
`psb_scene_terminate` ORs into the already-emitted value of register `0x480`
on the final pass when a depth buffer is present (`0x2a3c2`, through the
back-pointer at `scene->0x5cc`). Register `0x480` carries the depth format and
width, so those bits are depth-related and quite possibly the ZLS
store-on-final-pass control — but that is inference, not a reading.


## 5. The lockup path and recovery

Entirely GPL, entirely readable, and directly reusable by `tools/baremetal/`.

**Detection is two-stage.** The kernel's own watchdog runs every
`PSB_WATCHDOG_DELAY = DRM_HZ/10` (`psb_drv.h:222`) and only tests deadlines:

```
psb_schedule.c:32  #define PSB_ALLOWED_RASTER_RUNTIME (DRM_HZ * 20)
psb_schedule.c:33  #define PSB_RASTER_TIMEOUT (DRM_HZ / 2)
psb_schedule.c:34  #define PSB_TA_TIMEOUT (DRM_HZ / 5)
```

`psb_scheduler_lockup` (`psb_schedule.c:100`) reports a lockup if a current TA
task is past `ta_end_jiffies` or a current raster task past
`raster_end_jiffies`. Those are 200 ms and 500 ms — aggressively short. That is
why the second stage exists: `psb_reset_wq` (`psb_reset.c`) *asks the
responder* before doing anything:

```c
if (psb_xhw_check_lockup(dev_priv, &buf, &xhw_lockup) == 0) {
        if (xhw_lockup == 0 && psb_extend_raster_timeout(dev_priv) == 0) {
                /* no lockup, just re-schedule */
                dev_priv->timer_available = 1;
                psb_schedule_watchdog(dev_priv);
                return;
        }
}
```

`psb_extend_raster_timeout` (`psb_schedule.c:401`) grants another 500 ms and
returns `-EBUSY` once the accumulated raster time passes 20 s. So the
responder's `CHECK_LOCKUP` progress watchdog is what lets a legitimately long
render run: eleven signature registers XOR-ed and compared three times
(`xpsb_hw.c:200`), `value = 0` meaning "still moving". A 20 s ceiling still
applies.

**Recovery does not need a power cycle**, and the sequence is:

1. `psb_reset(dev_priv, 0)` — write
   `BIF|DPM|TA|USE|ISP|TSP_RESET` to `PSB_CR_SOFT_RESET`, read back, 1 ms,
   write 0, then set and clear `_PSB_CB_CTRL_CLEAR_FAULT` in `PSB_CR_BIF_CTRL`
   with a 1 ms gap. The 2D engine is deliberately *not* reset.
2. `psb_xhw_mmu_reset` — `psb_mmu_set_pd_context(pd, 0)` to re-write
   `CR_BIF_DIR_LIST_BASE0`, then `CLEAR_FAULT | INVALDC` in `BIF_CTRL`, 1 ms,
   restore, then `PSB_XHW_RESET_DPM` (which in our responder is
   `Xpsb_sgx_uninit` followed by `Xpsb_sgx_initialize`).
3. `psb_scheduler_pause`, `psb_scheduler_reset(dev_priv, -EBUSY)` — every
   queued task is completed with `psb_fence_error(... DRM_CMD_HANG)` on
   `TA_DONE|RASTER_DONE|SCENE_DONE|FEEDBACK`, every scene's flags are zeroed
   and its hardware context returned to the free list.
4. `psb_scheduler_ta_mem_check` then **up to ten attempts** of
   `msleep(100)` + `psb_xhw_ta_mem_load(TA|RASTER|HOSTA|HOSTD|INIT)`, with a
   further `psb_reset` + MMU reset between failures.
5. `psb_scheduler_restart`, watchdog re-armed.

Before all that, `psb_print_pagefault` dumps `CR_BIF_INT_STAT` and
`CR_BIF_FAULT`, naming the faulting requestor (cache, TA, VDM, 2D, PBE, TSP,
ISP, USSEPDS, host) and the failing address. For bare metal that decode
(`psb_reset.c:66-101`) is worth lifting verbatim; it turns "it hung" into "the
TA faulted at 0x…".

The important structural point: **recovery is a full device reset plus a
reload of the DPM binding.** There is no per-scene abort that leaves other work
running. Anything in flight dies with `DRM_CMD_HANG`.


## 6. Memory classes and why the windows matter

The GPU virtual map is documented in the kernel, `psb_buffer.c:59-83`:

```
0x00000000 - 0x10000000   temporary tiling/copy space, unmanaged, mutex-protected
0x10000000 - 0x20000000   DRM_PSB_MEM_KERNEL
0x20000000 - 0x30000000   DRM_PSB_MEM_PDS       (PSB_MEM_PDS_START)
0x30000000 - 0x40000000   DRM_PSB_MEM_RASTGEOM  (PSB_MEM_RASTGEOM_START)
0x40000000 - gatt_start   DRM_PSB_MEM_MMU       (PSB_MEM_MMU_START)
gatt_start - stolen_end   DRM_BO_MEM_VRAM       pre-populated GATT
stolen_end - twod_end     DRM_BO_MEM_TT         GATT usable by the 2D engine
twod_end   - gatt_end     DRM_PSB_MEM_APER      GATT not usable by the 2D engine
```

(`PSB_MEM_KERNEL_START` 0x10000000, `PSB_MEM_PDS_START` 0x20000000,
`PSB_MEM_RASTGEOM_START` 0x30000000, `PSB_MEM_MMU_START` 0x40000000 —
`psb_drv.h:97-99`, `psb_drm.h:55`. Note `DRM_PSB_MEM_RASTGEOM` is
`DRM_BO_MEM_PRIV4`, so its *flag* is 1<<31, while its *window* is at
0x30000000; the two numbers are unrelated and easy to confuse.)

The windows are load-bearing because three of the six relocation operations
write a value that is only meaningful relative to a base the hardware holds
separately:

- `PSB_RELOC_OP_2D_OFFSET` — `val = bo->offset + pre_add - dev_priv->mmu_2d_offset`,
  bounds-checked against `PSB_2D_SIZE` = 256 MB (`psb_sgx.c:697-704`). The base
  register is `PSB_CR_BIF_TWOD_REQ_BASE`, written once in `psb_init_2d`.
- `PSB_RELOC_OP_PDS_OFFSET` — `val = bo->offset + pre_add - PSB_MEM_PDS_START`,
  bounds-checked against `PSB_MEM_MMU_START - PSB_MEM_PDS_START`
  (`psb_sgx.c:706-711`). **A PDS descriptor that is not in PDS memory produces a
  wrapped 32-bit value and a wild fetch**, which is precisely the failure mode
  `tools/baremetal/sgxtri.c` ran into.
- `PSB_RELOC_OP_USE_OFFSET` / `PSB_RELOC_OP_USE_REG` — shader addresses are a
  *register index plus an offset within a 512 KB window*:
  `PSB_USE_OFFSET_MASK = 0x0007FFFF` (`psb_reg.h:103`). `psb_grab_use_base`
  (`psb_regman.c:83`) allocates one of the `CR_USE_CODE_BASE` registers, aligns
  its base down to the window, and returns `reg_seq` and `base - use_reg->base`.
  `psb_init_use_base(dev_priv, 3, 13)` (`psb_drv.c:585`) means **registers 0, 1
  and 2 belong to X / `Xpsb.so` and 3..15 to the kernel's manager.** Those
  registers are fenced: `drm_regs_fence(&dev_priv->use_manager, fence)` after
  each submit (`psb_schedule.c:1281`), so a shader buffer cannot be recycled
  under a running job. The kernel additionally refuses any data master other
  than `_PSB_CUC_DM_PIXEL` or `_PSB_CUC_DM_VERTEX` (`psb_sgx.c:723-728`),
  because a shader under another data master could rewrite MMU mappings.

Which class each kind of allocation goes in, gathering §2 and the kernel:

| allocation | class | why |
| --- | --- | --- |
| parameter heap (`ta_memory`) | RASTGEOM | the DPM's page window |
| DPM page table (`ta_mem->hw_data`) | MMU | plain GPU-readable/writable pages |
| scene buffer (`scene->hw_data`) | MMU, cached, `PSB_BO_FLAG_SCENE` | CPU zeroes it, GPU reads and writes it; the flag adds `_PSB_FENCE_TYPE_SCENE_DONE` |
| vertex/index data (`geom` pool) | RASTGEOM | fetched by the TA from the same window |
| PDS programs (`pds` pool) | PDS | `PDS_OFFSET` relocations subtract the window base |
| USSE shaders (`usse` pool) | PDS + `PSB_BO_FLAG_USSE` | reached through a `CR_USE_CODE_BASE` window |
| per-scene tiler heap (`mmu` pool) | MMU + `PSB_BO_FLAG_TA` | fenced on TA completion only, so it recycles a render early |
| command buffers, state (`local`, `cmdBuf`) | LOCAL, cached, EXE | copied by the kernel, never read by the GPU |
| occlusion query results (`feedback`) | LOCAL + `PSB_BO_FLAG_FEEDBACK` | `psb_feedback_buf` requires `MEM_LOCAL\|CACHED\|WRITE` |
| colour and depth surfaces | VRAM / TT / APER | must be scanout-reachable or 2D-blittable |

The flag-to-fence mapping is the one non-obvious rule and it is worth
memorising (`psb_buffer.c:39-57`):

```c
case PSB_ENGINE_TA:
    *type = DRM_FENCE_TYPE_EXE | _PSB_FENCE_TYPE_TA_DONE | _PSB_FENCE_TYPE_RASTER_DONE;
    if (bo->mem.mask & PSB_BO_FLAG_TA)       *type &= ~_PSB_FENCE_TYPE_RASTER_DONE;
    if (bo->mem.mask & PSB_BO_FLAG_SCENE)    *type |=  _PSB_FENCE_TYPE_SCENE_DONE;
    if (bo->mem.mask & PSB_BO_FLAG_FEEDBACK) *type |=  _PSB_FENCE_TYPE_FEEDBACK;
```

`PSB_BO_FLAG_TA` on a buffer is a promise that the *rasteriser never touches
it*. Setting it on anything the ISP or PBE reads is a use-after-free that will
usually look like intermittent corruption rather than a crash.


## 7. Fences and what is safe to reuse when

Five fence types on the TA fence class (`psb_drm.h:172-182`):
`EXE` (bit 0), `TA_DONE` (1), `RASTER_DONE` (2), `SCENE_DONE` (3),
`FEEDBACK` (4). They are *not* a monotonic sequence on one counter — the
scheduler keeps a separate `sequence`/`reported` pair per type
(`struct psb_scheduler_seq seq[_PSB_ENGINE_TA_FENCE_TYPES]`,
`psb_schedule.h:109`) and `psb_poll_ta` (`psb_fence.c:29`) walks them
independently, calling `drm_fence_handler` once per distinct sequence value.
That is why a single buffer's fence can signal `TA_DONE` long before
`RASTER_DONE`.

`psb_fence_wait` (`psb_fence.c:245`) gives the TA class a **30 second** timeout
against 3 s for everything else, and returns `-EBUSY` on expiry.

The scheduler reports fences at these points and no others:

| point | type reported | source |
| --- | --- | --- |
| a raster-only task reaches the head of the TA queue | `TA_DONE` | `psb_schedule.c:257` |
| TA finished, action `PSB_RASTER` or `PSB_RETURN` | `TA_DONE` | `psb_schedule.c:455-457` |
| TA finished, action `PSB_RASTER_BLOCK` (the OOM path) | *nothing* | same |
| raster done with a scene, action `PSB_RETURN` | `SCENE_DONE` | `psb_schedule.c:508` |
| raster done without a scene | `RASTER_DONE` | `psb_schedule.c:534` |
| raster dispatch with a scene, action `PSB_RETURN` | `RASTER_DONE` | `psb_schedule.c:842-846` |
| vistest reply copied back | `FEEDBACK` | `psb_schedule.c:683` |
| submission returned a fence object | `EXE` | `psb_schedule.c:1284`, `:1357` |

The `EXE` bit is signalled by the *submitting ioctl*, before the hardware has
done anything (`fence_arg->signaled |= DRM_FENCE_TYPE_EXE`,
`psb_schedule.c:1286`). Waiting on `EXE` alone is waiting for nothing.

Buffer reuse is made safe by `drm_fence_buffer_objects` inside
`psb_fence_or_sync` (`psb_sgx.c:1023`): every buffer on the validate list is
attached to the new fence with the type mask `psb_fence_types` chose for it,
and `drm_bo_wait` then blocks any CPU map or eviction until those bits signal.
If fence creation fails, the kernel falls back to idling the engine
synchronously and reports `handle = ~0` (`psb_sgx.c:1036-1059`) — userspace must
handle that, and `tools/xpsb-open/xpsb_frame.c:1761` does (`fa.handle != ~0u`).

There is one hard serialisation userspace cannot see: `psb_cmdbuf_ioctl` takes
`dev_priv->cmdbuf_mutex` for its whole duration (`psb_sgx.c:1264`) and
`psb_cmdbuf_ta` additionally takes `dev_priv->reset_mutex`
(`psb_schedule.c:1248`). Submission from two contexts is fully serialised, and
a submission racing the reset work queue blocks until the reset finishes.

### What the GL driver actually waits on

Short version: **`RASTER_DONE` and nothing else, except occlusion queries,
which poll `FEEDBACK`.** `TA_DONE`, `SCENE_DONE` and `EXE` never appear as
literals anywhere in `psb_dri.so`.

After the ioctl returns, `0x37b51` copies the 24-byte `drm_fence_arg` out of
`ctx+0x2c` (`0x380e1`) and builds a userspace fence object with
`driBOFenceUserList(fd, list, "SuperFence", &arg)` at `0x3811f` — a 0x4c-byte
allocation with the `drmFence` embedded at +0x24 — which attaches it to every
buffer on the validate list via `driBOFence` (`0x4423a`). If `feedback_ops` is
set, the feedback buffer is fenced separately at `0x38136`. If
`fence_flags & DRM_FENCE_FLAG_NO_USER` (0x10) the kernel produced no fence
object at all and `*out = NULL` (`0x3818c`). The fence from the last submission
is kept at `scene_mgr->0x7c` (`0x2a536`-`0x2a558`), the previous one unref'd.

| site | call | type | what it is |
| --- | --- | --- | --- |
| `0x2791f` | `driFenceFinish(mgr->0x7c, 4, lazy=0)` | `RASTER_DONE` | `psb_scene_finish` (`0x278eb`) |
| `0x2575a` | `driFenceSignaled(result->fence, 0x10)` | `FEEDBACK` | `psb_scene_result_ready` |
| `0x3aad2` | `driFenceSignaled(swap_fences[2], 4)` | `RASTER_DONE` | swap throttle, spin variant |
| `0x3aaf0` | `driFenceFinish(swap_fences[2], 4, lazy=1)` | `RASTER_DONE` | swap throttle, blocking variant |
| `0x42cf1` / `0x42d0d` | `driFenceFinish/Signaled(buf->fence, pool->fenceType)` | per-BO | batch-pool recycling |

`driFenceFinish` (`0x44097`) is `drmFenceWait(fd, lazy ? 4 : 0, &fence->drm, type)`
at `0x440e6`. `driBOWaitIdle` (`0x451a0`) has exactly one caller,
`intel_region_map` at `0x4b703`, and is not on the submit path at all.

**`glFlush` does not wait.** `glFlush` is `0x49379`, installed in
`dd_function_table+0x18` at `0x49055`: `intel_flush_renderbuffers`, then
`psb_set_engine_mode(intel->0x13b8c, 2)` at `0x493bb`, then the single-buffered
front copy. Leaving 3D engine mode calls the render-engine vtable slot +0x28
(`0x518c7`), which is `pbr_flush` at `0x2673d` → `psb_scene_terminate` → the
TA submit. So `glFlush` means "submit, do not wait" — exactly what the GL spec
asks for.

**`glFinish` waits on `RASTER_DONE`.** `glFinish` is `0x493d1`
(`dd_function_table+0x14`, installed at `0x4905e`): the same flush, then
`psb_flush_engines` (`0x483a3` → engine mode 0), then `psb_scene_finish` at
`0x49404`, which is

```
2791f: driFenceFinish(mgr->0x7c, /*type*/ 4, /*lazy*/ 0)
2792e: driFenceUnReference(...);  mgr->0x7c = NULL
```

Not `SCENE_DONE`. That is correct rather than sloppy: per §7's table,
`RASTER_DONE` is reported by `psb_dispatch_raster` only when
`task->raster_complete_action == PSB_RETURN` (`psb_schedule.c:842`), which
during an OOM recovery is true only on the *final* raster pass. `SCENE_DONE`
would additionally wait for the scene memory to be handed back, which no caller
needs. The pixels are in memory at `RASTER_DONE`.

**Buffer reuse is entirely delegated to the batch pools.** Every transient
allocation — vertex buffers, index buffers, PDS and USSE code, the TA stream,
the reg/value chunks — comes from one of the seven pools of §2, and a pool
buffer is only handed out again once its fence has signalled `pool->fenceType`
(`0x42cf1` blocking, `0x42d0d` polling, both in the pool check pass at
`0x42c98`, run every `checkFreq` allocations from `0x42eaf`). `pool->fenceType`
is not chosen by userspace: it is copied out of the pool's backing `drmBO` at
`kBuf+0x30`, i.e. it is whatever `psb_fence_types` (`psb_buffer.c:39`) decided
for those creation flags. That is the mechanism by which `PSB_BO_FLAG_TA`
becomes a performance feature rather than a label:

```
0x3f750  psb_vbm_increase_allocation: flags lo = 0x10000001   (MMU | READ)
0x3f758                               flags hi = 0x00010000   (PSB_BO_FLAG_TA)
0x3f783                               pool     = intel->0x13c6c  ("mmu")
```

so a vertex/index buffer is fenced `EXE|TA_DONE` (3) rather than
`EXE|TA_DONE|RASTER_DONE` (7), and is reusable the moment the tiler has consumed
it — which on a deferred renderer is a great deal earlier than the render.
`psb_vbm_reset` / `psb_vbm_unmap` (`0x3f505` / `0x3f492`) only unmap; the actual
wait happens inside `driBOData` (`0x44c90`) when the pool needs a fresh buffer.
The relocation buffer is unmapped before every submit (`0x37b77`) and remapped
by `psbResetBuffer` afterwards.

**Occlusion queries never block.** `psb_scene_result_ready` (`0x25733`) is
`result->fence ? driFenceSignaled(result->fence, 0x10) : 1`, a poll on
`_PSB_FENCE_TYPE_FEEDBACK`. `psb_query_get_result` (`0x25451`) forces an engine
flush if the result was not submitted, asserts `flushed`, and then — even when
its `wait` argument is set — reads the buffer whether or not the fence signalled
(`0x2551b` onwards), summing eight dwords per partial result through
`psb_scene_result_value` (`0x25680`). `feedback_breakpoints` is hard-coded to 0
(`0x37f8a`), so the kernel produces exactly one `struct drm_psb_vistest`
(`psb_sgx.c:1177`).


## 8. How the GL driver actually submits a scene

There is exactly one submission function, `psb_dri.so:0x37b51`, and exactly one
caller of it, at `0x2a50e` inside `psb_scene_terminate` (`0x2a39a`). Every 3D
frame goes through it. The ioctl itself:

```
37f97: movl $0x90,0xc(%esp)            ; 144 = sizeof(drm_psb_cmdbuf_arg) with PSB_DETEAR
37fb4: call drmCommandWrite            ; DRM_PSB_CMDBUF = 0x00
37fbb: cmp  $0xfffffff5,%eax           ; -EAGAIN
37fc0: je   37f97                      ; retry
```

`drmCommandWrite`, not `WriteRead`, and **the 144-byte form** — which is the
same conclusion `disasm/flush-paths.md` reached for `Xpsb.so` and for the same
reason: the short 116-byte form leaves `sVideoInfo` as uninitialised kernel
stack. The `-EAGAIN` retry loop matters: `psb_cmdbuf_ioctl` returns `-EAGAIN`
from four places (`psb_sgx.c:1267`, `psb_schedule.c:1250`, `:1327`, and any
interrupted buffer validation), and a driver that does not retry loses frames
under contention.

Field fill, from the frame at `-0xc4(%ebp)` zeroed with `$0x24` dwords at
`0x37e42`:

| offset | field | value |
| --- | --- | --- |
| +0x00 | `buffer_list` | `0x37e54` |
| +0x20 | `ta_flags` | **`$0x3` hard-coded** at `0x37e78` = FIRSTPASS\|LASTPASS |
| +0x24/28/2c | `ta_handle/offset/size` | `0x37e82`-`0x37ea6` |
| +0x30/34/38 | `oom_handle/offset/size` | `0x37eac`-`0x37ed0` |
| +0x3c/40/44 | `cmdbuf_handle/offset/size` | `0x37ed6`-`0x37efd` |
| +0x48/4c/50 | `reloc_handle/offset/num_relocs` | `0x37f06`-`0x37f27`, byte count `/40` |
| +0x54 | `damage` | 0 at `0x37f39` |
| +0x5c | `engine` | `0x37f30`; selector 0 → **3 (`PSB_ENGINE_TA`)**, 2 → 0 (2D), else 2 (rasteriser) |
| +0x60..0x70 | `feedback_*` | `0x37f6c`-`0x37f8a` |

Sizes are `outbuf_ref->[8] >> 2`, i.e. dword counts, matching
`psb_submit_copy_cmdbuf`'s `cmd_offset + (cmd_size << 2)` (`psb_sgx.c:522`).
Handles come from `driBOKernel()` (`0x4521d`), offsets from
`driBOPoolOffset() + ref->[4]` (`0x43efe`) — again, pool plus offset.

**`ta_flags = 3` unconditionally settles §3**: every GL submission is a last
pass, so `pool->cur_scene` advances every frame and the four scenes rotate.
`PSB_TA_FLAG_FIRSTPASS` is set and, as established, never read.

The three register/value chunks are all built by `psb_scene_preterminate`
(`0x2a57b`) at scene *creation* time, out of the same outbuf `psb->0x64`:

- TA pairs — `0x2b258(…, w, h, scene+0x558)`
- rasteriser pairs — `0x2ab70(…, w, h, (float)ctx->Depth.Clear,
  ctx->Stencil.Clear, depth_rb, &scene->0x5cc, scene+0x1c, scene+0x3fc,
  scene+0x564)`
- OOM pairs — `0x2b140(…, scene+0x28, depth clear, stencil clear, scene+0x570)`,
  only when the colour buffer is cleared

Because all three come out of one buffer, `ta_handle == cmdbuf_handle ==
oom_handle` — exactly the aliasing case the kernel special-cases at
`psb_sgx.c:1322` and `:1339`. A responder or a test harness that assumes three
distinct buffer objects will not match a real GL frame.

`psb_scene_terminate` itself, in order (`0x2a39a`):

1. on the last pass with a depth buffer, OR `0x004000d0` into the already
   emitted value of register `0x480` through the back-pointer at `scene->0x5cc`
   (`0x2a3c2`) — the meaning of those bits is **not established**;
2. `psb_scene_flush_prim` — close the open index list;
3. `psb_outbuf_release_reservation(psb->0x78, 12, 1, 1)` — release the 12 bytes
   `psb_scene_preterminate` had reserved in the TA stream;
4. `psb_ta_state(psb->0x78, &scene->0x57c)`;
5. write the TA terminate token **`0xc0000000`** into the TA stream
   (`0x2a46b`), commit 4 bytes;
6. finalise the five outbufs (`0x27890`);
7. the submit at `0x2a50e`, with `oom_ref = scene->0x578 ? scene+0x570 : NULL`
   and `feedback_ops = (feedback_bo != 0)`;
8. store the returned fence in the query object and in `psb->0x7c`;
9. free the VS-PDS cache, free the CPU heap, `_mesa_free(scene)`.

The scene object is a single `_mesa_calloc(0x5d0)` at `0x2707e` and is
destroyed on every terminate — the *scene* is per-frame, the *scene pool*, the
*scene-argument cache* and the *buffer pools* are not.

**Only one scene is under construction at a time.** `pbr_start_render` asserts
`!psb->scene` (`psb_render.c:101`), `pbr_allocate_vb` asserts `psb->scene`
(`psb_render.c:207`), and `psb_scene_bufs_reset` asserts
`!psb_context(&buf->intel->ctx)->scene` (`psb_scene_bufs.c:205`). So the driver
builds one scene, terminates it, and only then builds the next. Whatever
pipelining exists is the kernel's four-scene rotation plus whatever the driver
declines to wait for — not concurrent scene assembly in userspace.


## 9. Render targets, resize, FBOs and the swap

**Every render-target change flushes the pending scene first.** The driver holds
at most one open scene (§8), and the engine-mode state machine at `0x51860` is
what closes it: leaving 3D mode calls vtable slot +0x28, `pbr_flush`
(`0x2673d`, installed at `0x266f1`), which does `psb_vbm_unmap` →
`psb_scene_terminate` → the submit → `intel->0x13c78 = NULL` → outbuf reset.
`intel_fbo.c` calls `psb_flush_engines` on every FBO and renderbuffer rebind
(`0x49f43`, `0x4a222`), and `intel_flush_renderbuffers` (`0x4926d`) does the
same from `_mesa_update_state` / `intelDrawBuffer` (`0x49314`). The next draw
call runs `pbr_start_render` → `psb_scene_create` and builds a fresh scene.

**A resize never reaches the kernel's dirty-scene check.**
`psb_scene.c:187-199` refuses to resize a scene carrying
`PSB_SCENE_FLAG_DIRTY`, and the GL driver avoids it in two independent ways:

1. every submission carries `ta_flags = FIRSTPASS|LASTPASS`, so the scheduler
   always reaches `PSB_RETURN` and clears `DIRTY|COMPLETE`
   (`psb_schedule.c:504`) — no scene is ever left half-tiled between frames;
2. any geometry or target change flushes first, as above, so by the time the
   new `w`/`h` is presented the scene is clean.

`intelWindowMoved` (`0x47897`) itself does *not* touch scenes: it updates the
cliprects, sets `dPriv->0xf4 = 1` and re-runs `Driver.Viewport` /
`Driver.Scissor` (`0x4794a`, `0x47970`); it is reached from the lock-reacquire
path at `0x51bdf` when the drawable stamp changed. The scene rebuild follows
from the flush that the viewport change provokes, not from the move itself.

The four-slot `drm_psb_scene` cache (§3) keeps `handle_valid` and `handle` when
it rotates a slot and rewrites only `w`, `h`, `num_buffers` (`0x27709`-`0x2771b`).
So the kernel is handed a *live* pool with new dimensions and does the tear-down
and reallocation itself, one scene at a time as each comes round.
`DRM_PSB_SCENE_UNREF` is issued only at context teardown, four times, once per
cache slot (`0x277a9`, `0x277c6`, `0x277e3`, `0x27800`, from `0x27735` under
`intelDestroyContext`).

**The swap is pipelined two deep.** `intelCopyBuffer` (`0x3aa2a`) keeps a
three-slot fence ring at `intel->0x13be0/4/8` with the index constant 2 at
`intel->0x13bf0` (`0x48cce` sets it in `intelInitContext`):

```
3aa9f: eax = intel->0x13bf0            ; 2
3aaa5: esi = intel->swap_fences[eax]   ; the fence from two swaps ago
3aac7:   while (!driFenceSignaled(esi, 4)) usleep(1);     /* if intel->0x13c58 == 1 */
3aadd:   else if (driFenceFinish(esi, 4, lazy=1)) abort();
3aafe: driFenceUnReference(esi)
3ab06: swap_fences[1] -> [2];  swap_fences[0] -> [1];  swap_fences[0] = NULL
...
3b0e1: assert(intel->swap_fences[0] == NULL)              /* psb_swapbuffers.c:389 */
3b114: intel->swap_fences[0] = <fence from the blit>
```

so before starting swap N the driver blocks until the *raster* of swap N−2 has
completed: **two swaps in flight**, throttled on `RASTER_DONE`. `abort()` on a
failed wait is worth noting — a 3 s or 30 s fence timeout kills the client.

Which blit is used depends on the front buffer's pitch, tested at `0x3af42`:
pitch above 2048 goes to `intelEmitCopyBlit2D` (`0x464e0`, `engine = 0`,
`fence_flags = DRM_FENCE_FLAG_NO_USER`, so **no fence at all**); pitch at or
below 2048 goes to the USSE blit (`0x46924`, `engine = 2`, fenced). Only the
USSE path installs a fence in slot 0, and only for the last cliprect
(`edx = (i == n-1) ? &fence : NULL`, `0x3aff8`). **On a wide screen the swap
throttle therefore degenerates**: every `swap_fences[]` slot stays NULL, the
wait is a no-op, and the only back-pressure left is the 2D engine's own queue.
That is a real behavioural cliff at pitch 2048 and it is worth knowing before
blaming the hardware for tearing or unbounded queueing at large resolutions.

`intelCopyBuffer` takes the DRM lock around the whole blit (`0x51ad0`,
`drmGetLock` at `0x51b65`, released at `0x51a58`) and asserts
`intel_fb->Base.Name == 0` (`0x3ad41`) — i.e. it refuses to swap an FBO.

There is no `glReadPixels` fast path in the backend: readback goes through
`intel_region_map` (`0x4b703`), which is the one place `driBOWaitIdle` is
called, so a read blocks on the *whole* buffer's fence rather than on
`RASTER_DONE` specifically.

One piece of shipped-but-dead code worth not chasing: the command-buffer dumper
at `0x456e0` carries the `"TA cmd buffer is %u offset %u"` /
`"OOM cmd buffer is %u offset %u"` / `"Raster cmd buffer is %u offset %u"`
strings and has **no callers**.


## 10. Draw records accumulate — there is no per-scene draw limit

Confirming a result the vertex-pipeline track reached independently, because it
removes a hard blocker in this project's open code and it deserves to be shown
rather than asserted.

`psb_scene_draw_elements` (`0x27fa0`) has two paths.

**New record** (`0x28163`-`0x281c2`): it calls `psb_ta_index_list` (`0x3b890`)
with `&scene->0x5bc` as the last argument (`0x28166: add $0x5bc,%eax`),
alongside `scene->0x5b0` (primitive), `scene->0x5c0` (first index),
`scene->0x3f4` (the VS-PDS) and `scene+0x598`. `psb_ta_index_list` emits a fresh
seven-dword draw record into the TA stream and stores **the address of that
record's count dword** back into `scene->0x5bc`.

**Continuation** (`0x281c6`-`0x2825f`): no new record at all.

```
281c6: mov  0x8(%ebp),%edx
281c9: add  0x5c0(%edx),%eax          ; scene->first_index + index_count
281cf: cmp  -0x10(%ebp),%eax          ; == first_index of this draw?
281d2: je   281fe                     ; else assert psb_scene_draw.c:224
...
28256: call *-0x24(%ebp)              ; append this draw's indices to the same buffer
2825f: add  %edx,0x5b4(%eax)          ; scene->index_count += count
```

and then `psb_scene_flush_prim` (`0x27f03`) **back-patches the saved dword**:

```
27f22: mov  0x5b4(%edx),%eax          ; index_count
27f28: cmp  0x5b8(%edx),%eax          ; anything new?
27f5e: or   0x5b0(%edx),%eax          ; | primitive
27f64: or   $0x81400000,%eax
27f69: mov  %eax,(%ecx)               ; *scene->0x5bc = the finished draw command
```

So consecutive `glDrawElements` calls whose index ranges are contiguous and
whose state has not changed are merged into **one** draw record whose count is
rewritten in place. Only a state change, or a primitive that cannot be
concatenated, forces a new record — `0x28265` flushes immediately for
`0x0c000000` (strip) and `0x10000000` (fan), which is why
`psb_scene_draw_elements` converts both to triangle lists first (`0x27e37`,
`0x27eb2`, `count = 3*(n-2)`).

The number of draw records a scene can hold is therefore bounded only by the TA
stream, and that grows: `psb_outbuf_increase_allocation` (`0x38762`) carves from
the current buffer while `request <= outbuf->allocation` (`0x3884a`), and
otherwise allocates another pool buffer, asserting only that one request fits in
one pool buffer (`outbuf->pool_bufsize >= minsize`, `psb_outbuf.c:151`,
`0x38884`). The outbuf is a chain, and each chunk carries its own BO reference
(`psb_outbuf_dump` asserts `outbuf->driBO == bufaddr->driBO`), so relocations
name whichever buffer their chunk landed in.

**This contradicts `tools/xpsb-open/xpsb_frame.c`'s three-draw ceiling directly,
and the ceiling is an artefact of our captured constants, not of the hardware.**

### Two vertex paths, and they do change buffer sizing

The coordinator asked whether sizing is conditioned on which vertex path is
active. It is — for the *userspace* buffers, and not at all for GPU parameter
memory. There are two distinct flags and it is easy to conflate them:

| flag | where | set by | what it sizes |
| --- | --- | --- | --- |
| `0x2bb280`, direct at `%ebx+0x28c` | `.data`, initial 1 | `getenv("INTEL_NO_HWTNL")` at `0x485b8`, once | the seven context pools (§2), fixed at context creation |
| the int behind GOT slot `%ebx-0x2c4` (`0x2bad30`) | indirect | rewritten **per draw** at `0x52dd2` (←1), `0x52e1e` (←0), `0x52ebf` (←0) | the relocation buffer and the five per-scene buffers |

> **Correction (hardware-TCL track).** The two rows above are **one variable**,
> reached two ways. `0x2bad30` is a GOT slot holding an `R_386_RELATIVE`
> relocation whose stored addend is `0x2bb280` — verified in the relocation
> table and by reading the dword at that address. So `getenv("INTEL_NO_HWTNL")`
> sets it once at context creation and stage 0 rewrites the *same* int per draw;
> it sizes both the context pools and the per-scene buffers. The genuinely
> per-draw driver-private flags are `psb+0x14104/8/c`. See
> [`hw-tcl-selection.md`](hw-tcl-selection.md).

The second is the vertex-path selector, and the 4999 threshold is visible in it:

```
52dbd: mov  0x13a78(%ecx),%edi        ; the TNL context
52e0c: cmpl $0x1387,0x444(%edi)       ; 4999
52e16: ja   52e49                     ; more than 4999 -> the other path
52e18: mov  -0x2c4(%ebx),%eax
52e1e: movl $0x0,(%eax)               ; <= 4999 -> flag = 0
52e2e: orl  $0x1000000,0x13aec(%ecx)  ; and two dirty-state bits
52e38: orl  $0x2,0x13af0(%ecx)
```

`psbResetBuffer` reads it at `0x37550` (`relocBO` size `0xe8000` when 1,
`0x40000` when 0) and `psb_scene_bufs_create` at `0x27a75` (five per-scene
buffers; flag 1 gives command 0x20000 / vertex-index 0x40000 / USSE 0x2000 /
geom 0x1000 / TA stream 0x45800, flag 0 gives 0x40000 / 0x20000 / 0x1000 /
0x1000 / 0x40000).

So the ≤4999-vertex path — the one every capture in this tree was taken on —
runs with a **smaller relocation buffer and a smaller TA stream** and a larger
vertex/index buffer than the >4999 path. Since the TA stream grows on demand
anyway, the practical difference is the relocation buffer: `0x40000 / 40 = 6710`
relocations against `0xe8000 / 40 = 23756` (`psbResetBuffer` computes exactly
that at `0x37600`).

None of this touches GPU parameter memory. The parameter heap is the kernel's
`ta_mem_size` (§2) and the scene buffer is `SCENE_INFO`'s answer from `w` and
`h` (§1); neither is reachable from userspace and neither varies with the vertex
path. **The sizing policy is not conditioned on the TNL path in any way that
affects OOM behaviour** — which is the reassuring answer, because it means the
unreversed hardware-TCL path at `0x4626c` cannot have a different scene or
parameter-memory story hiding in it. It can only push more geometry through the
same heap, and therefore OOM sooner.


## 11. The background object, coverage versus correctness

Reversed and measured on hardware, August 2026, while making X render.

**The object paints the complement of its own geometry.** The captured
triangle covers 56.2% of the surface and leaves the far side of the diagonal
holding whatever was in memory. Collapsing the three vertices onto one point
paints 99.9%.

**That collapse is not usable for a load-back.** A zero-area triangle has no
interpolation, so every covered pixel takes the same clamped corner texel and
the whole surface comes back one flat colour. It read as working for a long
time because the colour under test happened to be that texel's colour in
every probe we had - `loadprobe` preserves the clear colour, and under X the
preserved colour was the root fill.

Measured with `/root/tmp/gen5`, which paints four distinct quadrants and then
checks all four are still in place:

| background geometry | coverage | gen3 result |
| --- | --- | --- |
| captured triangle | 56.2% | not measured |
| all three vertices on one point | 99.9% | `ffff00:65280` - top-right texel, flat |
| captured triangle translated by (w,h) | 99.9% | `ff0000:65280` - bottom-left texel, flat |

The sampled texel moves when the geometry moves, and it is still one texel.
So non-degenerate geometry is necessary and not sufficient: the source
coordinates are not being derived from the vertices at all. Records 1 and 2
carry two extra `1.0f` words at `+5` and `+8` that record 0 does not, written
as `b[0x019]`/`b[0x01c]` and `b[0x405]`/`b[0x408]` in
`xpsb_gen_rastgeom_from()`; those are the next thing to decode.

**The record holds exactly three vertices, and its header's bits 25-27 are
not counts.** Two experiments, both built and both measured on hardware, both
negative:

* Grown to a four-vertex quad - coordinate block six dwords to eight,
  positions to `+13`, record 1 moved to `0x018` for the sixteen-byte
  alignment, the two header relocations, the load-back `pre_add` and the
  out-of-memory record address all following - the load-back stops
  interpolating and ordinary drawing breaks with it: a red half of 32768
  pixels comes back as 58139 with every corner red. `paramblock.md` derives
  the positions' offset as `3 + 3*ntex*2 + 2 = 11` and asserts it of all three
  records, but record 0 has **zero** textures (`h1` low field 0) and still has
  `vtx - at == 11`. So `+11` is fixed, not computed, the six dwords at
  `+3..+8` are a fixed three-vertex slot, and a fourth `(u,v)` pair has
  nowhere to go.
* `emit-layer.md` gives the header as `(vert_count-1) << 25 |
  (tri_count-1) << 27`, and `0x0c000000` decodes exactly to three vertices and
  two triangles - which would explain the complement as a second triangle
  built from a vertex nobody supplied. Declaring four vertices
  (`0x0e000000`) changes nothing; declaring one triangle (`0x04000000`)
  changes nothing either, on the default three-vertex record. Both were
  applied in the generator **and** in the three relocations that rewrite the
  same word, which is what actually reaches the hardware. So that field
  mapping does not describe this record.

What remains is whether raster register `0x4c4` points at this inline record
form at all, or at the uploaded four-vertex-plus-index structure in
`work/vertex-pds/README.md:149`.

**What is settled.** It is not a cache: the vendor's render kick pulses no BIF
flush at all, `BIF_TA_FLUSH` is already pulsed on every TA kick as the vendor
does, and forcing extra target rebinds changes nothing. It is not the clear
program running by mistake - a `gen4` that changes `glClearColor` without
clearing still returns the old colour, so `bg_load` and its relocation work.
It is not `h[0x04b]` carrying width rather than stride, which is a real defect
but never reached here, because the X screen is the only render target and
1280 needs no padding.


## Corrections to `tools/xpsb-open`

1. **`xpsb_hw.c:554` misattributes the OOM branch.** The comment on
   `xpsb_oom_partial` says it is "the recovery the kernel calls *the extensive
   closed source OOM handler*". The kernel's comment (`psb_xhw.c:341-346`) is
   attached to `psb_xhw_ta_oom`, i.e. to `PSB_XHW_OOM` /
   `Xpsb_oom_abort` — a different handler. `xpsb_oom_partial` is reached from
   `Xpsb_scene_switch_fire`'s TA branch and, per §4 phase 5, is the **tiler
   resume after a partial render**, not the abort. The code is right; the
   comment sends the next reader to the wrong place.

2. **`xpsb_ta_mem_info` documents the wrong contract.** The comment at
   `xpsb_hw.c:292` says "the parameter heap is a fixed 6.125 MB". It is not:
   `0x620000` is only a *suggested minimum* that the kernel discards on success
   (`psb_scene.c:462`). The actual heap is `pages * PAGE_SIZE`, 32 MB by
   default, and the cookie fields the function fills in are computed from
   `pages`, not from `0x620000`. A reader who believes the comment will size the
   DPM free lists wrongly.

3. **`XPSB_RAS_OOM_SIZE = 0` is fine but for a non-obvious reason.** The raster
   pass in `xpsb_frame_submit` (`xpsb_frame.c:1774`) submits on
   `PSB_ENGINE_RASTERIZER`, and `psb_cmdbuf_raster` (`psb_schedule.c:1330`)
   passes `NULL` for the OOM buffer and no scene at all — the field is simply
   never read. Worth a one-line comment so nobody "fixes" it by filling it in.

4. **The OOM chunk is conditional in the GL driver and unconditional in ours.**
   `xpsb_gen_oom_stream` always emits three pairs. `psb_dri.so` emits them only
   when the scene starts with a colour clear (§4), because otherwise the
   ordinary background object already loads the target back. Ours is not wrong —
   the capture it was taken from does clear — but as soon as
   `xpsb_frame`/`xpsb_3d` renders onto an existing surface without clearing (the
   EXA composite case, which is most of them), the OOM chunk must either point
   at the same background object as the main chunk or be omitted, otherwise a
   partial render will switch the ISP to an object that is not the one the
   render is using. Today `xpsb_gen_oom_stream` hardcodes `pre_add 0x50`,
   record 1, the load-back object, unconditionally — which is right for a
   clearing frame and wrong for a non-clearing one.

5. **The three chunks must be allowed to share one buffer object.**
   `xpsb_frame_submit` already sets `ta_handle == cmdbuf_handle == oom_handle`
   from `XPSB_BUF_CMD`, which matches the GL driver and is the case
   `psb_sgx.c:1322`/`:1339` special-cases. Worth keeping and documenting; an
   "obvious" refactor into three buffers would take a different, less-tested
   kernel path.

6. **The TA and raster register streams must be replay-safe, and nothing says
   so.** `psb_schedule_ta` (`psb_schedule.c:314`) and `psb_schedule_raster`
   (`psb_schedule.c:386`) call `psb_reg_submit` on *every* fire of the same
   task. In the OOM sequence that is three raster replays and two TA replays of
   the same six/twenty-six register pairs. Anything in those streams that is a
   one-shot — a counter, a "kick", an address that the previous pass advanced —
   is a hazard. `test/`'s streams happen to be pure state, but
   `xpsb_gen_ta_stream` / `xpsb_gen_ta_raster_stream` should carry an explicit
   invariant to that effect.

7. **`f->scene` is reused across resizes, and the reason it works is not the
   reason the code thinks.** `xpsb_frame_set_geometry` and
   `xpsb_frame_set_dest` change `f->scene.w/h` while `handle_valid` stays set,
   and `psb_validate_scene_pool` then destroys and rebuilds the current scene
   (`psb_scene.c:187-199`) — unless it is `PSB_SCENE_FLAG_DIRTY`, in which case
   it returns `-EINVAL` with "Trying to resize a dirty scene.". Reusing the
   handle is right and is what the vendor driver does too (§9). What makes it
   safe there is `ta_flags = LASTPASS` on every submit plus a flush before any
   geometry change; here it is `ta_flags = 3` (same thing) plus the
   unconditional fence wait. So the current code is correct — but the comment
   should say *why*, because the fence wait looks like the load-bearing part and
   is not: dropping it would still be safe, dropping `LASTPASS` would not.
   The one genuine gap is that a change of `f->scene.w/h` between
   `xpsb_frame_set_geometry` and the next submit is not forced to flush anything
   in between, because there is no open-scene concept in `xpsb_frame` at all.

8. **Nothing releases the scene pool.** `xpsb_frame` never issues
   `DRM_PSB_SCENE_UNREF` (`psb_drm.h:341`). The pool is a
   `drm_user_object` and is reclaimed when the file descriptor closes, so this
   leaks nothing across a process lifetime, but a long-lived X server that
   resizes repeatedly accumulates up to `num_buffers` scene buffers per size
   until the last one is evicted by TTM pressure. Explicitly unref-ing on
   resize is cheaper than relying on eviction.

9. **The three-draw ceiling in `xpsb_frame.c` is not a hardware limit and
   should go.** §10 shows the GL driver merging contiguous draws into a single
   back-patched record and growing the TA stream a pool buffer at a time. Our
   limit exists because `xpsb_draw_descs[4]` and the per-block heap state at
   heap+0x0300/0x44e0/0x4560 are captured constants, not because more than three
   blocks cannot be expressed. Generating draw records — header, sequence byte,
   `0x81400000 | prim | index_count`, index address, primitive descriptor,
   kind — and letting `psb_outbuf`-style growth supply the space removes the
   ceiling entirely. It also removes a second, subtler limit: today every draw
   needs its own record, where the hardware is happy with one record covering an
   arbitrary run of contiguous indices.

10. **`xpsb_frame` has no lockup story.** If the kernel's watchdog fires, every
   in-flight fence completes with `DRM_CMD_HANG` and
   `drm_fence_object_wait` returns success with `fence->error` set. The current
   code only checks `fa.handle` (`xpsb_frame.c:1761`) and cannot distinguish a
   completed frame from a reset one, so it will happily submit the next frame
   into a device that has just been reset and whose DPM binding may still be
   being reloaded (up to ten 100 ms attempts, `psb_reset.c`). It should read
   back the fence error and, on `DRM_CMD_HANG`, re-establish the scene pool.


## What an open implementation would have to write

Ordered by what will actually hang hardware if it is missing.

1. **Build two background objects per scene, and send the OOM chunk whenever
   the scene clears.** One `ps_clear` object for the first pass and one
   `ps_texreplace` object that samples the colour buffer back. Six dwords —
   `0x4c4` = the texreplace object's address `>> 4` with `0x02000000` in the
   high bits, `0x4bc` = stencil clear `| 0x200`, `0x4b8` = depth clear as a
   float. `PSB_MAX_OOM_CMDS` is 6, so there is no room for anything else. When
   the scene does not clear, the main object is already the texreplace one and
   the chunk must be omitted (`oom_size = 0`), which the responder handles.

2. **Never assume a submission is one round trip.** Once
   `PSB_FIRE_FLAG_XHW_OOM` is set, one `psb_cmdbuf_ta` produces up to three
   raster fires and two TA fires, each with a responder round trip, and the
   completion actions are chosen by the responder's `sb.rca` on the fly. A
   responder that returns a constant `rca` will either livelock or drop
   geometry.

3. **Always set `PSB_TA_FLAG_LASTPASS`.** The GL driver hard-codes
   `ta_flags = 3` and it is not laziness: `final_pass` is what makes the
   scheduler reach `PSB_RETURN` and clear `PSB_SCENE_FLAG_DIRTY`
   (`psb_schedule.c:504`), which is in turn what makes a later resize legal.
   Submitting without it leaves the scene permanently dirty and every
   subsequent resize returns `-EINVAL`. Multi-pass scenes are not implemented
   in this kernel anyway.

4. **Size `ta_mem_size` deliberately and early.** It is latched on the first
   3D submission and costs twice its nominal size in system pages. 32 MB
   default → 64 MB resident. For a fixed-function workload 8-12 MB is likely
   ample; for arbitrary GL it should be as large as the machine tolerates,
   because the alternative is exercising the partial-render path on every
   frame.

5. **Get the memory class right per allocation, and get `PSB_BO_FLAG_TA`
   right.** Vertex and index data in RASTGEOM, PDS descriptors in PDS, shaders
   in PDS with `PSB_BO_FLAG_USSE` and reached through a `CR_USE_CODE_BASE`
   window, the scene buffer in MMU with `PSB_BO_FLAG_SCENE`. `PSB_BO_FLAG_TA`
   only on buffers the rasteriser genuinely never reads.

6. **Wait on the right fence bit, which is `RASTER_DONE`.** `EXE` is signalled
   by the submitting ioctl and means nothing. The vendor driver waits on
   `RASTER_DONE` for `glFinish` and for the swap throttle, polls `FEEDBACK` for
   occlusion queries, and never names `TA_DONE` or `SCENE_DONE` at all —
   `TA_DONE` reaches it only through the per-BO mask the kernel derives from
   `PSB_BO_FLAG_TA`, which is what lets vertex and TA-stream buffers recycle
   before the render finishes. `glFlush` submits and does not wait.

7. **Flush the open scene before any render-target or geometry change.** One
   scene is open at a time; changing the target, the viewport or the FBO must
   terminate and submit it first. That, plus `LASTPASS`, is the whole of what
   keeps a later resize legal — no explicit drain is needed and the vendor
   driver does not do one. It also never resets `handle_valid`: it hands the
   kernel a live pool with new `w`/`h` and lets `psb_validate_scene_pool`
   rebuild each of the `num_buffers` scenes as it comes round.

8. **Check `fence->error`.** A hardware reset completes every outstanding
   fence with `DRM_CMD_HANG` rather than failing the wait. Treat that as "the
   scene pool, the hardware contexts and the DPM binding have all been torn
   down and rebuilt" and start the next frame from a clean state. Do not do
   what `intelCopyBuffer` does at `0x3aadd` and call `abort()`.

9. **Retry the submit ioctl on `-EAGAIN`.** `psb_cmdbuf_ioctl` returns it from
   four places, and the vendor driver re-issues the identical argument struct
   in a loop (`0x37fbb`). A driver that treats it as an error loses frames
   under contention.

10. **Keep the TA and raster register streams idempotent.** They are replayed
    verbatim on every fire of the same task.

11. **Generate draw records rather than carrying captured blocks**, so that
    contiguous draws merge into one back-patched record and the count is
    bounded by the TA stream rather than by a table (§10).

12. **Implement the reset sequence for bare metal.**
    `PSB_CR_SOFT_RESET` = `BIF|DPM|TA|USE|ISP|TSP`, 1 ms, release, then
    `BIF_CTRL` clear-fault set/clear with a 1 ms gap; then re-write
    `CR_BIF_DIR_LIST_BASE0`, `CLEAR_FAULT|INVALDC`, and re-run the SGX and DPM
    init; then reload the DPM binding with `TA|RASTER|HOSTA|HOSTD|INIT`,
    retrying up to ten times with 100 ms between attempts. Decode
    `CR_BIF_INT_STAT` / `CR_BIF_FAULT` first — it names the faulting requestor
    and the address, and turns a hang into a diagnosis. No power cycle is
    required.

## What a render stall with no fault means (reverse engineered, 2026-08)

`EVENT_STATUS == 0` at the render timeout is stronger than "the render did not
end". The wait polls only `PIXELBE_END_RENDER` (bit 18) and `sgx_wait_event()`
acknowledges only that plus the OOM bits, so the other status bits are never
cleared. A genuine zero therefore also means no `ISP_END_TILE` (0x00800000),
no `ISP_HALT`, no `ISP_VISIBILITY_FAIL`, no `TA_DPM_FAULT`, no
`DPM_3D_MEM_FREE`: **the 3D pass has not retired a single tile.** The stall is
at or before the first tile — the ISP fetching the object list, or the fragment
task for the first object never completing.

One caveat, and it is a real defect independent of any stall:
`gma_sgx_interrupt()` writes back *every* bit it read
(`psb_irq.c:192-195`, raw `stat_1` from `:227`), so any concurrent 2D blit can
clear `PIXELBE_END_RENDER` out from under the polling render wait. It should
mask the clear with `EVENT_HOST_ENABLE`.

`sgx_progress_sig()` is not one register: it is an XOR of eleven
(`psb_sgx_render.c:700-721`), from `Xpsb_sgx_check_lockup` at binary offset
`0x38f0`. None of `0x0308`, `0x04cc`, `0x0b08` is named in any vendor header —
they fall in unmapped gaps — so the value means only "moved / did not move".
It also cannot tell a core that finished and went idle from a stuck one; the
vendor only consults it with a task known to be current.

**The vendor's own dump** (`SGXDumpDebugInfo()`, 1.5 `sgxinit.c:973-1097`)
reads, in order: `EVENT_STATUS`, `EVENT_STATUS2`, `BIF_CTRL`, `BIF_BANK0`,
`BIF_INT_STAT`, `BIF_FAULT`, `BIF_MEM_REQ_STAT`, `CLKGATECTL`, `PDS_PC_BASE`.
The larger set (DPM free-list status, `VDM_TASK_KICK_STATUS`, `MTE_CTRL`, …)
is `RESTRICTED_REGISTERS` only and none of it is defined for SGX535. The
vendor kernel's lockup detector does not use signature registers at all: it
reads one or two registers whose offsets closed user-mode supplies
(`ui32EDMTaskReg0/1`), not present in open source.

The only documented hang-without-fault condition is a **BIF hang**
(`sgxinit.c:1744`, "It could be a BIF hang so do a INVAL_PTE"), and it does not
apply here: `sgxerrata.h` gives SGX535 rev 121 exactly BRN 22934, 23944 and
23410, and `EUR_CR_BIF_CTRL` on 535 has no `INVAL_PTE` bit. Degenerate and
zero-area primitives are explicitly *not* a hang: the expanders do no filtering
(`vertex-pipeline.md:468-476`), a fully coincident triangle bins and covers the
frame (`:1200-1215`). Dropping a record, rather than collapsing it, is what
leaves the tiler unfinished (`xpsb_frame.h:488-493`). Nothing anywhere in this
tree documents a minimum primitive size, sub-pixel rule or guardband.

Acting on this, the render timeout now also reports `CLKGATESTATUS` (0x0004,
which names the block still clocked), `BIF_MEM_REQ_STAT` (0x0CA8),
`BIF_BANK_STATUS` (0x0CB4), `PDS_PC_BASE` (0x0B2C), `3D_STATUS` (0x0404) and
`2D_BLIT_STATUS` (0x0E04) — all offsets taken from `sgx535defs.h`. On the
`tinytri` stall these read `clkgate 0x00111111`, `bif req 0`, `pds pc
0x0800406c`, `3d 0`, `2d 0`: nothing parked on an outstanding memory read.

Note also that recovery is broken independently of any first stall:
`sgx_stall_recover()` clears `dpm_loaded`, asking for a fresh
`sgx_ta_mem_load()` with `SGX_H_MEM_FLAG_INIT`, and the hardware accepts that
handshake **once per power-on**. The second is refused and every frame after it
renders nothing, uncleared by module reload or a D3hot cycle. See
[[dpm-heap-load-is-once-per-boot]] in the driver notes.
