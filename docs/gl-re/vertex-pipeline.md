# The vertex pipeline of the closed PowerVR GL driver — reversing notes

Copyright (C) 2026 Rene Rebe <rene@exactco.de>

Everything below comes from disassembling
`upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/dri/psb_dri.so`
(i386, local symbols stripped, 1636 dynamic symbols), from source shipped
alongside it in `.../xpsb-glx-0.19/mesa/`, or from captures already in `test/`.
Addresses are `.text`/`.rodata` VMAs in `psb_dri.so`; VMA == file offset for
`.rodata`. `_GLOBAL_OFFSET_TABLE_` is `0x2baff4`, so a PIC string reference
`lea -0xNNNN(%ebx)` resolves to `0x2baff4 - 0xNNNN`.

Anything I could not settle from a disassembly, a shipped source file or a
capture is marked **not determined**. Inference is marked **inferred**.

---

## 0. The single most useful discovery: the binary is self-documenting

`psb_dri.so` is a release build with `assert()` **left in**. Every
`__assert_fail` call carries the expression string, the source file name and
the enclosing function name. Dumping `.rodata` between `0x2564a0` and
`0x25a200` yields the closed backend's entire file and function inventory:

```
psb_vb.c        psb_create_vb_manager  psb_vbm_alloc_vb  psb_vbm_release_vb
                psb_vbm_increase_allocation  psb_vbm_unmap  psb_vbm_reset
psb_ta.c        psb_ta_index_list  psb_ta_state  psb_ta_input_state
                psb_validate_index_count
psb_scene_draw.c    psb_scene_draw_elements  psb_scene_flush_prim
psb_render.c        pbr_start_render  pbr_allocate_vb  pbr_allocate_vertices
                    pbr_set_prim  pbr_draw_indexed_prim  pbr_release_vertices
                    pbr_destroy_context
psb_state_vertex.c  psb_calculate_vertex_format
psb_state_vertprog.c
psb_state_mteusse.c psb_translate_isp_prim
psb_vs.c            upload_vs_pds_primary  upload_vs_pds_primary_hw
psb_use_mesa_vp.c   psbSetupProgStateVP  translateMesatoUniflexVP
                    mesaVPDestToUF  mesaVPSrcToUF
psb_use_compiler.c  psbCompileVPProgusc  PVRUniFlexCompileToHw
psb_paramblock.c    psb_emit_vprects_paramblock
```

plus the assert texts themselves, several of which are load-bearing findings
(§4, §6). This inventory should be treated as a permanent asset for the other
tracks too — it names the closed source files behind every part of the driver.

A second discovery of the same weight: **large parts of what the closed driver
does are open source shipped in the same tarball.** `mesa/src/mesa/clip/` and
`mesa/src/mesa/vf/` are present and are exactly the modules `psb_dri.so`
links (their symbols are exported un-mangled: `clip_vb`, `clip_pipe_clip`,
`vf_emit_vertices`, `vf_set_vertex_attributes`, …). `clip/` is Tungsten
Graphics' `draw` module with `draw_` renamed to `clip_`; `vf/` is Mesa's
vertex-format/emit helper. Both are MIT.

---

## 1. Where a `glDrawArrays` goes

```
glDrawElements / glDrawArrays
  -> vbo_exec_DrawElements            (Mesa, linked in, live)
  -> vbo->draw_prims = 0x48f05        (driver wrapper, installed at 0x48be8)
  -> _tnl_draw_prims  0xe1a49         (Mesa; vbo_rebase_prims @0xe1ab3,
                                       vbo_split_prims @0xe1b20)
  -> tnl->Driver.RunPipeline = 0x48eb8 (driver; lock textures, update state,
                                        _tnl_run_pipeline)
  -> _tnl_run_pipeline 0xe17f9  over the driver's pipeline array at 0x2bb2a0
```

The driver calls `_tnl_destroy_pipeline` at `0x48bff` and installs its own
array at `0x48c14`. That array is:

| # | stage struct | name |
| --- | --- | --- |
| 0 | `0x2b45a4` | **"Hardware Transforming, Clipping and Lighting"** (closed), `run = 0x52da0` |
| 1..9 | Mesa | vertex_transform, vertex_cull, normal_transform, lighting, fog_coordinate, texgen, texture_transform, point_attenuation, vertex_program |
| 10 | `0x2b458c` | **"check state and draw"** (closed), `run = 0x52fcc` |

`_tnl_render_stage` is **not** in the list. Consequently:

* `tnl->Driver.Render.*` is never written by driver code — only
  `_tnl_CreateContext` fills `PrimTabVerts`/`PrimTabElts` with Mesa's own
  tables, and nothing calls them. There is **no `t_dd_dmatmp.h`-style
  primitive dispatch table in this driver.**
* `t_vertex.c` is entirely dead: `_tnl_emit_vertices_to_buffer`,
  `_tnl_emit_indexed_vertices_to_buffer`, `_tnl_build_vertices`,
  `_tnl_init_vertices` have **zero** call sites, and the single
  `_tnl_install_attrs` call at `0xf2769` is the `map=NULL, nr=0` call inside
  `_tnl_init_vertices` itself. **There are no `struct tnl_attr_map` arrays in
  the binary.** The hardware vertex layout is described with `vf_attr_map`
  (§3), not `tnl_attr_map`.
* `vbo_all_varyings_in_vbos` (`0x19af50`) is never called. There is no path
  that binds a user VBO as a hardware vertex source; every VBO is walked by
  `_tnl_import_array` in `tnl/t_draw.c` and re-emitted.

### 1.1 The software / hardware fork, `0x52da0`

