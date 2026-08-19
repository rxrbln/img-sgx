# Intel Poulsbo / GMA500 — PowerVR SGX535 reverse engineering

Working notes, tooling and freestanding test programs for writing an open source
3D driver for the Intel GMA500 (PowerVR SGX535), whose entire 3D path ships only
as stripped x86 binaries.

Copyright (C) 2026 René Rebe <rene@exactco.de>

Reference machine: Sony VAIO P (`sony-vaiop`, 192.168.1.196), Ubuntu 9.10,
kernel 2.6.31, SGX core id `0x01130000` — SGX535 revision 1.2.1.

## Where to start

| Document | What it answers |
| --- | --- |
| [`GL-IMPLEMENTATION.md`](GL-IMPLEMENTATION.md) | **the consolidated reference** — everything decoded so far, and precisely what is still missing |
| [`BINARY-STACK-INVENTORY.md`](BINARY-STACK-INVENTORY.md) | what the stock stack is made of, which parts are proprietary, and where a new driver must cut |
| [`upstream/SOURCES.md`](upstream/SOURCES.md) | the licence-clean open source base and where it came from |
| [`upstream/USSE-ISA.md`](upstream/USSE-ISA.md) | the shader ISA: what is known and how each claim is sourced |
| [`gl-re/README.md`](gl-re/README.md) | what the stock `psb_dri.so` actually does — ~10,700 lines of reversing notes across eleven documents |

`GL-IMPLEMENTATION.md` is the one to read first. It is written against a working
freestanding renderer, so "known" there means *demonstrated on hardware*, not
inferred.

## The tree

```
test/     freestanding renderers and the capture/trace shims
tools/    USSE and PDS toolchains — assemblers, disassemblers, compiler
work/     the differential capture sweeps that produced the findings
gl-re/    reversing notes on the stock closed GL driver (the specification track)
upstream/ open source base and research notes (mirrored trees are not tracked)
```

### `gl-re/` — what the vendor driver does

Eleven documents, ~10,700 lines, covering the binary map, vertex pipeline,
state model, textures, shader compiler, scene management and the hardware TCL
path of `psb_dri.so`. Where `GL-IMPLEMENTATION.md` means "demonstrated on
hardware", these mean "read off the binary". Start at
[`gl-re/README.md`](gl-re/README.md).

One finding from that track reframes earlier work: **draws of ≤ 4999 vertices
run Mesa's software TNL**, so every capture in `test/` predating 2026-08-19 is
from the software path — on which the vertex compiler is never entered at all,
which is why no generated vertex arithmetic appears in any of them.

The hardware TCL path at `0x4626C` is now reversed across five `hw-tcl-*.md`
documents **and captured on hardware**. It is reached with `MESA_TNL_PROG=1` —
or by binding any vertex shader — on any draw, not by a 5000-vertex draw. It
generates real vertex arithmetic via Mesa's `ffvertex_prog.c`, linked in and
reachable from nowhere else: a `fddp` plus four `efo` MAC chains performing the
4x4 transform for a triangle, and a complete 33-instruction fixed-function T&L
program for glxgears, against a passthrough `mov`+`emitvtx` on the software
path. See [`work/tcl-capture/`](work/tcl-capture/README.md).

### `test/` — what actually runs on the hardware

Two programs drive the SGX535 with no libGL, libX11, libdrm or DRI driver — libc
and `/dev/dri/card0`, nothing else:

- **`drmquad.c`** — a textured, rotating quad; the program that established the
  submission protocol. `-F prog.usse` runs a fragment program from a file, which
  makes it a shader test rig on real silicon.
- **`drmgears.c`** — the glxgears scene at glxgears' own geometry and rotation
  rates, 720 triangles per frame, Gouraud shaded, animating on screen.

See [`test/DRM-3D.md`](test/DRM-3D.md) for how the submission works,
[`test/DRM-TRACE.md`](test/DRM-TRACE.md) for the kernel interface as observed
through the stock driver, and [`test/README.md`](test/README.md) for the
acceptance harness.

### `tools/` — the shader and data-sequencer toolchains

- **`isa-usse/`** — our own USSE assembler, disassembler and mini-compiler,
  recovered by bit-flipping probes through Imagination's decoder. 21504/21504
  lines against the reference corpora once known reference-build formatting
  differences are excluded.
- **`isa-pds/`** — assembler, disassembler and *generator* for the Programmable
  Data Sequencer. 100% of the corpus decoded and round-tripped, and **26 of the
  28 opcodes executed on real SGX535 with their results read back** — the
  arithmetic itself, not just the encodings. Each opcode carries two independent
  labels in the code: seen in a capture, and executed on hardware.
- **`usse-cc/`** — GLSL ES 1.00 to SGX535 machine code, plus a fixed-function
  shader generator. 38/38 on the conformance corpus.
- **`usse-*.so`** — `LD_PRELOAD` shims that reach the assembler, disassembler and
  binary writer inside Imagination's freely distributed offline compiler. See
  [`tools/README.md`](tools/README.md), including the licensing note.

### `work/` — how the findings were produced

Capture sweep harnesses, 45 analysis scripts and the saved `-p1` patches behind
sections 3-6 of `GL-IMPLEMENTATION.md`. Captures are bit-exact reproducible:
identical arguments give zero differing bytes across the full 7.5 MB heap, so any
difference is signal. See [`work/README.md`](work/README.md).

## Two things that will cost you a reboot

- A rejected submission (`-EPERM`) breaks the TA task queue and the scheduler does
  not recover. Every client then blocks in `psb_fence_wait`, the stock GL stack
  included, and results stay meaningless until the machine is rebooted.
- A USSE program whose last instruction lacks the `.end` flag runs on into
  whatever follows. Check `.end` before submitting; `drmquad -F` warns.

Concurrent submissions can also leave the hardware unusable, so parallel work on
the target serialises on `flock /root/gma500/.gpulock`.

## Not tracked here

The PowerVR SDK installs under `tools/` and the mirrored upstream trees under
`upstream/` are third-party and excluded by `.gitignore` — roughly 750 MB.
`upstream/SOURCES.md` records exactly what to fetch and from where.
