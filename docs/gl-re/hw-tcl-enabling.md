# How to turn the hardware TCL path on

The hardware TCL path does not need a 5000-vertex draw. It is reachable with an
environment variable, on any draw, because the condition that selects it is a
stock Mesa field that stock Mesa populates on request.

Copyright (C) 2026 René Rebe <rene@exactco.de>

Binary: `psb_dri.so`, md5 `678f5ccd98ff93d352c1e0b1aeda8bce`. Addresses are
link-time virtual addresses (vaddr == file offset in the first `PT_LOAD`).

## 1. The two context fields, settled by arithmetic

`vertex-pipeline.md` §1.1 left `ctx->[0x12510]` undetermined, with `ctx+0x12E18`
as a competing candidate. Both are real, and they are different fields of
`struct gl_vertex_program_state`. Mesa's own exported
`_tnl_UpdateFixedFunctionProgram` (`0x0F1C6C`) writes both, four instructions
apart:

```
 f1c93:  cmp    0x12e18(%edi),%esi
 f1c99:  jne    f1cce
 f1c9e:  call   79bf5 <_mesa_get_fixed_func_vertex_program@@Base>
 f1ca3:  mov    %eax,0x12e18(%edi)
 f1ca9:  mov    %eax,0x12510(%edi)
```

which is `mtypes.h`'s

```c
   struct gl_vertex_program *_Current;                    /* line 1979 */
   GLfloat Parameters[MAX_PROGRAM_ENV_PARAMS][4];
   GLenum  TrackMatrix[MAX_PROGRAM_ENV_PARAMS / 4];
   GLenum  TrackMatrixTransform[MAX_PROGRAM_ENV_PARAMS / 4];
   GLboolean _MaintainTnlProgram;
   struct gl_vertex_program *_TnlProgram;                 /* line 1991 */
```

With `MAX_PROGRAM_ENV_PARAMS = 128` (`config.h:188`) the predicted distance from
`_Current` to `_TnlProgram` is

```
  4            _Current pointer
+ 16 * 128     Parameters[128][4] GLfloat        = 2048
+  4 *  32     TrackMatrix[32] GLenum            =  128
+  4 *  32     TrackMatrixTransform[32] GLenum   =  128
+  4           _MaintainTnlProgram, padded
= 2312 bytes
```

and `0x12E18 - 0x12510 = 2312` exactly. **CONFIRMED:**

| Offset | Field |
| --- | --- |
| `ctx+0x12510` | `ctx->VertexProgram._Current` |
| `ctx+0x12E14` | `ctx->VertexProgram._MaintainTnlProgram` |
| `ctx+0x12E18` | `ctx->VertexProgram._TnlProgram` |

(Independently reached by the `hw-tcl-entry.md` and `hw-tcl-vertex-format.md`
tracks from the psb-side updater at `0x461F8`. Three routes, same answer.)

## 2. `_MaintainTnlProgram` has exactly one writer, and it is `getenv`

```
 577ac:  lea    -0x5a2a7(%ebx),%eax        ; "MESA_TEX_PROG"
 577b5:  call   9034d <_mesa_getenv@@Base>
 577bc:  setne  0x1363c(%esi)              ; FragmentProgram._MaintainTexEnvProgram
 577c3:  lea    -0x5a299(%ebx),%eax        ; "MESA_TNL_PROG"
 577cc:  call   9034d <_mesa_getenv@@Base>
 577d3:  setne  %al
 577d6:  mov    %al,0x12e14(%esi)          ; VertexProgram._MaintainTnlProgram
 577dc:  test   %al,%al
 577de:  je     577e7
 577e0:  movb   $0x1,0x1363c(%esi)         ; "this is required"
```

The PIC base is constant for the object: the thunk at `0x46275` plus
`add $0x274d7a,%ebx` at `0x4627A` gives `%ebx = 0x2BAFF4`, so
`ebx-0x5a2a7 = 0x260D4D = "MESA_TEX_PROG"` and
`ebx-0x5a299 = 0x260D5B = "MESA_TNL_PROG"`.

This is **stock Mesa 7.4**, not psb code — `mesa/src/mesa/main/context.c`:

```c
1204     = (_mesa_getenv("MESA_TEX_PROG") != NULL);
1206  ctx->VertexProgram._MaintainTnlProgram
1207     = (_mesa_getenv("MESA_TNL_PROG") != NULL);
1208  if (ctx->VertexProgram._MaintainTnlProgram) {
1209     /* this is required... */
1210     ctx->FragmentProgram._MaintainTexEnvProgram = GL_TRUE;
1211  }
```

matching the disassembly instruction for instruction, comment included. A
`grep` of the whole `.text` finds no other writer of `0x12e14` — the remaining
four references (`0x46229`, `0xA4A73`, `0xA50FC`, `0xE1719`, `0xE18A2`) are all
`cmpb`.

