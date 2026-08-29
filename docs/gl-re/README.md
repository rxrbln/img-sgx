# `gl-re/` — reversing notes on the closed PowerVR GL driver

What the stock `psb_dri.so` actually does, read off the binary. This is the
*specification track*: `GL-IMPLEMENTATION.md` records what has been demonstrated
on hardware, these notes record what the vendor driver does and why.

Copyright (C) 2026 René Rebe <rene@exactco.de>

## Subject

`/usr/lib/dri/psb_dri.so` from `xpsb-glx 0.19-0ubuntu1ppa10.04`, md5
`678f5ccd98ff93d352c1e0b1aeda8bce`, 32-bit x86 PIC shared object, stripped.
A bit-identical copy is at
`upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/dri/psb_dri.so`
(that tree is fetched, not tracked — see `upstream/SOURCES.md`).

**Address convention throughout: link-time virtual addresses.** For the first
`PT_LOAD` (vaddr 0 … 0x2b1370) vaddr == file offset; the second is file
0x2b1b04 → vaddr 0x2b2b04. So `objdump -d --start-address=` works directly.

The single most useful property of this binary: it is a **release build with
`assert()` left enabled**, so a large fraction of it de-strips itself — assert
strings carry original source file names, line numbers and expression text.
`binary-map.md` §0 explains how far that goes.

## The documents

| Document | Covers | Status |
| --- | --- | --- |
| [`binary-map.md`](binary-map.md) | what is open Mesa 7.4 and what is the closed backend; entry chain; `dd_function_table`; `.rodata` inventory; relationship to `Xpsb.so` | the map to read first |
| [`vertex-pipeline.md`](vertex-pipeline.md) | where a `glDrawArrays` goes; the software/hardware fork; vertex formats; primitives; index buffers; the draw record dword by dword | software path complete; hardware path now covered by the `hw-tcl-*` documents |
| [`state-model.md`](state-model.md) | the atom list (there are no per-state callbacks); ISP/depth/stencil; blending; alpha test; rasterisation; the per-draw staging block | settled; the per-draw stream, face culling and the y-flip predicates closed by [`../work/gl-re-followup/`](../work/gl-re-followup/README.md) |
| [`textures.md`](textures.md) | `psb_set_texctrl`; the format table; mipmap packing; cube/3D; twiddling; NPOT and stride; upload path; sampler limits | settled |
| [`shader-compiler.md`](shader-compiler.md) | the two compilers in the binary; the pipeline; fixed-function generators; Mesa IR → UniFlex; the vertex program path; register allocation | fragment path settled; vertex path settled by `hw-tcl-vertex-program.md` |
| [`scene-management.md`](scene-management.md) | parameter buffer sizing and growth; scenes and hardware contexts; out-of-memory / partial render; the lockup path; fences; submission | settled |
| [`hw-tcl-entry.md`](hw-tcl-entry.md) | the hardware TCL entry point `0x4626C` reversed: it is a private re-implementation of `clip_vb` that force-installs the `clip_noop` renderer over the `pbr_*` hardware renderer; callee inventory; where the hardware programming really happens | entry point settled; **atom 9 / `psb_vs.c` still open** |
| [`hw-tcl-selection.md`](hw-tcl-selection.md) | when the hardware path is chosen: all eight stage-0 predicates decoded against a recompiled `mtypes.h`; the `g_A` latch; the absorbing software state | settled |
| [`hw-tcl-enabling.md`](hw-tcl-enabling.md) | how to *turn the path on* — `MESA_TNL_PROG`, the `_Current`/`_TnlProgram` offsets proved by struct arithmetic, and what a capture should show | settled, **capture done** |
| [`hw-tcl-vertex-format.md`](hw-tcl-vertex-format.md) | `psb_calculate_vertex_format` `0x2DAAD`, both branches; the hardware `EMIT_4F` layout and stride; viewport on the GPU; how the format reaches hardware | settled |
| [`hw-tcl-vertex-program.md`](hw-tcl-vertex-program.md) | **yes, real USSE vertex arithmetic is generated** — Mesa's `ffvertex_prog.c` is linked in and reachable only from this path; the full call chain; `position_invariant` codegen; the VP code buffer layout | settled |
| [`usse-memory-access/`](usse-memory-access/README.md) | the USSE LD and ST instructions (groups `0x1D`/`0x1E`) bit by bit; absolute / local / tiled addressing; the per-instance local-mode scratch model; DRC + WDF; the vendor's register-spilling idiom | encoding settled; `tiled` mode and a few store flags open |
| [`usse-register-pressure/`](usse-register-pressure/README.md) | what the vendor compiler does about register pressure: USC's graph-colouring allocator located in `.text`, its iterated spill-everywhere loop, the **96-temporary budget** the driver hands it, and the two PDS words the temporary count is programmed into | allocator and budget settled; the `[31:27]` field's granularity open |

