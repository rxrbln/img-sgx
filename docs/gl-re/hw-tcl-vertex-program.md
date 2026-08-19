# The hardware TCL vertex program path in `psb_dri.so`

Copyright (C) 2026 Rene Rebe <rene@exactco.de>

Target: `upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/dri/psb_dri.so`
— ELF32 i386, PIC, local symbols stripped. Everything below is disassembly I
ran (`objdump -d`), `.rodata` I dumped, or source shipped in the same tarball at
`../mesa/`. No hardware was touched; this is static analysis only.

Addresses are link-time virtual addresses. The first `PT_LOAD` covers
vaddr 0 .. 0x2B1370 with vaddr == file offset; the second maps file 0x2B1B04 to
vaddr 0x2B2B04. `_GLOBAL_OFFSET_TABLE_` = **0x2BAFF4**, so `lea -0xNNN(%ebx)`
names the object at `0x2BAFF4 - 0xNNN`.

Claims are marked **CONFIRMED** (read directly out of the disassembly or out of
a shipped source file that the disassembly matches instruction for instruction),
**LIKELY** (with the reasoning given) or **UNKNOWN**.

This document answers the question left open by `shader-compiler.md` §4.1, §7.1
and §12.3, and by `vertex-pipeline.md` §1.1: *does the closed driver ever
generate real USSE vertex arithmetic, and is the fixed-function vertex program
generator live on the hardware TCL path at 0x4626C?*

---

## 0. The answer

**Yes, and it is reachable from nowhere else.**

`psb_dri.so` contains Mesa's complete fixed-function vertex program generator
(`main/ffvertex_prog.c`, statically linked, not stubbed). The driver calls it
through **its own private copy of `_tnl_UpdateFixedFunctionProgram` at
0x461F8**, which is called from exactly one place, which is called from exactly
one place, which is the hardware branch of the software/hardware fork at
0x52DA0. The whole vertex compile chain —
`translateMesatoUniflexVP` → `psbCompileVPProgusc` → `PVRUniFlexCompileToHw` —
hangs off that single call site.

```
_tnl_run_pipeline 0xE17F9
  └─ stage 0 "Hardware Transforming, Clipping and Lighting"   run = 0x52DA0
       ├─ software branch (0x52E18)   → return GL_TRUE, Mesa stages 1..9 run
       └─ hardware branch  (0x52EF1)
            ├─ 0x52EF4  call 0x2E864   psb_state_vertprog.c: VP state atom
            │    ├─ 0x2E88F  if (!_Current || _Current == _TnlProgram)
            │    │    └─ 0x2E8A4  call 0x34246  (one-line thunk)
            │    │         └─ 0x3425E  call 0x461F8   psb's _tnl_UpdateFixedFunctionProgram
            │    │              └─ 0x4621E  call 0x79BF5
            │    │                   _mesa_get_fixed_func_vertex_program
            │    │                   → main/ffvertex_prog.c  ← THE GENERATOR
            │    ├─ 0x2EA84  position_invariant() (inlined) — ARB programs only
            │    └─ 0x2ECD1  call 0x34746
            │         ├─ 0x34814  psbSetupProgStateVP        0x34269
            │         ├─ 0x34830  translateMesatoUniflexVP   0x3441E
            │         └─ 0x3486A  psbCompileVPProgusc        0x34CE4
            │              └─ 0x34E67  PVRUniFlexCompileToHw 0x1C6B56
            ├─ 0x52EFC  call 0x2E7F2   allocate/refresh the VS state object
            ├─ 0x52F04  call 0x2ED23   _mesa_load_state_parameters(ctx, vp->Parameters)
            └─ 0x52F57  call 0x4626C   the hardware renderer
```

**CONFIRMED.** Call-site counts, from an exhaustive grep of the whole
disassembly:

| callee | call sites | where |
| --- | --- | --- |
| 0x2E864 (VP state atom) | **1** | 0x52EF4 — hardware branch of stage 0 |
| 0x34246 (thunk) | **1** | 0x2E8A4 — inside 0x2E864 |
| 0x461F8 (driver's ff-VP update) | **1** | 0x3425E — inside 0x34246 |
| 0x34746 (VP compile driver) | **1** | 0x2ECD1 — inside 0x2E864 |
| 0x4626C (hardware renderer) | **1** | 0x52F57 — hardware branch of stage 0 |

So the corollary is as strong as the answer itself:

> **On the software TNL path the vertex program is never compiled at all.**
> Not "compiled to a passthrough" — the compiler is not entered. The vertex USE
> code used on that path is emitted directly by `upload_vs_pds_primary`
> (0x40355), which allocates its own USE space at 0x403B2 and fills it without
> reference to any compiled program (**LIKELY**: I read the allocation and the
> emit loop, not every emitted word). That is why all 79 captured code buffers
> contain only `mov`, `emit`, `ptoff` and `nop`
> (`shader-compiler.md` §4.1): the 1677 instructions in the corpus are the
> *absence* of the compiler, not its output.

---

## 1. The fork at 0x52DA0, decoded completely

`vertex-pipeline.md` §1.1 gave the shape. Here it is with every predicate
resolved.

```
52da0 <psb_hw_tcl_stage_run>:
  52dbd  edi = TNL_CONTEXT(ctx)              ; ctx+0x13A78
  52dc3  if (g_B != 0) { *g_hwtnl = 1; g_B = 0; }        ; .bss ebx+0xF26C
  52de9  else if (*g_hwtnl == 0) return GL_TRUE;         ; .data 0x2BB280

  52dfa  if (g_A != 0)                     goto hw_checks   ; .bss ebx+0xF268
  52e03  if (ctx->VertexProgram._Current)  goto hw_checks   ; ctx+0x12510
  52e0c  if (tnl->vb.Count > 4999)         goto hw_checks   ; tnl+0x444
         /* SOFTWARE */
  52e18  *g_hwtnl = 0; g_B = 1;
         ctx->0x13AEC |= 0x01000000; ctx->0x13AF0 |= 0x02;
         return GL_TRUE

hw_checks:
  52e49  if (ctx->Light.Model.TwoSide)                    goto sw_sticky
  52e52  if ((ctx->Extensions.NV_point_sprite ||
              ctx->Extensions.ARB_point_sprite)
             && ctx->Point.PointSprite)                   goto sw_sticky
  52e6d  if (ctx->Polygon.StippleFlag)                    goto sw_retry
  52e7a  if (ctx->Line.StippleFlag)                       goto sw_retry
  52e87  if (ctx->0x13B7C)                                goto maybe_hw
  52e94  if (ctx->0x13BD8)                                goto sw_retry
  52ea1  if ((u16)ctx->0x13BC8 & ctx->0x13BD4)            goto sw_retry
         goto maybe_hw

sw_sticky:                                                ; 52EB9
  *g_hwtnl = 0;  /* g_B NOT set — stays software until something else sets it */
  dirty; return GL_TRUE

sw_retry:                                                 ; 52F9E
  *g_hwtnl = 0; g_B = 1;  dirty; return GL_TRUE

maybe_hw:                                                 ; 52F85
  clear_after = 1
  if (ctx->VertexProgram._Current) { g_A = 1; clear_after = 0; }   ; 52EE0
  ...
  call 0x2E864 / 0x2E7F2 / 0x2ED23
  vb.AttribPtr[VF_ATTRIB_CLIP_POS] = vb.ObjPtr            ; tnl+0x44C -> +0x4B4
  ctx->0x14104 = ctx->0x14108 = ctx->0x1410C = 1
  call 0x4626C(psb->0x13BA0, &tnl->vb)
  if (clear_after) ctx->VertexProgram._Current = 0        ; 52F67
  return GL_FALSE
```

### 1.1 The GLcontext fields, identified

All **CONFIRMED** against the shipped `mesa/src/mesa/main/mtypes.h` plus a
witness site in the binary:

| offset | field | witness |
| --- | --- | --- |
| ctx+0x9914 | `Light.Model.LocalViewer` | 0x79CE9, `make_state_key` |
| **ctx+0x9915** | **`Light.Model.TwoSide`** | 0x79CF9, `make_state_key` |
| ctx+0x9918 | `Light.Model.ColorControl` | 0x79CB9 compares `0x81FA` = `GL_SEPARATE_SPECULAR_COLOR` |
| ctx+0x99DC | `Light.Enabled` | 0x79CD8 |
| ctx+0x99EC/0x99F0 | `Light.ColorMaterialBitmask` / `ColorMaterialEnabled` | 0x79D09 |
| **ctx+0xAB21** | **`Line.StippleFlag`** | `_mesa_init_line` at 0x93BC0 writes `0xAB20=0, 0xAB21=0, 0xAB22=0xFFFF, 0xAB28=1.0f` — exactly `gl_line_attrib` |
| **ctx+0xAD09** | **`Point.PointSprite`** | `Point` base 0xACE8; `SpriteRMode` at +0x34 = 0xAD1C is written by `_mesa_PointParameterfv`'s `GL_POINT_SPRITE_R_MODE_NV` case (0x9F2CA, values 0/`GL_S`/`GL_R`) |
| **ctx+0xAD33** | **`Polygon.StippleFlag`** | `_mesa_set_enable` at 0x17688D, `_NEW_POLYGON` (0x4000) plus `_TriangleCaps` bit 0x40 |
| ctx+0xAD32 | `Polygon.SmoothFlag` | 0x176843, same function, `_TriangleCaps` bit 0x20 |
| **ctx+0xB7F** | **`Extensions.ARB_point_sprite`** | `_mesa_PointParameterfv` `GL_POINT_SPRITE_COORD_ORIGIN` case tests `ARB || NV` at 0x9F2F4/0x9F2FD |
| **ctx+0xBD5** | **`Extensions.NV_point_sprite`** | the `R_MODE_NV` case tests only this one, 0x9F23C |
| ctx+0x12509 | `VertexProgram._Enabled` | `update_program`, 0xA50D5 |
| ctx+0x1250C | `VertexProgram.Current` | 0xA50DE |
| **ctx+0x12510** | **`VertexProgram._Current`** | see §2.1 |
| **ctx+0x12E14** | **`VertexProgram._MaintainTnlProgram`** | 0x577D6, `getenv("MESA_TNL_PROG")` |
| **ctx+0x12E18** | **`VertexProgram._TnlProgram`** | see §2.1 |
| ctx+0x12E38 | `FragmentProgram._Current` | 0xAB9CC and 0x4F3D4 |
| ctx+0x13700 | `RenderMode` | 0x79C8F compares `0x1C01` = `GL_FEEDBACK` |
| ctx+0x13AC8 | `&ctx->VertexProgram` (= ctx+0x12508) | 0x4F3C2 `lea 0x12508(%eax)` |
| ctx+0x13ACC | `&ctx->FragmentProgram` (= ctx+0x12E30) | 0x4F3CE |

`ctx->0x13AC8->0x8` is therefore `ctx->VertexProgram._Current` — the indirection
`psb_state_vertprog.c` uses throughout.

### 1.2 The driver-private predicates

`ctx+0x13B7C` is set to 1 at 0x528A4 and cleared at 0x52189, in a matched pair
that also saves and restores `ctx->0x13AE4/0x13AE8` into `ctx->0x13B68/0x13B6C`
and stashes `ctx->FragmentProgram.Current` (0x12E34) into `ctx->0x13B74`. That
is a state push/pop around an internal driver operation (clear / copy blit) —
**LIKELY** "inside an internal meta operation"; when set, the remaining
predicates are skipped and the hardware path is taken.

`ctx+0x13BD4` is a primitive-class mask built at 0x48F8D from
`ctx->Polygon.FrontMode`/`BackMode` (`GL_POINT` 0x1B00 → bit 0, `GL_LINE` 0x1B01
→ bit 1, otherwise bit 4). `ctx+0x13BC8` (u16) is a mask of primitive classes
that require the software pipeline, built at 0x2BBB5 from
`ctx->0x13AAC->0xF != 1` (→ 0x3F0) and a line-width / `ctx->0x13AA4->0` test
(→ |= 0xE). The intersection test at 0x52EA1 rejects the hardware path when a
primitive class in use needs software emulation. Exact bit semantics
**UNKNOWN**; the *shape* — "software-required classes ∩ classes in use" — is
**LIKELY**.

`ctx+0x13BD8` is a flags word written at 0x48151..0x48177 and tested for bit
0x40 at 0x47F7D. **UNKNOWN**.

### 1.3 The two latches

* **`g_A` (`.bss`, `ebx+0xF268`)** is written in exactly one place, 0x52EE0,
  and never cleared. It is set the first time the stage is entered with
  `VertexProgram._Current != NULL`. From then on the `≤ 4999` test at 0x52E0C
  is bypassed permanently. **CONFIRMED** by grep: two references total, one
  compare and one store.

  > Consequence: **once an application has bound an `ARB_vertex_program` or a
  > GLSL vertex shader even once, every subsequent draw in that process takes
  > the hardware TCL path, including small fixed-function draws.** The 4999
  > threshold only protects a process that has never used a vertex program.

* **`g_B` (`ebx+0xF26C`)** forces `*g_hwtnl = 1` on the next entry, i.e. "retry
  the decision". Note that the two-sided-lighting and point-sprite rejections
  at 0x52EB9 do *not* set it, so those are sticky in the other direction until
  something else re-arms `*g_hwtnl`.

`*g_hwtnl` is the `GLint` at **0x2BB280** (resolved from the `R_386_RELATIVE`
relocation on GOT slot 0x2BAD30), initial value 1. It is also read by
`psb_calculate_vertex_format` (0x2DB41) and by
`upload_vs_pds_primary`/`_hw` selection (0x29E92).

---

## 2. The generator: 0x461F8

### 2.1 It is `_tnl_UpdateFixedFunctionProgram`, forked

Mesa's own copy is linked in and is at **0xF1C6C** (it carries the dynamic
symbol `_tnl_UpdateFixedFunctionProgram`). Side by side:

```
; Mesa, mesa/src/mesa/tnl/t_vp_build.c:41            ; the driver's fork
f1c6c: push %ebp                                     461f8: push %ebp
f1c86: edi = ctx                                     46212: esi = ctx
f1c89: esi = ctx->0x12510          ; _Current        46215: edi = ctx->0x12510      ; _Current
f1c8f: if (!esi) goto gen
f1c93: if (esi != ctx->0x12e18) goto out ; _TnlProgram
f1c9b: gen:
f1c9e: call _mesa_get_fixed_func_vertex_program      4621e: call _mesa_get_fixed_func_vertex_program
f1ca3: ctx->0x12e18 = eax          ; _TnlProgram     46223: ctx->0x12510 = eax      ; _Current
f1ca9: ctx->0x12510 = eax          ; _Current        46229: if (ctx->0x12e14)       ; _MaintainTnlProgram
f1caf: if (eax == esi) goto out                      46232:     ctx->0x12e18 = eax  ; _TnlProgram
f1cb3: edx = ctx->0x1c4            ; Driver.BindProgram 46238: if (ctx->0x12510 != edi)
f1cbd: edx(ctx, GL_VERTEX_PROGRAM_ARB, eax)          46242:   edx = ctx->0x1c4
                                                     4625b:   edx(ctx, 0x8620, eax)
```

`0x8620` is `GL_VERTEX_PROGRAM_ARB`. The two functions are the same routine;
the driver moved the `!_Current || _Current == _TnlProgram` guard out to its
call site (it is inlined at 0x2E88F) and made the `_TnlProgram` store
conditional on `_MaintainTnlProgram`. **CONFIRMED.**

This settles the field identification that `shader-compiler.md` §4.1 flagged as
unresolved. 0xF1C6C stores the *same* pointer into 0x12E18 and 0x12510, and
`update_program` in `_mesa_update_state_locked` does

```
a50af:  eax = shProg->VertexProgram                        ; shProg+0x1c
a50cb:  _mesa_reference_program(ctx, &ctx->0x12510, eax)   ; GLSL case
a50d5:  if (ctx->0x12509 /* _Enabled */)
a50de:      _mesa_reference_program(ctx, &ctx->0x12510, ctx->0x1250C /* Current */)
a50fc:  else if (ctx->0x12e14 /* _MaintainTnlProgram */) {
a5108:      _mesa_reference_program(ctx, &ctx->0x12510, _mesa_get_fixed_func_vertex_program(ctx));
a512d:      _mesa_reference_program(ctx, &ctx->0x12e18, ctx->0x12510);
a5141:  } else _mesa_reference_program(ctx, &ctx->0x12510, NULL);
```

which is `main/state.c:259-281` line for line.

> **CONFIRMED: `ctx+0x12510` is `VertexProgram._Current`, `ctx+0x12E18` is
> `VertexProgram._TnlProgram`.** The 0x100 discrepancy that blocked
> `shader-compiler.md` §4.1 is simply that `_Current` is not at
> `_MaintainTnlProgram - 0x804`; the two program blocks are laid out with the
> 128×vec4 parameter arrays between them and the arithmetic does not close.

### 2.2 Why the Mesa-native call sites are dead, and the driver's is not

`_mesa_get_fixed_func_vertex_program` (0x79BF5) has exactly three call sites:

| site | guard | live? |
| --- | --- | --- |
| 0xA5108 | `if (ctx->VertexProgram._MaintainTnlProgram)` | no |
| 0xF1C9E | reached only from 0xE18AE, guarded at 0xE18A2 by `if (ctx->VertexProgram._MaintainTnlProgram)` | no |
| **0x4621E** | **none** | **yes** |

`_MaintainTnlProgram` (ctx+0x12E14) is written in exactly **one** place —
0x577D6 in `_mesa_initialize_context`, from `getenv("MESA_TNL_PROG")`. The psb
driver never sets it (contrast `_MaintainTexEnvProgram` at ctx+0x1363C, which
the driver forces to 1 unconditionally at 0x48B22). **CONFIRMED** by grep: six
references to 0x12E14, five compares and one store.