Stage 0 decides. Returning `GL_TRUE` continues into Mesa's stages 1..9;
returning `GL_FALSE` ends the pipeline.

```
0x52dbd  edi = TNL_CONTEXT(ctx)            ; ctx+0x13a78
0x52dfa  if (g_A /* .bss ebx+0xf268 */ != 0)      goto hw_checks
0x52e03  if (ctx->[0x12510] != 0)                 goto hw_checks
0x52e0c  if (tnl->vb.Count > 0x1387 /* 4999 */)   goto hw_checks
         *g_hwtnl = 0; g_B = 1; dirty |= …; return GL_TRUE   /* SOFTWARE */
hw_checks:
0x52e49  … eight predicate tests on GLcontext bytes …
0x52f09  vb.AttribPtr[VF_ATTRIB_CLIP_POS] = vb.ObjPtr   ; 0x44c -> 0x4b4
0x52f57  call 0x4626c(psb->[0x13ba0], &tnl->vb)         /* HARDWARE */
         return GL_FALSE
```

`tnl->vb` sits at `tnl+0x440` (`Size` `+0x440`, `Count` `+0x444`) — cross-checked
by the `ObjPtr(+0xc) -> AttribPtr[19](+0x74)` copy above, which is exactly
`clip_context.c`'s `VB->AttribPtr[VF_ATTRIB_CLIP_POS] = VB->ClipPtr` with the
object position substituted because the vertex shader has not run yet.

**The threshold is the finding that reframes the whole project: a draw of
4999 vertices or fewer runs Mesa's software TNL. Every capture in `test/` and
every number in `GL-IMPLEMENTATION.md` is from the software path.** The
hardware TCL path at `0x4626c` has never been captured here.

`g_A` (`.bss`, `ebx+0xf268`) is a sticky latch set only at `0x52ee0` once the
hardware path has been entered with `ctx->[0x12510] != 0`; `g_B`
(`ebx+0xf26c`) forces re-evaluation on the next draw; `*g_hwtnl` is a `GLint`
at `0x2bb280` (initial value 1) also read by `psb_calculate_vertex_format`
(§3) to choose which of the two vertex layouts to build. The meaning of
`ctx->[0x12510]` is **not determined**; it behaves like "a hardware vertex
program is bound / required" — settling it needs a run-time capture with
`glProgramStringARB(GL_VERTEX_PROGRAM_ARB, …)` bound.

> **Corrections (hardware-TCL track).** Three items above are now settled
> statically, no capture needed:
>
> - `ctx->[0x12510]` **is `ctx->VertexProgram._Current`**, and `ctx+0x12E18` is
>   `_TnlProgram`. Proved three independent ways; the cleanest is struct
>   arithmetic — with `MAX_PROGRAM_ENV_PARAMS = 128` the predicted `_Current`
>   → `_TnlProgram` distance is 2312 bytes and `0x12E18 - 0x12510 = 2312`
>   exactly. `_MaintainTnlProgram` is the `GLboolean` between them at
>   `ctx+0x12E14`. See [`hw-tcl-enabling.md`](hw-tcl-enabling.md) §1.
> - `0x52F09` writes `AttribPtr[_TNL_ATTRIB_POS]` (index 0), **not**
>   `AttribPtr[VF_ATTRIB_CLIP_POS]` — the paragraph above line 117 has the wrong
>   attribute.
> - `*g_hwtnl` at `0x2bb280` and "the flag behind GOT slot `0x2bad30`" recorded
>   in `scene-management.md` are the same variable; the GOT slot's
>   `R_386_RELATIVE` addend is `0x2bb280`.
>
> And the practical consequence: because `_Current` is non-NULL whenever a
> vertex program is in effect, **`MESA_TNL_PROG=1` reaches the hardware path on
> any draw** — the 4999-vertex experiment proposed above is not necessary.

### 1.2 The software path in full

```
stage 10 "check state and draw"  0x52fcc
  -> clip_vb 0xdcc4a                    (mesa/src/mesa/clip/clip_context.c:422)
       vf_set_sources(vf, VB->AttribPtr, 0)
       vf_emit_vertices(vf, VB->Count, verts)   <- builds the hardware vertex
       per tnl_prim:  render->set_prim(mode); render->draw_indexed_prim(elts,n)
  -> clip_noop.c wrapper                (decomposes quads / line loops)
  -> pbr_* vtable in psb_render.c
  -> psb_scene_draw_elements 0x27fa0    (expands strips/fans, fills the index buf)
  -> psb_ta_index_list 0x3b890          (writes the 5-dword TA draw command)
```

Optionally the *primitive pipeline* (`clip_pipe_clip`, `_cull`, `_twoside`,
`_offset`, `_unfilled`, `_wide`, `_stipple`, `_flatshade`, `_emit`) is spliced
in between `clip_vb` and the renderer when clipping, polygon mode, wide
lines/points, stipple or two-sided lighting are active. That module's
`clip_pipe_emit.c` asserts `emit->verts.count <= 256`, so it re-emits in
256-vertex batches — but those batches are merged again downstream (§5), so
they do not become separate hardware draws.

**Answer to "how much does an open driver have to write":** for the software
path, essentially none of the vertex front end. `tnl`, `vbo`, `clip/` and
`vf/` are all open and already in the tree. What must be written is only what
turns a `vf`-emitted vertex block plus a `GLuint` element list into the
hardware draw command — `psb_render.c`, `psb_scene_draw.c`, `psb_vb.c`,
`psb_ta.c`. That is roughly the `pbr_*` vtable plus §4–§6 below.

---

## 2. Is there a vertex shader stage? Yes.

The evidence is unambiguous even though the path is not exercised by any
capture in this tree:

* `psb_state_vertprog.c` — the function at `0x2eafd..0x2ed22` builds **four**
  new `prog_instruction`s (0x40 bytes each), prepends them to the Mesa vertex
  program with `_mesa_copy_instructions(new + 0x100, old, NumInstructions)`,
  bumps `NumInstructions` by 4, and then asserts
  `vpi->Opcode == OPCODE_END` on the new last instruction (psb_state_vertprog.c:143).
  The loop index `edi` runs 0..3 and the emitted operand fields
  (`or $0x3440000`, swizzle `(edi) | (edi<<3) | (edi<<6) | (edi<<9)`) are a
  row-of-the-MVP `DP4`. This is `position_invariant` handling — the
  `position_invariant` string sits right next to the assert.
* `psb_use_mesa_vp.c` — `translateMesatoUniflexVP`, `mesaVPDestToUF`,
  `mesaVPSrcToUF`, assert `ufprog->UFInsts`.
* `psb_use_compiler.c` — `psbCompileVPProgusc`, `PVRUniFlexCompileToHw failed`.
* `psb_vs.c` — `upload_vs_pds_primary`, `upload_vs_pds_primary_hw`, `use_set_rcnt`.
* `psb_state_mteusse.c` — the MTE (vertex output) USSE state.

So: Mesa vertex programs — including the fixed-function ones that
`_tnl_UpdateFixedFunctionProgram` (`0xf1c6c`, called from `_tnl_draw_prims` at
`0xe18ae`) generates from `ffvertex_prog.c` — are translated to IMG's UniFlex
IR, compiled to USSE by `PVRUniFlexCompileToHw`, and bound by a vertex-stage
PDS program.

**But in the software path the vertex program does not do the transform.**
`vf` emits the position with `EMIT_4F_VIEWPORT` (§3), i.e. the viewport
transform is applied on the CPU, and the resulting record is screen-space —
which is exactly what `GL-IMPLEMENTATION.md` §3 recorded. The vertex USE
program in that configuration is the pass-through that
`tools/xpsb-open/xpsb_frame.h` already documents at `XPSB_USSE_VTX_OFF`
("emits the record the vertex DMA fetched", dword count less one in bits
[47:44]).

How attributes are bound to a real vertex program: `psb_calculate_vertex_format`'s
hardware branch (§3.1) builds the fetched-vertex layout **from
`vp->InputsRead`**, in `VERT_ATTRIB_*` numbering, which is identical to
`VF_ATTRIB_*` for slots 0..15. So attribute *n* of the program is fetched from
map entry with `attrib == n`. How the USSE program then addresses those
primary attributes, and how it writes position and varyings to the MTE, is
**not determined here** — that is `psb_vs.c` / `psb_state_mteusse.c` and
overlaps the shader-compiler track.

---

## 3. Vertex formats — `psb_calculate_vertex_format` at `0x2daad`

The function builds a `struct vf_attr_map map[]` (12 bytes per entry:
`{GLuint attrib; enum vf_attr_format format; GLuint offset;}` — see
`mesa/src/mesa/vf/vf.h`) on the stack at `-0xfc(%ebp)`, then

```
0x2e1e0 / 0x2e54d   clip_set_hw_vertex_format(clip, map, nr, vertex_size)
```

and caches it in the driver context:

| field | meaning |
| --- | --- |
| `ctx+0x13c88` | `struct vf_attr_map hw_map[]` |
| `ctx+0x13d78` | `nr` |
| `ctx+0x141c0` | `current.vertex_size` in **bytes** |
| `ctx+0x14194` | vertex-format control word |
| `ctx+0x141a4` | texture-coordinate dimension word, 3 bits per set |
| `ctx+0x1411c`, `+0x14120` | two derived sizes (padded / packed) |

The enums, verbatim from the shipped `vf.h`:

```
VF_ATTRIB_POS 0  WEIGHT 1  NORMAL 2  COLOR0 3  COLOR1 4  FOG 5
COLOR_INDEX 6  EDGEFLAG 7  TEX0..TEX7 8..15  POINTSIZE 16
BFC0 17  BFC1 18  CLIP_POS 19  VERTEX_HEADER 20   (MAX 32)

EMIT_1F 0  2F 1  3F 2  4F 3  2F_VIEWPORT 4  3F_VIEWPORT 5  4F_VIEWPORT 6
3F_XYW 7  1UB_1F 8  3UB_3F_RGB 9  3UB_3F_BGR 10  4UB_4F_RGBA 11
4UB_4F_BGRA 12  4UB_4F_ARGB 13  4UB_4F_ABGR 14  4CHAN_4F_RGBA 15  PAD 16
```

### 3.1 Hardware-TCL layout (`*g_hwtnl != 0` and a vertex program present)

Driven by `vp->InputsRead` (`gl_program+0x1c`) and cross-checked against
`fp->InputsRead` (`FRAG_ATTRIB_*` numbering):

| vp InputsRead bit | map entry | bytes |
| --- | --- | --- |
| 0 `POS` | `{VF_ATTRIB_POS, EMIT_4F}` | 16 |
| 2 `NORMAL` | `{2, EMIT_4F}` | 16 |
| 3 `COLOR0` | `{3, EMIT_4F}` (needs `fp & FRAG_ATTRIB_COL0`) | 16 |
| 4 `COLOR1` | `{4, EMIT_4F}` (needs `fp & FRAG_ATTRIB_COL1`) | 16 |
| 8..15 `TEX0..7` | `{8+n, EMIT_4F}` (needs `fp & (1 << (4+n))`) | 16 |

Position is `EMIT_4F` — **untransformed**. That is the whole point: the USSE
vertex program does the transform.

### 3.2 Software layout — this is what every capture shows

