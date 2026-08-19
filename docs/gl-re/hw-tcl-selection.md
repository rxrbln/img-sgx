# When the closed PowerVR driver picks hardware TCL over Mesa's software TNL

Copyright (C) 2026 Rene Rebe <rene@exactco.de>

Target: `upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/dri/psb_dri.so`
(ELF32 i386 DSO, local symbols stripped). Addresses are link-time virtual
addresses; for the first `PT_LOAD` (vaddr 0 … 0x2b1370) vaddr == file offset,
for the second (file 0x2b1b04 → vaddr 0x2b2b04) file offset = vaddr − 0x1000.
`_GLOBAL_OFFSET_TABLE_` = **0x2baff4**, so `disp(%ebx)` after
`call 1ead7; add $imm,%ebx` resolves to `0x2baff4 + disp`.

This document replaces the "not determined" parts of `vertex-pipeline.md` §1.1
and corrects the two-flag table in `scene-management.md`. Everything below is
static analysis only — no hardware was touched. Each claim is marked
**CONFIRMED**, **LIKELY** or **UNKNOWN**.

---

## 0. Method — the GLcontext layout is exactly reproducible

`psb_dri.so` links stock Mesa 7.4.0 (`mesa/src/mesa/main/version.h:31-33`), and
that source ships in the same tarball. Recompiling `mtypes.h` for i386 with the
tree's own `configs/linux-dri` `DEFINES` reproduces the binary's `GLcontext`
layout exactly:

```
gcc -m32 -std=c99 -D_POSIX_SOURCE -D_POSIX_C_SOURCE=199309L -D_SVID_SOURCE \
    -D_BSD_SOURCE -D_GNU_SOURCE -DPTHREADS -DUSE_EXTERNAL_DXTN_LIB=1 \
    -DIN_DRI_DRIVER -DGLX_DIRECT_RENDERING -DGLX_INDIRECT_RENDERING \
    -DHAVE_ALIAS -DHAVE_POSIX_MEMALIGN \
    -I mesa/src/mesa -I mesa/include -I mesa/src/mesa/main -g3 probe.c
gdb -batch -ex 'set max-value-size unlimited' \
    -ex 'ptype /ox struct __GLcontextRec' ./probe
```

gives

```
sizeof(GLcontext)                  = 0x13a88
offsetof(GLcontext, swtnl_context) = 0x13a78
```

and `0x13a78` is precisely the displacement stage 0 uses at `0x52dbd` to fetch
`TNL_CONTEXT(ctx)`. **CONFIRMED**: this is a bit-exact anchor — every other
offset in this document is read off the same dump, and every driver-private
field is one with offset ≥ `0x13a88`, i.e. past the end of `GLcontext`.

A second independent cross-check falls out of the extension tables (§5.2):
Mesa's `default_extensions[]` in `.data.rel.ro` stores
`offsetof(struct gl_extensions, X)` per entry, and it holds `0x0b` for
`GL_ARB_point_sprite` and `0x61` for `GL_NV_point_sprite`. With
`offsetof(GLcontext, Extensions) = 0xb74` that is `0xb7f` and `0xbd5` — the two
bytes tested at `0x52e52`/`0x52e5b`. **CONFIRMED**.

`TNLcontext` reproduces the same way (`tnl/t_context.h`):

```
offsetof(TNLcontext, vb)                 = 0x440
  vb.Size    +0x00 -> 0x440     vb.ObjPtr    +0x0c -> 0x44c
  vb.Count   +0x04 -> 0x444     vb.ClipPtr   +0x14 -> 0x454
  vb.Elts    +0x08 -> 0x448     vb.NdcPtr    +0x18 -> 0x458
  vb.AttribPtr[0] +0x74 -> 0x4b4   AttribPtr[16] +0xb4 -> 0x4f4
```

---

## 1. Stage 0 in full — `0x52da0`

Pipeline stage 0 of the driver's own `_tnl_run_pipeline` array
(`stage struct 0x2b45a4`, "Hardware Transforming, Clipping and Lighting").
`_tnl_run_pipeline` breaks out of the stage loop when `run()` returns
`GL_FALSE`, so **`GL_TRUE` = continue into Mesa's stages 1..9 (software),
`GL_FALSE` = the draw has already been submitted (hardware)**.