The consequence is a clean division of labour and it is worth stating
explicitly, because it looks like dead code until you see it:

1. `_mesa_update_state` runs, `_Enabled` is false, `_MaintainTnlProgram` is
   false, so `update_program` takes the `else` at 0xA5141 and sets
   `VertexProgram._Current = NULL`.
2. `_tnl_run_pipeline` enters stage 0. `_Current` is NULL, so the `≤ 4999`
   test decides. Small draw → software, and *nothing further happens*.
3. Large draw (or `g_A` latched) → hardware branch. 0x2E864's inlined guard
   sees `_Current == NULL`, calls 0x461F8, and `ffvertex_prog.c` produces a
   real fixed-function vertex program which is installed as `_Current`.
4. After the draw, 0x52F67 sets `_Current` back to NULL, so the next draw
   re-evaluates the threshold.

`_mesa_get_fixed_func_vertex_program` keeps its own `state_key`-hashed program
cache (`ctx->VertexProgram.Cache`, `_mesa_search_program_cache` at
ffvertex_prog.c:1755), so step 3 is a hash lookup on all but the first draw of
a given GL state.

### 2.3 The corroborating call at 0x52F04

Immediately after the compile, the hardware branch calls 0x2ED23:

```
2ed23: eax = ctx->0x13AC8->0x8        ; VertexProgram._Current
2ed41: eax = vp->0x16C                ; gl_program.Parameters
2ed4e: call _mesa_load_state_parameters(ctx, params)     ; 0x10EB11
```

`_mesa_load_state_parameters` walks the program's parameter list and evaluates
every `PROGRAM_STATE_VAR` entry — the MVP matrix rows, light positions,
material colours, fog parameters, texgen planes — into the parameter storage
that `psb_ps_secondary.c`'s relocation table then DMAs into secondary
attributes. **This call exists only on the hardware path** (its psb call sites
are 0x2CC46, the fragment stage, and 0x2ED4E). A passthrough program has no
state parameters and would not need it. **CONFIRMED** that the hardware path
expects a program that consumes GL state.

---

## 3. What the generator emits

### 3.1 The compiled `ffvertex_prog.c` is the shipped source

The tarball ships `mesa/src/mesa/main/ffvertex_prog.c`. Three asserts in the
binary reference the file-name string at `.rodata` 0x271C34 and carry line
numbers:

| call site | line | shipped source at that line |
| --- | --- | --- |
| 0x79C37 | 192 (0xC0) | `assert(fp);` in `make_state_key` |
| 0x761FD | 621 (0x26D) | `assert((GLint) p->program->Base.NumInstructions <= p->max_inst);` in `emit_op3fn` |
| 0x76CD4 | 865 (0x361) | `assert(normal.file == PROGRAM_TEMPORARY);` in `get_transformed_normal` |

and the function-name strings that follow at 0x271CF8 onwards are the complete
static inventory of that file: `make_state_key`, `build_tnl_program`,
`emit_transpose_matrix_transform_vec4`, `build_lighting`,
`get_transformed_normal`, `emit_matrix_transform_vec3`, `get_scenecolor`,
`make_temp`, `calculate_light_attenuation`, `emit_normalize_vec3`,
`get_lightprod`, `emit_degenerate…`. Nothing is stubbed out.

**CONFIRMED: the shipped `ffvertex_prog.c` is authoritative for what the
hardware path generates.** That is a large win — the generator does not have to
be reversed, only located.

### 3.2 Mesa opcode numbering, as this binary was built

Two call sites in `emit_transpose_matrix_transform_vec4` (0x76364) pass the
opcode in `%edx` and the `__LINE__` on the stack:

```
763e3:  mov $0x2c,%edx ;  ... $0x2ce = 718 ... ; call 761bc   -> ffvertex_prog.c:718 OPCODE_MUL
76431:  mov $0x28,%edx ;  ... $0x2cf = 719 ... ; call 761bc   -> ffvertex_prog.c:719 OPCODE_MAD
79b91:  mov $0x2b,%edx ;  ... $0x670 = 1648 .. ; call 761bc   -> ffvertex_prog.c:1648 OPCODE_MOV
79bcf:  mov $0x19,%edx ;  ... $0x69b = 1691 .. ; call 761bc   -> ffvertex_prog.c:1691 OPCODE_END
```

so **`OPCODE_MUL = 0x2C`, `OPCODE_MAD = 0x28`, `OPCODE_MOV = 0x2B`,
`OPCODE_END = 0x19`**. That is the shipped `shader/prog_instruction.h` enum
*with `OPCODE_INT` commented out* — the header ships it as
`//   OPCODE_INT,`, and with that entry excluded the enum has 93 opcodes plus
`MAX_OPCODE`, which is exactly the 93-entry `.bss` dispatch table at 0x2C9E20
that `shader-compiler.md` §6.3 found. **CONFIRMED.**

The values the fixed-function generator can emit:

| Mesa opcode | value | | Mesa opcode | value |
| --- | --- | --- | --- | --- |
| `ABS` | 0x01 | | `MAX` | 0x29 |
| `ADD` | 0x02 | | `MIN` | 0x2A |
| `DP3` | 0x14 | | `MOV` | 0x2B |
| `DP4` | 0x15 | | `MUL` | 0x2C |
| `END` | 0x19 | | `NRM3` | 0x32 |
| `EX2` | 0x1D | | `POW` | 0x39 |
| `LIT` | 0x25 | | `RCP` | 0x3E |
| `MAD` | 0x28 | | `RSQ` | 0x41 |
| | | | `SLT` | 0x49 |
| | | | `SUB` | 0x4D |

Every one of these falls in 8..83, the range that `mesaInstToUF` (0x31381)
dispatches through the 76-case hand-written jump table at `.rodata` 0x258CBC —
so the whole fixed-function opcode set is covered by the translator's explicit
cases, not by the `.bss` fallback table. `ABS` (1) and `ADD` (2) go through the
table's opcode field, and `shader-compiler.md` §6.3 already reads those as
UniFlex `0x17` and `0x00`.

