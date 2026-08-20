# The hardware-TCL vertex layout of the closed PowerVR GL driver — reversing notes

Copyright (C) 2026 Rene Rebe <rene@exactco.de>

Companion to `vertex-pipeline.md`. That document reversed the *software* vertex
layout of `psb_calculate_vertex_format` in full and left the hardware layout as
the largest open item ("§8.3 The hardware TCL path is entirely unreversed").
This document closes the vertex-format part of that gap.

Source is
`upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/dri/psb_dri.so`
(i386 PIC, local symbols stripped) plus the Mesa 7.4 tree shipped beside it in
`.../xpsb-glx-0.19/mesa/`. Addresses are link-time VMAs; the first `PT_LOAD`
(0 .. 0x2b1370) has VMA == file offset. `_GLOBAL_OFFSET_TABLE_` is `0x2baff4`,
so `lea -0xNNNN(%ebx)` resolves to `0x2baff4 - 0xNNNN`.

Every claim is tagged **CONFIRMED** (read directly out of the disassembly or a
shipped header), **LIKELY** (structural inference, reasoning given) or
**UNKNOWN**. Nothing here was measured on hardware — no capture of this path
exists (see `vertex-pipeline.md` §1.1: the driver only takes it above 4999
vertices, or with a vertex program bound).

---

## 0. Summary of what changed

| question | answer |
| --- | --- |
| Where is `psb_calculate_vertex_format`? | `0x2DAAD .. 0x2E72A`, atom 8. **CONFIRMED** |
| Where does it fork on `*g_hwtnl`? | `0x2DB41`, `if (*g_hwtnl == 0) goto 0x2E24D` (software). **CONFIRMED** |
| Hardware position format | `EMIT_4F` — **object space, untransformed**. **CONFIRMED** |
| Who applies the viewport on the hardware path? | The GPU. Atom 12, the only writer of the hardware viewport registers, **returns immediately when `*g_hwtnl == 0`** (`0x2BE79`). **CONFIRMED** |
| Hardware attribute width | every attribute is a full `float4` (16 B); only fog is 1 float. **CONFIRMED** |
| Does the CPU still repack vertices on the hardware path? | Yes — `clip_set_hw_vertex_format()` / `vf_emit_vertices()` are used on both branches. Only the *content* differs. **CONFIRMED** |
| Where does the layout land in hardware state? | `ctx+0x14194` → staging presence bit 10 → `psb_scene_state+0x484`; `ctx+0x141a4` → presence bit 14 → `state+0x494`. **CONFIRMED** |

Two long-standing open items in the other documents fall out on the way:

* `ctx->[0x12510]`, the second trigger of the hardware path in
  `vertex-pipeline.md` §1.1, is **`ctx->VertexProgram._Current`** (§6.1).
* Draw-record word 6 bits [31:25], sourced from `prim_state->[0x38]`
  (`vertex-pipeline.md` §6.2, §8.3), is the **MTE output vertex size in
  dwords** (§5.3).

---

## 1. `psb_calculate_vertex_format` — entry, and the fork

The function is proved by its own asserts. At `0x2DADA`:

```
2dad0:  mov  %edx,-0x144(%ebp)            ; fp = ctx->[0x13acc]->[0x8]
2dad6:  test %edx,%edx
2dad8:  jne  2db04
2dada:  __assert_fail("psb_fp", "psb_state_vertex.c", 108,
                      "psb_calculate_vertex_format")
```

(`0x2baff4-0x628f8 = 0x2586fc` → `"psb_state_vertex.c"`, `+0x13` → `"psb_fp"`,
`+0x1a` → `"psb_calculate_vertex_format"`. **CONFIRMED**.)

Context pointer caches, all established from `0x4F390` and `0x520C0`
(**CONFIRMED**, they are literal `lea ctx+N`):

```
ctx+0x13ac0 = &ctx->Transform          (ctx+0xca0c)
ctx+0x13ac4 = &ctx->Viewport           (ctx+0xcaf8)
ctx+0x13ac8 = &ctx->VertexProgram      (ctx+0x12508)
ctx+0x13acc = &ctx->FragmentProgram    (ctx+0x12e30)
ctx+0x13ad0 =  ctx->DrawBuffer         (ctx+0xe0)
```

`gl_vertex_program_state` is `{Enabled, _Enabled, PointSizeEnabled,
TwoSideEnabled, Current, _Current}`, so `ctx+0x12510 == ctx->VertexProgram._Current`
and `ctx->[0x13ac8]->[0x8]` is the same word. Likewise
`ctx->[0x13acc]->[0x8] == ctx->FragmentProgram._Current`. **CONFIRMED.**

### 1.1 Prologue

```
2db04:  edi = &map[0] = -0xfc(%ebp)
        rep stos  0x3c dwords, 0                  ; 240 B = 20 vf_attr_map entries
2db16:  fp_in = 0x13                              ; FRAG_BIT_WPOS|COL0|TEX0
2db23:  if (ctx->RenderMode /*ctx+0x13700*/ != GL_FEEDBACK /*0x1c01*/)
2db2f:      fp_in = fp->Base.InputsRead            ; gl_program+0x1c
2db41:  eax = *(GOT-0x2c4)                         ; &g_hwtnl
2db47:  if (*g_hwtnl == 0)      goto 2e24d         ; ---- SOFTWARE ----
2db50:  vp = ctx->VertexProgram._Current
2db59:  if (!vp)                goto 2e24d         ; ---- SOFTWARE ----
2db61:  if (ctx->[0x14104] == 0) return            ; nothing computed at all
2db6e:  vp_in  = vp->Base.InputsRead               ; gl_program+0x1c
2db77:  vp_out = vp->Base.OutputsWritten           ; gl_program+0x20
```

`gl_program` offsets `InputsRead = 0x1c` and `OutputsWritten = 0x20` are read
straight off `mesa/src/mesa/main/mtypes.h` (`Id, String, RefCount, Target,
Format, Resident+pad, Instructions, InputsRead, OutputsWritten`).
**CONFIRMED**, and independently corroborated at `0x2ED41`, which passes
`vp->Base.[0x16c]` to `_mesa_load_state_parameters()` — `0x16c` is exactly
`offsetof(gl_program, Parameters)` under the same layout.

`ctx+0x14104` is a latch set to 1 (together with `+0x14108`, `+0x1410c`) by
pipeline stage 0 at `0x52F15` when it commits to the hardware path, and zeroed
by `psbInitAtoms` at `0x37256`. So **the hardware branch produces nothing until
the hardware TCL funnel has been entered at least once** — the first draw of a
context still uses whatever layout the software branch left behind.
**CONFIRMED** (control flow), the *purpose* of the three separate latches is
**UNKNOWN**.

The GOT slot `-0x2c4(%ebx)` = `0x2bad30` is `R_386_RELATIVE` and is the same
slot used at `0x485B8`, where `getenv("INTEL_NO_HWTNL")` writes
`movl $0x0,0x28c(%ebx)` = `0x2bb280`. So `*g_hwtnl` is the `GLint` at
`0x2bb280`. **CONFIRMED.**

