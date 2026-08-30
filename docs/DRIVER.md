# The driver side

Copyright (C) 2026 René Rebe <rene@exactco.de>

`MESA-DRI-GAPS.md` splits what is left into reverse engineering, which is nearly
finished, and driver code, which is not started. This directory is where the
second half starts.

Nothing here is a working driver. What it is: the interface both halves have to
agree on before either can be written, put in a form that can be argued with.

## `uapi/sgx_drm.h`

A proposed render-node UAPI for SGX535 on Poulsbo, as the render side of the
existing `gma500` display driver. `make check` verifies the structures are the
same size on 32- and 64-bit, which is not cosmetic: Poulsbo userspace is 32-bit,
and a mismatch means every ioctl needs a compat handler.

```
$ make check
64-bit:
  drm_sgx_gem_new          16 bytes
  ...
ok: layout is stable
32-bit:
  ...
ok: layout is stable
```

It is written deliberately against what the 2008 `psb` driver did, in three
places, each for a reason this project measured rather than assumed:

**No `xhw` round trip.** `psb` pushed scene management into userspace and had
the kernel ask it questions over a mailbox. That is unupstreamable, and it is
also unnecessary now: the responder is open C, about 900 lines in
`tools/xpsb-open/xpsb_hw.c`, so it belongs in the kernel. Userspace never sees a
scene cookie.

**No relocations.** A frame currently applies 77 TA and 16 raster relocations.
Userspace assigns GPU addresses itself here, through `VM_BIND`, and the kernel
validates rather than patches. Relocation-based submit is an argument upstream
would lose.

**The kernel owns the out-of-memory path.** There is no `oom_cmds` member in the
submit structure. The recovery is subtle - it took the `0x4bc` bit-8 fix to stop
it silently dropping geometry - and its failure mode is a slightly wrong frame
rather than an error. That is not something to hand to userspace.

The register streams stay, because they are what the hardware consumes, but the
kernel validates every offset against a whitelist. That check does not exist in
the old driver and is one of the reasons its submit path could not be
upstreamed.

## `kernel/sgx_drv.c`

The kernel half, and it builds:

```
$ make -C ../linux-7.1 M=$PWD/kernel KBUILD_MODPOST_WARN=1 modules
$ ls kernel/sgx_drv.ko
kernel/sgx_drv.ko
```

Zero compiler diagnostics under the kernel's own `-Werror`. `KBUILD_MODPOST_WARN=1`
is needed only because a `defconfig` kernel has DRM disabled, so the DRM symbols
are unresolved at modpost time; against a config with `CONFIG_DRM` it links
normally.

**It is not a working driver and does not pretend to be.** `SUBMIT` validates
everything it can and then returns `-ENODEV`. The whole hardware sequence -
scene binding, the DPM phases, both kicks - is in the module and tested against
the bare-metal original, and the scene cookie is built and checked against the
bound parameter heap. What is missing is device plumbing: no MMIO is bound and
there is no fence. What is implemented is the part that has to be right whatever the
hardware logic looks like:

- **GEM objects** on the shmem helpers, with write-combining by default. A
  cached mapping of the parameter heap is a correctness bug rather than a
  performance choice - the DPM reads it without snooping - so `SGX_BO_CPU_CACHED`
  has to be asked for.
- **The address space**, per *file* and as four separate windows in red-black
  trees, because
  the SGX reaches them through different requestors with different base
  registers and they are not one flat space. Binds are range-checked against
  their window and refused if they overlap. Per file matters: a render node is
  opened by several unprivileged clients at once, and one shared address space
  means one client can collide with another's bindings or name an address
  another client bound. It was device-wide until an audit caught it, and no
  host test could have - they open one file. A `postclose` handler drops
  whatever a client left bound, which otherwise lives until the module unloads
  and keeps its addresses occupied.
- **The register whitelist.** A submitted stream is `{offset, value}` pairs,
  which is what the hardware consumes, but an unchecked one lets userspace write
  the MMU base or the reset. Three ranges are allowed - TA, ISP/3D, DPM - taken
  from what `tools/xpsb-open` actually programs. `psb` had no such check, and
  that alone would have kept its submit path out of tree.
- **`GET_PARAM`** returns the core ID and the 200 MHz clock this project
  measured off the message bus, so a userspace driver has something to key on.

### The validation is tested now, not later

`kernel/sgx_check.h` holds the two pieces that are pure logic - the register
whitelist and the address-window arithmetic - so the module and a host test
share them verbatim. `make test` runs them with no kernel involved:

```
$ make test
ok: 39 checks, 0 failures
```

That matters for the whitelist in particular. It is a security boundary: if it
is wrong, a submitted stream can write the MMU directory base or the soft reset.
Leaving it untested until the hardware path exists would leave it untested for
as long as that takes. The tests assert both directions - that the TA, ISP and
DPM ranges a real frame needs are allowed, and that the BIF, the MMU base, the
soft reset, the clock gate and the 2D slave port are refused, along with
unaligned offsets, odd dword counts, zero-length binds, wrapping binds and
overlapping ones.