```
00052da0 <psb_hw_tcl_stage_run>:
  52da0: push %ebp / mov %esp,%ebp / sub $0x18,%esp        ; ctx at 0x8(%ebp)
  52daf: call 1ead7 ; add $0x268240,%ebx                   ; ebx = 0x2baff4 (GOT)
  52dba: mov  0x8(%ebp),%ecx                               ; ecx = ctx
  52dbd: mov  0x13a78(%ecx),%edi                           ; edi = ctx->swtnl_context

  ;; ---- entry gate on the two process-global latches -------------------
  52dc3: cmpl $0x0,0xf26c(%ebx)                            ; g_B  (.bss 0x2ca260)
  52dca: je   52de4
  52dcc: mov  -0x2c4(%ebx),%eax                            ; &g_hwtnl  (GOT 0x2bad30)
  52dd2: movl $0x1,(%eax)                                  ; *g_hwtnl = 1
  52dd8: movl $0x0,0xf26c(%ebx)                            ; g_B = 0
  52de2: jmp  52df8
  52de4: mov  $0x1,%edx                                    ; default return GL_TRUE
  52de9: mov  -0x2c4(%ebx),%eax
  52def: cmpl $0x0,(%eax)
  52df2: je   52f76                                        ; *g_hwtnl == 0 -> SOFTWARE, no re-eval

  ;; ---- preconditions --------------------------------------------------
  52df8: mov  %ecx,%esi                                    ; esi = ctx
  52dfa: cmpl $0x0,0xf268(%ebx)                            ; g_A  (.bss 0x2ca25c) sticky
  52e01: jne  52e49                                        ; latched -> straight to the filter
  52e03: cmpl $0x0,0x12510(%ecx)                           ; ctx->VertexProgram._Current
  52e0a: jne  52e49
  52e0c: cmpl $0x1387,0x444(%edi)                          ; tnl->vb.Count > 4999 ?
  52e16: ja   52e49
  ;; SOFT_A: no vertex program, small draw
  52e18: mov  -0x2c4(%ebx),%eax
  52e1e: movl $0x0,(%eax)                                  ; *g_hwtnl = 0
  52e24: movl $0x1,0xf26c(%ebx)                            ; g_B = 1  (re-evaluate next draw)
  52e2e: orl  $0x1000000,0x13aec(%ecx)                     ; psb->NewState |= _NEW_BUFFERS
  52e38: orl  $0x2,0x13af0(%ecx)                           ; psb->dirty |= 0x2
  52e3f: mov  $0x1,%edx
  52e44: jmp  52f76                                        ; return GL_TRUE

  ;; ---- the state filter ----------------------------------------------
  52e49: cmpb $0x0,0x9915(%ecx)      ; T1 ctx->Light.Model.TwoSide
  52e50: jne  52eb9                  ;      -> SOFT_B (terminal)
  52e52: cmpb $0x0,0xbd5(%ecx)       ; T2 ctx->Extensions.NV_point_sprite
  52e59: jne  52e64
  52e5b: cmpb $0x0,0xb7f(%ecx)       ; T3 ctx->Extensions.ARB_point_sprite
  52e62: je   52e6d
  52e64: cmpb $0x0,0xad09(%ecx)      ; T4 ctx->Point.PointSprite
  52e6b: jne  52eb9                  ;      -> SOFT_B (terminal)
  52e6d: cmpb $0x0,0xad33(%ecx)      ; T5 ctx->Polygon.StippleFlag
  52e74: jne  52f9e                  ;      -> SOFT_C (re-evaluating)
  52e7a: cmpb $0x0,0xab21(%ecx)      ; T6 ctx->Line.StippleFlag
  52e81: jne  52f9e                  ;      -> SOFT_C
  52e87: cmpb $0x0,0x13b7c(%esi)     ; T7 psb->meta_active
  52e8e: jne  52f85                  ;      -> HARDWARE
  52e94: cmpl $0x0,0x13bd8(%esi)     ; T8 psb->Fallback
  52e9b: jne  52f9e                  ;      -> SOFT_C
  52ea1: movzwl 0x13bc8(%esi),%eax   ; T9 psb->sw_prim_mask (u16)
  52ea8: test %eax,0x13bd4(%esi)     ;    & psb->prim_class_mask
  52eae: je   52f85                  ;      -> HARDWARE
  52eb4: jmp  52f9e                  ;      -> SOFT_C

  ;; SOFT_B — terminal software latch (note: g_B is NOT set)
  52eb9: mov  -0x2c4(%ebx),%eax
  52ebf: movl $0x0,(%eax)                                  ; *g_hwtnl = 0
  52ec5: orl  $0x1000000,0x13aec(%esi)
  52ecf: orl  $0x2,0x13af0(%esi)
  52ed6: mov  $0x1,%edx
  52edb: jmp  52f76                                        ; return GL_TRUE

  ;; HARDWARE
  52ee0: movl $0x1,0xf268(%ebx)                            ; g_A = 1  (only writer in the binary)
  52eea: movl $0x0,-0x10(%ebp)                             ; restore_vp = 0
  52ef1: mov  %esi,(%esp) ; call 2e864                     ; psb vertex-program state
  52ef9: mov  %esi,(%esp) ; call 2e7f2                     ; lazily alloc VS work object
  52f01: mov  %esi,(%esp) ; call 2ed23                     ; _mesa_load_state_parameters()
  52f09: mov  0x44c(%edi),%eax                             ; VB->ObjPtr
  52f0f: mov  %eax,0x4b4(%edi)                             ; VB->AttribPtr[0] = VB->ObjPtr
  52f15: movl $0x1,0x14104(%esi)                           ; three "hw vertex path" flags
  52f1f: movl $0x1,0x14108(%esi)
  52f29: movl $0x1,0x1410c(%esi)
  52f33: orl  $0x1000000,0x13aec(%esi)                     ; _NEW_BUFFERS
  52f3d: orl  $0x2,0x13af0(%esi)
  52f44: lea  0x440(%edi),%eax                             ; &tnl->vb
  52f4e: mov  0x13ba0(%esi),%eax                           ; psb->clip_context
  52f57: call 4626c                                        ; the hardware draw
  52f5c: mov  $0x0,%edx                                    ; return GL_FALSE
  52f61: cmpl $0x0,-0x10(%ebp)
  52f65: je   52f76
  52f67: movl $0x0,0x12510(%esi)                           ; restore _Current = NULL
  52f71: mov  $0x0,%edx

  52f76: mov  %edx,%eax ; ... ; ret

  ;; entry to the hardware branch
  52f85: movl $0x1,-0x10(%ebp)                             ; restore_vp = 1
  52f8c: cmpl $0x0,0x12510(%esi)                           ; a real VP bound?
  52f93: jne  52ee0                                        ;   yes -> also latch g_A
  52f99: jmp  52ef1                                        ;   no  -> do not latch

  ;; SOFT_C — software, but re-evaluate on the next draw
  52f9e: mov  -0x2c4(%ebx),%eax
  52fa4: movl $0x0,(%eax)                                  ; *g_hwtnl = 0
  52faa: movl $0x1,0xf26c(%ebx)                            ; g_B = 1
  52fb4: orl  $0x1000000,0x13aec(%esi)
  52fbe: orl  $0x2,0x13af0(%esi)
  52fc5: mov  $0x1,%edx
  52fca: jmp  52f76                                        ; return GL_TRUE
```

