# Bringing up an open driver for an undocumented GPU

A procedure for taking a graphics part with no public documentation from
nothing to an accelerated desktop: what to trace, in what order, and how to
keep the measurements honest.

Copyright (C) 2026 René Rebe <rene@exactco.de>

This document is vendor neutral on purpose. It names no part and assumes no
architecture beyond "programmable shaders and a command stream". Where a
hardware style changes the advice — immediate-mode versus tile-based deferred,
in particular — it says so.

Three claims shape everything below.

**The order matters more than the cleverness.** Every phase exists because
skipping it makes a later phase unfalsifiable. A shader compiler cannot be
debugged before a triangle can be trusted to reach the screen, and that cannot
be trusted until a frame can be submitted without the vendor stack underneath.

**The second half is bigger than the first.** Reverse engineering ends around
the time the driver starts working. Conformance, real applications and the 2D
path are more total work than the decoding was, and much less interesting.

**Most elapsed time is not spent decoding — it is spent discovering that a
measurement lied.** §11 is not an appendix; it is the part that decides whether
the project finishes.

---

## 1. Phase map

| # | Phase | Exit criterion |
| --- | --- | --- |
| 1 | Inventory | you can name every component the 3D path loads, its licence, and where a replacement attaches |
| 2 | Submission interface | you can replay a captured frame and get the same picture |
| 3 | Hardware bring-up | the part answers, a deliberate fault is reported correctly, and a trivial job completes |
| 4 | First triangle | a triangle renders from a program linking nothing but libc |
| 5 | Shader ISA | a shader you assembled by hand runs, and its output is read back |
| 6 | State model | you can change one state bit and predict the pixel change |
| 7 | Stack bring-up | the system's own GL loader reports your driver, not software |
| 8 | GL ladder | §9 passes in dependency order |
| 9 | 2D and desktop | a window manager, terminal and browser render correctly |

Phase 3 applies only if you cut below the kernel; above it, the vendor module
does this for you. Phases 1–6 are reverse engineering and bring-up; 7–9 are
ordinary driver work, punctuated by returns to phase 5 or 6 whenever the part
refuses something.

---

## 2. Phase 1 — Inventory and the cut line

Establish which components are proprietary and where a replacement must attach,
before decoding anything.

**Trace the loader, not the documentation.** On a stock system running the
vendor stack:

```
ldd <the GL library>                      # declared dependencies
LD_DEBUG=libs <a GL program> 2>&1         # what is actually mapped, in order
strace -f -e trace=openat,mmap,ioctl      # config, firmware, device nodes
lsof -p <pid>                             # what it holds open
```

For each component record: licence, whether stripped, and which interface it
sits on. The output that matters is the **boundary list** — every place a
proprietary component talks to something open:

- the kernel ioctl surface
- the display server's driver module interface
- firmware or microcode blobs, and who uploads them
- the client API entry-point table (EGL/GLX/WGL)
- any userspace-to-userspace private protocol between the 3D driver and the
  display driver

**Choose the cut line explicitly**, because it decides the size of the project:

| Cut | You write | You inherit | Choose when |
| --- | --- | --- | --- |
| Above the kernel | userspace only | the vendor's kernel semantics, undocumented but observable | the vendor kernel driver builds and is maintainable |
| Below the kernel | kernel *and* userspace | nothing | the kernel driver is binary, unbuildable, or the bottleneck |

Cutting below is much more work and much more freedom. It is the only option
when the vendor module will not build against a current kernel.

**Hunt for a specification-grade artefact** before starting to guess:

- a vendor SDK or DDK for a *related* part — often a later generation of the
  same architecture, and usually close enough to be a specification
- register headers for a cousin part, from any vendor tree
- the vendor's own assembler, validator or shader compiler
- an existing open driver for a different generation of the same family

The vendor's assembler is the highest-value find of all, because it is an
**oracle**: assemble the same instruction with it and with your encoder, and
diff. An oracle converts "I think this bit means X" into a test that runs.

---

## 3. Phase 2 — The submission interface

Map the *shape* of the interface here — which calls exist, what they carry, and
in what order. Their payloads, and replaying them, are §4.

An `LD_PRELOAD` shim wrapping `ioctl`, `mmap`, `munmap` and the allocator entry
points is enough, recording the call number, direction, and the argument struct
before and after each call.

**Trace in this priority order:**