## 3. The chain

```
MESA_TNL_PROG set in the environment
  -> ctx->VertexProgram._MaintainTnlProgram = GL_TRUE      context.c:1207 / 0x577D6
  -> _tnl_run_pipeline calls _tnl_UpdateFixedFunctionProgram   t_pipeline.c:134
  -> ctx->VertexProgram._Current = _mesa_get_fixed_func_vertex_program(ctx)   0x0F1CA9
  -> psb TNL stage 0 at 0x52DA0:
       0x52E03  if (ctx->[0x12510] != 0) goto hw_checks      <- now always true
  -> 0x52F57  call 0x4626C                                   HARDWARE TCL
```

**The vertex count never enters into it.** The `> 4999` test at `0x52E0C` is only
reached when `_Current` is NULL; once it is non-NULL the hardware path is taken
on every draw, including a single triangle.

## 4. Consequences

- **The decisive experiment is far cheaper than previously recorded.**
  `vertex-pipeline.md` §1.1 and `shader-compiler.md` §7 both propose "a single
  `glDrawArrays` of more than 4999 vertices with the USE code buffer captured".
  `MESA_TNL_PROG=1` on any existing capture does the same job and exercises the
  path from the first draw, with the whole existing capture harness unchanged.
- **A second route exists with no environment variable**: `_Current` is also
  non-NULL whenever a real `GL_ARB_vertex_program` or GLSL vertex shader is
  bound. Any shader-using application already runs hardware TCL. This is
  probably why the path exists at all.
- It also explains why every capture so far is the software path: the capture
  programs use fixed-function GL, no shader, and no `MESA_TNL_PROG` — so
  `_Current` stays NULL and only the 4999 rule remains, which nothing hit.
- `MESA_TNL_PROG` also forces `_MaintainTexEnvProgram`, so a capture taken this
  way exercises the *fragment* program generator too. When diffing against an
  existing capture, expect both to move.

## 5. Suggested capture

**Run on 2026-08-19; results in [`../work/tcl-capture/`](../work/tcl-capture/README.md).** Items 1 and 2 below are confirmed; 3, 4 and 5 are not yet visible in the captured command stream and remain open.

```sh
MESA_TNL_PROG=1 <existing capture harness>
```

What to look for, in order:

1. does `0x4626C` execute at all (breakpoint or trace)?
2. does the USE code buffer now contain arithmetic — `fmad`, `efo`, `fddp` —
   rather than only `mov`/`emit`/`ptoff`/`nop`? That settles the open question
   in `shader-compiler.md` §7 directly.
3. the vertex stride: `hw-tcl-vertex-format.md` predicts 48 bytes for
   fixed-function with one 2D texture, against 44 on the software path.
4. atom 12 (`0x2BE59`) should now program the six hardware viewport floats,
   which it skips entirely when `*g_hwtnl == 0`.
5. the relocation buffer should be `0xe8000` rather than `0x40000`
   (`scene-management.md`), so the memory map moves too.

## 6. Not determined

- Whether `MESA_TNL_PROG=1` alone is sufficient in practice, or whether one of
  the eight stage-0 fallback predicates at `0x52E49` (two-side lighting, point
  sprite, polygon/line stipple, …) still diverts a given draw back to software.
  Those are documented in `hw-tcl-entry.md` and `hw-tcl-vertex-format.md`; a
  capture is the way to settle it.
- Whether the path is *correct* on this silicon. It is plainly less travelled
  than the software path, and `hw-tcl-vertex-format.md` already identifies a
  latent stride bug at `0x2E65E` and a 20-entry map array both branches can
  overrun. Expect to find bugs rather than a reference implementation.

## The MTE viewport transform (reverse engineered, 2026-08)

Not a register. There is no MTE, TE, viewport or clip register anywhere in
`sgx535defs.h` — every `EUR_CR_*` symbol falls under 2D, BIF, CLKGATE*, CORE,
DESIGNER, EVENT, PDS, SOFT_RESET or USE. The transform lives in the **MTE state
block in the parameter heap**, as **group 8** of the mask-driven state stream:
six IEEE floats, validated over 253 descriptors from 73 captures
(`GL-IMPLEMENTATION.md:672`).

Order is offset-then-scale per axis, the y pair carrying the framebuffer flip:

    x + W/2,  W/2,   fbH - y - h/2,  -H/2,   (n+f)/2,  (f-n)/2

Producer: atom 12 at `0x2BE59`, writing `ctx[0x14178..0x1418c]`
(`state-model.md:1238-1256`); staging→stream map at `state-model.md:1140`.
Note an unresolved disagreement on the third float: the disassembly gives
`fbHeight - y - h/2`, `GL-IMPLEMENTATION.md:709` gives `H/2 - y`; they agree
only when `fbHeight == h` (`state-model.md:1264-1270`). Untested on hardware.