> **Minor correction to `shader-compiler.md` §6.3.** Its table row
> "`OPCODE_TXP_NV` (85) → 0x0E" is off by one: with `OPCODE_INT` excluded,
> index 84 is `OPCODE_TXP_NV` and index 85 is `OPCODE_TRUNC`. The `XPD` (92)
> row is correct.

### 3.3 A plain modelview-projection transform

`build_tnl_program` (ffvertex_prog.c:1652) starts with `build_hpos`
(ffvertex_prog.c:873). `PREFER_DP4` is `0` in this tree (ffvertex_prog.c:319),
so it takes the **transposed** branch:

```c
register_matrix_param5(p, STATE_MVP_MATRIX, 0, 0, 3, STATE_MATRIX_TRANSPOSE, mvp);
emit_transpose_matrix_transform_vec4(p, hpos, mvp, pos);
```

which expands (ffvertex_prog.c:706-726) to four instructions:

```
MUL  tmp,             vertex.position.xxxx, state.matrix.mvp.transpose.row[0]
MAD  tmp,             vertex.position.yyyy, state.matrix.mvp.transpose.row[1], tmp
MAD  tmp,             vertex.position.zzzz, state.matrix.mvp.transpose.row[2], tmp
MAD  result.position, vertex.position.wwww, state.matrix.mvp.transpose.row[3], tmp
```

Confirmed in the binary at 0x78252-0x78290: `register_matrix_param5` is called
with `%edx = 0x71` (`STATE_MVP_MATRIX` = 113) and the fifth argument
`0x76` (`STATE_MATRIX_TRANSPOSE` = 118), then
`emit_transpose_matrix_transform_vec4` at 0x76364. The equivalent modelview
call for eye-space lighting is at 0x76673 with `%edx = 0x6F`
(`STATE_MODELVIEW_MATRIX` = 111).

For the minimal case — `glDrawArrays` of a large `GL_TRIANGLES` batch with
colour, no lighting, no textures, no fog — `build_tnl_program` then adds
`emit_passthrough(VERT_ATTRIB_COLOR0, VERT_RESULT_COL0)` (one `MOV`) and
`OPCODE_END`. **Six Mesa instructions, four of them arithmetic, consuming
sixteen state-parameter floats.**

### 3.4 How lighting, texgen and fog change it

All from the shipped source; the binary matches, so these are **CONFIRMED** as
the code that runs, though I did not walk every emitter in disassembly.

| feature | function | what it adds |
| --- | --- | --- |
| eye-space position (needed by lighting, texgen `EYE_LINEAR`/`SPHERE_MAP`, and depth fog) | `get_eye_position`, :765 | another `MUL` + 3 `MAD` against `state.matrix.modelview.transpose`, into a reserved temp |
| normal transform | `get_transformed_normal`, :824 | `emit_matrix_transform_vec3` (:728) = 3 `DP3` against `state.matrix.modelview.invtrans` rows 0..2; plus one `MUL` by `STATE_NORMAL_SCALE` if `rescale_normals`; plus `emit_normalize_vec3` (:739) = `DP3` + `RSQ` + `MUL` if `normalize`. The one-instruction `NRM3` alternative is `#if 0`'d out at :743, so **`NRM3` is never emitted** despite appearing in the opcode census |
| lighting | `build_lighting`, :1064 | `MOV`×6, `MAD`×6, `ADD`×5, `DP3`×4, `LIT`×4, `MUL`×3, `SUB`×3, `RSQ`×1 across its branches: `DP3` for the diffuse and specular dot products, `LIT` for the shininess curve, `MAD`/`ADD` accumulation into `result.color`, a second accumulator chain for `result.backcolor` when `light_twoside` |
| light attenuation / spot cutoff | `calculate_light_attenuation`, :982 | `RCP`×3, `MUL`×3, `DP3`×2, `SLT`×2, `POW`×1, `MAX`×1 |
| fog | `build_fog`, :1358 | `ABS`; then `MAD`+`MAX`+`MIN` (linear), or `MUL`+`EX2` (exp), or `MUL`+`MUL`+`EX2` (exp2), against `STATE_FOG_PARAMS_OPTIMIZED` |
| texgen / texture matrix | `build_texture_transform`, :1478 | per unit and per channel: one `DP4` against `STATE_TEXGEN` object or eye plane for `OBJECT_LINEAR`/`EYE_LINEAR` (:1519, :1529); `MOV` for `NORMAL_MAP` and for untouched channels; `build_sphere_texgen` / `build_reflect_texgen` for the other two modes. When the texture matrix is not identity, `emit_transpose_matrix_transform_vec4` (`MUL` + 3 `MAD`) against `state.matrix.texture[i].transpose` |
| attenuated point size | `build_atten_pointsize`, :1595 | `MAD`×2, `MUL`×2, `ABS`, `RSQ`, `MAX`, `MIN`, `MOV` against `STATE_POINT_SIZE` and `STATE_POINT_ATTENUATION` |

Whole-file opcode census of `ffvertex_prog.c` (source occurrences, not dynamic
counts): `MUL` ×16, `MAD` ×16, `MOV` ×13, `DP3` ×13, `ADD` ×8, `DP4` ×7,
`RSQ` ×4, `LIT` ×4, `RCP` ×3, `MAX` ×3, `SUB` ×3, `ABS` ×3, `SLT` ×2, `MIN` ×2,
`EX2` ×2, `NRM3` ×1 (unreachable, see above), `POW` ×1, `END` ×1.

Note the two features that are **not** in the vertex program even here:
clipping (the `clip/` module does it on the CPU, and the hardware path still
sets `vb.AttribPtr[VF_ATTRIB_CLIP_POS] = vb.ObjPtr` at 0x52F09 before calling
0x4626C) and the viewport transform, which on the hardware path is *not*
applied by `vf` — §3.1 of `vertex-pipeline.md` shows position emitted as
`EMIT_4F` rather than `EMIT_4F_VIEWPORT`, so the viewport must be applied by
the MTE. That last point is stated as **UNKNOWN** below.