### The kick sequences are ported, and the port is held to the original

One piece of the hardware logic is here now: `kernel/sgx_kick.h` has the
register order that starts the tiler and the renderer. It is kernel-safe -
register access and the clock are injected rather than a volatile deref and
`gettimeofday()` - and that rewrite is exactly where a transcription quietly
goes wrong.

So it is not trusted on inspection. `make kick-test` extracts the four kick
functions *from `xpsb_hw.c` itself* at build time, rewrites only their register
accessors to record instead of touching MMIO, and compares the two traces
operation for operation:

```
$ make kick-test
  kick_ta: 22 register ops identical
  kick_render: 22 register ops identical
  kick_ta, other use_ctrl: 22 register ops identical
ok: 4 checks, 0 failures - the kernel kick matches bare metal
```

The reference side is the real file, not a copy of it, so a change to the
bare-metal sequence is compiled into the comparison rather than drifting away
from it unnoticed. Order is compared as strictly as content: dropping the
read-back after `TA_KICK` fails the test, and so does swapping `3D_CTRL` with
`PDS_CTRL`. Both were tried, and both fail as they should - on hardware the
first is a posted write overtaken by its own kick, and neither would be visible
as anything but an intermittently wrong frame.

What is still missing from `SUBMIT` is the scene setup those kicks come after:
bind the objects, size the scene, program the DPM, hand back a `dma_fence`. That
is `xpsb_scene_switch_fire()` in `tools/xpsb-open/xpsb_hw.c`, driving real
hardware from userspace today. Kicking without it would fault the GPU rather
than render anything, which is why `SUBMIT` still returns `-ENODEV` even though
half the sequence now exists in the module - and why no device with MMIO is
bound yet.

## `gallium/sgx_context.c` — the layer that makes the rest compose

`sgx_state.c` translates one piece of state at a time. What was missing was the
thing that decides what a draw and a flush actually *do* with the results:
which objects a frame needs, in which address window, and what reaches the
kernel. That is `sgx_context.c`, shaped like a `pipe_context` without being one.

```
$ make context-test
ok: 73 checks, 0 failures - state, cookie and winsys compose
```

It is driven the way Gallium drives a driver - `bind_depth_stencil_alpha_state`,
`set_framebuffer_state`, `draw_vbo`, `flush` - and it is the first test here
that fails if the layers disagree with *each other* rather than each with its
own specification. Setting a framebuffer sizes the scene from the cookie and
allocates the parameter heap to fit it, so the `-ENOSPC` path in `SUBMIT` is
one a correct driver never reaches. Two draws and one flush produce one submit.

Four mutations were tried against it and one initially slipped through: putting
the render target in the PDS window instead of the surface window. The windows
are not interchangeable - the SGX reaches them through different requestors
with different base registers - so that is a fault on real hardware, and the
test said nothing because it never checked *which* window each object landed
in. It does now, and the mutation fails.

Still no Mesa tree in the loop, deliberately. The structs mirror Gallium's
field names, so attaching a real `pipe_context` is assignment rather than
translation, and everything here is testable on the host today, which a real
`pipe_context` would not be.

## `gallium/sgx_screen.c` — the limits, and where each came from

A `pipe_screen` answers two things: what are the limits, and is this format
supported. Both are answers this project *measured*, which is what makes the
file worth writing before any Mesa glue exists - the numbers are the reverse
engineering, and a wrong one is a driver advertising a capability it does not
have.

```
$ make screen-test
ok: 24 checks, 0 failures - the screen agrees with the hardware
```

The test checks the answers against their sources rather than against
themselves. The format enum is checked against `xpsb_frame.h`'s own numbering,
because a private copy that drifted would build descriptors the ISP does not
decode. The surface word is checked against the generator's macro. The render
extent is checked against the cookie the hardware actually consumes: at 4096 the
12-bit field still holds the size, and at 4097 it wraps to zero rather than
clamping, which is *why* the cap sits there rather than wherever the silicon
would stop.

Two limits are less obvious than they look:

- **YUY2 and UYVY are sampler-only.** The render target's pixel-format field has
  no encoding for a subsampled format, so offering them as render targets offers
  something the descriptor cannot express. `sgx_surface_format_word()` returns
  zero for them rather than a valid-looking word.
- **Vertex attributes and uniforms share one 32-dword bank**, measured by
  walking a `DOUTD` past its end until the frame changed. Reporting them as
  independent limits would let a shader ask for both and get neither; the test
  asserts they still fit together.

## `gallium/sgx_shader.c` — TGSI in, something a context can bind out

A shader object is the code *and* the upload the driver owes it. A compiled
USSE program does not carry its constants inline; it reads them from the
secondary attribute bank, and the driver has to have put them there first.

```
$ make shader-test
ok: 16 checks, 0 failures - a TGSI shader becomes something a driver can bind
```