### 1.2 The map store idiom

Throughout both branches entries are written as

```
lea  (%edi,%edi,2),%eax          ; 3*nr
lea  -0xc(%ebp,%eax,4),%eax      ; &map[nr] + 0xf0
movl $A,-0xf0(%eax)              ; map[nr].attrib = A
movl $F,-0xec(%eax)              ; map[nr].format = F
```

`-0xc + 12*nr - 0xf0 == -0xfc + 12*nr`, and `struct vf_attr_map` is
`{GLuint attrib; enum vf_attr_format format; GLuint offset;}` (12 bytes, from
`mesa/src/mesa/vf/vf.h`). `offset` is left at the memset zero on **every**
entry in both branches; `vf_set_vertex_attributes()` (shipped source) only
consults `offset` for `EMIT_PAD` and otherwise assigns offsets sequentially:

```c
offset += vf_format_info[format].attrsize;
```

so **map order == byte order** and the offsets below are simply the running
sum. **CONFIRMED.**

> **Latent stack overflow.** The scratch array is 20 entries. The hardware
> branch can emit up to 1 (POS) + 1 (NORMAL) + 2 (COLOR0/1) + 8 (TEX) +
> 16 (GENERIC) + 1 (FOG) = 29 entries, the software branch up to 21. Nothing
> bounds `nr`. In practice `nr` stays small, but an open reimplementation should
> size the array `VF_ATTRIB_MAX`. **CONFIRMED** from the `$0x3c` memset and the
> loop bounds; never observed to trigger.

---

## 2. The hardware branch, `0x2DB6E .. 0x2E248`

Six accumulators live on the stack:

| slot | meaning |
| --- | --- |
| `-0xfc` | `struct vf_attr_map map[20]` |
| `%edi` / `-0x110` | `nr` |
| `-0x130` | **fetch size** — bytes of the record `vf` builds (== the primary-attribute record the vertex DMA loads) |
| `-0x12c` | **output size** — bytes the MTE emits per vertex, before packing |
| `-0x128` | **waste** — bytes of texcoord/varying padding to subtract from the output size |
| `-0x13c` | vertex-format / output-select control word |
| `-0x138` | texcoord-width word, 3 bits per interpolator slot |

The distinction between `-0x130` and `-0x12c` is the whole point of the
hardware path and does **not** exist in the software branch, where both end up
holding the same number (`0x2E4A1`/`0x2E4A7` store the same register twice).

### 2.1 Position — `0x2DB80`

```
2db80:  if (vp_in & 0x1)                        goto emit   ; VERT_BIT_POS
2db85:  nr = 0 ; fetch = 0
2db94:  if (vp->[0x11d9] == 0)                  goto normal
emit:
2db9d:  map[nr] = { 0 /*VF_ATTRIB_POS*/, 3 /*EMIT_4F*/ }
2dbb1:  nr = 1 ; fetch = 0x10
```

`vp->[0x11d9]` is `gl_vertex_program.IsPositionInvariant`:
`sizeof(struct gl_program)` computes to `0x11d8` under Mesa 7.4's
`MAX_PROGRAM_INPUTS=32`, `MAX_PROGRAM_OUTPUTS=32`, `MAX_TEXTURE_UNITS=16`,
`MAX_PROGRAM_LOCAL_PARAMS=256`, `MAX_SAMPLERS=16`, and
`struct gl_vertex_program` is `{Base; GLboolean IsNVProgram;
GLboolean IsPositionInvariant; void *TnlData;}`, putting `IsNVProgram` at
`0x11d8` and `IsPositionInvariant` at `0x11d9`. The same arithmetic
independently predicts `Parameters` at `0x16c`, which `0x2ED41` confirms.
**CONFIRMED.**

That test is exactly right: an `ARB_vertex_program` with the
`OPTION ARB_position_invariant` header never declares a read of
`vertex.position`, but `psb_state_vertprog.c` (`0x2EAFD`, see
`vertex-pipeline.md` §2) prepends four `DP4`s that need it.

**`EMIT_4F`, not `EMIT_4F_VIEWPORT`.** From `mesa/src/mesa/vf/vf.h`:

```
EMIT_1F 0  EMIT_2F 1  EMIT_3F 2  EMIT_4F 3
EMIT_2F_VIEWPORT 4  EMIT_3F_VIEWPORT 5  EMIT_4F_VIEWPORT 6
EMIT_3F_XYW 7  EMIT_1UB_1F 8  ... EMIT_PAD 16
```

`0x2DBA7: movl $0x3,-0xf8(%ebp)` is `EMIT_4F`. The software branch's
counterpart at `0x2E257` is `movl $0x6,...` = `EMIT_4F_VIEWPORT`. **CONFIRMED.**

Because stage 0 returns `GL_FALSE` before Mesa's stages 1..9 run
(`vertex-pipeline.md` §1.1), `VB->AttribPtr[VF_ATTRIB_POS]` still points at the
raw `glVertexPointer` data at the time `vf_emit_vertices()` runs. **The
hardware vertex record therefore holds object-space positions.** **CONFIRMED**
by construction of the pipeline; not verified against a capture.

### 2.2 Normal — `0x2DBC0`

```
2dbc0:  if (vp_in & 0x4) {                       ; VERT_BIT_NORMAL
            map[nr] = { 2, EMIT_4F } ; nr++ ; fetch += 0x10
        }
```

No format-word bit, no output-size contribution: the normal is consumed by the
vertex shader and never leaves it. **CONFIRMED.**

### 2.3 Colours — `0x2DBEE` (COLOR0), `0x2DC79` (COLOR1)

This is the first place where the code cross-checks the *fragment* program.
COLOR0, unrolled:

```
2dbee:  if (vp_in & 0x8) {                                  ; VERT_BIT_COLOR0
2dbf7:      if (!(fp_in & FRAG_BIT_COL0)) {                 ; 2e5ba
                map[nr]={3,EMIT_4F}; nr++; fetch+=0x10;
                fmt = 0x1000 ; out = 0x10                   ; position only
            } else {                                        ; 2dc04
                map[nr]={3,EMIT_4F}; nr++; fetch+=0x10;
                fmt = 0x1800 ; out = 0x20
            }
        } else if (fp_in & FRAG_BIT_COL0) {                 ; 2dc3f
            fmt = 0x1800 ; out = 0x20;
            if (!(vp_out & (1<<VERT_RESULT_COL0)))          ; 2dc5c
                { fmt = 0x1000 ; out = 0x10; }
        } else { fmt = 0x1000 ; out = 0x10; }
```

COLOR1 (`0x2DC79`) is the same shape with `VERT_BIT_COLOR1` / `FRAG_BIT_COL1` /
`VERT_RESULT_COL1`, `fmt |= 0x400`, `fetch += 0x10`, `out += 0x10`.

The rule that emerges and holds for every attribute below (**CONFIRMED**):

* **the map (what the DMA fetches) is driven by `vp->InputsRead`**;
* **the format word and the output size (what the MTE emits) are driven by
  `fp->InputsRead` ∧ (`vp->InputsRead` ∨ `vp->OutputsWritten`)**.