### 3.5 What that becomes in USSE

`shader-compiler.md` §7.3 measured the reference compiler on exactly this
shape — `gl_Position = uMVP * aPos` — and got, disassembled by this project's
`usse-dis`:

```
0: 0xFA10000000010404  smlsi #0, #1, #4, #4, incrementmode, ...
1: 0x10A83205F000050B  fddp.skipinv.repeat4 o0, i1, pa0, sa10, sa11
2: 0x38980605F020060D  efo.skipinv o1= i1, i0=m0, i1=m1, a0=m0+m1, a1=i1+i0,
                                   m0=src0*src1, m1=src0*src2, pa0, sa12, sa13
3: 0x38820604FFC04811  efo.skipinv i2= i0, ... pa1, sa16, sa17
4: 0x38820604FFC08A15  efo.skipinv i2= i0, ... pa2, sa20, sa21
5: 0x38A20205F040CC19  efo.skipinv o2= a0, ... pa3, sa24, sa25
6: 0x28831001E0600080  mov.skipinv o3, i1
```

The mnemonics are `SMLSI`, `DDP`, `EFO` and the `MOV` form, all in
`tools/isa-usse/README.md` §1.5's decoded set; `EFO`'s routing fields are §2.5
there. `fddp` is USSE `DDP` (double dot product), not a separate opcode. The
sixteen matrix scalars land in secondary attributes `sa10..sa25`, which is
exactly the destination that `psbCompileVPProgusc`'s constant-to-SA relocation
table (`shader-compiler.md` §8.3, result+0x1D4 / +0x1E0) describes and that
`psb_ps_secondary.c : emit_saconsts` turns into a PDS `DOUTD` program.

So the expected shape of a compiled fixed-function vertex program on this part
is **one `smlsi` + one `fddp.repeat4` + four `efo` + a `mov`** for the position
alone, with the lighting and texgen chains layered on top. That is precisely
what a capture of a >4999-vertex draw should show, and none of it can appear in
the existing corpus.

---

## 4. `position_invariant` is `MUL`/`MAD`, not `DP4`

`shader-compiler.md` §7.1b and `vertex-pipeline.md` §2 both read the four
instructions that `psb_state_vertprog.c`'s `position_invariant` (inlined at
0x2EA84) prepends as `DP4`. Reading the opcode literals directly:

```
2ea84:  if (!vp->0x11D9) return;                    ; IsPositionInvariant
2ea91:  state[5] = { 0x71, 0, 0, 0, 0x76 }          ; STATE_MVP_MATRIX, .., STATE_MATRIX_TRANSPOSE
2eab4:  params = vp->0x16C
2eac9:  newinsts = _mesa_alloc_instructions(vp->NumInstructions + 4)
2eae4:  _mesa_init_instructions(newinsts, n)
2eaf7:  for (i = 0; i < 4; i++) {
2eafd:      state[2] = state[3] = i                 ; row index, twice
2eb13:      p = _mesa_add_state_reference(params, state)
2eb1a:      if (i == 0)  inst->Opcode = 0x2C        ; OPCODE_MUL
2eb3f:      else         inst->Opcode = 0x28        ; OPCODE_MAD
2eb5a:      DstReg.File = (i == 3) ? 5 : 0          ; PROGRAM_OUTPUT : PROGRAM_TEMPORARY
2eb6d:      DstReg.Index = 0                        ; VERT_RESULT_HPOS / temp 0
2eb73:      DstReg.WriteMask = 0xF, CondMask = 8    ; XYZW, COND_TR
2eb8a:      SrcReg[0].File = 3                      ; PROGRAM_STATE_VAR
2eb97:      SrcReg[0].Index = p
2ebb5:      SrcReg[0].Swizzle = 0x688               ; SWIZZLE_NOOP
2ebc1:      SrcReg[1].File = 4, Index = 0           ; PROGRAM_INPUT, VERT_ATTRIB_POS
2ebd0:      SrcReg[1].Swizzle = i|i<<3|i<<6|i<<9    ; replicate component i
2ebff:      if (i > 0) SrcReg[2] = { File 0, Index 0, Swizzle 0x688 }   ; temp 0
2ec20:      inst += 0x40
        }
2ec4c:  _mesa_copy_instructions(newinsts + 4, vp->Instructions, vp->NumInstructions)
2ec80:  assert(last->Opcode == 0x19 /* OPCODE_END */)
```

Field offsets are from the shipped `prog_instruction.h` with
`FEATURE_MESA_program_debug` on: `Opcode` +0x00, `StringPos` (GLshort) +0x04,
`Data` +0x08, `SrcReg[0..2]` +0x0C/+0x14/+0x1C, `DstReg` +0x24, size 0x40.
`INST_INDEX_BITS` is 10, so a source packs `File[3:0]`, `Index[14:4]`,
`Swizzle[26:15]`, `RelAddr[27]`, `NegateBase[31:28]` — which is why the
`and $0xf8007fff ; or $0x3440000` at 0x2EBB0 writes `0x688` (`SWIZZLE_NOOP`)
into bits [26:15], and why `andw $0xc00f` at 0x2EB6D clears a destination
`Index` and `movl … or $0x3c000` writes `WriteMask = 0xF` into bits [17:14].

So the emitted sequence is

```
MUL  tmp0,             state.matrix.mvp.transpose.row[0], vertex.position.xxxx
MAD  tmp0,             state.matrix.mvp.transpose.row[1], vertex.position.yyyy, tmp0
MAD  tmp0,             state.matrix.mvp.transpose.row[2], vertex.position.zzzz, tmp0
MAD  result.position,  state.matrix.mvp.transpose.row[3], vertex.position.wwww, tmp0
```