It refuses a program whose last instruction lacks `.end` - such a program runs
on into whatever follows it in memory, and that has cost this project a
machine. The check disassembles the last word rather than trusting the
compiler, so it is independent of what it is checking.

`sgx_context` binds these. A draw with only one program bound is refused: this
hardware has no fixed-function path, so there is nothing for it to run. The
stages are not interchangeable and binding one as the other is refused, as is
binding a shader that did not compile - at bind, where the caller still knows
which shader it was, rather than at draw.

The flush uploads each bound program's literal pool into the heap object at the
offset `pool_base` names, which is where the secondary PDS program DMAs it from.
Two draws with the same shaders cost one upload. A pool that would land past the
end of the heap object is refused rather than written; without that guard the
test does not fail, it faults, which is the correct outcome for a memcpy past
the end of a mapping and is how it was found.

## `gallium/sgx_pipe.c` — the Gallium entry points

This is the **only** file in the driver that includes a Mesa header, and that
is the point. Everything it calls - state translation, the screen's limits,
shader compilation, sampler views, resources, the context - was written and
tested with no Mesa tree in the loop. This file fills in `pipe_screen` and
converts between Mesa's enumerations and the hardware's.

```
$ make pipe-test MESA=/path/to/mesa
ok: 92 checks, 0 failures - the Gallium adapter agrees with the layer below it
```

Keeping it thin is deliberate: a bug here is a wrong assignment, a bug below is
a wrong frame.

The conversions are still where it can be wrong invisibly, so each is asserted
one at a time rather than assumed. Gallium's comparison functions and the
hardware's happen to agree today; two enumerations that agree by coincidence
are two that can stop agreeing. Six mutations were tried - swapping BGRA and
RGBA, letting unknown formats fall through to 8888, accepting multisample,
accepting cube and 3D targets, swapping two stencil ops, and dropping scanout
from the render-target bindings - and all six fail.

`is_format_supported` carries the same asymmetry the screen reports: YUYV is
samplable and is not a render target. Multisample, cube and 3D targets are
refused because there is no descriptor for them, not because they are
unimplemented.

### Building it

`p_screen.h` needs `util/format/u_format_gen.h`, which Mesa generates rather
than ships:

```sh
cd <mesa>/src/util/format
python3 u_format_table.py u_format.yaml --enums > u_format_gen.h
make -C driver pipe-test MESA=<mesa>
```

Without `MESA` set the suite **skips and says so in four lines**. A test that
quietly does not run reads as one that passed, and that has already cost time
here.

## `winsys/` — the userspace side

A Gallium driver does not talk to ioctls directly; it sits on a winsys. That
layer exists now, and it is the reason the UAPI above is worth more than a
sketch: something real exercises it.

```
$ make winsys-test
ok: 19 checks, 0 failures
```

`sgx_winsys.c` owns buffer objects, **address assignment** and submission. The
addresses are its job rather than the kernel's - that is what makes the submit
path relocation free - so each window is an allocator and `sgx_bo_bind()` hands
back the GPU address the frame builder then writes into its streams.

Two things it checks that the kernel cannot:

- **Every object a frame names must be bound before submission.** With no
  relocations, an address in a stream that nothing backs is a fault rather than
  something the kernel patches up. The winsys catches it and can say which
  object; the kernel could only say the frame faulted.
- **The kernel's address map must match the one compiled in.** `sgx_winsys_create()`
  asks `GET_PARAM` for every window and refuses to open if a single bound
  differs. A userspace driver that assumed instead would drift silently.

The test runs against a **mock kernel that shares `kernel/sgx_check.h` with the
module** rather than reimplementing its rules. A call sequence that passes the
test is one the real kernel would accept, and the two cannot drift apart
without a test noticing - which is the only way to get value out of a mock.

## The whitelist was wrong, and a test caught it

`make realframe-test` builds a frame with the **actual generators from
`tools/xpsb-open`** - the code driving the hardware today - and pushes it
through the winsys to a mock kernel applying the module's own rules. It refused
the frame.

The whitelist had been three round ranges, and it was wrong in both directions:

- **Too narrow.** A real raster stream writes `0x0800`, `0x0a5c-0x0a64` and
  `0x0cb0`, none of which were allowed. A driver built on it would have had
  every frame rejected.
- **Too wide, and this one matters more.** It allowed the whole DPM block
  `0x0600-0x06ff`, which no stream writes at all. `0x062c` is `DPM_PAGE_TABLE` -
  the register whose misprogramming was the out-of-memory fault that took days
  to find. Userspace would have been able to point the DPM's page table
  anywhere.

The list is now enumerated from what the generators emit rather than guessed at,
and the test keeps it honest: if a future frame needs a register the whitelist
does not have, or the generators stop needing one it does, this fails.

That is the argument for writing the userspace side before freezing the
interface, in one example.

## `gallium/` — state translation

The boilerplate of a Gallium driver is boilerplate. The part this project's
reverse engineering actually pays for is turning
`pipe_depth_stencil_alpha_state` and `pipe_rasterizer_state` into the per-draw
ISP words the hardware reads, and that can be written and tested now:

```
$ make state-test
ok: 18 checks, 0 failures
```

It takes plain structs rather than Gallium's, so it needs no Mesa tree, but the
field names match so wiring it up later is assignment rather than translation.
The field layout is `GL-IMPLEMENTATION.md` section 3, verified there by enum
sweeps on hardware.

Three details it exists to get right, all of which fail silently:

- **Depth off is not "no word".** It is compare `ALWAYS` with write-disable set,
  which is exactly the `0x01d00000` the captured frame holds. The test asserts
  that reproduction, so the driver's idea of "no depth test" is the one the
  hardware was measured with.
- **`[20]` is write *disable*.** Gallium's `depth_writemask` is the inverse. An
  inverted boolean here renders almost correctly, which is the worst kind.
- **The stencil ops are not in Gallium's order.** The hardware numbers `INVERT`
  5 where Gallium numbers it 7, and the two wrap ops shift with it. A cast
  instead of a table gives the wrong stencil op with no error anywhere - so it
  is a table, and the three that differ are each asserted.

## What has to come next, in order

1. **The kernel module.** GEM on top of what `gma500` already has, the SGX MMU
   from `mmu.c` behind `VM_BIND`, `drm_sched` and `dma_fence` around the
   submit, and `xpsb_hw.c` moved in as the scene and recovery logic. Out of
   tree first: the UAPI has to be exercised by something real before it is
   frozen.
2. **The Gallium driver.** Mandatory - upstream does not merge a render UAPI
   without an open userspace consumer. The compiler exists
   (`tools/usse-cc`, 38/38 on its corpus) and the frame builder exists
   (`tools/xpsb-open`, heap 87% synthesised); nothing wires them to a
   `pipe_context`.
3. **Then upstream both together**, as a render node inside `gma500`.

Doing 1 before 2 and upstreaming it alone would fail the userspace requirement
and freeze an interface no real workload has touched.

## Out-of-memory recovery: what the kernel still has to do

`tools/baremetal/README.md` §"The out-of-memory path renders the whole scene"
records the sequence as it runs on bare metal. This section records the *delta*
- what `driver/gma500/` is missing against it, established by reading both
sides. The register machinery is already here: `sgx_scene.h:116-263` is a
write-for-write transcription of `scene_fire_common()` and `sgx_scene.h:271-338`
of `xpsb_oom_partial()`. The `oom` command stream is generated
(`gallium/sgx_context.c:1854`), relocated (`:1938-1945`), carried through the
UAPI (`winsys/sgx_winsys.c:389-424`), validated (`psb_sgx_render.c:1119-1130`)
and handed to both fires (`:1341`, `:1404`). **Only the driving of it is
absent**, which is what `sgx_fire.h:13-15` already says.

| missing | where it belongs |
| --- | --- |
| `sgx_oom_abort()` does not exist; `SGX_S_DPM_STATUS` (0x0720) is not defined anywhere in `driver/gma500/` | new inline in `sgx_scene.h` beside `sgx_oom_partial()` at `:271` |
| `sgx_scene_env.oom_page_table` and `.regions` are declared (`sgx_scene.h:85-86`) and **never assigned** | allocate one page in `sgx_scene_ensure()` (`psb_sgx_render.c:759`), assign near `sgx_mmu_arm()` (`:1230`) |
| `sgx_wait_event()` (`sgx_fire.h:114-132`) cannot report "out of memory"; it only times out after `SGX_FIRE_TIMEOUT_US` | a tri-state wait modelled on `sgxtri.c:3846-3938`, plus a bounded no-OOM retry after `sgxtri.c:3946-3960` |
| no recovery loop: the TA wait at `psb_sgx_render.c:1356` fails straight into `sgx_stall_recover()` | the `while (… == WAIT_OOM)` loop of `sgxtri.c:4675-4686` |
| no `frame_oom_cycle()` equivalent - no `TA_TERMINATE` wait, no two-pass raster, no `XHW_OOM` re-fire | new static function around `psb_sgx_render.c:1398` |
| `fire_flags` are hard-coded in `sgx_fire_ta()` (`sgx_fire.h:69`) and `sgx_fire_raster()` (`:101`); `PSB_FIRE_FLAG_XHW_OOM` (`sgx_scene.h:70`) is defined and never used | a parameter on both |
| `SGX_TA_ZLS_BASE` is written only in the clean-bind branch (`sgx_scene.h:138`), which `SETUP_ONLY` skips | first statement of the new cycle, after `sgxtri.c:4538-4540`. Low expected value: `tools/baremetal/README.md:701-707` lists it among the writes *eliminated* on hardware |
| `sgx_dpm_reset()` (`psb_sgx_render.c:1671-1685`) covers the five registers but not `cookie[13]`/`cookie[14]`, which `sgxtri.c:4321-4322` also clears | latent today, a trap once `sgx_oom_abort()` lands: a failed recovery leaves `cookie[14] == 1` and the next frame takes the partial-render branch |
| no heap growth after a recovered frame (`sgxtri.c:4326-4353`, driven from `:5074-5081`); the DPM is loaded once per file (`psb_sgx_render.c:1256`) and the size never revisited | after a recovered frame, before `unlock:`. The heap is already mapped four times over, so the memory is there |