In our replayed frame the six floats are heap dwords `0x114c..0x1151` (bytes
`0x4530..0x4544`). `xpsb_frame.c:284-287` already recomputes four of them from
the render size; the comment there calling them "the viewport quad" is wrong —
they are the group 8 scale/offset pairs. The z pair is never recomputed for
`glDepthRange`. There is no `XPSB_HEAP_STATE_G8` symbol; the floats are reached
by the literal `0x114c`.

**The enable is group 12 bit 16**, and it means "the vertices were transformed
on the CPU": `ctx+0x14108` is set to 1 at `0x52F1F`, immediately before the
hardware-TCL call at `0x52F57`, and atom 11 (`0x2BC07`) turns that into
`v |= 0x10000` when it is clear (`state-model.md:829-841`, `:900-908`). The
paired capture confirms the bit tracks CPU-vs-GPU transform — same scene, same
culling and shading, only group 12 differs:

    software  0x451c: 00004f41   bits 0,6,8,9,10,11,14      trailer 81c0000e
    hardware  0x451c: 00005f41   bits 0,6,8,9,10,11,12,14   trailer 81e0000f

That bit 16 is specifically what *gates the MTE viewport unit* is inference, not
established fact. Supporting it: our frame omits group 12 entirely (mask
`0x4f41`) and renders correctly with screen-space vertices *and* non-identity
group 8 floats, which only holds if the unit is inactive; and the closed
driver's own perturbation of the group on the software path is inert — scale
x0.5/x2/x0.05 and bias +40/+400 all byte-identical, with a depth-word control
proving the stream live (`GL-IMPLEMENTATION.md:1468-1485`).

Two measured corrections to claims elsewhere in `gl-re/`:

* The six floats are **byte-identical between the software and hardware
  captures**, so "atom 12 early-outs on the software path"
  (`hw-tcl-vertex-format.md:546-560`, `hw-tcl-enabling.md:149`) does not hold
  for the staged values. Only group 12 distinguishes the emitted blocks.
* `tools/baremetal/sgxtri.c:3092-3096` says the hardware path needs "the MTE
  output-size field of draw-record word 6" and that it "is not placed in the
  captured heap". Both halves are wrong: the output-size field is group 10
  `[28:24]` (heap `0x1153`), and it *is* written; draw-record word 6 is the
  fetch granule count (`xpsb_frame.h:59-63`).

Programming the viewport means the vertex program emits **clip space** and the
hardware does the divide and the map. The captured hardware-path program
(`work/tcl-capture/vp-hw.usse`) is `o0..o3 = MVP · pos` then `emitvtx.end.freep`
with no reciprocal anywhere — grep for `frcp|rcp` finds none, in it or in the
33-instruction glxgears program, which renders correctly under `glFrustum`
(so `w != 1`). Vertex buffers for the same quad read `12.8 … 115.2` on the
software path and `-0.8 … +0.8` on the hardware path, and
`(1 ± 0.8)/2 × 128 = 12.8 / 115.2` exactly. The divide being fixed-function is
inference from that, not a stated fact. Consequences: `EMIT_4F` replaces
`EMIT_4F_VIEWPORT` for position, and each enabled user clip plane costs one
extra 4-byte shader output plus one bit in group 10 `[5:0]`.

## Running the hardware transform: what works and what does not (2026-08, measured)

The MTE viewport described above is now implemented behind `SGX_MTE_VP` and is
**proven in circuit**: scaling the group 8 floats by 0.5 halves the rendered
box exactly (`0,0..63,63` -> `0,0..31,31`), while the same perturbation on the
software path changes nothing at all. That is the discriminator the closed
driver's own inert-perturbation experiment predicted. With it, the vertex
program emits clip space and carries no viewport epilogue, and `ndcfan`,
`mat4fan` and `mat4flat` all pass.

Four things had to change together for the part to run the transform:

* `hw_transform` was hardcoded to 0 (`sgx_pipe.c:1042`), so group 12 bit 16
  always said "the vertices arrived already transformed" even on the hardware
  path. It must be clear there, and the group must be **present** - its
  presence is what puts the MTE viewport in circuit, so a raster word of zero
  still has to emit it.
* Group 8 must come from the caller's viewport, not from the render size.
  `xpsb_frame.c` fills it from width/height, which is only right when the
  viewport covers the whole target.
* The epilogue keeps its varying completion but must drop the RCP, the divide,
  the viewport MADs and the `o0.w = 1.0` store: w has to survive, because the
  divide happens downstream of `emitvtx`.