## Findings worth knowing before reading anything else

- **35% of `.text` is the closed backend** — 812 KB of 2.32 MB. Of that, 620 KB
  is the USC/useasm shader compiler and only 192 KB (~60 source files) is the
  actual `psb_*`/`intel_*` driver. The other 65% is stock Mesa 7.4 and DRI
  common code. No exported symbols exist inside either closed region, and none
  of it is shared with `Xpsb.so`. (`binary-map.md` §7)

- **There is no blend unit.** Blending is emitted entirely into the fragment
  shader. An open driver has to do the same. (`state-model.md` §4)

- **State is not driven by per-state callbacks.** The `dd_function_table` has 68
  slots overridden, but the real model is an atom list. (`state-model.md` §1-2)

- **Textures can be linear or twiddled and the hardware supports both** — the
  choice is driver policy. Twiddled is Morton order, y in even bit positions.
  Mip levels are packed contiguously with no per-level padding.
  (`textures.md` §0, §5)

- **The per-draw state stream is a *delta*, not a presence list.** Word 0 says
  what changed since the last block of the same scene state, so the hardware
  retains MTE state between blocks and an open driver may emit the full set
  every time. The stream is 16 bits wide; bits 13 and 15 have staging slots
  that nothing in the driver can ever set — one of them is guarded by the
  vendor's own `assert(0)`. (`state-model.md` §7, `work/gl-re-followup/` §1-2)

- **Face culling is `glFrontFace` XOR `glCullFace` XOR the render target's
  y-flip**, resolved into which device-space winding the rasteriser discards —
  and the neighbouring bit 16 of the same word is not part of the shade model,
  it says whether the vertices were transformed on the CPU. Confirmed against
  the software/hardware TCL capture pair. (`state-model.md` §6.1)

- **Draws of ≤ 4999 vertices run Mesa's software TNL.** Every capture in `test/`
  and every number in `GL-IMPLEMENTATION.md` therefore comes from the software
  path. This reframes a lot of the earlier work. (`vertex-pipeline.md` §1.1)

- **Real generated vertex arithmetic has now been captured on hardware** —
  see [`../work/tcl-capture/`](../work/tcl-capture/README.md). Before that, all
  79 captured USE code buffers (1677 instructions) held only `mov`, `emit`,
  `ptoff` or `nop`, because on the software path the vertex compiler is *never
  entered at all*. The whole chain from the
  VP state atom down to `PVRUniFlexCompileToHw` hangs off `0x52EF4`, inside the
  hardware branch, and every link in it has exactly one call site. The captures
  contain movers because nothing ran, not because the compiler emitted movers.
  (`hw-tcl-vertex-program.md`)

- **Real vertex arithmetic does exist.** Mesa's own `main/ffvertex_prog.c` is
  statically linked and complete, reached through the driver's fork of
  `_tnl_UpdateFixedFunctionProgram` at `0x461F8`, then translated to UniFlex and
  compiled by the USC. First captured running on 2026-08-19.

## The question these notes converged on, and how it came out

The hardware TCL path is now both reversed statically and **captured on
hardware**. What remains open is the detail of what its state atoms build —
chiefly the vertex PDS program in `psb_vs.c` (`upload_vs_pds_primary`
`0x40355`, `upload_vs_pds_primary_hw` `0x4252D`).
Stage 0 of Mesa's TNL pipeline, at `0x52DA0`, forks:

```
0x52dfa  if (g_A /* sticky latch, .bss ebx+0xf268 */ != 0)  goto hw_checks
0x52e03  if (ctx->[0x12510] != 0)                           goto hw_checks
0x52e0c  if (tnl->vb.Count > 0x1387 /* 4999 */)             goto hw_checks
         /* otherwise: software TNL, return GL_TRUE */
hw_checks:
0x52e49  ... eight predicate tests on GLcontext bytes ...
0x52f57  call 0x4626c(psb->[0x13ba0], &tnl->vb)   /* HARDWARE */, return GL_FALSE
```

4999 is a **floor for reaching hardware TCL, not a cap on vertices** — a
frequent misreading. Two other conditions reach the hardware path irrespective
of vertex count: the sticky `g_A` latch, and `ctx->[0x12510]`, now settled three
independent ways as **`ctx->VertexProgram._Current`** (`hw-tcl-enabling.md` §1
proves the offset by struct arithmetic; `hw-tcl-entry.md` §8 and
`hw-tcl-selection.md` reach it from the psb updater at `0x461F8`).

**The decisive experiment is much cheaper than previously recorded here.**
`_Current` is non-NULL whenever the application has a vertex program in effect —
and stock Mesa will synthesise one for fixed-function on request, so

```sh
MESA_TNL_PROG=1 <existing capture harness>
```

drives the hardware path from the first draw, at any vertex count, with no
harness changes. Binding any GLSL or ARB vertex shader does the same. See
[`hw-tcl-enabling.md`](hw-tcl-enabling.md).

**This has now been done** — [`../work/tcl-capture/`](../work/tcl-capture/README.md)
records the first captures of the path, proof that it was taken (`*g_hwtnl`
never reaches 0), and the generated vertex programs. A single triangle gives
`fddp` plus four `efo` MAC chains doing the 4x4 transform; **glxgears gives a
complete 33-instruction fixed-function T&L program** — normalise the normal,
transform, diffuse term, clamp, emit — against a passthrough `mov`+`emitvtx` on
the software path. Both render correctly.

Whether real USSE vertex arithmetic is generated is **no longer open** — it is,
and the generator is reachable from nowhere but this path
([`hw-tcl-vertex-program.md`](hw-tcl-vertex-program.md)). The path has since
been captured on hardware and the vertex side is now accounted for end to end:
the 48-byte stride, the 4x4 constant block, and the vertex PDS program (which
differs from the software one by a single extra `DOUTD`). See
[`../work/tcl-capture/`](../work/tcl-capture/README.md).

What remains: how `upload_vs_pds_primary` / `_hw` are reached, and the two
latent bugs spotted statically in the hardware layout code.

Two corrections this track produced, which the older documents still carry:

- **`0x2bb280` and "the flag behind GOT slot `0x2bad30`" are one variable, not
  two** — the slot is an `R_386_RELATIVE` whose stored addend is `0x2bb280`
  (verified in the relocation table). `scene-management.md`'s two-flag table
  needs fixing; the real per-draw driver flags are `psb+0x14104/8/c`.
- `0x52F09` writes `AttribPtr[_TNL_ATTRIB_POS]` (index 0), not
  `AttribPtr[VF_ATTRIB_CLIP_POS]` as `vertex-pipeline.md` §1.1 records.

And one trap worth knowing: the `0x52EB9` exit — taken on two-sided lighting or
point sprites — leaves both latches clear in a state the entry gate then reads
as "software, permanently", process-wide, without re-evaluating anything
(`hw-tcl-selection.md`).

## House rules for these notes

- Every claim is marked as read off the disassembly, inferred, or not
  determined. "Not determined" is used freely and is preferred to a guess.
- Addresses are given for everything, so any statement can be re-checked with
  `objdump` against the md5 above.
- Where these notes correct an earlier conclusion elsewhere in the tree, they
  say so explicitly — see the "Corrections to `tools/xpsb-open`" section at the
  end of `scene-management.md`.
