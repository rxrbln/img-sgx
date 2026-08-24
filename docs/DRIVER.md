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
share them verbatim. `make test` runs thirty checks with no kernel involved:

```
$ make test
ok: 30 checks, 0 failures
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
ok: 32 checks, 0 failures - state, cookie and winsys compose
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
ok: 41 checks, 0 failures - the Gallium adapter agrees with the layer below it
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