* `SGX_HWTCL_MAX_IN` was 1. Any real draw has a position and a normal or a
  colour, which is why almost nothing used this path.

**The remaining blocker is vertex uniform capacity, not the varying.** Four
delivery schemes exist and only one renders correctly:

| scheme | renders | capacity |
|---|---|---|
| primary bank (default) | yes | **18 dwords** |
| limm (`SGX_VTX_LIMM`) | black, render stalls | 128 |
| in-record (`SGX_VTX_INREC`) | black, render stalls | 18 |
| secondary bank (`SGX_VTX_SA`) | no geometry at all | large |

18 is the primary bank's room: the record occupies pa0..13 of a 32-deep bank
and the uniform DOUTD lands at `ao=14`. The control word has **no bank field** -
`ao` is only an offset - so this DMA can never reach the secondary bank. Both
DMAs decode as `doutd` into the vertex task's primary bank:

    mul    ds1[48], ir0.l, ds1[0].l            ; fetch address from the index
    movsa  doutd, ds0[0], ds0[1], ds1[48]      ; record   -> pa0..13
    movs   doutd, ds0[2], ds0[3]               ; uniforms -> pa14..29
    movs   doutu, ds0[4], ds0[5], ds1[1]
    halt

glxgears needs 36 dwords, so it cannot use the one scheme that works. Its
program is 95 instructions, 28 temps, 36 uniform dwords / 40 limm refs - all
within every other limit.

**The secondary-bank path is implemented and correct, and still renders
nothing.** Verified: the compiler emits `USSE_SA` reads when
`vtx_uniform_pa_base` is 0 (`usse_cg.c:545-552`); the DOUTD control is
`81e0000f`, sixteen dwords at `ao=0`; the built program at heap `+0x500`
matches the vendor capture byte for byte

    data 20010480 81e0000f 00200014 44000000
    code 07030223 / 07042345 / af000000

the two-dword input-state record reaches the stream (`42001050 0c01e101`), and
the per-vertex program correctly drops its own uniform DMA. `SGX_VTX_ONE_LAUNCH`,
which suppresses the second DOUTU, changes nothing. `mat4fan` - which passes
with primary-bank uniforms - draws no geometry at all under `SGX_VTX_SA=1`.

Stall signatures differ between the two failing schemes, which is worth
keeping: limm gives `bif req 0x00000000, pds pc 0x0800406c`; the secondary bank
gives `bif req 0x00000004, pds pc 0x08004100`.

Ruled out by measurement for the limm failure: the limm patching (24 refs, 20
supplied, highest ref 19, **0 patched as zero**), the per-record vertex PDS copy
(`SGX_NO_VPDS_COPY=1` fails identically), output-slot padding (implemented and
verified emitting `mov.repeat4 o4, c48` before `emitvtx`; no change), and the
materialisation temps (they sit above the program's live values with a budget
check).

### The capacity question is closed (2026-08, measured)

glxgears' fixed-function vertex program reports 36 uniform dwords and the
limm patcher reports `40 refs, 40 supplied dwords, **highest ref 35**` - so it
genuinely reads dword 35 and no compaction of the block can help. The primary
bank cannot hold that under any arrangement: even with the MTE viewport freeing
record dwords 8..13 and the uniform base lowered from pa14 to pa8, the room is
24 dwords. So glxgears can only run on the part through limm or the secondary
bank; there is no third option and no way to shrink the requirement.

The secondary-bank route has been exhausted against the documented model. All
four candidates from the RE were applied and verified live in the emitted
stream - the block-size declaration corrected from 4 registers to n
(`0c01e101` -> `0c01e104`), the DOUTU repointed at a `nop.end` stub
(`00200014` -> `00230014`, word1 `0x04000000`, word2 cleared), the wrong
`ONE_LAUNCH` control removed, and the record spliced into the draw block in the
vendor's order (state pair, input-state, index list - a 9 dword block, dumped
and confirmed) - and `mat4fan` still draws nothing.

The finding that bounds it: **`SGX_TA_HALT=1` fails too.** With the input-state
program reduced to a bare HALT the program cannot be at fault, and neither can
its size declaration or its position, yet no geometry appears while the
primary-bank baseline passes. A valid `0x0001e100` record in the parameter
stream stops all rasterisation on this part for a reason outside the model we
have. What is still unknown and would explain it: a per-task
secondary-attribute allocation the kernel must program, or a field in the
`psb_ta_state` pair that has to agree with the record. Also unresolved and
relevant: the tree disagrees with itself on where the vertex task's temporary
count lives - `sgx_hwtcl_set_temps()` writes DOUTU word1 [31:27]
(`sgx_hwtcl.c:343-352`), `tools/isa-pds/pds_isa.c:922` puts it in word2 [3:0].