`0x13aec` is the driver's accumulated `NewState` in Mesa `_NEW_*` numbering —
`_NEW_BUFFERS` is `0x1000000` (`mtypes.h:2735`), and the meta-state
save/restore pair (§5.1) writes `_NEW_COLOR 0x20`, `_NEW_DEPTH 0x40`,
`_NEW_FOG 0x100`, `_NEW_HINT 0x200`, `_NEW_LIGHT 0x400`, `_NEW_LINE 0x800`,
`_NEW_POINT 0x2000`, `_NEW_POLYGON 0x4000`, `_NEW_SCISSOR 0x10000`,
`_NEW_STENCIL 0x20000`, `_NEW_TEXTURE 0x40000`, `_NEW_TRANSFORM 0x80000`,
`_NEW_VIEWPORT 0x100000`, `_NEW_PROGRAM 0x8000000` into the same word for the
matching groups. **CONFIRMED**. `0x13af0` is a driver-private dirty mask
(bit 0x1 "state group pointer changed", 0x2 set here, 0x4 when
`prim_class_mask` changes, 0x20 when `sw_prim_mask` changes, 0x40 when
`meta_active` changes); which emitter consumes bit 0x2 is **UNKNOWN**.

---

## 2. `ctx->[0x12510]` settled — it is `VertexProgram._Current`

### 2.1 The arithmetic

```
offsetof(GLcontext, VertexProgram)                     = 0x12508
offsetof(struct gl_vertex_program_state, Enabled)      = 0x000
offsetof(struct gl_vertex_program_state, _Enabled)     = 0x001
offsetof(struct gl_vertex_program_state, Current)      = 0x004
offsetof(struct gl_vertex_program_state, _Current)     = 0x008
offsetof(struct gl_vertex_program_state, _MaintainTnlProgram) = 0x90c
offsetof(struct gl_vertex_program_state, _TnlProgram)  = 0x910

  0x12508 + 0x008 = 0x12510   ->  ctx->VertexProgram._Current
  0x12508 + 0x910 = 0x12E18   ->  ctx->VertexProgram._TnlProgram
  0x12508 + 0x90c = 0x12E14   ->  ctx->VertexProgram._MaintainTnlProgram
```

So **the competing candidate `ctx+0x12E18` is `_TnlProgram`, not `_Current`;
`_Current` is `ctx+0x12510`.** **CONFIRMED** (bit-exact layout, §0).

### 2.2 Four independent corroborations in the binary

1. `0x5210b`: `lea 0x12508(%esi),%eax ; mov %eax,0x13ac8(%esi)` — the driver
   caches `&ctx->VertexProgram` in `psb+0x13ac8`. `psb_calculate_vertex_format`
   then reads `ctx->[0x13ac8]->[0x8]` at `0x2db50` as "the current vertex
   program object", i.e. `0x12508 + 8 = 0x12510`. Same field, two addressing
   forms.
2. `0x2ed23` (called from the hardware branch) does
   `_mesa_load_state_parameters(ctx, ctx->[0x13ac8]->[8]->[0x16c])`, and
   `offsetof(struct gl_program, Parameters) = 0x16c`. Only a
   `struct gl_vertex_program *` makes that dereference type-correct.
3. `0x2e88f` compares `ctx->[0x12510]` against `ctx->[0x12e18]` — the classic
   `_Current == _TnlProgram` ("this is the generated fixed-function program")
   test from `state.c`/`t_vp_build.c`.
4. `0x46215..0x4623e` is a driver-private reimplementation of the vertex half of
   Mesa's `update_program()` (`main/state.c:157`):