Branch at `0x2e24d`, taken when `*g_hwtnl == 0` or no vertex program object
exists. Driven entirely by `fp->InputsRead` (`FRAG_ATTRIB_*`):

| condition | map entry | bytes | flag |
| --- | --- | --- | --- |
| always | `{VF_ATTRIB_POS, EMIT_4F_VIEWPORT}` | 16 | `0x1000` |
| `FRAG_ATTRIB_COL0` (bit 1) | `{VF_ATTRIB_COLOR0, EMIT_4F}` | 16 | `0x0800` |
| `FRAG_ATTRIB_COL1` (bit 2) | `{VF_ATTRIB_COLOR1, EMIT_4F}` | 16 | `0x0400` |
| `FRAG_ATTRIB_TEX0+n` / `VAR0+n`, bits 4..19 | `{VF_ATTRIB_TEX0+n, EMIT_2F/3F/3F_XYW/4F}` | 8/12/12/16 | — |
| point size enabled | `{VF_ATTRIB_POINTSIZE, EMIT_1F}` | 4 | `0x0100` |
| `FRAG_ATTRIB_FOGC` (bit 3) | `{VF_ATTRIB_FOG, EMIT_1F}` | 4 | `0x0200` |

`EMIT_4F_VIEWPORT` is the key line (`0x2e257: movl $0x6,-0xf8(%ebp)`): the
viewport scale/translate is applied by `vf` on the CPU. **This is why the
captured vertex record holds screen pixels, and it is a property of the
software path only.**

Checked against the captures: 16 + 16 + 12 = **44 bytes** for one texture
unit; +12 per further unit; 128 bytes at eight units. Exactly the table in
`GL-IMPLEMENTATION.md` §Textures and `xpsb_vtx_stride(ntex) = 8 + 3*ntex`
floats in `tools/xpsb-open/xpsb_frame.c`. The 44 → 56 step that
`xpsb_frame.c` documents is one more `EMIT_3F` texcoord set.

The per-set dimension comes from driver state, not from the map:

```
slot  = fp->[0x1254]->[0x90 + frag_attrib]        ; byte
code  = (fp->[0x1254]->[0x1bc] >> (2*slot)) & 3
code 0 -> EMIT_2F     ( 8 B)   dim word field 1
code 1 -> EMIT_3F     (12 B)   dim word field 3
code 2 -> EMIT_3F_XYW (12 B)   dim word field 5
code 3 -> EMIT_4F     (16 B)   dim word field 7
```
and the 3-bit field is packed at `3 * set` in `ctx+0x141a4`.

### 3.3 Vertex-format control word (`ctx+0x14194`)

```
bits [31:24]  vertex_size_bytes / 4          (0x2e486: shr $2; shl $0x18)
bit  12       position present
bit  11       COLOR0
bit  10       COLOR1
bit   9       fog       (1 float)
bit   8       point size(1 float)
bits [5:0]    (hardware branch only) generic attributes from ctx->[0xcad0]
```
Texture coordinates are *not* represented here; they live in the dimension
word. Bits [23:13] and [7:6] were zero in everything I decoded — **not
determined**.

### 3.4 Which attribute types the hardware ingests

**None directly.** `vf_generic.c` / `vf_sse.c` are the only things that touch
application attribute types, and they always read `GLvector4f` (float x4)
from Mesa's `VB->AttribPtr[]`. Mesa's `tnl/t_draw.c` `_tnl_import_array` has
already converted every `GL_BYTE`/`GL_SHORT`/`GL_INT`/`GL_DOUBLE`/normalised
array to `GLfloat` before that. So: **arbitrary GL vertex-array types, sizes,
strides, interleaving and VBOs never reach the hardware. Mesa converts and
repacks all of them in software.** The hardware only ever sees a tightly
packed float record whose layout the driver chose.

This is a large and welcome simplification: an open driver inherits all of
`glVertexAttribPointer`'s type matrix for free.

### 3.5 The vertex-fetch DMA control word — generalised

`tools/xpsb-open/xpsb_frame.h` has

```c
#define XPSB_DMA_CTL(n)  (0x80000000u | ((n-1) << 21) | ((n-1) & 0xff))
```
which reproduces `0x8140000a` (11 dwords) and `0x81a0000d` (14 dwords). The
general form is the PDS `DOUTD` payload word 1, already decoded and
round-trip-verified against 1695 corpus words by `tools/isa-pds/pds_isa.c:894`:

```
bits [3:0]    BSIZE  - 1     burst size in dwords, max 16
bits [7:4]    BLINES - 1     number of lines
bits [18:8]   AO             destination attribute offset, in dwords
bits [20:19]  INSTR
bits [29:21]  STRIDE         line stride
bit  31                      last descriptor
```
`0x8140000a` = BSIZE 11, BLINES 1, AO 0, STRIDE 10, last.
`0x81a0000d` = BSIZE 14, BLINES 1, AO 0, STRIDE 13, last.
So `XPSB_DMA_CTL`'s "(n-1) << 21" is really the STRIDE field being set to
`BSIZE-1`, which is a no-op at BLINES == 1. Generalising to an arbitrary
vertex is therefore: `BSIZE = min(dwords, 16)`, `BLINES` and further
descriptors as needed, `AO` = dword offset of the chunk.

> **Contradiction with `GL-IMPLEMENTATION.md`.** §"Scaling past three texture
> units" gives this word as `bits[8:4] repeat count - 1` and
> `bits[15:12] destination attribute offset / 16`. Those disagree with the
> verified PDS ISA decode (`[7:4]` and `[18:8]`). They agree *numerically* on
> every value observed, because all observed AOs were multiples of 16 dwords
> and all repeat counts fit in four bits — but `isa-pds` is the correct
> general form and should be used. The *split rule* stated there (17 → 16+1,
> 23 → 16+7, 29 → 16+13, but 20 = 10×2 and 32 = 8×4 unsplit) is right and
> follows directly from BSIZE ≤ 16 with BLINES as the second factor.