| Surface | Why |
| --- | --- |
| open, version, feature/capability query | tells you what the driver believes the part is |
| memory allocation, mapping, cache attributes | every later structure lives in these buffers |
| GPU virtual address binding | addresses appear inside command buffers as bare integers |
| command submission | the "do work" call |
| fence, completion, wait | nothing can be measured without knowing when work ended |
| fault, stall and reset reporting | needed constantly from bring-up onward |

**Exercise the interface in several shapes** while you are here — one triangle,
two, a textured one, a state change between draws — so the trace shows which
calls are per-frame, which are per-draw and which happen once. What the buffers
*contain* is §4's problem.

**Record the part's identity and feature registers**, and find where the vendor
driver branches on them. Per-revision behaviour and errata will matter later.

**Note the memory attributes.** Whether buffers are cached, write-combined or
uncached decides both correctness (you may owe explicit cache maintenance) and
performance (read-back from write-combined memory is catastrophically slow, and
it is easy to do by accident).

---

## 4. Phase 3 — Capturing and replaying vendor command streams

§3 traced the *calls*. This is about their *contents*, and about the single
technique that produces more decoded structure than any other: capture a
working frame, replay it, then change one thing and capture again.

Do this while the vendor stack still runs. Once you have replaced part of it,
the reference is gone.

### 4.1 Replay is the proof

Notes that have never been replayed are hypotheses, however convincing they
read. A replay that reproduces the frame demonstrates that your model of the
protocol is complete — not merely plausible — because anything you
misunderstood is a byte you got wrong.

Three levels, in order of what they prove:

| Level | You do | Proves |
| --- | --- | --- |
| Dumb | re-issue the same calls with the same buffer bytes | the calling protocol and the buffer set |
| Structured | rebuild the buffers from your decoded description, then submit | your understanding of the *contents* |
| Parameterised | regenerate the frame with one value changed | that you know which field means what |

Get to structured replay as early as possible. Dumb replay is a useful
milestone but it can succeed while you understand nothing.

### 4.2 What a capture must contain

- every buffer's **contents at submit time** — not at allocation, not at unmap
- each buffer's GPU virtual address, size, and the flags it was created with
- the submit call's own arguments; some state lives there and never appears in
  a command buffer
- any relocation, patch or fixup list the interface carries
- the ordering of submits, and which buffers each one referenced
- the return path: fences, sequence numbers, and completion status
- enough identity to correlate: process, context, and a stable buffer id

### 4.3 Capturing, and the traps in it

An `LD_PRELOAD` shim wrapping `ioctl`, `mmap`, `munmap` and `close` is enough
to start. The difficulty is not interception, it is knowing *when* a buffer's
contents are final.

- **Snapshot at submit, not at unmap.** Drivers keep mappings alive for the
  process lifetime. Dumping at unmap gives you the state after the GPU finished,
  which is a different thing and sometimes garbage.
- **A persistent mapping keeps changing.** The vendor driver may write into a
  buffer after you snapshot it and before the GPU reads it. If the interface has
  an explicit "I am done writing" point, hook that; otherwise snapshot at submit
  and accept that a buffer written after submit is a bug you must detect.
- **Buffers are reused.** The same handle serves many submits with different
  contents. Key your dumps on (handle, submit index), never on handle alone.
- **Reading write-combined memory is very slow.** Snapshotting a large buffer
  can change the timing enough to alter the driver's behaviour. Capture what you
  need, not everything.
- **Not all input is in the command buffer.** Registers the kernel writes on
  submit, and fields in the ioctl argument, are state too.
- **Not all buffer content is input.** Query results, feedback and counters are
  written by the GPU. Capturing them and replaying them as input is a subtle way
  to waste a day.
- Serialise the log across threads, and handle a process that forks.

### 4.4 Normalise, or the diffs will drown you

**A capture that does not diff cleanly against a second capture of the same
frame is useless for the differential work in §4.6**, and that is the work that
actually decodes the hardware. Two runs of an identical program will differ in:

- GPU virtual addresses and buffer handles
- fence and sequence numbers
- timestamps
- uninitialised padding inside structures
- allocation order, and therefore buffer ordering

Normalise all of it at capture time: rewrite addresses to symbolic buffer
references, renumber handles in first-use order, zero known timestamp fields,
and mark padding explicitly rather than hiding it. Then verify the normaliser
by **capturing the same frame twice and diffing: the result must be empty.**
Until that holds, every difference you find later is suspect.