```
000461f8 <psb_update_ff_vertex_program>:
  46215: mov  0x12510(%esi),%edi              ; prev = ctx->VertexProgram._Current
  4621e: call _mesa_get_fixed_func_vertex_program
  46223: mov  %eax,0x12510(%esi)              ; ctx->VertexProgram._Current = ffvp
  46229: cmpb $0x0,0x12e14(%esi)              ; if (_MaintainTnlProgram)
  46232: mov  %eax,0x12e18(%esi)              ;     _TnlProgram = ffvp
  46238: mov  0x12510(%esi),%eax
  4623e: cmp  %edi,%eax
  46240: je   4625d
  46242: mov  0x1c4(%esi),%edx                ; ctx->Driver.BindProgram
  4624a: je   4625d
  46250: movl $0x8620,0x4(%esp)               ; GL_VERTEX_PROGRAM_ARB
  4625b: call *%edx
```

   `offsetof(dd_function_table, BindProgram) = 0x1c4` and `0x8620` is
   `GL_VERTEX_PROGRAM_ARB`. **CONFIRMED.**

### 2.3 What `_Current != NULL` actually means here

In stock Mesa `update_program()` sets `VertexProgram._Current` to, in priority
order, the linked GLSL vertex shader, the enabled ARB/NV vertex program, the
generated fixed-function program **if `_MaintainTnlProgram`**, else `NULL`.

`_MaintainTnlProgram` (`ctx+0x12e14`) is written in exactly one place in the
binary: `0x577d6`, inside `_mesa_initialize_context`, from
`getenv("MESA_TNL_PROG")` (string at `0x260d5b`). No driver code ever sets it.

Therefore, in normal operation:

> **`ctx->VertexProgram._Current != 0` ⟺ the application has a GLSL vertex
> shader linked-and-in-use, or `GL_VERTEX_PROGRAM_ARB`/`_NV` enabled with a
> program bound.** **CONFIRMED** (modulo `MESA_TNL_PROG=1` in the environment,
> which makes it always non-NULL).

The `0x52ee0`/`0x52f67` pair completes the picture. Entering the hardware branch
with `_Current == NULL` sets the stack flag `restore_vp = 1`; the first callee
(`0x2e864`) then does

```
  2e88f: mov  0x12510(%esi),%eax
  2e895: test %eax,%eax
  2e897: je   2e8a1                  ; _Current == NULL
  2e899: cmp  0x12e18(%esi),%eax
  2e89f: jne  2e8a9                  ; a real, non-generated program -> keep it
  2e8a1: call 34246                  ; -> 0x461f8: install the fixed-function VP
```

so a fixed-function program is manufactured for the draw, and `0x52f67` puts
`_Current` back to `NULL` afterwards. **CONFIRMED.** That is why the field
"behaves like a hardware vertex program is bound": on the hardware path it
temporarily *is* one, even for fixed-function geometry.

---

## 3. The other predicate fields

### 3.1 The six `GLcontext` bytes

| test | offset | arithmetic | GL state |
| --- | --- | --- | --- |
| T1 | `0x9915` | `Light 0x10c4` + `Model 0x8840` + `TwoSide 0x11` | `glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 1)` |
| T2 | `0x0bd5` | `Extensions 0xb74` + `0x61` | `ctx->Extensions.NV_point_sprite` |
| T3 | `0x0b7f` | `Extensions 0xb74` + `0x0b` | `ctx->Extensions.ARB_point_sprite` |
| T4 | `0xad09` | `Point 0xace8` + `0x21` | `glEnable(GL_POINT_SPRITE)` |
| T5 | `0xad33` | `Polygon 0xad24` + `0x0f` | `glEnable(GL_POLYGON_STIPPLE)` |
| T6 | `0xab21` | `Line 0xab20` + `0x01` | `glEnable(GL_LINE_STIPPLE)` |

All **CONFIRMED** by `ptype /ox`.

T2/T3 are capability bytes, not application state; they gate T4. Both are set
by this driver — `driInitExtensions` is called twice with two
`struct dri_extension` tables in `.data.rel.ro`:

* `0x2b33e0` (10 entries, from `0x37331`) contains `GL_ARB_point_sprite`;
* `0x2b3440` (43 entries, from `0x48587` and `0x48c9e`) contains
  `GL_NV_point_sprite`.

Both calls are unconditional in context creation. **CONFIRMED.** So T2 is
always true and the T2/T3/T4 group reduces to "is `GL_POINT_SPRITE` enabled".

### 3.2 `psb+0x13b7c` — driver meta-operation in progress

Byte. Written `1` at `0x528a4` (end of the "save GL state and install driver
defaults" routine `0x52670`) and `0` at `0x52189` (end of the matching restore
routine `0x51f88`). Its only caller pair is the function at `0x47a90`, whose
`__assert_fail` strings are `intel_clear_surface` / `intel_clears.c`
(`.rodata` `0x25a71b`, `0x25a704`). **CONFIRMED**: `0x13b7c != 0` means *the
driver is drawing its own full-screen clear quad*, and such a draw is sent to
hardware TCL unconditionally (T8/T9 are skipped).