`sgx_stall_recover()` is **not** a substitute: applied to an out-of-memory it
throws away a scene that was recoverable and re-runs the heap load. It should
be gated to waits that failed *without* the OOM bits set.

Note that `_PSB_CE_DPM_OUT_OF_MEMORY_ZLS` is not part of the OOM mask and is
fatal on the bare-metal side too (`sgxtri.c:3885-3892`).

## Why a failing frame took the machine with it

Measured symptom: glxgears under Xorg exhausted parameter memory, and the
target stopped answering ssh and had to be power cycled by hand.

That a *GPU* lockup follows an unrecovered out-of-memory is expected and
documented - `psb_sgx_render.c:1266-1272`, `sgxtri.c:5047-5051`,
`tools/baremetal/README.md:684` and `:686-696` all record it, and the log order
matches: "tiler ran out of parameter memory", then a fault at `0x3ffff000`,
which is DPM page index `0xffff` - the 16-bit index saturated, the tiler walked
off the end of its span.

That the *host* went with it is a separate defect and was not documented
anywhere in this tree. The best-supported cause is `sgx_poll_reg()`
(`sgx_kick.h:65-77`): a busy loop with no `cpu_relax()` and no `cond_resched()`,
entered under the device-wide `fire_lock` (`psb_sgx_render.c:1158`-`:1470`)
with a two-second budget (`:996`). Poulsbo is a single core. Every failing
frame span one core for two seconds inside an ioctl holding the only lock, then
reset the core, and X submitted again immediately. It is preemptible in
principle - the loop is process context - but it presents as an unresponsive
machine and is enough to trip a soft-lockup watchdog. `cpu_relax()` and
`cond_resched()` are now in that loop.

Two other candidates were considered and are *not* established:

* A `DRM_ERROR` flood from hard IRQ context - `psb_irq.c:159-190` emits up to
  eleven lines per interrupt on a BIF fault and never pulses `CLEAR_FAULT`, so
  the fault stays latched. Against it, and now settled by reading the code
  rather than the machine: `sgx_cold_init()` writes zero to both
  `EVENT_HOST_ENABLE` and `EVENT_HOST_ENABLE2`, and it runs from
  `psb_sgx_init()` - which `psb_driver_load()` calls at `psb_drv.c:418`, after
  `gma_irq_install()` at `:390`. The mask `gma_irq_postinstall()` programs is
  therefore overwritten before any frame is submitted, and again after every
  recovery, so the SGX raised no interrupt at all. `sgx_cold_init()` now
  re-arms what the render wait needs; see the next section.
* A stalled BIF blocking the memory arbiter. Physically plausible on a part
  that shares the memory path with the display engine; **no evidence either
  way in this tree**.

## The render wait sleeps on an interrupt

Measured symptom: a perf profile of ioquake3 put **23.9% of all CPU time inside
`gma500_gfx`**, nearly all of it under `sgx_poll_reg()`. A render on this part
takes about 5.4 ms and the wait spun through the whole of it, on the only core
Mesa's software vertex path has.

`EVENT_HOST_ENABLE` (`0x0130`) masks the interrupt *line*, not the status
register, and its bit layout is the same as `EVENT_STATUS`'s:
`EUR_CR_EVENT_HOST_ENABLE_PIXELBE_END_RENDER_MASK` is `0x00040000`
(`upstream/openpvrsgx/.../hwdefs/sgx535defs.h:273-274`), the same bit the render
wait polls for as `SGX_F_EV_END_RENDER` (`sgx_fire.h:53`). So END_RENDER *can*
be delivered as an interrupt on this part; nothing had asked for it.

Enabling it is not free, because the two mechanisms are exclusive per event.
`gma_sgx_interrupt()` acknowledges every bit it is enabled for, and the
acknowledge is exactly what takes the bit out of `EVENT_STATUS` - an event on
the line can no longer be polled for. That is the hazard already recorded in
that function: a 2D-complete interrupt acknowledged `PIXELBE_END_RENDER` out
from under a render wait that was polling for it.

The handler therefore records what it acknowledges before acknowledging it,
into `sgx->event_pending` under `sgx->event_lock`, and wakes `sgx->event_wq`.
It records the whole acknowledged set rather than one chosen event, so the
invariant "nothing the handler clears is lost" holds however the enable mask is
changed, including while it is being changed.

Three races, and what closes each:

* **The event arrives before the sleeper is queued.** `wait_event_timeout()`
  queues the task before evaluating its condition, and the handler stores under
  the lock before it wakes. A record that lands before the queueing is read by
  the condition; one that lands after it delivers a wakeup.