Enum values used, from `main/mtypes.h`: `VERT_ATTRIB_POS 0, WEIGHT 1, NORMAL 2,
COLOR0 3, COLOR1 4, FOG 5, COLOR_INDEX/POINT_SIZE 6, EDGEFLAG 7, TEX0..7 8..15,
GENERIC0..15 16..31`; `VERT_RESULT_HPOS 0, COL0 1, COL1 2, FOGC 3, TEX0..7
4..11, PSIZ 12, BFC0 13, BFC1 14, EDGE 15, VAR0 16`; `FRAG_ATTRIB_WPOS 0,
COL0 1, COL1 2, FOGC 3, TEX0..7 4..11, VAR0 12`.

### 2.4 Texture coordinates — the loop at `0x2DCEA .. 0x2DF09`

`edx` runs 4..11 (= `FRAG_ATTRIB_TEX0+n`), `esi = edx+4` (= `VERT_ATTRIB_TEX0+n`
and `VF_ATTRIB_TEX0+n` — the two numberings coincide for slots 0..15).

```
2dd06:  vpReads = vp_in & (1 << (edx+4))                    ; -0x14c
2dd1d:  if (!vpReads && !(fp_in & (1 << edx)))  continue

2dd32:  slot = fp->[0x1254]->[0x90 + edx]                   ; byte
        cls  = (fp->[0x1254]->[0x1bc] >> (2*slot)) & 3
        cls 0 -> waste += 8 ; fmt2 = EMIT_2F     ; size =  8 ; dim = 1
        cls 1 -> waste += 4 ; fmt2 = EMIT_3F     ; size = 12 ; dim = 3
        cls 2 -> waste += 4 ; fmt2 = EMIT_3F_XYW ; size = 12 ; dim = 5
        cls 3 ->              fmt2 = EMIT_4F     ; size = 16 ; dim = 7
        else assert(0)                                      ; psb_state_vertex.c:211

2de3d:  if (vpReads) {
2de4a:      if (!(fp_in & (1 << edx))) {                    ; 2e622
                map[nr] = { esi, EMIT_4F } ; nr++ ; fetch += 0x10;
                waste += size - 16;                          ; cancels the add above
            } else {                                        ; 2de5f
                map[nr] = { esi, EMIT_4F } ; nr++ ;
                dimword |= dim << (3*slot);
                fetch += 0x10 ; out += 0x10;
            }
        } else if ((fp_in & (1<<edx)) && (vp_out & (1<<edx))) {   ; 2decc
                dimword |= dim << (3*slot);
                out += 0x10;
        }
```

Three findings here (all **CONFIRMED**):

1. **The fetched texture coordinate is always a full `float4`.** The 2/3/4-float
   class taken from the compiled fragment-shader variant only ever reaches the
   *width* word and the output-size bookkeeping. Contrast the software branch,
   which puts `EMIT_2F` / `EMIT_3F` / `EMIT_3F_XYW` straight into the map.
2. The `waste` accumulator exists solely so that the MTE output size can be
   *packed* to the declared widths while the fetch record stays 16-byte per
   attribute. `out - waste` is the packed size.
3. The dimension source is unchanged from the software branch: the *variant*,
   not GL state — `variant+0x90+attr` gives the interpolator slot,
   `variant+0x1bc` holds two bits per slot. `fp->[0x1254]` is a driver field
   past the end of `struct gl_fragment_program` (whose size is `0x11e4`), i.e.
   the driver subclasses the Mesa program object and hangs the compiled variant
   there. Field identity **LIKELY** (it matches `state-model.md` §7.2's
   independent decoding of the same two offsets).

### 2.5 Generic varyings — the loop at `0x2DF0F .. 0x2DFED`

`edx` runs 12..19 (`FRAG_ATTRIB_VAR0..VAR7`), matched against
`vp_out & (1 << (edx+4))` (`VERT_RESULT_VAR0..VAR7`).

```
2df0f:  if (!(fp_in & (1<<edx)))                continue
2df24:  if (!(vp_out & (1<<(edx+4))))           continue
        slot/cls decoded exactly as §2.4        ; assert psb_state_vertex.c:256
        dimword |= dim << (3*slot);
        out += 0x10;
```

**No map entry is ever produced.** GLSL varyings are computed by the vertex
shader, so nothing is fetched for them; they only occupy MTE output space and a
width field. **CONFIRMED.**

### 2.6 Generic vertex attributes — `0x2DFF3 .. 0x2E033`

```
2dff9:  for (a = 16; a < 32; a++)
2e004:      if (vp_in & (1 << a)) {
                map[nr] = { a, EMIT_4F } ; nr++ ; fetch += 0x10;
            }
```

`VERT_ATTRIB_GENERIC0..15` are 16..31, so `glVertexAttribPointer(n)` is fetched
as `VF_ATTRIB_(16+n)`, always as a `float4`, and contributes nothing to the
format word or the output size. **CONFIRMED.**

> **Slot collision.** `VF_ATTRIB_16..20` are `POINTSIZE, BFC0, BFC1, CLIP_POS,
> VERTEX_HEADER` in `vf.h`. Atom 9 (`0x2D940`, §5.4) builds the
> *primitive-pipeline* format by prepending `VERTEX_HEADER` (20) and
> `CLIP_POS` (19) to this same map and appending `BFC0` (17) / `BFC1` (18).
> `vf_set_vertex_attributes()` asserts `vf->lookup[map[i].attrib] == 0`, so a
> program using generic attributes 1..4 together with clipping or two-sided
> lighting would trip that assert. **CONFIRMED** from the shipped `vf.c` plus
> atom 9's constants; never observed.

### 2.7 Point size — `0x2E03D`

```
2e040:  if (ctx->[0xad08])                      goto set     ; Point._Attenuated
2e049:  if (ctx->[0x13b7c])                     goto skip
2e052:  if (!(ctx->[0x13bd4] & 1))              goto skip
set:
2e05b:  fmt |= 0x100 ; out += 4
```

No map entry — on the hardware path point size is a vertex-shader *output*
(`VERT_RESULT_PSIZ`), never a fetched attribute. The software branch
(`0x2E3F0`) instead emits `{VF_ATTRIB_POINTSIZE, EMIT_1F}` into the map.
**CONFIRMED.**

`ctx+0xad08` is `ctx->Point._Attenuated`. Two independent anchors:
`_mesa_update_tnl_spaces` at `0x916F0` tests, in source order,
`_ForceEyeCoords` (`0x13721`), `Texture._GenFlags & 0x1d` (`0xae44`),
`Point._Attenuated` (`0xad08`), `Light._NeedEyeCoords` (`0xab00`) — matching
`main/light.c:1197` verbatim; and `sizeof(gl_point_attrib) = 0x3c` with
`_Attenuated` at `+0x20` puts `&ctx->Point` at `0xace8`, hence
`&ctx->Polygon = 0xad24` and `ctx->PolygonStipple = 0xad44`, which is the value
`0x4F3DA` caches into `ctx+0x13ab0`. **CONFIRMED.**