### 4.5 Replaying

The obstacle is addresses. The GPU virtual addresses your replay obtains will
not be the ones the vendor driver had, and those addresses are embedded inside
the captured buffers as bare integers.

Two ways through, and the first is much better:

1. **Bind at the captured address.** If the interface lets you request a
   specific GPU virtual address, do that, and the replay is byte-exact. This
   turns a research problem into a mechanical one.
2. **Find and patch every embedded address.** Harder, and it forces you to
   locate every place an address appears — which is exactly the knowledge you
   need anyway. Searching the captured buffers for the known addresses of other
   buffers is an effective way to find them, and the resulting map is the start
   of your understanding of the structures.

Verify a replay by **comparing rendered pixels against the vendor's own
output**, not by checking that the submit returned success.

### 4.6 Differential capture — the actual method

This is where the decoding happens. Change exactly one thing in the test
program, capture again, diff against the normalised baseline. The bits that
moved are the bits that mean it.

Build a sweep harness rather than doing this by hand, and sweep:

- each state item across its legal range, one at a time
- each texture format, each primitive type, each blend factor
- geometry counts, so you can tell a count field from an address
- a shader with exactly one instruction changed
- the same frame at two resolutions, which separates size fields from strides

The deliverable is a table mapping *dword offset → the API state it tracks*,
built up incrementally and checked against every later capture.

Two cautions:

- **Vary one thing.** A sweep that changes two produces a diff you cannot
  attribute, and it is tempting to change two because it is half the runs.
- **A field that never changes is not necessarily constant.** It may be
  constant for everything you have tried. Note it as unexplored rather than as
  understood.

### 4.7 Decode with one tool, used on both sides

Write a command-stream decoder that prints a buffer as named structures and
fields, and make it read **both the vendor's captures and your own driver's
output**. A single decoder used on both sides turns "why is my frame different"
into a readable diff, and it stays useful for the rest of the project — long
after the vendor stack is gone, it is how you read your own bugs.

---

## 5. Phase 4 — Hardware bring-up checklist

Only needed if you cut below the kernel. Work top to bottom: each step is
verifiable, and a failure at step *n* makes every later step's diagnosis
worthless. Nothing here involves rendering.

### 4.1 Before the first register write

- [ ] the device enumerates, and its register aperture is mapped
- [ ] an identity or revision register reads a **plausible constant**. All-ones
      means the device is not decoding or not powered; all-zeros usually means
      the same. This is the first real test that anything works.
- [ ] the device is in its full-power state, and any **platform power domain,
      power island or regulator** feeding it is enabled. A part can enumerate
      and answer config space while its core is powered down.
- [ ] clocks are running, and **clock gating is disabled or forced fully on for
      bring-up**. Re-enable it later as an optimisation, never before.
- [ ] the interrupt is routed and mapped, even if you do not use it yet
- [ ] you know the register-access rules: required widths, ordering, whether a
      read-back is needed to post a write, and any indirect/message-bus path

### 4.2 Reset

- [ ] you can enumerate every independently resettable block and its bit
- [ ] **the release order is deliberate.** The memory interface must be held in
      reset while its state is cleared — fault status, bank registers, address
      base registers — then released *alone*, given its real bases, invalidated,
      and only then the rest of the pipeline released. Releasing everything at
      once lets a request already in flight be answered from a base it is about
      to be given, using whatever the last frame left behind. This is a real bug
      that produces intermittent, unattributable corruption.
- [ ] you know what a block reset does **not** clear: counters, sticky status
      bits, and anything the hardware was "handed" and holds until released
- [ ] you have measured what each level of reset actually recovers

Fill this table in for your part, from experiment rather than from the
documentation:

| Level | Typically recovers | Typically does not |
| --- | --- | --- |
| block soft reset | a stalled pipeline | anything handed over and held |
| function-level or power-state cycle | most device state | resources held across it |
| driver reload | whatever init re-runs | anything the above did not clear |
| warm reboot | almost everything | |
| power cycle | everything | |

**Write it down.** Rediscovering it mid-debugging costs hours every time, and
the distinction between "warm reboot" and "power cycle" is the difference
between a script and a trip to the machine. Note especially that a driver
reload can be *weaker* than it looks: the init path may run every reset it
knows about and still not recover a resource the hardware only releases on a
true restart.