---

## 4. Primitives

### 4.1 The hardware primitive field — `psb_validate_index_count` at `0x3b430`

The assert text is `psb_validate_index_count(primitive_type, index_count)`;
the function is a five-way switch on the primitive word and returns
`GLboolean`.

| primitive word | rule enforced | psb_ta.c line | primitive |
| --- | --- | --- | --- |
| `0x00000000` | `count >= 3 && count % 3 == 0` | 70 | triangle **list** |
| `0x04000000` | `count >= 2 && (count & 1) == 0` | 66 | line **list** |
| `0x08000000` | `count != 0` | 62 | point / sprite list |
| `0x0c000000` | `count >= 3` | 74 | triangle **strip** |
| `0x10000000` | `count >= 3` | 78 | triangle **fan** |
| anything else | `assert(0)` | 81 | — |

The `%3` test is the classic `mul $0xaaaaaaab; shr $1` at `0x3b4f6`. So the
field is **bits [28:26]**, values 0..4. Source-order of the cases (62, 66, 70,
74, 78) is GL enum order `POINTS, LINES, TRIANGLES, TRIANGLE_STRIP,
TRIANGLE_FAN` — **inferred**, but it agrees with §4.2's table, which is
independent evidence.

### 4.2 GL primitive → hardware word: `hw_prim_tab` at `0x00258040`

Indexed by GL mode 0..9 in `pbr_set_prim` (`0x26aa1`,
`mov -0x62fb4(%ebx,%ecx,4),%eax`). `od -A x -t x4 -j 0x258040 -N 40`:

```
258040  08000000 04000000 04000000 04000000
258050  00000000 0c000000 10000000 08000000
258060  08000000 10000000
```

| GL mode | word |
| --- | --- |
| `GL_POINTS` 0 | `0x08000000` |
| `GL_LINES` 1 | `0x04000000` |
| `GL_LINE_LOOP` 2 | `0x04000000` |
| `GL_LINE_STRIP` 3 | `0x04000000` |
| `GL_TRIANGLES` 4 | `0x00000000` |
| `GL_TRIANGLE_STRIP` 5 | `0x0c000000` |
| `GL_TRIANGLE_FAN` 6 | `0x10000000` |
| `GL_QUADS` 7 | `0x08000000` |
| `GL_QUAD_STRIP` 8 | `0x08000000` |
| `GL_POLYGON` 9 | `0x10000000` |

Entries 7 and 8 are **dead**: `clip_noop.c`'s `noop_set_prim` (shipped source)
rewrites `GL_QUADS`/`GL_QUAD_STRIP` to `GL_TRIANGLES` and `GL_LINE_LOOP` to
`GL_LINE_STRIP` before the renderer's `set_prim` is reached, so `pbr_set_prim`
only ever sees modes 0, 1, 3, 4, 5, 6, 9. `GL_POLYGON → 0x10000000` (fan) is
correct and live.

A parallel 10-entry `reduced_prim[] = {0,1,1,1,4,4,4,4,4,4}` sits at
`0x2580a0` (dumped and confirmed; identical copies at `0x25ac80` and
`0x277180`, the latter matching `clip_context.c:433`'s
`prims |= 1 << reduced_prim[mode]`).

### 4.3 What actually reaches the hardware

Three successive decompositions, all of them CPU work:

1. **`clip_noop.c`** (open source, in tree)
   * `GL_QUAD_STRIP` → triangle list, 6 indices per 2 vertices advanced
   * `GL_QUADS` → triangle list, `(0,1,3)(1,2,3)` per quad
   * `GL_LINE_LOOP` → the strip plus a 2-index closing draw (or a single
     `n+1` index list for `n <= 10`)
2. **`pbr_draw_indexed_prim`** at `0x26896`: if `current.prim == 3`
   (`GL_LINE_STRIP`), `malloc(8n)` and expand `n` indices to `2n-2`
   (`lea -0x2(%edi,%edi,1),%edi`) — a line list.
3. **`psb_scene_draw_elements`** at `0x27fa0`: if the hardware word is
   `0x0c000000` or `0x10000000`, the index count becomes `3n-6`
   (`lea -0x6(%edx,%edx,2),%edx`) and the primitive word is **reset to
   `0x00000000`**. Two expanders:
   * strip, `0x27e37`: alternating winding, `(e[i],e[i+1],e[i+2])` for even
     `i`, `(e[i+1],e[i],e[i+2])` for odd `i`
   * fan, `0x27eb2`: `(e[0], e[i], e[i+1])`
   * pass-through, `0x27e08`: `dst[i] = base + (uint16)src[i]`

So the hardware's strip and fan primitives exist and are validated but are
**never used** by this driver. Confirms and sharpens `GL-IMPLEMENTATION.md`'s
"Quads, strips and fans are all triangulated into indexed independent
triangles".

Finally, `psb_translate_isp_prim` (inlined around `0x2c09c`,
`psb_state_mteusse.c:150`) switches only on `reduced_prim`:
`0` → OR `0x00018000` into the ISP word, `1` → OR `0x00088000`, `4` →
triangle path; anything else asserts. So the ISP only ever sees points, lines
and triangles.

**Primitive restart: not present.** No reference to `GL_PRIMITIVE_RESTART` or
`_mesa_PrimitiveRestartIndex` anywhere; the extension is not exposed by this
Mesa. Degenerate triangles are simply emitted as-is (the expanders do no
filtering); `trim()` in `clip_context.c` drops the incomplete tail of a
primitive before any of this.