`0x52670` also redirects the driver's state-group pointers
(`psb+0x13a90` … `0x13abc`) away from the real `GLcontext` attribute groups to
private defaults, and `0x51f88` restores them to `&ctx->Color 0xc40`,
`&ctx->Depth 0xff0`, `&ctx->Fog 0x106c`, `&ctx->Hint 0x10a0`,
`&ctx->Light 0x10c4`, `&ctx->Line 0xab20`, `&ctx->Point 0xace8`,
`&ctx->Polygon 0xad24`, `&ctx->Scissor 0xadc4`, `&ctx->Stencil 0xadd8`,
`&ctx->Texture 0xae38`, `&ctx->Transform 0xca0c`, `&ctx->Viewport 0xcaf8`,
`&ctx->VertexProgram 0x12508`, `&ctx->FragmentProgram 0x12e30`. **CONFIRMED**
(each `lea` matches an `offsetof` exactly).

### 3.3 `psb+0x13bd8` — the software-rasterisation fallback mask

Dword. `0x4814a` is the classic DRI `FALLBACK()` helper:

```
0004814a <psb_fallback>:
  48151: mov  0x13bd8(%esi),%ecx        ; old = psb->Fallback
  48157: cmpb $0x0,0x10(%ebp)           ; mode
  4815d: mov  0xc(%ebp),%eax ; or %ecx,%eax ; mov %eax,0x13bd8(%esi)   ; |= bit
  4816a: mov  0xc(%ebp),%eax ; not %eax ; and %ecx,%eax ; mov ...      ; &= ~bit
  48177: cmpl $0x0,0x13bd8(%esi)        ; transition 0 <-> non-0 ?
```

**CONFIRMED** as `psb->Fallback`. Observed bits: `0x80` set by the state-update
routine when `ctx->RenderMode != GL_RENDER` (`0x2bb00`, `0x13ad8` compared with
`0x1c00`) or when a bound texture is not renderable; bit `0x40` tested at
`0x47f7d`. A full bit inventory is **UNKNOWN** — only "any fallback bit set ⇒
no hardware TCL" matters here.

### 3.4 `psb+0x13bd4` — primitive classes present in this draw

Dword, written by the `vbo->draw_prims` wrapper at `0x48f05`:

```
  48f3b: movzbl (%esi),%eax                     ; prims[i].mode
  48f3e: mov  -0x60374(%ebx,%eax,4),%ecx        ; table at .rodata 0x25ac80
  48f45: mov  $0x1,%eax ; shl %cl,%eax ; or %eax,%edi
  ...                                           ; over all nr_prims
  48f5d: test $0x10,%edi                        ; any triangle-class prim?
  48f65: and  $0xffffffef,%edx
  48f6b: mov  0xad28(%ecx),%eax                 ; ctx->Polygon.FrontMode
         GL_POINT(0x1b00) -> |1 ; GL_LINE(0x1b01) -> |2 ; else |0x10
  48f90: mov  0xad2c(%ecx),%eax                 ; ctx->Polygon.BackMode
         GL_POINT -> |1 ; GL_LINE -> |2 ; else |0x10
  48fba: cmp / 48fc2: orl $0x4,0x13af0 / 48fc9: mov %eax,0x13bd4(%edx)
```

The shift table at `0x25ac80` is `{0,1,1,1,4,4,4,4,4,4}` for
`GL_POINTS … GL_POLYGON`, so the mask is **bit 0 = points, bit 1 = lines,
bit 4 = filled triangles**, with `glPolygonMode` folded in. **CONFIRMED.**

### 3.5 `psb+0x13bc8` — primitive classes that must use the software path

`GLushort`, written at `0x2bbc7` in the same state-update routine that computes
the fallback mask:

```
  2bb86: mov  0x13aac(%edi),%eax        ; the effective gl_polygon_attrib
  2bb8c: cmpb $0x1,0xf(%eax)            ; ->StippleFlag  (0xad24+0xf = 0xad33)
  2bb90: sbb %edx,%edx ; not %edx ; and $0x3f0,%edx      ; StippleFlag ? 0x3f0 : 0
  2bb9a: fld1 ; fcomps 0x430(%edi)      ; 1.0 vs ctx->Const.MaxLineWidthAA
  2bba5: jae  2bbb5
  2bba7: mov  0x13aa4(%edi),%eax ; cmpb $0x0,(%eax)      ; effective Line.SmoothFlag
  2bbb2: or   $0xe,%edx
  2bbb5: movzwl 0x13bc8(%edi),%eax ; cmp ; orl $0x20,0x13af0 ; mov %dx,0x13bc8(%edi)
```

The immediates are in *raw GL primitive-mode* numbering: `0x3f0` = bits 4..9 =
`GL_TRIANGLES … GL_POLYGON`, `0xe` = bits 1..3 = `GL_LINES`, `GL_LINE_LOOP`,
`GL_LINE_STRIP`. They line up with `0x13bd4`'s class representatives (bit 4 for
triangles, bit 1 for lines), which is why the `test` at `0x52ea8` works.
**LIKELY** (the numbering is inferred from the two immediates plus the shift
table; no string or assert names the field).