### 4.3 Address translation and memory

- [ ] page table format decoded: levels, entry layout, valid/permission/cache
      bits, page sizes
- [ ] you can program the page directory base, and you know how many contexts
      the hardware supports
- [ ] the **invalidation sequence** is known, including how to tell it completed
- [ ] the address-space layout is settled: any regions the hardware requires at
      fixed addresses, and any per-engine base offsets that requests are
      relative to
- [ ] **cache maintenance is correct in both directions.** If buffers are
      cached or write-combined on the CPU side, you may owe explicit flushes
      before the GPU reads and invalidates after it writes. A missing flush
      corrupts data in a way that looks like a random driver bug and wastes days.
- [ ] **verified by:** write a known pattern through the CPU mapping, have the
      GPU copy it to a second buffer, read that back and compare. This exercises
      translation, permissions and cache maintenance in one test, before any
      rendering exists.

### 4.4 Faults and events

- [ ] the fault status registers are decoded: faulting address, engine,
      read/write, and the reason
- [ ] **fault registers latch.** Clear them at init, or your first fault report
      will describe something that happened before your driver loaded. This has
      produced entirely fictional bug hunts.
- [ ] event and interrupt enable/clear registers are understood, and everything
      is masked until a handler exists
- [ ] the completion mechanism works, **with a polling path that does not
      require interrupts** — the interrupt path is one more thing to be wrong
      during early bring-up
- [ ] a register-dump helper exists and can be called from anywhere
- [ ] **verified by:** deliberately submit a job with a bad address, and confirm
      you get a fault, decoded, naming the address you chose. A bring-up that
      cannot report a fault correctly will cost you the entire rest of the
      project.

### 4.5 First job

- [ ] the smallest possible job completes: a clear, a fill, or a copy — nothing
      involving shaders or geometry
- [ ] completion is observed through the fence/sequence mechanism, not a sleep
- [ ] **verified by reading the target memory back and comparing values**, not
      by looking at a screen

### 4.6 Recovery

- [ ] a stalled job is detected by timeout rather than hanging forever
- [ ] the driver can reset and continue without a reboot, where the table in
      §5.2 says that is possible
- [ ] a client that dies or is killed mid-job leaves the device usable. **Test
      this explicitly**: kill a client during a submission. If a stalled client
      can hold a resource the hardware never takes back, every later run on that
      machine is poisoned, and this failure mode is invisible until it costs a
      day.

### 4.7 Display, if you own it

- [ ] mode setting, and the scanout address, stride and format
- [ ] the vblank interrupt and its counter
- [ ] plane configuration and the hardware cursor
- [ ] panel or output power sequencing — and check whether it is being run more
      often than necessary. A panel re-sequenced on every mode set, including
      ones that change nothing, can consume a startling amount of CPU time and
      wall-clock delay for no visible reason.

### 4.8 Clocks and performance baseline

- [ ] you can read the core's actual operating frequency
- [ ] you know what power management can change it, and how to pin it
- [ ] **confirm the clock under load before recording any performance number.**
      A part or CPU quietly running at a fraction of its rated speed makes every
      build look uniformly slower, which reads as a code regression and is not.

---

## 6. Phase 5 — First triangle, with no stack underneath

Write a **freestanding renderer**: a program that opens the device node, builds
a frame by hand and submits it, linking nothing but libc.

This is worth more than it sounds:

- it removes every layer that could be lying
- it turns "the driver is broken" into "these 400 bytes are wrong"
- it can splice one instruction into a live program, which no client API can
- it works before your real driver exists, and still works when that driver is
  broken

**Go one level lower if the hardware allows** — driving registers and page
tables directly with no kernel driver at all. It is the only vehicle that can
modify a program the GPU is about to run and observe the pixel change, and on
this project that is what finally settled the shader constant path.

**Exit criterion:** a triangle of a known colour at known coordinates, verified
by reading pixels back and comparing values — not by looking at the screen.

---

## 7. Phase 6 — The shader ISA

Build, in this order:

1. **A disassembler.** Aim it at the vendor's own shipped shaders first: the
   blit, clear and composite programs inside the binary driver are small,
   numerous and functionally obvious, which makes them ideal Rosetta stones.
2. **An assembler**, so shaders become files you can edit.
3. **An execution harness** — the freestanding renderer with a "run this
   program file" switch.
4. **A compiler**, last. Do not start here.