* **A record left over from an earlier frame.** `sgx_event_arm()` drops the bit
  immediately before the fire that will raise it - before, because a render can
  finish inside the fire sequence.
* **No interrupt at all**, whether lost, masked, or because the part turns out
  not to raise the line. Every pass of the wait re-reads `EVENT_STATUS` as
  well, at `sgx_irq_recheck_us` (default 2000, rounded up to a jiffy). The wait
  then degrades to a *sleeping* poll rather than failing, and the counters in
  the `sgx_timing` line say which of the two ended each wait.

What is still polled, and could follow: `TA_FINISHED` (`psb_sgx_render.c:2075`)
is the tiler pass and is the same shape of wait; the `DPM_3D_MEM_FREE` drain
(`:2368`) and `TA_TERMINATE` (`:1605`) are short handshakes where a sleep would
cost more than it saves. The DPM handshakes inside `sgx_scene.h` and the kick
preamble in `sgx_kick.h` answer in microseconds and must stay spinning - an
earlier attempt to reschedule in `sgx_poll_reg()` on every pass made the DPM's
heap load fail outright.

`sgx_irq_wait=0` puts the driver back on the polling path, hardware mask and
all, on the next frame.

## What the draw module hands the vertex backend

Established against Mesa 26.2.1's `src/gallium/auxiliary/draw/`, because
`sgx_vbuf_tris()` had been written as if only triangles could arrive.

`draw_vbuf.h:94-100` says it outright: a backend must handle TRIANGLES, LINES
and POINTS, and *"other prims at the discretion of the driver, for the benefit
of the passthrough path"*.

**QUADS, QUAD_STRIP and POLYGON arrive unreduced** whenever `PT_PIPELINE` is
not set. Nothing on the pt/emit path reduces them: `draw_pt.c:120` passes the
original mode, `draw_pt_vsplit.c:231` forwards it, `draw_pt_fetch_shade_pipeline.c:80`
applies only `u_assembled_prim()` (which strips adjacency and leaves quads
alone), and `draw_pt_emit.c:157`/`:239` call `set_primitive()` with that value.
`draw_prim_assembler.c:274-291` turns a QUAD_STRIP into QUADS, not triangles.

`PT_PIPELINE` is set only by: no render backend at all; `draw_need_pipeline()`
(`draw_pipe_validate.c:49-135`, which tests the *reduced* prim, so there is no
quad-specific rule - poly stipple, non-FILL fill mode, polygon offset,
`light_twoside`, written cull distances); actual clipping
(`draw_pt_fetch_shade_pipeline.c:358-360`); or a GS/TES emitting over 65535
vertices. The pipeline path itself only ever emits points, lines and triangles
(`draw_pipe_vbuf.c:273`, `:285`, `:297` - three constant `set_primitive()`
calls, and `draw_stage` has no quad entry point).

There is a driver override, `vbuf_render::need_pipeline` (`draw_vbuf.h:68-70`,
consulted at `draw_pipe_validate.c:57-60`). No in-tree Mesa driver implements
it and neither do we. `PIPE_CAP_QUADS_FOLLOW_PROVOKING_VERTEX_CONVENTION` is
not a gate - it only picks which corner is last during decomposition.

So a desktop-GL client that draws quads reaches `sgx_vbuf_tris()` with
`MESA_PRIM_QUADS`, and dropping it drew nothing. glxgears is exactly that
client: `/srv/t2/xc/programs/glxgears/glxgears.c:96-221` is six `glBegin`
blocks, **all quads and quad strips, not one triangle** - 1058 vertices, 440
quads, 880 triangles per frame in 18 batches. It also enables `GL_CULL_FACE`
(`:281`, default `GL_BACK`, `glFrontFace` never called), `GL_DEPTH_TEST`
(`:284`, default `GL_LESS`), and toggles `glShadeModel` between `GL_FLAT`
(`:111`) and `GL_SMOOTH` (`:210`) *inside* the display list. Colour comes from
`glMaterialfv` only - there is no `glColor` in the file.

## Three state words that are computed and thrown away

Found by grepping for the readers of each field rather than the writers.

* **`ctx->raster_word`** - cull, front face and shade model. Computed at
  `gallium/sgx_context.c:456` from a correct implementation of the
  `v = 1 + (winding XOR face XOR y_flipped)` rule (`gallium/sgx_state.c:70-83`).
  It has exactly two references in the tree: its declaration
  (`sgx_context.h:122`) and that assignment. **Nothing ever emits it**, so the
  frame runs with whatever the captured `drmquad` state block held and
  `glEnable(GL_CULL_FACE)` is ignored.
* **`ctx->isp_word2`** - the stencil word, `sgx_context.c:455`, same story.
  Worse than inert: `sgx_isp_word0()` sets bit 11, *"a second ISP set
  follows"*, when `stencil[1].enabled` (`sgx_state.c:29-30`), promising the
  hardware a block nothing writes.