The AA-line term is **dead code**: `0x48b81` in context creation writes
`ctx->Const.MaxLineWidthAA = 1.0f` (`0x3f800000`; the same block writes
`MinLineWidth = MinLineWidthAA = 1.0`, `MaxLineWidth = 16.0`,
`MaxTextureMaxAnisotropy = 16.0`, `MinPointSize = 1.0`), so `1.0 <
MaxLineWidthAA` is never true. **CONFIRMED.** Hence `psb->sw_prim_mask` is
either `0` or `0x3f0`, driven solely by the effective polygon stipple flag.

Consequence: by the time T9 is reached, T5 has already rejected
`ctx->Polygon.StippleFlag != 0`, and inside a meta operation the effective
polygon attrib is the driver's own (stipple off) *and* T7 has already jumped to
hardware. **T9 therefore always passes in practice** — it is a belt-and-braces
re-check of a condition T5 already covers. **LIKELY** (follows from the two
CONFIRMED facts above; the only escape would be a state-update ordering where
`0x13bc8` is stale, which I did not rule out).

---

## 4. The decision table

Notation:

| symbol | location | meaning |
| --- | --- | --- |
| `F` | `0x2bb280` (`.data`, init `1`) | the hardware-TCL path flag, process-global |
| `A` | `0x2ca25c` (`.bss`) | sticky "an app vertex program has been seen" latch |
| `B` | `0x2ca260` (`.bss`) | "re-evaluate on the next draw" |
| `VP` | `ctx->VertexProgram._Current != NULL` | app vertex shader/program in effect |
| `N` | `tnl->vb.Count` | vertices in this draw |
| `META` | `psb+0x13b7c` | driver clear/meta draw in progress |
| `FB` | `psb+0x13bd8` | software fallback mask |

### 4.1 Entry gate (runs first, every draw)

| `B` | `F` | action |
| --- | --- | --- |
| ≠0 | — | `F ← 1`, `B ← 0`, fall through to §4.2 |
| 0 | 0 | **return `GL_TRUE` immediately — software, and no test is evaluated at all** |
| 0 | ≠0 | fall through to §4.2 |

### 4.2 Preconditions

| condition | result |
| --- | --- |
| `A ≠ 0` | go to the filter (§4.3) |
| `A = 0` and `VP` | go to the filter (§4.3) |
| `A = 0`, no `VP`, `N ≤ 4999` | **SOFT_A**: `F←0`, `B←1`, `GL_TRUE` |
| `A = 0`, no `VP`, `N > 4999` | go to the filter (§4.3) |

### 4.3 The filter

Evaluated in this order; the first match wins.

| # | condition | outcome |
| --- | --- | --- |
| T1 | `Light.Model.TwoSide` | **SOFT_B — terminal** |
| T2-4 | `(NV_point_sprite ∥ ARB_point_sprite)` and `Point.PointSprite` | **SOFT_B — terminal** |
| T5 | `Polygon.StippleFlag` | SOFT_C |
| T6 | `Line.StippleFlag` | SOFT_C |
| T7 | `META ≠ 0` | **HARDWARE** |
| T8 | `FB ≠ 0` | SOFT_C |
| T9 | `sw_prim_mask & prim_class_mask` | SOFT_C |
| — | otherwise | **HARDWARE** |

* **SOFT_B** (`0x52eb9`): `F ← 0`, `B` untouched (so `B` stays `0`), `GL_TRUE`.
* **SOFT_C** (`0x52f9e`): `F ← 0`, `B ← 1`, `GL_TRUE`.
* **HARDWARE** (`0x52f85`): if `VP` then `A ← 1`; run the VP state/constant
  setup; `VB->AttribPtr[_TNL_ATTRIB_POS] = VB->ObjPtr`; set
  `psb+0x14104/8/c = 1`; `call 0x4626c(psb->clip_context, &tnl->vb)`;
  restore `_Current = NULL` if it was NULL on entry; `GL_FALSE`.

### 4.4 In plain English

Hardware TCL runs for a draw when **all** of the following hold:

1. `INTEL_NO_HWTNL` is not in the environment, and the driver has not previously
   latched SOFT_B in this process;
2. either an application vertex program/shader is in effect, or the sticky latch
   `A` is already set, or the draw has **more than 4999 vertices**;