**Decode by execution.** Write one instruction, run it, read the answer off a
pixel. Reading a listing produces hypotheses; running one produces facts.

**Establish these early, because everything above depends on them:**

- register banks and their sizes: temporaries, constants/uniforms, interpolated
  inputs, and any secondary bank
- **where the declared resource counts are written.** A count split across two
  fields, with only one of them written, silently caps every program at the low
  field's maximum. This is a common and expensive bug — see §12.2.
- the output convention: how a fragment program delivers a pixel and in what
  format. Packed-integer outputs read as floats (or the reverse) give zero or
  garbage with otherwise perfect geometry.
- flow control: branches, loops, calls; what the hardware does natively and what
  must be flattened
- instruction pairing, dual issue, or scheduling restrictions, including whether
  illegal combinations depend on instruction parity or position
- texture sampling: how a coordinate reaches the sampler, and whether the
  texture unit iterates it for you or the program must compute it
- derivative and interpolation modes: perspective-correct versus linear, and
  where the perspective divisor comes from

---

## 8. Phase 7 — State model and command stream

The least transferable phase; the method transfers exactly.

**Rule the memory, not the colour.** Arrange every test so each candidate
source writes a value identifying *itself*. When a wrong pixel can come from
three places, make the three distinguishable, then read which one arrived.
This single technique produced more answers here than any other.

**Differential sweeps**, run as §4.6 describes, are how this section gets done:
vary one state item across its range and tabulate which dwords moved. The
output is a table of dword offset to the API state it tracks.

**Decode in this dependency order:**

1. submission header — what the "do work" call points at
2. render target: address, stride, format, dimensions, tiling
3. draw record: how one draw's geometry, state and programs are named
4. state block: raster, depth/stencil, blend, and which unit reads which word
5. program binding: code address, and how inputs and constants are bound
6. vertex/attribute layout: stride, components, and input mapping
7. binning/tiling structures, for a deferred part

**If the part is tile-based deferred**, budget serious time here. The
parameter/bin buffer and its lifecycle is the structure most likely to have no
analogue in your experience, most likely to lock the part when wrong, and least
likely to be documented anywhere. Specifically determine:

- who allocates the bin memory and how its size relates to scene complexity
- what happens when it runs out mid-scene (usually: a stall the driver must
  service, not an error)
- whether that memory is handed over once per power-on or per frame
- how a frame is split when the buffer fills, and what must be reloaded to make
  the split invisible

---

## 9. Phase 8/9 — Stack bring-up and the GL ladder

### 7.1 Bring-up traps

**The loader matches a name you do not choose.** The GL loader maps device IDs
to a driver name; if your driver does not answer to exactly that name it falls
back to software, everything appears to work, and you measure nothing. Check
the reported renderer string and disbelieve success until it names your driver.

**Build for the target architecture, and verify by hash.** A host-architecture
build of the same tree installs cleanly and breaks GL confusingly.

**Watch for a second copy.** A stale driver elsewhere in the search path will
be found first by tools, by the loader, or by both.

### 7.2 What to trace on the vendor stack

If a vendor GL driver exists, wrap the client API before you write your own.
Log per call, and correlate against the ioctl capture from §3:

- context and surface creation, and every capability the app queries
- `glGetString`, `glGetIntegerv` of all `GL_MAX_*` — the vendor's own answers
  are a specification of the part's real limits
- shader source in, and the command buffer out — the compiler's input/output
  pairs are how you decode the ISA's calling convention
- state-setting calls, one at a time, against the command-stream diff (§8)

### 7.3 The GL ladder

Build **one test binary, one case per feature, each rendering to a known-answer
target and checking pixel values**. Properties that make it worth having:

- each case names the arithmetic it expects, so a failure says which factor is
  wrong rather than only that the picture is
- **one process per case** — a long-lived process degrades and produces false
  failures in later cases
- **a crashing case must fail, not pass.** A case that aborts prints no failure
  line; a harness that greps only for failures scores it as a pass.
- a reset between cases, so one case's damage is not the next case's result

Bring the API up in this order. Each tier assumes the ones above it; do not
chase a tier-6 defect while a tier-2 case fails, because it is usually the same
bug.

**Tier 0 — the frame exists**
`glClear` with colour, depth and stencil; `glClearColor/Depth/Stencil`;
`glViewport`; `glScissor`; non-default render target sizes.
Nothing above is meaningful until a cleared, scissored frame is exact.