* **`target_y_flipped`** - declared `sgx_state.h:57`, used in the cull polarity
  XOR at `sgx_state.c:76`, and never assigned, so always 0. Checked rather than
  assumed: `gl-re/state-model.md:852` says the flip predicate is 0 exactly when
  the viewport transform flips y, and `xpsb_frame.c:265,287-288` builds that
  transform as `H/2, -H/2` unconditionally - there is no path in this driver
  that emits the non-flipped form. So 0 is the correct value today and the
  field is inert rather than wrong. It becomes live the moment a render target
  needs the other convention, and the cull word is what would then invert.

Emitting the cull word is not just a store, and that is the reason it is still
open - see `GL-IMPLEMENTATION.md`, "The captured state block has no cull
group".

## The DPM's heap load is once per boot, and what that costs

Measured, not inferred, and it invalidates any result taken without allowing
for it.

`sgx_ta_mem_load()` carries `SGX_H_MEM_FLAG_INIT` (`psb_sgx_render.c:1489`).
The hardware accepts that handshake **once per boot**; a second one comes back
refused, which the driver reports as "the DPM did not take the heap". None of
the resets available clears it - not a module reload, not `sgx_dpm_reset()`,
and not the D3hot cycle in `sgx_hw_reset()`, which was verified to run
("reset through D3hot (No_Soft_Reset is clear)") and still leave the DPM
holding its load. A warm reboot does clear it.

Three things follow.

**The load has to be device-wide.** It was per `drm_file`, so the second client
to submit was always refused - which is precisely why a GL client could not run
beside the X server's own glamor context. `dpm_loaded`, `dpm_pages` and
`dpm_cookie` now live in `struct sgx_device` (`psb_sgx_render.h`), and every
file shares the one load: the page directory is re-armed per submit
(`sgx_mmu_arm()`, `:1400`), so the heap the DPM holds resolves to the
submitting client's own pages.

**The first client fixes the budget for the rest.** Whatever page count that
one load is given is what every later client gets, so a small render target
running first starves a larger one, and the larger one faults at `0x3ffff000` -
DPM page index `0xffff`, the index saturated. Each of the five framebuffer
feature tests passes on its own; four of them fail if another ran first. The
driver now floors the mapped heap at `SGX_DPM_MIN_CAP_PAGES`
(`gallium/sgx_context.h`) so contexts are sized alike, and hands the DPM a
quarter of what is mapped - the same 1:4 ratio the heap is allocated at, which
keeps the headroom the tiler overruns into. That reduces the problem without
removing it: the load is still one per boot.

**A failed frame poisons everything after it.** Once a submit has faulted,
every later one renders black, so a measurement taken after a fault cascade
says nothing about the change under test. Several hours went into bisecting
kernel changes against a target that was black for this reason alone - a
pristine `HEAD` build drew nothing either, which is what finally identified it.

`driver/test/fbcheck.sh --isolate` reboots before each check for exactly this
reason, and is the only way to get a per-feature verdict that is not
contaminated by whatever ran before it.

**A crash leaves nothing in the log.** When this target goes down hard it does
so before journald can write, so the last lines on disk are from before the
crash rather than from it - a normal-looking init followed by silence, or by
the shutdown of the reboot that followed. Absence of an oops, an MMU fault or
a "did not finish" is therefore **not** evidence that the GPU survived, and a
cause must not be constructed from it. If the machine went away, treat it as a
GPU crash unless there is positive evidence otherwise.

## `driver/test/fbcheck.sh` - the framebuffer feature checks

Runs the 3D feature tests against the render node with no X server involved,
and blits to `/dev/fb0` with `--fb` so the panel shows what is being measured.

```
$ driver/test/fbcheck.sh --isolate --fb
  PASS texture                13456 px, (32,32) 808000  (96,96) 000080
  PASS gears                  114128/307200 px, 697 colours
  PASS blending               over-only 283c14  blended 643278
  PASS mipmapping             9 of 9 levels selected correctly
  PASS hardware TCL           8500 px, (32,32) 808000  (96,96) 000080
```

Every check reads rendered pixels - a pixel count, a distinct-colour count, or
a texel read back. None of them passes on frame rate or on an absent fault
count, because a driver that submits nothing runs at vsync and reports no
faults while drawing an entirely black frame. This project has twice drawn
conclusions from exactly that, and the checks are shaped to make it impossible.

## Fixed-size allocations, and which of them were real limits

A sweep over the driver's fixed arrays, separating the ones that were an
arbitrary software ceiling from the ones that describe the hardware. Only the
first kind should grow; making the second kind dynamic moves a clean refusal
into a malformed frame.

**Now grown on demand:**

| was | now | why it mattered |
| --- | --- | --- |
| `ctx->range[64]` | `SGX_DRAWS_INITIAL` doubling to `SGX_MAX_DRAWS` | glxgears issues eighty-six draws a frame; records past the limit were dropped and the geometry went missing silently |
| `sgx_shader.code[512]` | doubling to `SGX_SHADER_MAX_CODE` | a program that did not fit was refused, and lighting or bump-mapping shaders run well past five hundred instructions |
| `tgsi_insn insns[256]` in `sgx_pipe_create_shader()` | sized from the token count | the same refusal one stage earlier, before codegen ever ran |