3. two-sided lighting is off;
4. `GL_POINT_SPRITE` is off;
5. polygon stipple and line stipple are off;
6. no software-rasterisation fallback is active
   (— or, overriding 5 and 6, the draw is the driver's own clear quad).

**CONFIRMED** except for the T9 reduction, which is **LIKELY** (§3.5).

---

## 5. The `A` latch

* `A` lives at `0x2ca25c` in `.bss` — i.e. it is **process-global, not
  per-context**, and zero at load. **CONFIRMED.**
* A full-binary scan for `0xf268(%<any pic base>)` yields exactly two sites:
  the test at `0x52dfa` and the store at `0x52ee0`. **Nothing ever clears it,
  and nothing else writes it.** **CONFIRMED.**
* `0x52ee0` is reached only from `0x52f93`, i.e. only when the hardware branch
  is entered with `ctx->VertexProgram._Current != NULL`. A hardware draw that
  merely used the manufactured fixed-function program (`_Current == NULL` on
  entry) does **not** set it. **CONFIRMED.**

Practical consequence: `A` is best read as *"this process has drawn at least
once with a real vertex shader bound"*. From then on the two preconditions in
§4.2 are bypassed and **every** draw — including small fixed-function ones —
goes through the state filter and can reach hardware TCL. Before that latch, an
application that never binds a vertex program alternates per draw: a batch of
> 4999 vertices takes hardware, the next batch of ≤ 4999 takes software.

`A` is **not** a "hardware forever" latch. It removes preconditions; the filter
still runs on every draw, and T1/T2-4 can still drop the process permanently
into software afterwards.

The genuinely irreversible transition is the other one: **SOFT_B leaves
`F = 0` and `B = 0`, and the entry gate then returns `GL_TRUE` on every
subsequent draw without evaluating anything.** Because `B` is written nowhere
outside stage 0 and `F` is written nowhere outside stage 0 and the
`INTEL_NO_HWTNL` check, this state is absorbing for the lifetime of the
process. Enabling two-sided lighting or point sprites once therefore disables
hardware TCL permanently — even after the state is turned off again, and
**across all GL contexts in the process**, since `F`, `A` and `B` are all
globals rather than context fields. **CONFIRMED** (by exhaustive scan of the
four displacements over the whole `.text`). Whether that is deliberate or a bug
is **UNKNOWN**; it looks like a bug.

---

## 6. `0x2bb280` and "the flag behind GOT slot `0x2bad30`" are the same variable

This corrects the two-row table in `scene-management.md` (§"Two vertex paths").

```
GOT base                              = 0x2baff4
direct form   0x28c(%ebx)             = 0x2baff4 + 0x28c = 0x2BB280
indirect form -0x2c4(%ebx)            = 0x2baff4 - 0x2c4 = 0x2BAD30   (a .got slot)
readelf -r    002bad30 R_386_RELATIVE
objdump -s -j .got   2bad24 ... 80b22b00   ->  *(0x2bad30) = 0x2BB280
```

**CONFIRMED**: the GOT slot at `0x2bad30` holds the address `0x2bb280`. There is
one `GLint`, not two. `.data` at `0x2bb280` reads `01 00 00 00`, so the initial
value is `1`.

Why two addressing forms for one object: the compiler emitted `@GOTOFF` in the
translation unit that defines it and `@GOT` in the others, and the static linker
resolved the `@GOT` slot to a plain `R_386_RELATIVE` because the symbol is not
exported (no `.dynsym` entry at `0x2bb280`). Consistent with a
`visibility("hidden")` definition. **LIKELY** — not load-bearing either way.

### 6.1 Every access site

| address | form | operation |
| --- | --- | --- |
| `0x485b8` | direct | `= 0` when `getenv("INTEL_NO_HWTNL")` (string `0x25a745`) |
| `0x486d2`, `0x48740`, `0x487ae`, `0x4881c`, `0x488e7` | direct | `cmpl $1` — sizes the seven context pools at creation |
| `0x52dd2` | indirect | `= 1` (entry gate, when `B` was set) |
| `0x52e1e`, `0x52ebf`, `0x52fa4` | indirect | `= 0` (the three software exits) |
| `0x26c17`, `0x28125`, `0x2926e`, `0x29e31`, `0x29e92`, `0x2be73`, `0x428e9` | indirect | read |
| `0x27a75` | indirect | `psb_scene_bufs_create` — five per-scene buffer sizes |
| `0x2db41` | indirect | `psb_calculate_vertex_format` — hardware vs software vertex layout |
| `0x37550` | indirect | `psbResetBuffer` — relocation BO `0xe8000` (1) / `0x40000` (0) |
| `0x3f8aa` | indirect | a buffer size, `0x11600` (1) / `0x10000` (0) |
| `0x45c04` | indirect | the same `0xe8000/0x40000` figure, for a `_mesa_printf` |

**CONFIRMED** by an exhaustive scan of both displacements. Only stage 0 and the
`getenv` write it.

### 6.2 What it selects

One variable with two jobs, sampled at different times:

* **Buffer sizing.** The five direct `cmpl $1` sites at context creation read it
  once, before any draw, so they see the initial `1` (or `0` under
  `INTEL_NO_HWTNL`). `psbResetBuffer` and `psb_scene_bufs_create` read it per
  reset/scene, so they see whatever the last draw left. The sizes are tabulated
  in `scene-management.md`; nothing in that table changes, only the claim that
  two variables are involved.
* **Vertex layout.** `psb_calculate_vertex_format` (`0x2daad`) takes its
  hardware branch only when

```
  2db41: mov  -0x2c4(%ebx),%eax ; cmpl $0x0,(%eax) ; je 2e24d   ; F == 0 -> software layout
  2db50: mov  0x13ac8(%esi),%eax ; mov 0x8(%eax),%eax           ; ctx->VertexProgram._Current
  2db59: test %eax,%eax ; je 2e24d                              ; NULL -> software layout
  2db61: cmpl $0x0,0x14104(%esi) ; je 2e720                     ; the flag stage 0 sets at 0x52f15
  2db6e: mov  0x1c(%eax),%edx                                   ; vp->Base.InputsRead (0x1c)
```

  — three conditions, not one. `psb+0x14104` is set to `1` only at `0x52f15`
  (the hardware branch) and cleared at `0x28151`, `0x37256`; its siblings
  `0x14108`/`0x1410c` are cleared at `0x2bca1`, `0x29e56`, `0x29eca`,
  `0x37260`, `0x3726a`. They are one-shot "the next emit must use the hardware
  vertex path" flags. **CONFIRMED.**

`INTEL_NO_HWTNL` therefore does three things at once: it forces the small pool
sizes, it forces the `EMIT_4F_VIEWPORT` software vertex layout, and — because
`F = 0` with `B = 0` hits the entry-gate short circuit on the very first draw —
it makes stage 0 return `GL_TRUE` forever without ever evaluating a predicate.

---

## 7. What the hardware branch actually does

`0x4626c` is the driver's own inlined equivalent of `clip_vb()`
(`mesa/src/mesa/clip/clip_context.c`), not a separate command builder:

```
  46288: call *0x8(%edx)                      ; clip->vtbl[2](clip->...)
  462a1: call clip_noop_set_hw_render         ; install the *no-op* primitive pipeline
  462af: ... clip->0x420 = clip->0x288 ; clip->0x42c = clip+0xfc ; clip->0x430 = clip->0x27c
  4633e: call vf_set_sources(clip->vf, VB->AttribPtr, 0)
  46363: call vf_emit_vertices(clip->vf, VB->Count, verts)
  463a9: call clip_prim_info(mode, &len, &first)
  463f5: call *0x10(render)                   ; render->set_prim(mode)
  ...    render->draw_indexed_prim(...)
```

So the hardware path reuses the same `vf`/`clip`/`pbr_*` back end as the
software path. The differences are: (a) `clip_noop_set_hw_render` means **no CPU
clipping, culling, polygon-mode expansion, wide lines, stipple or two-sided
lighting** — which is exactly why T1/T4/T5/T6 must veto it; (b) the vertex
layout is the `EMIT_4F` object-space one from `psb_calculate_vertex_format`'s
hardware branch, so the USSE vertex program performs the transform; (c) Mesa
pipeline stages 1..9 never run. **CONFIRMED** by the call targets, which are
un-mangled exported symbols.

---

## 8. Corrections to the existing notes

1. `scene-management.md`, "Two vertex paths, and they do change buffer sizing":
   the two table rows are **one** variable, `0x2bb280`, reached directly at
   `%ebx+0x28c` and through GOT slot `%ebx-0x2c4`. The sizing figures in that
   section are unaffected; the "second, per-draw flag" is the same `GLint`
   rewritten per draw by stage 0. The per-draw *driver context* flags are
   `psb+0x14104/0x14108/0x1410c`, which that section does not mention.

2. `vertex-pipeline.md` §1.1: `0x52f09` is
   `VB->AttribPtr[_TNL_ATTRIB_POS] = VB->ObjPtr`, not `AttribPtr[VF_ATTRIB_CLIP_POS]`.
   `offsetof(struct vertex_buffer, AttribPtr) = 0x74`, so `vb+0x74 = 0x4b4` is
   element **0**, and `VF_ATTRIB_CLIP_POS` (19) would be `vb+0xc0 = 0x500`.
   Stage 10 (`0x52ffb`) does the analogous `AttribPtr[0] = VB->NdcPtr`
   (`vb+0x18 = 0x458`), which is the right source for `EMIT_4F_VIEWPORT`.

3. `vertex-pipeline.md` §1.1: "The meaning of `ctx->[0x12510]` is not
   determined" — settled, §2 above. No run-time capture is needed.

4. `vertex-pipeline.md` §3.1: the hardware vertex-layout branch needs three
   conditions, not two — add `psb+0x14104 != 0`.

---

## 9. Open questions

* The bit inventory of `psb->Fallback` (`psb+0x13bd8`) beyond `0x40` and `0x80`.
  **UNKNOWN.**
* Which emitter consumes `psb+0x13af0` bit `0x2`, set on every stage-0 path
  change. **UNKNOWN.**
* Whether the `sw_prim_mask` (`psb+0x13bc8`) numbering really is raw GL
  primitive modes — inferred from `0x3f0`/`0xe` plus the `0x25ac80` shift table,
  not from any symbol. **LIKELY**, would be confirmed by any state-update path
  that writes a bit other than those two groups.
* Whether the global (rather than per-context) placement of `F`, `A` and `B` is
  intentional. It makes the SOFT_B latch leak across contexts and across
  unrelated drawables in one process. **UNKNOWN.**
* Why the driver reimplements the vertex half of `update_program()` at
  `0x461f8` instead of setting `_MaintainTnlProgram`. Most likely to avoid
  paying for the generated program on the software path, but **UNKNOWN**.
* Nothing here has been observed on hardware; the whole hardware-TCL branch at
  `0x4626c` remains uncaptured, as `vertex-pipeline.md` §1.1 notes. The cheapest
  way to exercise it from an application is a single `glDrawArrays` of more than
  4999 vertices with two-sided lighting, point sprites and both stipples off.