**Tier 1 — geometry and coordinate spaces**
`glDrawArrays`, `glDrawElements`; every primitive type you intend to support;
`glVertexAttribPointer` with varying strides, offsets and component counts;
client arrays and buffer objects (`glBindBuffer`); index types; `glFrontFace`,
`glCullFace`; `glPolygonOffset`; point size and line width; degenerate,
sub-pixel and off-screen primitives; clipping against all six frustum planes.
Settle clip space, the viewport transform, winding and fill rules here, or
every later tier inherits the error.

**Tier 2 — interpolation**
Varyings of each width; flat versus smooth; perspective correctness (test with
strong perspective — an affine bug is invisible head-on); integer and
half-float attributes; the maximum varying count; packing of several small
varyings.
On a deferred part this tier fixes the per-primitive vertex layout and
constrains all of tier 3.

**Tier 3 — texture**
`glTexImage2D`, `glTexSubImage2D`, `glCompressedTexImage2D`; every internal
format you claim; `glTexParameter` filters and all wrap modes; non-power-of-two
sizes; mipmaps, both uploaded and `glGenerateMipmap`; LOD bias and clamps;
anisotropy; cube maps; 3D and array textures; sRGB and its decode; depth
textures and shadow comparison; multiple texture units simultaneously;
`glActiveTexture` ordering; swizzles; textures whose row stride is not their
width.
The largest tier, and the one with the most vendor-specific surprises: twiddled
or block layouts, wrap that operates on a padded size rather than the declared
one, per-unit state living in an unexpected bank.

**Tier 4 — fragment operations**
`glBlendFunc`, `glBlendFuncSeparate`, `glBlendEquation(Separate)`,
`glBlendColor`, and dual-source factors if supported; `glColorMask`;
`glDepthFunc`, `glDepthMask`, depth clear and ranges; `glStencilFunc/Op/Mask`
and the separate-face forms; `discard` in the fragment shader; alpha coverage.
**Check early whether these are fixed-function at all.** If blending is
implemented as instructions appended to the fragment program — which happens —
then every blend mode is a code-generation problem, and features like
dual-source blending become nearly free once you notice.

**Tier 5 — render targets**
Framebuffer objects, attachments and completeness rules; rendering to a texture
then sampling it; `glReadPixels` from every supported format; depth and stencil
attachments; multiple render targets; multisample and resolve; format
conversion on read-back.
On a deferred part this tier exercises the frame lifecycle. If your driver
splits frames, the load-back path is what makes a split invisible, and most
"this scene renders black in a real application" defects trace here.

**Tier 6 — shader language and resource limits**
Control flow: branches, nested branches, loops with constant and dynamic
bounds, early return, function calls; derivatives; the transcendental set;
uniform arrays and indexed access; the maximum temporary, constant, uniform,
sampler and varying counts, each tested *at* the declared limit and one past it.
**Every "hardware limit" hit in this tier should be suspected as your own
under-declaration first.** Multiple limits on this project turned out to be the
driver declaring less than the part had.

**Tier 7 — queries and synchronisation**
Occlusion queries; fences and sync objects; timer queries if present; buffer
mapping and the flags that avoid a stall.
Note that mapping a resource generally waits for the GPU, so a per-draw map
serialises CPU and GPU and will dominate a profile.

**Tier 8 — driver architecture, not GL**
Many small draws; many state changes between draws; several shaders alternating
within one frame; mixed textured and untextured draws; long command streams
that force a flush mid-frame; repeated resource creation and destruction.
These test *your* batching, state reuse and splitting rather than any GL
feature, and they catch the defects that only appear in real applications.

---

## 10. Phase 10 — 2D and the desktop

A driver that passes the ladder can still fail to run a desktop, which
exercises paths the ladder does not: tiny draws, constant state changes,
off-screen surfaces, and a compositor built on assumptions you did not make.

### 8.1 Choose the acceleration architecture

| Approach | Cost | When |
| --- | --- | --- |
| 2D through the 3D engine (e.g. glamor) | least new code; every 2D defect reproduces as a GL defect | the default |
| A dedicated 2D block, if present | a second command stream, state model and bug set; faster for pure blits | only when measurement justifies it |
| Software | none | keep it available regardless |