`ctx+0x13bd4` is the draw's primitive-class mask (bit 0 = points) and
`ctx+0x13b7c` a driver flag also tested by atoms 0 and 2; see
`state-model.md` §6. **CONFIRMED** as *used*, semantics of `0x13b7c`
**UNKNOWN**.

### 2.8 Fog — `0x2E06E`

```
2e06e:  if (vp_in & 0x20) {                                 ; VERT_BIT_FOG
2e077:      if (!(fp_in & FRAG_BIT_FOGC)) {                 ; 2e65e
                map[nr] = { 5, EMIT_1F } ; nr++ ;
                /* NOTE: fetch is NOT incremented */
            } else {                                        ; 2e084
                map[nr] = { 5, EMIT_1F } ; nr++ ;
                fmt |= 0x200 ; fetch += 4 ; out += 4;
            }
        } else if ((fp_in & FRAG_BIT_FOGC) && (vp_out & (1<<VERT_RESULT_FOGC))) {
                fmt |= 0x200 ; out += 4;
        }
```

> **Bug at `0x2E65E`.** That path adds a map entry but jumps straight to
> `0x2E0E1`, skipping the `fetch += 4`. `clip_set_hw_vertex_format()` then
> passes `vertex_size = fetch` to `vf_set_vertex_attributes()`, which asserts
> `vf->vertex_stride >= offset` — with the fog entry the computed `offset` is 4
> bytes larger than the stride, so the assert fires. Reaching it needs a vertex
> program that reads `vertex.fogcoord` while the fragment program does not read
> `fragment.fogcoord`. **CONFIRMED** by inspection of both the disassembly and
> the shipped `vf.c`; never observed to trigger.

Fog is also the **last** entry in the hardware map, after the generic
attributes — unlike the software map, where point size and fog follow the
texcoords. **CONFIRMED.**

### 2.9 Output-size publication, clip planes, and commit

```
2e0e1:  ctx->[0x14118]->[0x7c] = (out - waste) >> 2         ; MTE output dwords

2e0ff:  planes = ctx->[0xcad0];                             ; Transform.ClipPlanesEnabled
        for (i = 0, j = 0; i < 6; i++)
            if (planes & (1<<i)) { fmt |= (1 << j); out += 4; j++; }

2e156:  fmt |= ((out - waste) >> 2) << 24
        ctx->[0x1411c] = fetch                              ; fetch size, bytes
        ctx->[0x14120] = out                                ; output size, bytes
        memcpy(ctx+0x13c88, map, nr*12)
        ctx->[0x13d78] = nr
2e1e0:  clip_set_hw_vertex_format(ctx->[0x13ba0], map, nr, fetch)
2e20c:  if (ctx->[0x13c78]) psb_scene_state_set_vtxfmt(scene, fmt, dimword)   ; 0x286cd
        ctx->[0x14194] = fmt
        ctx->[0x141a4] = dimword
        ctx->[0x141c0] = fetch
        ctx->[0x13af0] |= 0x100000                          ; dirty: vertex format
```