i.e. the driver reimplemented `OPTION ARB_position_invariant` in the same
transposed `MUL`+3×`MAD` form that `ffvertex_prog.c` uses, **not** in the
`DP4` form that Mesa's own `shader/programopt.c : _mesa_insert_mvp_code` uses
(that one emits four `OPCODE_DP4` against untransposed rows, programopt.c:90).
The operand order is also swapped relative to `ffvertex_prog.c` — matrix row in
`SrcReg[0]`, replicated position component in `SrcReg[1]` — which is
arithmetically identical. **CONFIRMED.**

Two further corrections follow from the same reading:

* The state token is `{STATE_MVP_MATRIX, 0, i, i, STATE_MATRIX_TRANSPOSE}`,
  not `{0x71, i, i, 0, 0x76}`.
* **Neither 0x71 nor 0x76 is a driver-added `gl_state_index`.** The shipped
  `shader/prog_statevars.h` enum starts at `STATE_MATERIAL = 100`, so
  **113 = `STATE_MVP_MATRIX`** and **118 = `STATE_MATRIX_TRANSPOSE`**, both
  stock. By the same count the token **109 = `STATE_POINT_SIZE`**, which
  confirms `shader-compiler.md` §7.2's inference that the first synthetic
  instruction appended at `OPCODE_END` is the point-size fallback: it reads
  `state.point.size` and writes one channel (mask 1) of a vertex output.
  `shader-compiler.md` §7.1b/§7.2 called both tokens "driver-added"; they are
  not, and the open question in §12.3 about them is closed.

---

## 5. Where the compiled code buffer goes

### 5.1 The result record

`psbCompileVPProgusc` (0x34CE4) copies out of the 0x4E0-byte `UNIFLEX_HW`
result at 0x34EBB..0x34F6E:

| cached node | `uf_hw` | meaning |
| --- | --- | --- |
| **+0xA8** | +0x0C | **pointer to the USSE instruction array** |
| **+0xAC** | +0x04 | **instruction count** (8 bytes each) |
| +0xB0 | +0x10 | |
| +0xB4 | +0x24 | consumed as `obj+0x74` by the VS state object |
| +0xB8 | +0x00 | |
| +0xBC | +0x20 | |
| +0xC0 | +0x2C | descriptor count |
| +0x1C0/+0x1C4/+0x1C8 | +0x1C/+0x14/+0x28 | vertex-only |
| +0x1D4 | +0x420 | number of constants relocated into secondary attributes |

The +0xA8/+0xAC identification is **CONFIRMED** from two independent consumers
that memcpy `node->0xAC * 8` bytes from `node->0xA8`: the vertex uploader at
0x425AE and the fragment uploader at 0x26540. Eight bytes per element is one
USSE instruction word. This resolves the blank rows in `shader-compiler.md`
§8.3 for +0xA8 and +0xAC; the guess there that +0xB8 is "the USSE instruction
array" should be dropped.

### 5.2 The VS state object — 0x2E7F2 / 0x2E72C

Stage 0 calls 0x2E7F2 right after the compile. It hangs a 0x88-byte object off
the compiled node (`node+0x0C`), back-links `obj+0x20 = node`, publishes it as
`ctx->0x14118`, and fills it via 0x2E72C:

```
2e743:  buf = malloc(0x400)                 ; a 0x80-instruction USSE emitter
2e771:  obj->0x20 = node
2e77d:  obj->0x74 = node->0xB4
2e78e:  obj->0x6F = obj->0x71 = node->0x1D8 + 1
2e7b4:  call 0x3FD16(ctx, obj, &emitter)    ; emit USSE  (psb_state_mteusse.c)
2e7c5:  obj->0x84 = node->0x1D4 + 1
2e7d9:  call 0x40125(ctx, obj, &emitter)    ; emit USSE
2e7e1:  obj->0x78 = buf                     ; MTE / emit epilogue code
2e7e7:  obj->0x6C = emitter.count
```

### 5.3 `upload_vs_pds_primary_hw` — 0x4252D