**Always keep an unaccelerated reference path.** It is the control that says
whether a defect is yours. Comparing two accelerated paths against each other
proves nothing when both are wrong — a mistake that has produced published
conclusions that were false.

### 8.2 The 2D surface to trace and bring up

For an X11 server, the core protocol requests below must all be correct. Test
each into an off-screen surface and compare against the software path.

| Request group | What it is, and what it costs |
| --- | --- |
| `PolyFillRectangle` | the simplest operation; if it is wrong nothing else matters |
| `CopyArea` | test on-screen→on-screen **and off-screen surface as source**, which is a different path |
| `CopyPlane` | bit-plane extraction; rarely exercised, frequently broken |
| `PutImage` / `GetImage` | the upload and read-back paths, and the usual performance disaster |
| `PolyPoint`, `PolyLine`, `PolySegment` | line rasterisation rules differ from GL's; endpoints and diagonals are where they differ |
| `PolyRectangle`, `PolyArc`, `FillPoly` | arcs and concave polygons are easy to get subtly wrong |
| `ImageText8/16`, `PolyText8/16` | glyph upload and composition; the most performance-critical path on a desktop |
| Graphics-context state | fill style (solid, tiled, stippled), tile/stipple origin, **plane mask**, line width, style and dashes, join and cap |
| `SetClipRectangles`, clip masks | clipping by rectangle list and by bitmap |
| Raster operations | the full 16 logic ops. These need a GL feature that may not be advertised by default — check before promising them |

Then the compositing extension (RENDER, or the equivalent):

- `Composite` with the full operator set, over every picture format
- **component-alpha** compositing, which needs per-channel source factors — this
  is dual-source blending, and it turns subpixel-antialiased text into one pass
  instead of two
- glyph upload, glyph sets and glyph composition
- repeat modes: none, normal, pad, reflect
- transformed and filtered sources
- trapezoid and triangle rasterisation, if you accelerate them

And the presentation and display path:

- buffer presentation and page flip, and their fences
- vertical-blank synchronisation and the frame callbacks built on it
- **damage**: which region the server declares changed, whether the driver
  honours it, and whether the region can *grow* between the draw and the flush.
  Getting this wrong renders correct pixels in the wrong place.
- mode setting, plane configuration, and the hardware cursor
- format and modifier negotiation, and buffer import/export for zero-copy
  sharing between clients and the compositor

For a Wayland stack, most of the 2D list collapses — clients render with GL and
the compositor composites with GL, so the ladder in §9 covers it. What remains
is buffer import/export, damage, and presentation timing. **Bring a Wayland
compositor up early**: it exercises far less of the driver than an X server
does, so it reaches "working desktop" sooner and isolates X-specific defects
from real GL defects.

### 8.3 Desktop acceptance set

In increasing order of cruelty:

1. a bare window manager with a menu — catches state reuse between draws
2. a terminal emulator, scrolling — catches damage handling and glyph upload
3. a toolkit application — catches compositing, off-screen sources, clipping
4. a compositing window manager — catches render-to-texture
5. a browser or a game — catches everything else, slowly

---

## 11. The measurement discipline

**This section is the project.** Every rule was written after a measurement
lied.

### 9.1 A number without a control is not a result

- **A test that passes with and without your change proves nothing.** Run the
  control build every time. A "fix" here had a test that passed identically on
  the unfixed driver — the test never reached the code path it was written for.
- **A probe reporting zero needs a positive control.** Emit one unconditional
  line proving the instrument worked. A dead log and a condition that never
  fires are indistinguishable, and the tempting reading is the wrong one.
- **A difference is not a defect without a known-correct reference.** Use inputs
  whose right answer is known independently of the part.

### 9.2 Verify the machine before believing the run

Hardware in a bad state gives confident, wrong answers.

- **A hung GPU renders black, and black looks like a driver bug.** Keep a
  known-good test that runs in a second, and run it *first*. This project lost a
  full round of conclusions — and nearly published a compiler defect — to a part
  that was simply dead.
- **Put a hand-written constant in the output.** A literal you wrote coming back
  wrong is the machine, not the shader. One run, unambiguous.
- **Check the clock under load.** A CPU or GPU silently clocked down makes every
  build look uniformly slower, which reads as a code regression. Sample during
  the run, not around it.
- **Find out which failures are recoverable.** If any resource is handed to the
  hardware once per power-on, one failed frame can poison every later run until
  reboot, and everything measured in between is fiction.