`ctx+0xcad0` is `ctx->Transform.ClipPlanesEnabled`: `ctx+0xca0c` is
`&ctx->Transform` (`0x93DEA` writes `GL_MODELVIEW 0x1700` there — that is
`_mesa_init_transform`'s `MatrixMode`), and `gl_transform_attrib` places
`ClipPlanesEnabled` at `+0xc4`. `state-model.md` §6 independently records the
same mask at `Transform+0xc4`, and `MAX_CLIP_PLANES` is 6, matching the loop
bound. **CONFIRMED.**

So format-word bits [5:0] are **one bit per *enabled* clip plane, densely
packed** (`j` only advances for enabled planes), and each costs 4 bytes of MTE
output — i.e. the SGX535 emits one clip distance per enabled plane and the
vertex shader must write them. This is hardware-branch-only: the software
branch never touches bits [5:0], because `clip_pipe_clip.c` does user clipping
on the CPU. **CONFIRMED.**

Note also that the clip-plane bytes are added to `out` **after** the store to
`ctx->[0x14118]->[0x7c]` but **before** the `<< 24` in the format word, so the
two counts deliberately differ by the number of enabled clip planes.
**CONFIRMED**; why they differ is **UNKNOWN**.

> **No caching on this branch.** The software branch compares `fmt`, `dimword`
> and the map against the cached copies at `0x2E4AD..0x2E4E9` and returns early
> when nothing changed. The hardware branch has no such test and re-runs
> `clip_set_hw_vertex_format()` and the `0x100000` dirty flag on every atom
> evaluation. **CONFIRMED.**

---

## 3. The hardware layout, tabulated

Order below is emission order, hence byte order.

| # | condition | map entry | fetch bytes | output bytes | format bit |
| --- | --- | --- | --- | --- | --- |
| 1 | `vp_in & POS` **or** `vp->IsPositionInvariant` | `{VF_ATTRIB_POS, EMIT_4F}` | 16 | 16 | `0x1000` |
| 2 | `vp_in & NORMAL` | `{VF_ATTRIB_NORMAL, EMIT_4F}` | 16 | — | — |
| 3 | `vp_in & COLOR0` | `{VF_ATTRIB_COLOR0, EMIT_4F}` | 16 | 16 if `fp_in & COL0` | `0x0800` if `fp_in & COL0` |
| 3b | `!vp_in&COLOR0`, `fp_in&COL0`, `vp_out&COL0` | — | — | 16 | `0x0800` |
| 4 | `vp_in & COLOR1` | `{VF_ATTRIB_COLOR1, EMIT_4F}` | 16 | 16 if `fp_in & COL1` | `0x0400` if `fp_in & COL1` |
| 4b | `!vp_in&COLOR1`, `fp_in&COL1`, `vp_out&COL1` | — | — | 16 | `0x0400` |
| 5 | `vp_in & TEXn`, n = 0..7 | `{VF_ATTRIB_TEX0+n, EMIT_4F}` | 16 | 8/12/12/16 if `fp_in & TEXn` | width word |
| 5b | `!vp_in&TEXn`, `fp_in&TEXn`, `vp_out&TEXn` | — | — | 8/12/12/16 | width word |
| 6 | `fp_in & VARv` and `vp_out & VARv`, v = 0..7 | — | — | 8/12/12/16 | width word |
| 7 | `vp_in & GENERICg`, g = 0..15 | `{16+g, EMIT_4F}` | 16 | — | — |
| 8 | `Point._Attenuated`, or point primitive class | — | — | 4 | `0x0100` |
| 9 | `vp_in & FOG` | `{VF_ATTRIB_FOG, EMIT_1F}` | 4 *(0 — bug, §2.8)* | 4 if `fp_in & FOGC` | `0x0200` if `fp_in & FOGC` |
| 9b | `!vp_in&FOG`, `fp_in&FOGC`, `vp_out&FOGC` | — | — | 4 | `0x0200` |
| 10 | each enabled user clip plane | — | — | 4 | bit `j`, `j` = 0.. |

**Total fetch stride** = `16 * (#POS + #NORMAL + #COLOR0/1 + #TEX + #GENERIC) + 4 * #FOG`.
**Total output size** = `out - waste`, packed to the declared widths, plus 4 per
enabled clip plane.

### 3.1 Attribute-by-attribute contrast with the software layout

Software layout as reversed in `vertex-pipeline.md` §3.2 and re-verified here at
`0x2E24D..0x2E5B5`.

| attribute | software (`*g_hwtnl == 0`) | hardware (`*g_hwtnl != 0`) |
| --- | --- | --- |
| driving bitmask | `fp->InputsRead` only | `vp->InputsRead` for the map, `fp->InputsRead` + `vp->OutputsWritten` for the output |
| position | `{POS, EMIT_4F_VIEWPORT}` 16 B — **window coordinates, CPU-transformed** | `{POS, EMIT_4F}` 16 B — **object coordinates** |
| normal | never present (consumed by Mesa's lighting stage) | `{NORMAL, EMIT_4F}` 16 B when the program reads it |
| colour 0 / 1 | `{COLOR0/1, EMIT_4F}` 16 B when the fragment program reads it | `{COLOR0/1, EMIT_4F}` 16 B when the **vertex** program reads it |
| texcoord n | `{TEX0+n, EMIT_2F / EMIT_3F / EMIT_3F_XYW / EMIT_4F}` — **8/12/12/16 B, packed** | `{TEX0+n, EMIT_4F}` — **always 16 B**; the width only reaches the width word |
| varyings VAR0..7 | `{VF_ATTRIB_16+v, EMIT_2F/3F/3F_XYW/4F}` in the same loop as texcoords | never fetched |
| generic attribs | never fetched | `{16+g, EMIT_4F}` 16 B each |
| point size | `{POINTSIZE, EMIT_1F}` 4 B in the record | not in the record; format bit + 4 output bytes only |
| fog | `{FOG, EMIT_1F}` 4 B, last | `{FOG, EMIT_1F}` 4 B, last (after generics) |
| user clip planes | none — CPU clipping in `clip_pipe_clip.c` | format bits [5:0], 4 output bytes each |
| entry order | POS, COL0, COL1, TEX/VAR, PSIZE, FOG | POS, NORMAL, COL0, COL1, TEX, GENERIC, FOG |
| `ctx+0x1411c` vs `+0x14120` | identical | differ (fetch vs MTE output) |
| re-emit throttling | `memcmp` against the cached map, early-out | none, always re-emits |

**Worked example — fixed function, one 2D texture, lighting off.** Mesa's
`ffvertex_prog.c` program reads `POS`, `COLOR0`, `TEX0` and writes `HPOS`,
`COL0`, `TEX0`; the generated fragment program reads `COL0` and `TEX0` with
width class 1 (three floats, `s,t,q`).

```
software :  POS  EMIT_4F_VIEWPORT @ 0    16
            COL0 EMIT_4F          @16    16
            TEX0 EMIT_3F          @32    12     stride 44   (matches every capture)

hardware :  POS  EMIT_4F          @ 0    16
            COL0 EMIT_4F          @16    16
            TEX0 EMIT_4F          @32    16     stride 48
            fmt  = 0x1800 | (out_dwords << 24), dimword = 3 << (3*slot)
            out  = 16 + 16 + 16 = 48, waste = 4  ->  44 B = 11 MTE dwords
```

So the hardware path *fetches* more per vertex (48 vs 44) and hands the MTE the
same 44-byte post-shader vertex. **CONFIRMED** by construction; the 44-byte
software figure is corroborated by the captures cited in `vertex-pipeline.md`
§3.2.

> **The 48-byte hardware figure is now corroborated on hardware too.** A textured
> quad (`tri_unit -m quad`) captured both ways — see
> [`../work/tcl-capture/`](../work/tcl-capture/README.md) — differs in the
> parameter heap at `+0x003C0`:
>
> ```
>   +0x003c0   software 0x0000002c (44)    hardware 0x00000030 (48)
> ```
>
> exactly the `TEX0` `EMIT_3F` → `EMIT_4F` change predicted above, and nothing
> else in the stride path moves. Both renders pass.

---

## 4. The viewport transform — settled

**The hardware branch does not viewport-transform on the CPU, and the GPU-side
viewport registers exist and are programmed only on that branch.**

Evidence, in order of strength:

1. `EMIT_4F` vs `EMIT_4F_VIEWPORT` (§2.1). `vf.c`'s `insert_4f_viewport_4()`
   applies `vf->vp[]` — scale/translate — while `insert_4f_4()` copies. Only
   the software map ever names a `_VIEWPORT` format, so `vf` performs no
   viewport arithmetic at all on the hardware path. **CONFIRMED.**

2. **Atom 12 is gated on `g_hwtnl`.** Atom 12 (`0x2BE59`, `_NEW_BUFFERS |
   _NEW_VIEWPORT`) is the only writer of `ctx+0x14178..0x1418c`, the six
   viewport floats that `state-model.md` §7.1 decodes as
   `(x+w/2, w/2, fbH-(y+h/2), -h/2, (n+f)/2, (f-n)/2)` and that occupy staging
   presence bit 8. Its first three instructions are:

   ```
   2be6d:  add   $0x28f187,%ebx           ; ebx = 0x2baff4  (GOT)
   2be73:  mov   -0x2c4(%ebx),%eax        ; &g_hwtnl  — the same slot as 0x2db41
   2be79:  cmpl  $0x0,(%eax)
   2be7c:  je    2bfd2                    ; return, emit nothing
   ```

   **CONFIRMED.** With software TNL the GPU never receives a viewport
   transform, which is consistent with the record already being in window
   coordinates. With hardware TNL it does, which is consistent with the record
   being in object coordinates and the USSE program producing clip space.

3. Atom 4 (`0x2ED5C`, `clip_set_viewport()`) has **no** such gate and always
   programs the CPU-side scale/translate pair. That is harmless: `vf` only
   consults it through the `EMIT_*_VIEWPORT` inserters, which the hardware map
   never selects. **CONFIRMED.**

   > Atoms 4 and 12 also disagree on the y-flip predicate — atom 4 calls
   > `psb_target_is_yflipped(fb)` (`0x4981F`), atom 12 branches on
   > `fb->Name == 0` and a renderbuffer byte at `+0x84`. `state-model.md` §7.1
   > already flags this; it now matters more, because the two are used on
   > different paths and can no longer be assumed to agree by construction.

4. The division of labour is therefore: **USSE vertex program → clip space;
   MTE → viewport transform (presence bit 8) and clip distances (format word
   bits [5:0])**. **LIKELY** — parts 1–3 are confirmed code, but that the MTE
   is what consumes bit 8's six floats is inference from their arithmetic form
   and from the fact that nothing else in the parameter stream carries a
   viewport.

---

## 5. How the layout reaches the hardware

### 5.1 The two words in the per-draw staging block

`psb_calculate_vertex_format` publishes exactly two words into the presence
stream (`state-model.md` §7):

| word | staging address | presence bit | scene-state mirror |
| --- | --- | --- | --- |
| vertex-format / output-select | `ctx+0x14194` | 10 | `psb_scene_state+0x484` |
| texcoord widths, 3 bits per slot | `ctx+0x141a4` | 14 | `psb_scene_state+0x494` |

`psbInitAtoms` seeds the presence mask `ctx+0x14124 = 0x00005fc0`, whose bits
10 and 14 are set, so neither word is ever conditionally absent and
`psb_calculate_vertex_format` never touches the mask. **CONFIRMED.**

The mirror is `0x286CD`, called at `0x2E20C` (hardware branch) and `0x2E579`
(software branch):

```
286cd:  psb_scene_flush_prim(scene)          ; 0x27f03 — close the pending draw
286ef:  scene->[0x484] = format_word
286f8:  scene->[0x494] = texcoord_word
28701:  scene->[0x554] |= 1                  ; MTE-block dirty
```

Note the `psb_scene_flush_prim()` at the top: **a vertex-format change always
terminates the pending draw record**, which is the mechanism behind
`GL-IMPLEMENTATION.md`'s "only a state change between draws produces separate
blocks". **CONFIRMED.**

Dirty bit `0x554 |= 1` selects the 0x150-byte MTE state block rebuilt by
atom 15 (`0x2CCA3`) into `scene_state+0x38`. Which dword of that block the two
words land in is **UNKNOWN** — that is an open item of `state-model.md`, not
resolved here.

### 5.2 The format word, generalised

```
bits [31:24]  (out - waste) / 4        MTE output vertex size, in dwords,
                                       including the clip-plane distances
bit  12       position present
bit  11       COLOR0 present
bit  10       COLOR1 present
bit   9       fog        (1 float)
bit   8       point size (1 float)
bits [5:0]    one bit per *enabled* user clip plane, densely packed
                                       (hardware branch only)
bits [23:13], [7:6]                    never written by either branch — UNKNOWN
```

Identical field layout on both branches; the software branch simply never sets
[5:0] and uses `size / 4` (fetch == output) for [31:24]. **CONFIRMED.**

### 5.3 The three derived sizes

| field | value | consumed by |
| --- | --- | --- |
| `ctx+0x141c0` | fetch stride, **bytes** | `pbr_allocate_vb` `0x26802`, `pbr_allocate_vertices` `0x26CC6` (the `vertex_size == current.vertex_size` assert), atom 9 `0x2D9ED` |
| `ctx+0x1411c` | fetch stride, bytes | written, **never read anywhere in the binary** |
| `ctx+0x14120` | MTE output size, bytes | `upload_vs_pds_primary_hw` `0x428A2` → `prim_state->[0x38]` |
| `ctx+0x14118 ->[0x7c]` | `(out - waste)/4`, dwords | the 0x88-byte vertex-program variant object; consumer **UNKNOWN** |

The `0x14120` chain resolves an open question. `upload_vs_pds_primary_hw` does

```
4289f:  mov  0x14120(%edx),%eax
428ab:  mov  %eax,0x38(%ecx)            ; prim_state->[0x38] = MTE output bytes
```

and `psb_ta_index_list` (`vertex-pipeline.md` §6.2) builds draw-record word 6 as

```
w6 = ( ceil(prim_state->pds_data_dwords / 4)   & 0x3f )
   | ((ceil(vtxfmt->[0x10] / 4)      & 0x1ff)  << 8 )
   | ( ceil(prim_state->[0x38] / 4)            << 25);
```

so **bits [31:25] of draw-record word 6 are the MTE output vertex size in
dwords**, while bits [16:8] are the *fetched* vertex size in dwords. On the
software path the two are equal, which is exactly why every capture showed the
same value in all three fields and why `XPSB_DRAW_KIND(g)` appeared to work.
On the hardware path they diverge. **CONFIRMED**, and it supersedes
`vertex-pipeline.md` §8.3's "bits [31:25] … meaning not determined".

### 5.4 Two vertex-fetch PDS programs, selected by `g_hwtnl`

The DMA that loads the record into USSE primary attributes is built by
`psb_vs.c`. There are two builders, named by their own asserts
(`0x2baff4-0x610bb = 0x259f39` → `"psb_vs.c"`; `+0x9` →
`"upload_vs_pds_primary_hw"`; `+0x22` → `"upload_vs_pds_primary"`):

| function | address | naming assert |
| --- | --- | --- |
| `upload_vs_pds_primary` | `0x40355` | `0x40570`: `psb_vs.c:879`, `__func__ = "upload_vs_pds_primary"` (`0x2baff4-0x6108c = 0x259f68`) |
| `upload_vs_pds_primary_hw` | `0x4252D` | `0x426E1`: `__func__ = "upload_vs_pds_primary_hw"` (`0x2baff4-0x610b2 = 0x259f42`) |

A third name, `use_set_rcnt` (`0x259f5b`), appears at `0x403ED` *inside*
`upload_vs_pds_primary` — GCC keeps the original `__func__` for inlined code,
so the descriptor loop below is inlined `use_set_rcnt`, `psb_vs.c:169`.
**CONFIRMED.**

The selection, at `0x29E92`:

```
29e92:  eax = *(GOT-0x2c4)                     ; &g_hwtnl
29e98:  if (*g_hwtnl == 0)          goto sw
29e9d:  if (ctx->[0x1410c] == 0)    goto sw
        upload_vs_pds_primary_hw(ctx, …);      ; 0x4252d
        ctx->[0x1410c] = 0;                    ; one-shot
        goto done
sw:     upload_vs_pds_primary(…);              ; 0x40355
```

`ctx+0x1410c` is one of the three latches stage 0 sets at `0x52F1F`.
**CONFIRMED.**

> **Corrected, 2026-08-20.** The two paragraphs that stood here read the
> `0x403DA` loop as building `DOUTD` descriptors and the `0x425AE`/`0x425DF`
> `memcpy`s as copying precompiled ones. Both readings are wrong. Full account
> in [`../work/vertex-pds/`](../work/vertex-pds/README.md) §8; the corrected
> version follows.

**Neither uploader synthesises `DOUTD` descriptors in its own body.** Both call
the same helper, `0x381A0`, once — at `0x40567` (software) and `0x426D8`
(hardware) — with `{vb->[0], vb->[4], vb->[0x10] * 4}`, i.e. *one vertex*. That
helper is the only producer of `DOUTD` control words in the binary, and it
splits the range into one or two descriptors:

```
381ab:  d = size / 4                                   ; dwords
381bc:  if (d > 16) find largest bs in 15..2 with d % bs == 0 and d/bs <= 16
38291:  ctl = ((bs-1) << 21) | ((d/bs - 1) << 4) | (bs-1) | 0x80000000   ; ndesc = 1
        ; no divisor: split 16 + remainder
38202:  ctl0 = ((d & ~0xf) - 0x10) | 0x01e0000f                          ; BSIZE 16, not last
38246:  ctl1 = ((rem-1) << 21) | ((d - rem) << 8) | (rem-1) | 0x80000000 ; ndesc = 2
```

which is the ≤16-dword burst rule of `vertex-pipeline.md` §3.5 in its exact
form: `BSIZE-1` in `[3:0]`, `BLINES-1` in `[7:4]`, `AO` in `[18:8]`, `STRIDE` in
`[29:21]` (always `BSIZE-1`, i.e. contiguous), last in `[31]`. It reproduces
`0x8140000a` (11 dwords), `0x8160000b` (12), `0x80600003` (4), `0x81c0000e` (15)
and the split pair `0x01e0000f` + `0x80001000` (17) from the corpus and from
`work/tcl-capture/heap-hw-4400.bin`. **CONFIRMED.**

What the `0x403DA` loop actually builds is the **vertex USE program**. `0x30E22`
writes one 8-byte USSE instruction through `use_next_inst` (`0x2FABD`) into the
`count * 8` buffer `0x30FFD` allocated; `w0` and `w1` are USE register operands
of the form `(regnum << 4) | bank`, bank 1 = `o` and bank 2 = `pa`; the burst
count goes into `word1[15:12]`, the repeat count. The `assert` at `0x403ED` is
`psb_use.h:169`, `"rcnt != 0"` — a USE **repeat count**, which is what the
inlined `use_set_rcnt` is for. Reassembling the bits and disassembling with
`tools/isa-usse/usse-dis` gives, for an 11-dword vertex,

```
mov.skipinv.repeat11 o0, pa0
emitvtx.freep #0, #0                       ; + .end, set by 0x30FB7
```

which is bit-identical to the software-path vertex program
`work/attrib-binding` §10 and `work/tcl-capture` both captured. **CONFIRMED.**

**`upload_vs_pds_primary_hw`** likewise copies **USSE instructions**, not
descriptors — as `hw-tcl-vertex-program.md` §5.1/§5.3 already had it:

```
42556:  variant = ctx->[0x14118]; owner = variant->[0x20]
425ae:  memcpy(use, owner->[0xa8], owner->[0xac] * 8)              ; compiled vertex program
425df:  memcpy(use + owner->[0xac]*8, variant->[0x78], variant->[0x6c] * 8)  ; MTE epilogue
```

`owner->[0xa8]` is the compiled USSE instruction pointer and `owner->[0xac]` the
instruction count; `variant->[0x78]` is the `emitvtx` epilogue built by `0x2E72C`
at `0x2E7E1`. The vertex fetch itself is identical on both paths. **CONFIRMED.**

### 5.5 The primitive-pipeline format — atom 9, `0x2D940`

Not the hardware fetch format, but it *contains* it and is worth recording
because it is the only other consumer of the cached map. Atom 9 ends in
`clip_set_prim_vertex_format()` (shipped source) and builds:

```
2d96c:  map[0] = { 0x14 /*VF_ATTRIB_VERTEX_HEADER*/, EMIT_1F }   ; 4 B
2d98f:  if (ctx->[0x13bc4] & 1)
            map[1] = { 0x13 /*VF_ATTRIB_CLIP_POS*/, EMIT_4F }    ; +16 B
2d9e2:  memcpy(&map[nr], ctx+0x13c88, ctx->[0x13d78] * 12)       ; append the hw map
2d9e7:  size = base + ctx->[0x141c0]
2da04:  if (!(psb->[0x8918] && psb->[0x8851]) &&
            (!ctx->VertexProgram._Current ||
             !ctx->VertexProgram.TwoSideEnabled))  goto emit
2da2b:  if (fp_in & FRAG_BIT_COL0) { map[nr++] = { 0x11 /*BFC0*/, EMIT_4F }; size += 16; }
2da55:  if (fp_in & FRAG_BIT_COL1) { map[nr++] = { 0x12 /*BFC1*/, EMIT_4F }; size += 16; }
2da9d:  clip_set_prim_vertex_format(clip, map, nr, size)
```

`VertexProgram.TwoSideEnabled` is `ctx+0x1250b` = `&ctx->VertexProgram + 3`.
**CONFIRMED.** This is the layout `clip_pipe_*` uses for CPU-side clipping,
two-sided lighting and unfilled-polygon expansion; it is a *superset* of
whichever vertex format was selected.

---

## 6. What forces the software layout

### 6.1 Stage 0's predicates, identified

`vertex-pipeline.md` §1.1 recorded "eight predicate tests on GLcontext bytes"
at `0x52E49` without identifying them. They are:

```
52e49:  if (ctx->[0x9915])                             -> 52eb9  SOFTWARE
52e52:  if (ctx->[0xbd5] || ctx->[0xb7f])
52e64:      if (ctx->[0xad09])                         -> 52eb9  SOFTWARE
52e6d:  if (ctx->[0xad33])                             -> 52f9e  SOFTWARE
52e7a:  if (ctx->[0xab21])                             -> 52f9e  SOFTWARE
52e87:  if (ctx->[0x13b7c])                            -> 52f85  HARDWARE
52e94:  if (ctx->[0x13bd8])                            -> 52f9e  SOFTWARE
52ea1:  if ((uint16)ctx->[0x13bc8] & ctx->[0x13bd4])   -> 52f9e  SOFTWARE
        else                                           -> 52f85  HARDWARE
```

| offset | field | status |
| --- | --- | --- |
| `0x9915` | `ctx->Light.Model.TwoSide` | **CONFIRMED** — `sizeof(gl_lightmodel)=0x18`, `sizeof(gl_material)=0xc0`; `Light.Enabled` is at `0x99dc` (from `_mesa_update_tnl_spaces`, `main/light.c:1208`), so `&Light.Model = 0x9904` and `TwoSide = +0x11`. Written by `_mesa_init_lighting` (`0x92326`) and `_mesa_LightModelfv` (`0x92868`) |
| `0xbd5`, `0xb7f` | two `ctx->Extensions` booleans | **LIKELY** `ARB_point_sprite` / `NV_point_sprite` — `0xb7f` is set by both `_mesa_enable_2_0_extensions` (`0x720F0`) and `_mesa_enable_sw_extensions` (`0x72400`), `0xbd5` only by the latter, and they gate a `Point.PointSprite` test |
| `0xad09` | `ctx->Point.PointSprite` | **CONFIRMED** — `&ctx->Point = 0xace8` (§2.7), `PointSprite` at `+0x21` |
| `0xad33` | `ctx->Polygon.StippleFlag` | **CONFIRMED** — `&ctx->Polygon = 0xad24` (§2.7), `StippleFlag` at `+0x0f` |
| `0xab21` | `ctx->Line.StippleFlag` | **CONFIRMED** — `gl_light_attrib` ends at `0xab20` (`_BaseColor[2][3]` at `0xab08`), so `&ctx->Line = 0xab20` and `StippleFlag` is `+1` |
| `0x13b7c` | driver flag, also tested by atoms 0 and 2 | **UNKNOWN** (behaves like "meta-operation active") |
| `0x13bd8` | `psbFallback()` mask | **CONFIRMED** by `state-model.md` §2 |
| `0x13bc8`/`0x13bd4` | per-primitive-class software mask / this draw's class mask | **CONFIRMED** by `state-model.md` §6 |

So the features that force the software vertex layout are: **two-sided
lighting, point sprites, polygon stipple, line stipple**, any active
`psbFallback` bit, and any primitive class flagged for the software pipeline
(polygon mode, wide lines, etc.). Plus the unconditional
`VB->Count <= 4999` rule at `0x52E0C`. **CONFIRMED.**

### 6.2 Stage 0's tail, corrected

`vertex-pipeline.md` §1.1's sketch of the funnel is incomplete. The full tail:

```
52f85:  restore = 1
52f8c:  if (ctx->VertexProgram._Current != NULL) {
52ee0:      g_A = 1 ; restore = 0
        }
52ef1:  psb_state_vertprog_update(ctx)                ; 0x2e864 (psb_state_vertprog.c)
52efc:  psb_select_vp_variant(ctx)                    ; 0x2e7f2 -> ctx[0x14118]
52f04:  _mesa_load_state_parameters(ctx, vp->Base.Parameters)   ; 0x2ed23
52f09:  VB->AttribPtr[VF_ATTRIB_CLIP_POS] = VB->ObjPtr
52f15:  ctx[0x14104] = ctx[0x14108] = ctx[0x1410c] = 1
52f57:  psb_hw_draw(ctx->[0x13ba0], &tnl->vb)         ; 0x4626c
52f61:  if (restore) ctx->VertexProgram._Current = NULL
        return GL_FALSE
```

`0x2E7F2` lazily `_mesa_calloc(0x88)`s the per-program hardware variant, hangs
it off `ctx->[0x14114]->[0x0c]`, back-links `variant->[0x20]`, and stores it in
`ctx+0x14118` — the object `psb_calculate_vertex_format` writes `+0x7c` into
and `upload_vs_pds_primary_hw` reads its descriptor arrays from.
**CONFIRMED.** The `restore` dance means one of the three calls synthesises a
`_Current` when none is bound (**LIKELY** `0x2E864`, `psb_state_vertprog.c`,
which `vertex-pipeline.md` §2 shows generating the `position_invariant`
prologue) and it is torn down again afterwards.

### 6.3 What the hardware layout cannot express

* **`VERT_ATTRIB_WEIGHT` (1), `VERT_ATTRIB_COLOR_INDEX`/`POINT_SIZE` (6) and
  `VERT_ATTRIB_EDGEFLAG` (7) are never tested and never fetched.** A vertex
  program reading `vertex.weight`, `vertex.attrib[6]` or `vertex.attrib[7]`
  receives nothing, and there is no fallback for it. **CONFIRMED** (the bit
  tests simply do not exist), consequence **LIKELY** silent misrendering.
* **No packed formats.** Every fetched attribute except fog is 16 bytes. There
  is no `EMIT_2F`/`EMIT_3F`/`EMIT_3F_XYW` and no `EMIT_4UB_*` in the hardware
  map, so a 2-component texcoord still costs a full `float4` of vertex-buffer
  bandwidth. **CONFIRMED.**
* **Per-vertex point size cannot be fetched** — the format bit and the 4 output
  bytes exist, but no map entry does, so the value must be produced by the
  vertex shader (`VERT_RESULT_PSIZ`). **CONFIRMED.**
* The fog stride bug of §2.8 and the `VF_ATTRIB` slot collision of §2.6 are
  reachable-in-principle asserts, not fallbacks.
* Everything §3.4 of `vertex-pipeline.md` says still holds: `_tnl_import_array`
  has already converted every GL array type to `GLfloat` before `vf` sees it,
  so **arbitrary vertex-array types, strides, interleaving and VBOs never reach
  the hardware on either path.**

---

## 7. Open questions

* **No capture exists.** Everything above is static. The one experiment that
  would settle it is a single `glDrawArrays` of more than 4999 vertices with
  `INTEL_NO_HWTNL` unset, or any draw with an `ARB_vertex_program` bound
  (`ctx->VertexProgram._Current != NULL` alone is enough — §6.1). Dumping the
  vertex buffer would immediately confirm or refute "object-space positions,
  48-byte stride" for the §3.1 example.
* Which dword of the 0x150-byte MTE state block (`scene_state+0x38`) receives
  the format word and the width word. `state-model.md` leaves the block
  undecoded.
* Format-word bits [23:13] and [7:6]: never written by either branch.
* Why `ctx->[0x14118]->[0x7c]` excludes the clip-plane dwords while format-word
  bits [31:24] include them; and who reads `+0x7c`.
* The meaning of the three separate latches `ctx+0x14104`, `+0x14108`,
  `+0x1410c`. Only `0x14104` (gate on this atom) and `0x1410c` (gate on the PDS
  uploader choice) have identified readers; `0x14108` has none.
* `ctx+0x1411c` is computed and stored on both branches and never read. Dead,
  or read by code this pass did not reach.
* Whether the MTE really is what consumes presence bit 8's six viewport floats,
  and whether clip-plane distances really are what format bits [5:0] select
  (both **LIKELY**, neither proven).
* The identity of `ctx+0x13b7c`, which appears in stage 0, in both branches of
  the point-size test, and in atoms 0 and 2.
* ~~The exact layout of the precompiled DMA descriptor arrays at
  `owner->[0xa8]`/`variant->[0x78]`.~~ **Void.** They are not DMA descriptors;
  they are 64-bit USSE instructions — the compiled vertex program and its MTE
  epilogue. See §5.4 as corrected and
  [`../work/vertex-pds/`](../work/vertex-pds/README.md) §8.
* **Settled:** the vertex PDS program's data segment is 12 dwords and its code
  segment is four or five instructions, identical on both paths; the two
  uploaders differ in exactly four data-segment dwords, all four of which are
  confirmed against the textured-quad hardware capture.
  [`../work/vertex-pds/`](../work/vertex-pds/README.md) §3–§4.
* Whether `prog->[0x38]` — which the software uploader fills with the vertex
  size in *dwords* and the hardware uploader with `ctx->[0x14120]`, the MTE
  output size in *bytes* — is a deliberate reuse or a unit bug. `0x3FA61`
  divides 64 by it on both paths. **Not determined**; needs the consumer of
  `prog->[0x3c]`/`[0x40]`.


## Viewport — confirmed on hardware

The static claim (atom 12 at `0x2BE59` early-outs when `*g_hwtnl == 0`, so the
GPU-side viewport registers are programmed only on the hardware path) is now
confirmed by the vertex data itself. Same textured quad, same viewport, vertex
buffer at buffer 5 `+0x45800`:

| path | first vertices | space |
| --- | --- | --- |
| software | `12.8`, `115.2`, `0.5`, `1.0` | **screen** — the CPU already applied the viewport |
| hardware | `-0.8`, `0.8`, `0.0`, `1.0` | **NDC** — untransformed |

`(1 ± 0.8) / 2 × 128 = 12.8 / 115.2` exactly, so the two are the same geometry
either side of the viewport transform. This also closes the long-standing
`GL-IMPLEMENTATION.md` question of whether the hardware viewport group is
consumed by anything: it is, by this path and only this path.