What still bounds the first two is not the array: draw records have to fit the
room `ctx_emit_draw_records()` checks against `XPSB_VTX_OFF`, and both checks
stayed. The ceilings above are backstops against a runaway compile, not
descriptions of the part.

**Left fixed, because the hardware is the limit:**

* `fs_const[256]` dwords - the secondary attribute bank the PDS DMAs into.
  `ctx_sec_pds()` refuses a block bigger than that, so a larger array would
  only defer the refusal.
* `vs_const[UIR_MAX_LIMM]` and `uni_set[16][...]` - how many immediates a
  vertex program can carry, and how many uniform sets a frame's format has.
* `cookie[16]`, `scene_cookie[]`, the out-of-memory `save[16]` - hardware
  structures with a defined dword count.
* `views`/`samplers[SGX_MAX_SAMPLERS]` and `bo[SGX_CTX_BO_COUNT]` - the frame
  has two texture units and a fixed set of buffers.

Both remaining truncations - the fragment uniform block and the vertex uniform
clamp - now say so under `SGX_DEBUG` rather than rendering with values the
caller never set.


## Several clients at once

Measured, one boot, no reboots and no new faults: two `sgx-egl-gears` at 54 and
55 fps concurrently, plus `sgx-egl-tex` alongside them, all three correct - 606
and 581 distinct colours in the two gears frames, and the texture test's own
texel check exact.

That works because the parameter heap is the device's rather than each
context's (see above). It did not work before: the DPM takes one heap load per
boot, so the second client had different pages behind the same address and a
page table the single load never filled.

What this is *not* yet is concurrency in the hardware. Submits are serialised
device-wide by `sgx->fire_lock`, held for the whole frame while the driver
polls for completion, and the page directory is re-armed per submit. Clients
interleave at frame granularity, one frame in the part at a time. The vendor
stack multiplexes scenes over two hardware scene contexts and completes from
the interrupt handler; what of that is worth adopting without a microkernel is
a separate question.


## The submit does not wait for the render any more

The ioctl used to fire the tiler, fire the render and poll for END_RENDER
before it came back, so nothing in the application ever ran while the core was
working. A frame of ioquake3 is ~67 ms: ~24 ms of GPU and kernel over 3.8
submits - 53 us of setup, 884 us of tiler and 5432 us of render each - against
~43 ms of application CPU, and none of the two overlapped. The render wait is a
register poll, so those milliseconds were also spent spinning.

The wait is not removed, it is moved. `SGX_SUBMIT_DEFER_WAIT` makes the ioctl
return once `sgx_fire_raster()` has the render on the core; what would have
followed it is `sgx_render_wait()`, and the device carries the one frame that
owes a wait in `sgx_device::pend`. Every path that can touch what that render
is still reading drains it first: the head of the next submit, before it rearms
the MMU or clears a scene; `DRM_IOCTL_SGX_WAIT`, which is where userspace says
it needs the answer; a rebind, because a page-table change moves a translation
the render is walking; `GEM_WAIT`; close; and module teardown. The tiler is
already finished when the ioctl returns - the fire path waits for
`TA_FINISHED` before it fires the render - so the vertex buffer and the draw
records are free the moment the submit comes back, which is what lets the draw
module keep working into the same buffers.

Userspace drains through `sgx_wait_idle()`. It is called at the head of
`sgx_flush()` (before the heap, the shader code and the constants are rewritten
for the next frame), inside `sgx_resource_map()` (every CPU access to a
resource, whichever entry point it arrived through), at `fence_finish`, at
`resource_get_handle`, and when a resource or a context is destroyed.

What actually overlaps, then, is the submit up to the first of those - and
that is less than a whole frame, because this driver writes GPU-visible state
eagerly. `ctx_build_frame()`, `ctx_refresh_sampler_state()` and
`ctx_refresh_fs_constants()` write the heap outside the flush, so each of them
waits before it does, and a texture bind or a `glUniform` between two frames
ends the overlap early. Mid-frame submits - the ones a full vertex buffer
forces, which are most of ioquake3's - overlap with everything up to the next
texture change. `SGX_ASYNC_STATS=1` prints which of the wait sites the frames
actually landed in, which is the measurement to take before deciding whether
deferring those three writes to the flush is worth its risk.

Two switches, because a machine that stops booting is expensive: `SGX_ASYNC=0`
in the environment keeps userspace on the synchronous path, and `sgx_async=0`
on the module refuses every deferred submit whatever userspace asks for. The
userspace side also probes: if `DRM_IOCTL_SGX_WAIT` is not there, the submit
stays synchronous rather than failing against an older module.

Fences stay honest. A submit that asks for `SGX_SUBMIT_FENCE_OUT` waits in line
for its render whatever the deferral flag says, because the fence is created
already signalled and everything that reads one takes it for done.