Selected at 0x29E92 by `if (*g_hwtnl && ctx->0x1410C)`, where `ctx->0x1410C` is
set to 1 only at 0x52F29, in the hardware branch. The alternative is the
software-path uploader at 0x40355 — `psb_vs.c`'s `upload_vs_pds_primary`, whose
own assert is at 0x40570 and which has `use_set_rcnt` inlined into it (that
helper's assert, `psb_vs.c:169`, is at 0x403ED inside the same body).
**CONFIRMED**: `upload_vs_pds_primary_hw` is unreachable on the software path.

```
42556:  obj  = ctx->0x14118
4255c:  node = obj->0x20
42577:  n = ((obj->0x6C + node->0xAC + 1) & ~1) + 0x0A      ; instructions
4258e:  alloc USE code space, n instructions                 ; 0x30FFD
425AE:  memcpy(use,                    node->0xA8, node->0xAC * 8)   ; compiled VP
425F1:  memcpy(use + node->0xAC * 8,   obj->0x78,  obj->0x6C  * 8)   ; MTE epilogue
42646:  build PDS data segment                               ; 0x30A09 / 0x30FB7
42675:  alloc 0xC0 bytes of PDS program space, align 0x20     ; 0x38762
4282F:  relocate                                             ; 0x3A82C
```

The PDS primary program it writes (words at `pds+0x30` onwards) decodes with
this project's own `tools/isa-pds/pds-dis`:

```
0x67800070   mul   ds1[48], ir0.l, ds1[0].l
0x2f030343   movsa doutd, ds0[0], ds0[1], ds1[48], ds1[48]
0x2f070343   movsa doutd, ds0[2], ds0[3], ds1[48], ds1[48]   ; only when 2 DMA descriptors
0x030803e5   (if0) movs doutu, ds0[4], ds0[5], ds1[1], ds1[1]
0xaf000000   halt
```

— index × stride, one or two `DOUTD` bursts that pull the vertex record into
the primary-attribute bank, then `DOUTU` to launch the USSE program at the
address the three-relocation `USE_REG`/`USE_OFFSET` triple patched in. That is
the same PDS shape `tools/xpsb-open/` verified on silicon.

> **So the layout of the vertex USE code buffer on the hardware path is:
> `[ compiled vertex program ] ++ [ MTE / emit epilogue ] ++ 10 spare
> instructions`, padded to an even instruction count, in a single allocation,
> entered at offset 0 by the PDS `DOUTU`.** The epilogue is the `emitvtx` /
> `emitst` sequence that the software path uses on its own; on the hardware
> path it is appended after real arithmetic instead of after a `mov.repeatN`.

---

## 6. Reachability summary

| producer | Mesa opcodes it can emit | reachable from software TNL? | reachable from hardware TCL? |
| --- | --- | --- | --- |
| `main/ffvertex_prog.c` via 0x461F8 | `MUL MAD DP3 DP4 MOV ADD SUB RSQ RCP LIT MAX MIN ABS SLT EX2 NRM3 POW END` | **no** — only call site is 0x4621E, under 0x2E864 | **yes** |
| `main/ffvertex_prog.c` via 0xA5108 / 0xF1C9E | same | no (`_MaintainTnlProgram` never set) | no |
| app `ARB_vertex_program` / GLSL VS | anything | no — `_Current != 0` forces the hardware branch at 0x52E03 | **yes, always** |
| `position_invariant` prologue, 0x2EA84 | `MUL MAD` | no — inside 0x2E864 | yes, when `vp->IsPositionInvariant` |
| `translateMesatoUniflexVP` epilogue, 0x344D0 / 0x3457C | UniFlex 0x48 ×2 | no — inside 0x34746 | yes |
| software-path vertex program | none — no program is compiled | — | — |

The single sentence version: **`PVRUniFlexCompileToHw` is never invoked for a
vertex program except from the hardware TCL path.**

---

## 7. Corrections to the existing documents

1. `shader-compiler.md` §4.1's open question — "which of `ctx+0x12510` /
   `ctx+0x12E18` is `_Current`" — is settled: **0x12510 is `_Current`, 0x12E18
   is `_TnlProgram`** (§2.1 here).
2. `shader-compiler.md` §12.3's "whether fixed-function vertex programs are
   compiled on the hardware TCL path" is settled **affirmatively**, statically,
   without a capture (§0, §2).
3. `shader-compiler.md` §7.1b and `vertex-pipeline.md` §2 read
   `position_invariant`'s four instructions as `DP4`. They are one `MUL` and
   three `MAD` against the *transposed* MVP (§4).
4. `shader-compiler.md` §7.1b/§7.2 call `gl_state_index` 113, 118 and 109
   "driver-added extensions to Mesa's state-parameter enumeration". They are
   stock `STATE_MVP_MATRIX`, `STATE_MATRIX_TRANSPOSE` and `STATE_POINT_SIZE`;
   the enum starts at 100 (§4).
5. `shader-compiler.md` §8.3 leaves node+0xA8/+0xAC blank and guesses +0xB8 is
   the USSE array. **+0xA8 is the USSE instruction pointer and +0xAC the
   instruction count** (§5.1).
6. `shader-compiler.md` §6.3's opcode table row `OPCODE_TXP_NV (85)` is off by
   one; index 84 is `TXP_NV`, 85 is `TRUNC` (§3.2).
7. `vertex-pipeline.md` §2's remark that `_tnl_UpdateFixedFunctionProgram`
   (0xF1C6C) is "called from `_tnl_draw_prims` at 0xE18AE" is correct as far as
   it goes, but that call is gated on `_MaintainTnlProgram` and is therefore
   dead. The live generator is the driver's fork at 0x461F8 (§2.2).

---

## 8. Open questions

* **Who applies the viewport transform on the hardware path.** On the software
  path `vf` emits position as `EMIT_4F_VIEWPORT`; on the hardware path
  `psb_calculate_vertex_format`'s branch at 0x2DB61 emits plain `EMIT_4F` and
  the vertex program produces clip space. Nothing in `ffvertex_prog.c` applies
  a viewport. The two remaining candidates are the MTE state programmed by
  `psb_state_mteusse.c` (the epilogue emitted at 0x3FD16/0x40125 into
  `obj+0x78`) and a fixed-function viewport register. **UNKNOWN.** Settled by
  disassembling 0x3FD16 and 0x40125 as USSE and by decoding `obj+0x6F/0x71/0x74`.
* **The exact bit semantics of `ctx->0x13BC8` and `ctx->0x13BD4`**, the two
  primitive-class masks in the fork's last predicate, and of `ctx->0x13BD8`.
  **UNKNOWN**; the shape is inferred in §1.2.
* **Whether `ctx->0x13B7C` really means "inside an internal clear/copy"**, and
  therefore whether the driver's own blits go down hardware TCL. **LIKELY** but
  not confirmed; settled by identifying the callers of 0x52189/0x528A4.
* **The function at 0x341B2**, which builds a PDS fragment into a 0x400-byte
  buffer and stores it at `node+0xA8`/`+0xAC` — the same fields the compiler
  fills with USSE code. It has **no direct call sites** in the binary. Either
  it is dead code or it is reached through a function pointer I did not find.
  If it is live it would overwrite the compiled program, so this matters.
  **UNKNOWN.**
* **The `0x0A` versus `0x1F` argument** to `PVRUniFlexCompileToHw` (vertex
  versus fragment). Still **UNKNOWN**; needs the DDK's `uniflex.h`.
* **What the MTE does with each output dword.** §3.5 establishes that
  `gl_Position` lands in `o0..o3` and that the compiler will emit `efo`-based
  arithmetic to put it there, but not what the tile accelerator interprets each
  slot as. This remains the largest gap on the vertex side and, as
  `GL-IMPLEMENTATION.md` already noted, it cannot be closed from `psb_dri.so`
  alone.
* **Empirical confirmation.** Everything above is static. The decisive
  experiment is unchanged and now has a much cheaper variant: instead of a
  >4999-vertex draw, bind *any* `ARB_vertex_program` once — `g_A` latches at
  0x52EE0 and every subsequent draw, including small fixed-function ones, takes
  the hardware path. Capturing the USE code buffer of the next draw should show
  `smlsi` / `fddp` / `efo`, not `mov.repeatN`.
