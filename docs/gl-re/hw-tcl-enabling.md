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