---

## 5. Index buffers and draw merging

### 5.1 Format

16-bit, little-endian, in an index buffer object separate from the vertex
buffer. Established two ways:

* the expanders write `mov %ax,(%ecx,%edx,2)` — 16-bit stores
* `psb_ta_index_list`'s relocation uses `pre_add = ib->offset + 2*first_index`
  (`0x3b9c2: add %eax,%eax`)

The index buffer descriptor (e.g. `scene+0x598`) is

```
+0x00  driBO
+0x04  offset within the BO
+0x08  indices used so far          <- returned as `first_index`
+0x0c  capacity in indices
+0x10  map base (uint16_t *)
+0x14  current write pointer
```

The allocator at `0x373c0` is a bump allocator that fails (returns NULL) when
`(cur - map)/2 + n > capacity`. On failure `psb_scene_draw_elements` flushes
the pending primitive and grows the buffer through `0x37409`, which reserves
`align4(2 * count)` bytes in the out-buffer, memcpy's the old contents and
re-bases the descriptor. The growth floor is `max(needed, 0x2000)` = **8192
indices**.

### 5.2 The base-vertex mechanism

Every expander adds a 16-bit `base` taken from `vb->[0x0c]` (the vertex
buffer's first-vertex index) to each index. The hardware *also* has a base
field — draw-record word 4, `psb_ta_index_list`'s argument at `0x20(%ebp)` —
but `psb_scene_draw_elements` passes **0** for it (`0x28176: movl $0x0,0x18(%esp)`).
So in this driver the base is folded into the 16-bit indices on the CPU and
the hardware field is unused. That matches every capture, where word 4 is 0.

Consequence: **65536 vertices is the hard per-vertex-buffer limit** and a
single `vf` vertex block cannot exceed it.

### 5.3 Maximum index count per draw and how larger draws split

`pbr_create_context` at `0x26678` builds the `struct clip_render` vtable
(layout from the shipped `clip/clip_context.h`) with

```
limits.max_indices = 0x4000        /* 16384 */
```

`clip_noop.c`'s `noop_split_indexed_prim` (open source) splits on that:

```c
if (count < render->limits.max_indices) draw(indices, count);
else {
   fan_verts = clip_prim_info(mode, &first, &incr);   /* 1 for fan/loop/polygon */
   replay    = first - incr;                          /* strip/fan overlap */
   max_step  = max_indices - (fan_verts + replay);
   for (start = 0; start < count; ) {
      step = trim(MIN2(max_step, remaining), first, incr);
      /* fans re-prepend index[0]; strips replay `replay` vertices */
      ...
   }
}
```

so a large `glDrawElements` becomes a sequence of ≤ 16384-index chunks with
the correct strip/fan replay. There is no evidence that 16384 is a *hardware*
limit — it is the value this driver chose. **Not determined:** the width of
the index-count field in the draw word. Bits [21:0] are free in the `0x81400000`
tag and nothing bounds the count in `psb_validate_index_count`; the merging in
§5.4 can drive the emitted count well past 16384.

### 5.4 Multiple draws per scene — how the "three draw blocks" limit dissolves

This is the answer to the hardest open item in `tools/xpsb-open`.

The scene keeps five words:

```
scene+0x5b0  current hardware primitive word
scene+0x5b4  index_count accumulated into the pending draw
scene+0x5b8  the count already written into the pending word
scene+0x5bc  POINTER to the pending draw command dword in the out-buffer
scene+0x5c0  first_index of the pending draw
scene+0x5c4  the current vertex buffer
```

`psb_scene_draw_elements` (`0x27fa0`):

```c
if (scene->prim != hw_prim) { psb_scene_flush_prim(scene); scene->prim = hw_prim; }
ptr = idx_alloc(&scene->idx, n, &first);
if (!ptr) { flush; grow(max(n, 0x2000)); ptr = idx_alloc(...); first = ...; }
if (scene->index_count == 0) {
    scene->first_index = first;
    scene->[0x5b8]     = n;
    psb_ta_index_list(cb, scene->prim, &scene->idx, vtxfmt, primstate,
                      scene->first_index, /*base*/0, n, &scene->[0x5bc]);
} else {
    assert(first == scene->first_index + scene->index_count);   /* psb_scene_draw.c:224 */
}
expand(elts, count, vb->base, ptr);
scene->index_count += n;
```

`psb_scene_flush_prim` (`0x27f03`):

```c
if (scene->[0x5bc] && scene->index_count > scene->[0x5b8]) {
    assert(scene->index_count != 0);                       /* psb_scene_draw.c:58 */
    *scene->[0x5bc] = scene->index_count | scene->prim | 0x81400000;
}
scene->[0x5c0] += scene->index_count;
scene->index_count = scene->[0x5b8] = scene->[0x5bc] = 0;
```

So: **the driver emits one 7-dword draw record, keeps a pointer to its count
dword, and rewrites the count in place as more contiguous index ranges are
appended.** A new record is emitted only when the primitive type changes, when
the index buffer had to be re-based, or when state changes force a flush.
There is no per-scene draw limit at all — the number of records is bounded
only by the out-buffer.

This is exactly what `GL-IMPLEMENTATION.md` observed empirically ("Mesa/psb
merges consecutive same-state draws … Only a state change between draws
produces separate blocks"), now with the mechanism.

---

## 6. The draw record, dword by dword

The "7-dword (28-byte, stride 0x1C) draw block" of `GL-IMPLEMENTATION.md` §3
is two independent emitters concatenated. Both live in `psb_ta.c`.

### 6.1 Words 0–1 — `psb_ta_state` at `0x3b73b`

Reserves 8 bytes / 1 relocation.

```c
flag = (state->[0x18] & 0x2000) ? 0x20000000 : 0;
reloc(&w0, state->driBO, state->offset,
      rshift 4, lshift 0, mask 0x0fffffff, background 0x40000000 | flag);
assert((state->pds.data_dwords * 4) % 16 == 0);      /* psb_ta.c:287 */
w1 = ((state->pds.data_dwords << 24) & 0xfc000000)   /* = data_dwords/4 at [31:26] */
   | 0x0002a200
   | (((state->code_dwords * 4 + 15) >> 4) & 0xff);  /* code size in 16-byte blocks */
```

Checked against the capture in `GL-IMPLEMENTATION.md`: `0x0c02a2NN` decodes as
data size `0x0c000000 >> 26 = 3` sixteen-byte blocks = 12 dwords, constant
`0x2a200`, and `NN` = the PDS **code** size. The terminator's word 0
background `0x60000000` is `0x40000000 | 0x20000000`, i.e. the `flag` bit set.

> **Correction to `tools/xpsb-open/xpsb_frame.c`.** `struct xpsb_draw_desc`'s
> `seq` field, documented as "NN counts down 3,2,4,1 across the records", is
> not a counter — it is the code size in 16-byte blocks of that record's PDS
> state program. Replaying the captured values is still correct, but the field
> must be recomputed when the state program changes size.

### 6.2 Words 2–6 — `psb_ta_index_list` at `0x3b890`

Reserves 20 bytes / 2 relocations.

```c
assert(first_index + index_count <= ib->index_count);        /* psb_ta.c:174 */
assert(psb_validate_index_count(prim, index_count));         /* psb_ta.c:175 */

w2 = 0x81400000 | prim | index_count;          /* 0x3b95f..0x3b969 */
     reloc(&w3, ib->driBO, ib->offset + 2*first_index,
           rshift 0, lshift 0, mask 0xffffffff, background 0);
w4 = base_index;                                /* always 0 here, see §5.2 */
     reloc(&w5, prim_state->driBO, prim_state->offset,
           rshift 4, lshift 0, mask 0x0fffffff, background 0);
w6 = ( ceil(prim_state->pds_data_dwords / 4)        & 0x3f )
   | ((ceil(vtxfmt->[0x10] / 4)          & 0x1ff)   << 8 )
   | ( ceil(prim_state->[0x38] / 4)                 << 25);
```

The relocation ABI is `psbSetOffsetRelocation` at `0x37854`; the kernel
computes `((bo_gpu + pre_add) >> rshift << lshift) & mask | (~mask & background)`
(`0x37955..0x3797b`), with `assert((pre_add & ((1 << rshift) - 1)) == 0)` at
psb_ioctl.c:275. This matches `test/reloc_tables.h` exactly for all three
words — `{0x0fffffff, shift 0x40000, bg 0x40000000}` for word 0,
`{0xffffffff, shift 0, bg 0}` for word 3, `{0x0fffffff, shift 0x40000, bg 0}`
for word 5, where the kernel's packed `shift` field is `(rshift << 16) | lshift`.

> **Correction to `tools/xpsb-open/xpsb_frame.h`.**
> `XPSB_DRAW_KIND(g) = 0x3 | (g<<8) | (g<<25)` treats one value as filling
> three fields. They are three *independent* fields fed by two different
> structures; they happened to coincide in every capture. Only bits [16:8]
> track the vertex size (`ceil(vertex_dwords/4)`, matching the note about
> `bo5+0x50` in `GL-IMPLEMENTATION.md`); bits [5:0] are the PDS data size of
> the primitive state block and bits [31:25] come from a third field whose
> meaning is **not determined**.
>
> `XPSB_DRAW_CMD_TAG 0x81400000` is only the `GL_TRIANGLES` case. The general
> word is `0x81400000 | prim | index_count` with `prim` from §4.1.

### 6.3 A third emitter: `psb_ta_input_state` at `0x3b606`

Same shape as `psb_ta_state` but with constant `0x0001e100` instead of
`0x0002a200` and background `0x40000000` with no flag bit. It binds the
*input* (vertex-fetch) PDS program. Assert at psb_ta.c:345. Not present in
the 7-dword draw record; **not determined** where in the parameter stream it
lands.

### 6.4 The Xpsb.so inline index form is a different encoding

`tools/xpsb-open/disasm/paramblock.md` §1.4 documents an inline six-field
index word, `0x42104210 | s | (s<<16) | ((s+1)<<26) | ((s+3)<<21) |
((s+3)<<10) | ((s+2)<<5)`, with an unexplained `+16` bias on each 5-bit
field. **Nothing in `psb_dri.so` produces that form.** The GL driver always
emits a separate 16-bit index buffer plus a `0x81400000`-tagged command. Both
are real TA input formats; the X server's 2D composite path uses the inline
one, the GL driver uses the buffer one. This is not a contradiction, but the
inline form should not be generalised from — it is a dead end for a GL driver.

---

## 7. The vertex buffer

`psb_vb.c` implements a sub-allocator over a BO:

```
assert(vbm->allocation >= vertex_dwords * count)
assert(vbm->allocation % vertex_dwords == 0)
assert(vbm->buffer_dwords >= min_dwords)
```

`pbr_allocate_vertices(render, vertex_size, nr_vertices)` (`0x26c9f`) is the
`clip_render` hook that hands `clip_vb` the destination for
`vf_emit_vertices`; `psb_render.c` asserts

```
vertex_size == psb_context(&pbr->intel->ctx)->current.vertex_size   /* ctx+0x141c0 */
vertices_used >= pbr->vertices_used
pbr->vertices_used == 0                     (at start_render)
!pbr->intel->Fallback || pbr->intel->metaops.active
```

so the vertex size is a whole-context property that must not change inside a
`clip_vb` call — i.e. **one vertex layout per draw batch**, which is why
`psb_calculate_vertex_format` sets the `0x100000` dirty bit and forces a
re-emit whenever the layout word or the map changes (`0x2e4ad..0x2e4e9`
memcmp against the cached map).

---

## 8. What an open implementation would have to write

### 8.1 Can be lifted from `test/` and `tools/xpsb-open` as-is

* The 7-dword draw record shape, the terminator, and the placement of the
  index buffer and per-draw state in the heap —
  `xpsb_gen_draw_records()` / `xpsb_draw_descs[]` already emit a correct one.
  Only the three field corrections in §6.1/§6.2 are needed.
* The 44/56-byte software vertex record and `xpsb_vtx_stride()` — it is
  exactly `{POS EMIT_4F_VIEWPORT, COLOR0 EMIT_4F, TEXn EMIT_3F}`.
* The vertex-fetch DMA descriptor and the vertex-stride dword
  (`XPSB_VTXDMA_DW 0xe9`, `XPSB_VTXSTRIDE_DW 0xf0`), generalised per §3.5.
* The USSE pass-through vertex program and its dword count in bits [47:44]
  (`XPSB_USSE_VTX_OFF`) — correct for the software path.
* `test/drmcube.c`'s indexed draw with the `heap+0x3e4` retarget is a valid
  instance of the general index path; the index array just has to become
  16-bit, dynamically sized and shared across draws.
* The whole relocation ABI — `test/reloc_tables.h` and
  `disasm/relocations.md` already match `psbSetOffsetRelocation` field for
  field.

### 8.2 Must be generalised (mechanism known, code does not exist)

1. **Primitive encoding.** Replace `XPSB_DRAW_CMD_TAG` with
   `0x81400000 | prim | count`, `prim` from the §4.2 table, and enforce the
   §4.1 count rules. Implement the three decompositions of §4.3 — or take the
   easy road and always decompose to `prim = 0x00000000` triangle lists,
   which is what the closed driver effectively does anyway.
2. **Index buffers.** A 16-bit bump allocator with the descriptor of §5.1, a
   growth path with an 8192-index floor, `first_index` bookkeeping, and the
   base-vertex fold-in of §5.2. Split at 16384 indices with strip/fan replay —
   `clip_noop.c`'s `noop_split_indexed_prim` is shipped source and can be
   used verbatim.
3. **Multiple draws per scene.** Adopt §5.4 verbatim: keep
   `{prim, index_count, written_count, *pending_word, first_index}` in the
   scene, patch the count dword in place, flush on primitive or state change.
   This removes the three-block ceiling in `tools/xpsb-open/xpsb_frame.c`
   entirely — the per-block heap constants that force the limit today are the
   *per-draw state* blocks, which have to become generated rather than
   captured, but the draw records themselves become a simple append.
4. **Vertex layout.** Port `psb_calculate_vertex_format`'s software branch
   (§3.2) on top of the shipped `vf/` module: build a `vf_attr_map[]`, call
   `vf_set_vertex_attributes`, `vf_set_sources`, `vf_emit_vertices`. Then
   recompute the DMA control word, the vertex stride dword, the format word
   (§3.3), the texcoord dimension word, and draw-record word 6 bits [16:8]
   from the resulting size. All five are pure functions of the map.
5. **The renderer vtable.** `struct clip_render` from the shipped
   `clip/clip_context.h`, with `pbr_*`-equivalent hooks. `max_indices = 16384`.
6. **Front end.** Reuse Mesa's `vbo` + `tnl` + the shipped `clip/` and `vf/`
   unchanged, replace `_tnl_render_stage` with a stage that calls `clip_vb`.
   This is the largest single saving: **arbitrary vertex formats, VBOs, index
   buffers, clipping, polygon mode, two-sided lighting, wide lines, stipple
   and point sprites all come for free and never reach the hardware.**

### 8.3 Unknown

* **The hardware TCL path is entirely unreversed.** `0x4626c` is the funnel;
  everything past it — how `psb_calculate_vertex_format`'s hardware layout
  (§3.1) is fetched, how the USSE vertex program addresses primary
  attributes, how it writes to the MTE, what `upload_vs_pds_primary` builds —
  is unknown. Nothing in `test/` or `tools/` exercises it. It can be reached
  for capture by issuing a single `glDrawArrays` of **more than 4999
  vertices** (§1.1); that is the one experiment that would open the whole
  area, and it costs one afternoon.
* `ctx->[0x12510]`, the other trigger for the hardware path. Likely "a
  hardware vertex program is bound" — **inferred**, settle it by capturing
  with an `ARB_vertex_program` bound at a small vertex count.
* Draw-record word 6 bits [31:25], sourced from `prim_state->[0x38]`.
* The index-count field width in the `0x81400000` draw word.
* Whether `0x08000000` really is a sprite primitive: `hw_prim_tab` maps
  `GL_POINTS`, `GL_QUADS` and `GL_QUAD_STRIP` to it, but the quad entries are
  provably dead (§4.2), so only the point use is corroborated.
* Vertex-format word bits [23:13] and [7:6], and the hardware-branch bits
  [5:0] fed from `ctx->[0xcad0]`.
* `psb_ta_input_state`'s place in the parameter stream.
* Primitive restart and base-vertex — the hardware base-index field (word 4)
  exists and is never used; nothing tells us whether it is even honoured.