- **A stalled client can hold the device.** Check for one before believing that
  the next run failed.

### 9.3 Make the harness refuse to lie

Push these into tooling rather than into your discipline:

- clear leftover clients holding the device before starting
- refuse to start if the kernel log already shows faults or stalls
- re-check that count after every case, and name the case that spoiled the run
  rather than voiding the whole set
- record the exact binary under test, by hash, in the results
- treat "every case is one flat colour" as a dead part, not as N regressions

### 9.4 Believe the pixels

- **Frame rate is not correctness.** A large speedup here rendered black and
  passed the whole suite.
- **Colour counts are not correctness.** They prove "not blank" and nothing
  more.
- **Look at the picture before reporting or committing.**

### 9.5 Sharing a target

If two people or two automated sessions share the hardware, use a lock, and
make the helper **take** it rather than report on it — a script that prints
"busy" and then deploys anyway is the standard failure. A lock's timestamp is
when it was taken, not a heartbeat: check whether the holder's work is actually
running before treating it as abandoned.

---

## 12. Traps that generalise

Ranked by cost.

1. **The deferred-rendering frame lifecycle.** On a tiler, a "frame" is not what
   the API calls a frame. Your driver will split frames for its own reasons, and
   every split must be invisible: colour and depth reloaded, state rebuilt,
   geometry placed correctly. Most application-visible defects here were splits.
2. **Under-declared resources read as hardware limits.** Temporaries, constant
   bank size, sampler units, attribute components. Several "the hardware cannot
   do this" conclusions were the driver declaring less than the part had.
3. **State reuse between draws.** Reusing a previous draw's state block is a
   large win and a large hazard: a solid draw following a textured one can
   inherit state describing a texture it never samples.
4. **Sticky bindings.** A texture stays bound after the draw that used it, so
   "is a texture bound" is not the question — "does this program sample" is.
   Ask the program, not the context.
5. **The compiler's optimiser defeating your probe.** A shading-language
   compiler may fold the very expression your probe depends on. Write probes as
   sums of products, and read the generated code to confirm the probe still
   tests what it was written for.
6. **Two implementations of one interface.** If functionality exists in two
   places — an in-tree and a standalone driver, a software and a hardware
   transform path — a fix in one is not a fix in the other. Enumerate them.
7. **Diagnostics changing behaviour.** Enabling tracing altered batching here
   and hid the defect being chased. Prefer compile-time or out-of-band
   diagnostics, and always compare like with like.
8. **Read-back from write-combined memory.** Correct, and often the single
   largest cost in a profile. It is easy to introduce without noticing.

---

## 13. Tooling to build before you need it

Roughly in order of return on effort:

| Tool | Why |
| --- | --- |
| ioctl/mmap capture shim | the foundation of phases 2 and 3 |
| capture normaliser | §4.4 - without it nothing diffs, and diffing is the method |
| replay harness | proves the protocol is understood, not merely plausible |
| freestanding renderer | removes every lying layer |
| disassembler | reads the vendor's own shipped shaders |
| assembler + shader-from-file harness | turns ISA questions into experiments |
| command-stream decoder | one tool, run on both the vendor's captures and yours (§4.7) |
| differential sweep harness | §4.6 - one state item at a time, tabulated |
| feature suite with per-case isolation | §9.3 |
| frame capture at a fixed clock | reproducible comparison between builds |
| one-second liveness test | §11.2, and the cheapest tool in the list |
| pixel diff against a software reference | the only correctness oracle you get |

On the last: your software reference will fail some cases too. Compare against
it anyway — a case both paths fail is not your regression, and knowing that
saves chasing it.

---

## 14. What to write down

Keep three registers, and do not merge them:

- **What was demonstrated on hardware.** "Known" means a test rendered the
  expected pixels.
- **What was read off the vendor binary or a related specification.** Cite the
  address, file and line for every claim. This is inference, however good.
- **How each finding was produced.** The sweeps, experiments and patches behind
  it. This is what lets a later reader tell a measured claim from a plausible
  one.

**Leave corrections in place beside the original claim.** The reasoning that
produced a wrong answer is exactly what the next reader is about to repeat, and
a correction with its history is worth more than a quietly edited fact.

---

*A worked example of this procedure — a tile-based deferred part with no public
documentation, taken from binary-only stack to an accelerated desktop — is the
repository this document sits in. See `README.md` for its map.*
