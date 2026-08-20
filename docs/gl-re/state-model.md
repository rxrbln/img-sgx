# The GL state model — how OpenGL state becomes SGX535 hardware state

Copyright (C) 2026 Rene Rebe <rene@exactco.de>

Everything here is read off `objdump -d` of
`upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/dri/psb_dri.so`
(2.8 MB, i386, local symbols stripped, 1636 dynamic symbols) plus
`objdump -s` dumps of its `.data`, `.data.rel.ro` and `.rodata`, cross-read
against the Mesa 7.4 sources shipped beside it in
`upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/mesa/`.

Every struct offset used below was *measured* — a throw-away program that
`#include`s the shipped `main/mtypes.h` and prints `offsetof` for each field,
built `-m32 -DPTHREADS` (see §0 — the `PTHREADS` part matters; getting it
wrong shifts every `gl_framebuffer` field by 0x14).

Function and source-file names come from the binary's own `assert()` strings,
which the vendor left in the release build (see §0.4). They are the vendor's
names, not guesses.

Cross-checked against `GL-IMPLEMENTATION.md`,
`tools/xpsb-open/disasm/emit-pixel-shader.md`, `gl-re/binary-map.md` and the
parallel vertex-pipeline track. Agreements are called out, and so are the two
places where the disassembly contradicts `GL-IMPLEMENTATION.md` and the one
place where it corrects `binary-map.md`.

Address sanity: every function cited here lies in `0x250f4`–`0x53ff0`, the
`psb_*.c` / `intel_*.c` driver region that `binary-map.md` §1.2 establishes.
Nothing here is in Imagination's USC compiler (`0x1bdaca`–`0x254fd8`).

Anything not established is marked **not determined**.

A second pass in [`../work/gl-re-followup/`](../work/gl-re-followup/README.md)
closed several of them and is folded into §5, §6.1, §6.4, §7 and §11 here: the
per-draw stream turned out to be a *delta* mask 16 bits wide, face culling is
fully decoded, `glLineWidth` does reach the hardware, and the alpha test lands
in the fragment program's constant block. Corrections are marked in place.

---

## 0. Calibration

### 0.1 PIC base

Every function starts

```
call   1ead7                 ; 1ead7: mov (%esp),%ebx ; ret
add    $0x2xxxxx,%ebx
```

so `ebx = <return address> + <the added constant>`. Every such pair in the
binary resolves to **`ebx = 0x2BAFF4`**, exactly the address of `.got.plt`.
`lea -0xNNNN(%ebx),%eax` is therefore the absolute address `0x2BAFF4 - 0xNNNN`,
and that identity resolved every function pointer, jump table and string in
this document. Section `Addr == Off` for `.rodata`; for the writable sections
`Off = Addr - 0x1000`.

### 0.2 The context layout

`psbInitState` at **`0x4F320`** is a straight-line list of `lea`s caching
pointers to Mesa state blocks in the driver's context. `psb_context` embeds
`GLcontext` at offset 0 (`sizeof(GLcontext) == 0x13A88`; every driver-private
field lies above that), so these `lea`s *are* the `GLcontext` field offsets,
and they matched the `offsetof` program exactly:

```
0x13a90 = &ctx->Color      (ctx+0x0c40)   0x13ab0 = &ctx->PolygonStipple (0xad44)
0x13a94 = &ctx->Depth      (ctx+0x0ff0)   0x13ab4 = &ctx->Scissor        (0xadc4)
0x13a98 = &ctx->Fog        (ctx+0x106c)   0x13ab8 = &ctx->Stencil        (0xadd8)
0x13a9c = &ctx->Hint       (ctx+0x10a0)   0x13abc = &ctx->Texture        (0xae38)
0x13aa0 = &ctx->Light      (ctx+0x10c4)   0x13ac0 = &ctx->Transform      (0xca0c)
0x13aa4 = &ctx->Line       (ctx+0xab20)   0x13ac4 = &ctx->Viewport       (0xcaf8)
0x13aa8 = &ctx->Point      (ctx+0xace8)   0x13ac8 = &ctx->VertexProgram  (0x12508)
0x13aac = &ctx->Polygon    (ctx+0xad24)   0x13acc = &ctx->FragmentProgram(0x12e30)
```

Confirmed independently: `ctx+0x13700` is compared against `GL_RENDER`
(`0x1c00`), and `offsetof(GLcontext, RenderMode) == 0x13700`.

### 0.3 The `PTHREADS` trap

`_mesa_initialize_framebuffer` at `0x7B570` does `_mesa_bzero(fb, 0x380)` and
`rep movsl` of `0x34` dwords into **`fb+0x24`**. `sizeof(gl_config) == 0xd0 ==
0x34*4`, so `gl_framebuffer::Visual` is at `0x24`, not the `0x10` an
unmodified host build gives. The difference is `_glthread_Mutex`, a real
`pthread_mutex_t` (24 bytes) only when `PTHREADS` is defined. With
`-DPTHREADS` everything lines up:

```
fb+0x018 Name        fb+0x0f8 Width     fb+0x100 _Xmin   fb+0x110 _DepthMax
fb+0x01c RefCount    fb+0x0fc Height    fb+0x104 _Xmax   fb+0x114 _DepthMaxF
fb+0x024 Visual      fb+0x11c _Status   fb+0x108 _Ymin   fb+0x118 _MRD
fb+0x070 Visual.depthBits             fb+0x10c _Ymax
fb+0x074 Visual.stencilBits           fb+0x360 _ColorDrawBuffers[0]
```

`GLcontext` contains no mutex, so its offsets are unaffected. Corroborated by
`psbCreateBuffer` at `0x4BB8B`, which tests `mesaVis+0x4c == 24` and
`mesaVis+0x50 == 8` — `gl_config::depthBits` and `stencilBits`.

### 0.4 The binary de-strips itself

`assert()` was left enabled. Every call site loads `__FILE__`, the line number
and the enclosing function name. Scanning all 844 `__assert_fail` sites and
resolving the three string operands gives named functions with addresses. For
this track:

| module | functions recovered |
| --- | --- |
| `psb_state_mteusse.c` | `psb_translate_stencil_op` :72, `psb_translate_stencil_func` :96, `psb_translate_depthfunc` :121, `psb_translate_isp_prim` :150 |
| `psb_state_clip.c` | `translate_fill` :43, `get_offset_flag` :54 |
| `psb_state_fragprog.c` | `build_ckey` :148 |
| `psb_state_texctrl.c` | `translate_tex_format` :83, `psb_set_texctrl` :131/222/235/241 |
| `psb_state_vertex.c` | `psb_calculate_vertex_format` :108/211/256/365 |
| `psb_state_vertprog.c` | `position_invariant` :143 |
| `psb_use_blend.c` | `setDstReg` :35, `translateblendeqsop2` :131, `translateblendeqsop3` :148, `psbGenerateBlendCode` :1002 |
| `psb_scene_state.c` | `emit_mte_state` :77, `emit_input_const_state` :321/354/362, `psb_upload_input_state_program` :871, `psb_upload_state_program` :799, `psb_diff_mte_states` :976 |

There is a matching set for `clip/clip_context.c`, `clip/clip_pipe*.c`,
`vf/vf.c` — and **those are shipped as source** in
`mesa/src/mesa/clip/` and `mesa/src/mesa/vf/` (Tungsten Graphics'
`draw` module, renamed, MIT-licensed). That makes the CPU half of the state
model readable rather than reversible; §6 uses it.

`binary-map.md` §1.4/§1.6 does this inventory exhaustively (844 sites, 81
files) and should be preferred as the general reference. One gap in its §1.6
tiling matters for this track:

> **`psb_state_fragprog.c` is missing from the map's per-file table.** That
> table jumps from `psb_state_mteusse.c` (`0x2bce9`) straight to
> `psb_state_texctrl.c` (`0x2d2f9`), but the assert site at **`0x2CA5F`**
> carries `psb_state_fragprog.c` / `build_ckey` / line 148, and `0x2CA5F` lies
> inside that range. The file is real — its name string sits at `0x258563` in
> `.rodata`, between `psb_state_mteusse.c` and `psb_state_texctrl.c`. On the
> single assert plus the atom boundaries it occupies roughly
> **`0x2C610`–`0x2D2F9`**, which is atoms 6, 7, 13, 14 and 15 — the whole
> fragment-program and blend key machinery. The map's tiling rule ("first
> attributed function of each file to the first of the next") silently absorbs
> any file whose only assert sites fall inside a neighbour's span, so this is a
> known limitation of the method rather than a mis-read.

Because of that, file attributions below are given only where an assert site
proves them directly, and functions between two attributed spans are left
unattributed rather than assigned by tiling.

### 0.5 The path this describes

Per the parallel vertex-pipeline track: the driver replaces
`_tnl_render_stage`, and stage 0 at `0x52DA0` routes any draw of **≤ 4999
vertices** through Mesa's software TNL and the `clip` module. The hardware TCL
path at `0x4626C` is unreversed, and no capture in this tree exercises it.
**Everything below, and every number in `GL-IMPLEMENTATION.md`, is the
software-TNL path.** Where a state bit looks unused, that may only mean it is
live on the path nothing has captured. This caveat is repeated where it bites.

---

## 1. `dd_function_table` — no per-state callbacks exist

`binary-map.md` §3 has the authoritative inventory: **68 distinct slots from
nine installers**, with `offsetof(GLcontext, Driver) = 0xf0` and
`sizeof(dd_function_table) = 0x2ec` both verified against the binary. That
table is not reproduced here. Independently reached and agreed: I resolved the
ten GOT-loaded slots (`Clear → 0x47f51`, `Accum → 0x114b32`,
`Bitmap → 0x114ce4`, `DrawPixels → 0x4b028`, `ReadPixels → 0x4b084`,
`CopyPixels → 0x4afd4`, the four `CopyColor*`/`CopyConvolution*` `_swrast_`
entries) by reading the GOT image directly, and all ten match the map.

I reached the installer set from the other end — `_mesa_init_driver_functions`
is called from exactly one site, `0x49044`, inside **`intelInitDriverFunctions`
at `0x4902B`**, which then calls `0x4F49E` (texture), `0x4AE81` (pixel) and
`0x4730F` (buffer). The remaining five installers are reached from
`psbCreateContext` and `intelInitContext` rather than from `0x4902B`, which is
why they do not appear in that chain; the map found them by scanning for stores
instead, which is the better method for this question.

The load-bearing negative result is the map's and it is confirmed here:
**none of `AlphaFunc`, `BlendColor`, `BlendEquationSeparate`,
`BlendFuncSeparate`, `ColorMask`, `CullFace`, `DepthFunc`, `DepthMask`,
`DepthRange`, `Fogfv`, `LineWidth`, `LogicOpcode`, `PolygonMode`,
`PolygonOffset`, `Scissor`, `ShadeModel`, `StencilFuncSeparate`,
`StencilMaskSeparate`, `StencilOpSeparate`, `TexEnv` or `TexParameter` is
installed.** The brief's "find the backend's `DepthFunc`/`BlendFunc`/`CullFace`
implementations" has the answer: they do not exist.

**Correction to an earlier draft of this document:** it stated "there is no
`Enable`". There is one, at **`0x397B0`** (`psb_cb_program.c`, installed by
`0x397E1`), and it is thirteen instructions:

```
397b9: if (cap == GL_VERTEX_PROGRAM_ARB)   ctx[0x13af0] |= 0x400;
397c1: if (cap == GL_FRAGMENT_PROGRAM_ARB) ctx[0x13af0] |= 0x200;
397df: ret
```

It translates nothing — it sets two private dirty bits for the two
program-object enables and ignores every other capability, including
`GL_DEPTH_TEST`, `GL_BLEND`, `GL_STENCIL_TEST`, `GL_CULL_FACE`,
`GL_ALPHA_TEST`, `GL_SCISSOR_TEST` and `GL_DITHER`. So the *conclusion* stands
unchanged, and in fact this hook corroborates the atom masks in §2: dirty bit
`0x200` is "fragment program changed", exactly the `psb_mask` carried by
atoms 6 and 14.

`UpdateState` — `intelInvalidateState` at **`0x490D0`**, 145 bytes — is:

```
490f7: _swrast_InvalidateState(ctx, new_state)
49103: _vbo_InvalidateState(ctx, new_state)
4910f: _tnl_InvalidateState(ctx, new_state)
49147: ctx->psb.mesa_dirty |= new_state          ; ctx+0x13aec
4914d: ctx->psb.psb_dirty  |= 1                  ; ctx+0x13af0
```

Nothing else. **No GL state is translated at the point of the GL call.**
Everything is read out of `ctx->` at validate time by the atom list in §2. For
an open driver this is the single most important structural fact: the whole
"when does `glDepthFunc` reach the hardware" question has one answer — it does
not, until the next draw.

### 1.1 `intelInvalidateState` is not the state model

The coordinator's brief framed `0x490D0` as "your entry point … and therefore
the entire state model", with the method "read one large function and work out
which `ctx->` fields it consults". **That is not what the binary does, and it
would send an open-driver author to the wrong place.** `0x490D0` is 145 bytes,
consults no GL state at all, and writes no hardware word. It ORs two integers.

The state model is three things:

```
psbCreateContext   0x371F0 : _mesa_calloc(0x141C8) for psb_context, then
                             0x37251 -> psbInitAtoms
psbInitAtoms       0x2B3D4 : build the 17-entry atom table (§2)
psbValidateState   0x4F3EF : walk it, testing each atom's two masks
```

and the seventeen `emit` functions those atoms point at, which live in the
`psb_state_*.c` group. `binary-map.md`'s own §3.3 says exactly this — "the
actual register emission happens later, in the `psb_state_*.c` group
(0x2b5c4–0x2f420) driven from the draw path" — so this is a correction to the
brief's summary of the map, not to the map. The map is right.

Two incidental confirmations from `psbCreateContext`: `sizeof(psb_context) ==
0x141C8`, which means the per-draw staging block mapped in §7 (`0x14124` …
`0x141c0`) occupies the **last 0xA8 bytes of the context struct** and ends one
dword short of its end; and `ctx->Const.MaxTextureUnits`,
`MaxTextureImageUnits` and `MaxTextureCoordUnits` are all set to 8 at
`0x372AD`, matching `GL-IMPLEMENTATION.md`.

### 1.2 Two hooks worth naming

* `Viewport` (`0x4819A`) does **not** program a viewport. It compares
  `ctx->Viewport.Width/Height` against the current scene's `w`/`h`
  (`ctx+0x13c2c`, fields `+0x24`/`+0x28`) and, if the viewport has grown past
  the scene *and* `GL_SCISSOR_TEST` is off, resizes the scene (`0x24D7F`).
* `DrawBuffer`/`ReadBuffer` both funnel into `psbUpdateDrawBuffer` at
  `0x473BD`, which requires `fb->_Status == GL_FRAMEBUFFER_COMPLETE` and falls
  back to software when `fb->_NumColorDrawBuffers > 1`.

---

## 2. The atom list — the real state model

`psbInitAtoms` at **`0x2B3D4`** mallocs `0x44` bytes, sets the count to
**`0x11` (17)** and `memcpy`s a static array of 17 atom pointers from
`0x2BB200`. Each atom is 16 bytes:

```c
struct psb_state_atom {
    const char *name;      /* all 17 share one format string */
    GLbitfield  mesa_mask; /* tested against ctx+0x13aec (Mesa _NEW_*)   */
    uint32_t    psb_mask;  /* tested against ctx+0x13af0 (private dirty) */
    void      (*emit)(GLcontext *);
};
```

The walker is `psbValidateState` at **`0x4F3EF`**:

```
4f3fa: edi = &ctx->dirty[0]                     ; ctx+0x13aec, ctx+0x13af0
4f40c: cache ctx->DrawBuffer -> 0x13ad0, ReadBuffer -> 0x13ad4,
       ctx->RenderMode -> 0x13ad8
4f454: for (i = 0; i < ctx[0x13af8]; i++) {
4f463:     a = ctx[0x13af4][i];
           if ((a->mesa_mask & dirty[0]) || (a->psb_mask & dirty[1]))
4f475:         a->emit(ctx);
       }
4f480: dirty[0] = dirty[1] = 0;
```

Atom index 14 is special: if its pointer still equals the static `0x2B3348`,
`psbInitAtoms` replaces it with a per-context copy at `ctx+0x13b90`.

The table is built per context: `psbCreateContext` calls `psbInitAtoms` at
`0x37251`, immediately after installing the `dd_function_table`.

### The seventeen atoms, in emit order

Module attribution is from assert sites only (see §0.4); atoms whose emit
function contains no assert are marked by job alone.

| # | emit | `_NEW_*` mask | psb mask | module / job |
| --- | --- | --- | --- | --- |
| 0 | `0x2BAE0` | RENDERMODE TEXTURE POLYGON LINE | 0 | software-fallback probe; per-prim-class software mask `ctx+0x13bc8` |
| 1 | `0x2B652` | PROGRAM BUFFERS RENDERMODE POLYGON POINT LINE LIGHT | 0 | 32-byte `struct clip_state` → `clip_set_state()`; calls `psb_state_clip.c`'s `translate_fill` and `get_offset_flag` |
| 2 | `0x2D124` | 0 | 0x74 | `clip_set_render()` — pick hardware or software renderer |
| 3 | `0x2B4E0` | TRANSFORM | 0 | `clip_set_userclip()` — user clip planes |
| 4 | `0x2ED5C` | BUFFERS VIEWPORT | 0 | `clip_set_viewport()` — CPU transform scale/trans |
| 5 | `0x2D2F9` | TEXTURE | 0 | `psb_state_texctrl.c` — `psb_set_texctrl()` |
| 6 | `0x2C852` | TEXTURE STENCIL COLOR | 0x200 | `psb_state_fragprog.c` `build_ckey()` (assert-proven) — 60-byte shader key |
| 7 | `0x2C610` | COLOR | 0x02000200 | 16-byte **blend / logic-op / colour-mask / alpha-test** shader key |
| 8 | `0x2DAAD` | 0 | 0x242 | `psb_state_vertex.c` `psb_calculate_vertex_format()` (assert-proven) |
| 9 | `0x2D940` | PROGRAM LIGHT | 0x00100002 | `psb_state_vertex.c` — the **primitive-pipeline** vertex format; ends in `clip_set_prim_vertex_format()`. *Not* a PDS program — see note below |
| 10 | `0x2BFDF` | BUFFERS STENCIL POLYGON DEPTH COLOR | 0x08000204 | `psb_state_mteusse.c` (assert-proven) — **ISP: depth, stencil, polygon offset, object type** |
| 11 | `0x2BC07` | BUFFERS POLYGON LIGHT | 0 | **cull / front face / shade model** |
| 12 | `0x2BE59` | BUFFERS VIEWPORT | 0 | **hardware viewport transform (6 floats)** |
| 13 | `0x2D015` | LIGHT | 0x04420800 | vertex/MTE state record → `psb_scene_state.c` |
| 14 | `0x2CC10` | 0 | 0x200 | `_mesa_load_state_parameters` — fragment constants |
| 15 | `0x2CCA3` | COLOR | 0x05460200 | **0x150-byte MTE state block** → `psb_scene_state.c` |
| 16 | `0x2D1A8` | BUFFERS SCISSOR | 0 | **scissor rectangle** |

> **Correction.** Row 9 previously read "PDS vertex-attribute program". That is
> wrong: `0x2D940` builds the `VF_ATTRIB_*` map for the *CPU* primitive pipeline
> (`clip_pipe_*`: clipping, two-sided lighting, unfilled polygons), appends the
> cached hardware map with a `memcpy` at `0x2D9E2`, and hands the result to the
> shipped `clip_set_prim_vertex_format()` at `0x2DA9D`. Assert strings in the
> function are `psb_state_vertex.c` / `psb_calculate_vertex_format`, not
> `psb_vs.c`. The real PDS vertex programs are built by `upload_vs_pds_primary`
> (`0x40355`) and `upload_vs_pds_primary_hw` (`0x4252D`), both assert-proven to
> `psb_vs.c`. Full account in
> [`hw-tcl-vertex-format.md`](hw-tcl-vertex-format.md) §5.5.

Every atom starts with `if (ctx[0x13bd8] != 0) return;` — the software-fallback
mask, maintained by `psbFallback(ctx, bit, enable)` at `0x4814A`. Observed
bits: `0x01` >1 colour draw buffer, `0x04` depth buffer, `0x08` stencil buffer,
`0x40` (a buffer condition at `0x47650`), `0x10` forced by an environment
variable, `0x80` texture.

Atoms 13 and 15 additionally gate on `ctx[0x13c78] != 0`. **That word is not a
debug logger** — it is the current `psb_scene_state` object, and the functions
they call (`0x283D8`, `0x28559`, `0x28620`, `0x28691`, `0x286CD`, `0x28712`,
`0x28797`) are the real state recorders in `psb_scene_state.c`. Each one
compares its argument against the stored copy, writes it on a difference, and
sets a dirty bit in `scene_state+0x554`.

### Private dirty bits (`ctx+0x13af0`)

`0x1` any Mesa state change · `0x4` polygon-mode-derived primitive mask ·
`0x10` fallback mask changed · `0x20` per-prim software mask · `0x200`
fragment program changed · `0x40000` ISP state · `0x80000` cull word ·
`0x100000` vertex format · `0x200000` viewport · `0x1000000` fragment
constants · `0x2000000` shader variant · `0x4000000` blend variant.

---

## 3. Depth and stencil — the ISP atom, `psb_state_mteusse.c`, `0x2BFDF`

The atom builds two three-dword groups on the stack and stores them to a
staging block at `ctx+0x14124`:

```
2c551: ctx+0x14128 = word A   (ISP control, face 1)
2c55a: ctx+0x1412c = word B   (depth bias / visibility, face 1)
2c563: ctx+0x14130 = word C   (stencil, face 1)
2c56c: ctx+0x14134 = word D   (ISP control, face 2)
2c575: ctx+0x14138 = word E   (depth bias, face 2)
2c57e: ctx+0x1413c = word F   (stencil, face 2)
2c584: ctx+0x14124 = (old & ~0x3f) | presence_bits
2c5b8: psb_scene_state_set_isp(ctx[0x13c78], presence, &A, &D)   ; 0x28712
```

`0x28712` writes the same six words plus the six presence bits into the scene
state object:

```
2873a: state+0x414 = (state+0x414 & ~0x3f) | presence
2874c: state+0x418 = A ; +0x41c = B ; +0x420 = C
28766: state+0x424 = D ; +0x428 = E ; +0x42c = F
28783: state+0x554 |= 1
```

`ctx+0x14124` is therefore the **presence mask** of the per-draw state stream
that `GL-IMPLEMENTATION.md` §"Per-draw state" decodes; bits 0..5 are these six
words. The `and $0xffffffc0` in both places proves the low six bits belong to
this atom alone.

Presence bits accumulate in `-0x34(%ebp)`:

```
2c28d: presence  = 0x01                                  ; word A always
2c29a: if (word B != 0) { word A |= 0x200; presence |= 0x02; }
2c389: if (stencil live)  { presence |= 0x04; word A |= 0x100; }
2c3b9: if (two-sided)     { presence |= 0x08; word A |= 0x800; }
2c4e9: if (2nd stencil)   { presence |= 0x20; word D |= 0x100; }
2c4fa: if (word E != 0)   { presence |= 0x10; word D |= 0x200; }
```

Word A bit 9 = "a bias word follows", bit 8 = "stencil enabled", bit 11 =
"a second ISP set follows" — all three exactly as `GL-IMPLEMENTATION.md`
records them, now from code rather than from diffs.

### 3.1 Word A — depth compare, depth write

`0x2C0F0`:

```
eax = ctx->DrawBuffer
if (!eax || eax->Visual.depthBits == 0 || ctx->Depth.Test == 0)
    word A |= 0x01d00000;                    ; func = ALWAYS(7)<<22 | bit20
else {
    word A |= psb_translate_depthfunc(ctx->Depth.Func);
    if (ctx->Depth.Mask == 0) word A |= 0x00100000;
}
```

`psb_translate_depthfunc` (`psb_state_mteusse.c:121`) is a jump table at
`0x2584E0`, indexed `GLenum - 0x200`, each arm one `mov $imm,%eax`:

| `glDepthFunc` | arm | word A `[24:22]` |
| --- | --- | --- |
| `GL_NEVER` | `0x2C162` `$0x0` | 0 |
| `GL_LESS` | `0x2C194` `$0x400000` | 1 |
| `GL_EQUAL` | `0x2C152` `$0x800000` | 2 |
| `GL_LEQUAL` | `0x2C13C` `$0xc00000` | 3 |
| `GL_GREATER` | `0x2C143` `$0x1000000` | 4 |
| `GL_NOTEQUAL` | `0x2C14A` `$0x1400000` | 5 |
| `GL_GEQUAL` | `0x2C135` `$0x1800000` | 6 |
| `GL_ALWAYS` | `0x2C15A` `$0x1c00000` | 7 |

**Bit 20 = depth write disable** (`glDepthMask(GL_FALSE)`), and "depth test
off" really is `ALWAYS` + bit 20 — there is no separate enable. Identical to
`GL-IMPLEMENTATION.md`, reached from the opposite direction.

Note the extra gate: depth is also forced off when
`DrawBuffer->Visual.depthBits == 0`, so a visual without depth silently
ignores `glEnable(GL_DEPTH_TEST)`.

**Word A `[7:0]` = stencil reference**, from `Stencil.Ref[face]` (`0x2C2E4`,
`Stencil+0x38+4*face`).

### 3.2 Word A `[27:25]` is an object-type field, not a blend-enable bit

`0x2C1BD`:

```
fp = ctx->FragmentProgram[+8]                 ; the program actually in use
mask4 = ColorMask nibble  (R=8 G=4 B=2 A=1, Color+0x18..0x1b)
rmw   = Color.ColorLogicOpEnabled || Color.BlendEnabled || mask4 != 0xF

if (fp->Base.OutputsWritten & (1<<FRAG_RESULT_DEPR))   word A |= 0x0a000000;
else if (fp->UsesKill || ctx->Color.AlphaEnabled)
         word A |= rmw ? 0x04000000 : 0x08000000;
else {   if (rmw) word A |= 0x02000000;
         if (mask4 == 0 && !ctx->[0x13c84]) word A |= 0x00200000; }
```

| `[27:25]` | condition |
| --- | --- |
| 0 | opaque: no blend, no logic op, full colour mask, no alpha test, no `discard` |
| 1 | blend / logic op / partial colour mask ("translucent") |
| 2 | alpha test or `discard` **and** translucent |
| 4 | alpha test or `discard` alone ("punch-through") |
| 5 | fragment program writes `gl_FragDepth` ("depth feedback") |

plus bit 21 when nothing at all is written to colour (all four channels masked
and no occlusion query in flight) — a depth/stencil-only pass.

> **Disagreement with `GL-IMPLEMENTATION.md`.** That document (§"Blending")
> reads `block+0x04` bit 25 as "`GL_BLEND` enable". It is not a blend enable;
> it is the low bit of a 3-bit object-type field, and it is equally set by
> `glLogicOp` and by a partial `glColorMask`. One capture that enables only
> `glColorMask(1,1,1,0)` with blending off settles it — bit 25 should still
> come up set.

### 3.3 Word A `[19:15]` — `psb_translate_isp_prim`

```
2c0a5: switch (ctx[0x13bd0]) {                 /* psb_state_mteusse.c:150 */
         case 0: word A |= 0x18000;            /* bits 15,16 — points     */
         case 1: word A |= 0x88000;            /* bits 15,19 — lines      */
         case 4: (nothing);                    /*             triangles   */
         default: __assert_fail
       }
```

The primitive class comes from a translation table at `0x25AC80` indexed by
the GL primitive mode:

```
GL_POINTS -> 0   GL_LINES / LINE_LOOP / LINE_STRIP -> 1
GL_TRIANGLES / STRIP / FAN / QUADS / QUAD_STRIP / POLYGON -> 4
```

The function's own name settles what the field is: **an ISP primitive-type
field**. Polygon offset is applied only in class 4.

### 3.4 Word B — polygon offset and occlusion query

```
2c22d: word B = (word B & ~0xF) | (ctx[0x13c80] & 7) | ((ctx[0x13c84] & 1) << 3)
2c257: if (ctx->Polygon.OffsetFill && prim class == 4) {
2c26a:    word B |= f(ctx->Polygon.OffsetFactor) << 20;
2c280:    word B |= f(ctx->Polygon.OffsetUnits)  << 15;
       }
```

`f` at `0x2BBE0`:

```
2bbe6: save FPU control word, force round-toward-zero (0x0c00)
2bbf3: flds arg ; fistpl ; restore
2bc02: and $0x1f
```

i.e. **`f(x) = trunc(x) & 0x1F`, a signed 5-bit field truncated toward zero**.
Confirms `GL-IMPLEMENTATION.md`'s `[24:20]` factor / `[19:15]` units, and adds
the consequence: `glPolygonOffset(0.5, 0.5)` is *exactly*
`glPolygonOffset(0, 0)`, and anything at or beyond ±16 wraps. An open driver
must scale these itself or accept the same behaviour. (The CPU pipeline has a
float offset stage as well — §6.2 — so the effective behaviour on the software
path may differ; **not determined** which of the two actually shifts the
depth.)

`[3:0]` is the visibility/occlusion test: `[2:0]` an index from `ctx+0x13c80`,
bit 3 set while a query is active (`ctx+0x13c84`) — matching the observed `0x8`.

### 3.5 Word C — stencil

Gated by `DrawBuffer->Visual.stencilBits != 0 && ctx->Stencil.Enabled`
(`0x2C2B5`); otherwise word C is the literal `0x0E000000`, i.e. `ALWAYS`.

The face index at `0x2C2A8` is `face = (ctx->Polygon.FrontFace == GL_CCW)`,
i.e. **1 with the GL default**. Mesa's arrays are `[0] = front, [1] = back`, so
the first ISP group carries GL *back*-face stencil under the default winding
and `glFrontFace(GL_CW)` swaps the two groups — precisely what
`GL-IMPLEMENTATION.md` observed, here as the actual expression.

```
2c2EC: word C |= psb_translate_stencil_func(Stencil.Function[face])   ; +0x08
2c303: word C |= psb_translate_stencil_op (Stencil.FailFunc[face])<<22; +0x14
2c323: word C |= psb_translate_stencil_op (Stencil.ZFailFunc[face])<<19;+0x2c
2c344: word C |= psb_translate_stencil_op (Stencil.ZPassFunc[face])<<16;+0x20
2c360: word C |= (Stencil.ValueMask[face] << 8) & 0xffff              ; +0x44
2c37d: word C |= (uint8)Stencil.WriteMask[face]                       ; +0x50
```

`psb_translate_stencil_func` (`0x2BCE9`, table at `0x2584C0`) returns
`code << 25`, `code` in exact GL order `NEVER=0 … ALWAYS=7`.

`psb_translate_stencil_op` (`0x2BD7F`) is a `cmp` chain:

| GL enum | value | code |
| --- | --- | --- |
| `GL_KEEP` | 0x1E00 | 0 |
| `GL_ZERO` | 0x0000 | 1 |
| `GL_REPLACE` | 0x1E01 | 2 |
| `GL_INCR` | 0x1E02 | 3 |
| `GL_DECR` | 0x1E03 | 4 |
| `GL_INVERT` | 0x150A | 5 |
| `GL_INCR_WRAP` | 0x8507 | 6 |
| `GL_DECR_WRAP` | 0x8508 | 7 |

`GL-IMPLEMENTATION.md` §"Render-state block" lists `INCR_WRAP`/`DECR_WRAP` as
unknown; its §"Per-draw state" lists 6/7. **The disassembly settles it: 6 and
7, and the driver accepts them** — anything else reaches `__assert_fail`.

### 3.6 Words D/E/F — the second face

Emitted when `ctx->Stencil.TestTwoSide` (`Stencil+3`) and `Stencil.Enabled`
are both set (`0x2C3A6`). Word D is word A with the low byte replaced by the
other face's `Ref`; word E copies word B's `[24:20]` and `[19:15]` and its low
nibble; word F is word C built against `face ^ 1`.

---

## 4. Blending — **entirely shader-emitted; there is no blend unit**

The vendor's own function name settles it: **`psbGenerateBlendCode()` in
`psb_use_blend.c`**, which emits USSE SOP instructions.

### 4.1 Blend state is a fragment-program cache key

Atom 7 (`0x2C610`) builds a **16-byte key** and searches a linked list on
`ctx[0x13eac]->[0x0c]`; a miss `_mesa_calloc(0x88)`s a node, stores the key at
`node+0x08`, links it, and calls the compiler at `0x370D8`. The selected node
lands in `ctx[0x13eb0]`, setting dirty bit `0x4000000`.

```c
struct psb_blend_key {          /* 16 bytes */
    uint8  flags;   /* b0 fp writes depth  (Base.OutputsWritten & 4)
                       b1..b3 from ctx[0x13eac]->[0x14] bits 0..2
                       b4 fp->UsesKill     (gl_fragment_program+0x11dc)
                       b5 Color.AlphaEnabled         (Color+0x2c)
                       b6 Color.BlendEnabled         (Color+0x38)
                       b7 Color._LogicOpEnabled      (Color+0x6a) */
    uint8  colormask;  /* R=8 G=4 B=2 A=1 from Color.ColorMask[0..3] */
    uint16 srcRGB, dstRGB, srcA, dstA;   /* only when b6 */
    uint16 eqRGB, eqA;                   /*   "    "     */
    uint16 logicop;                      /* Color.LogicOp, only when b7 */
};
```

`glBlendFunc`, `glBlendFuncSeparate`, `glBlendEquation`,
`glBlendEquationSeparate`, `glColorMask` and `glLogicOp` are therefore
**shader recompiles**, not register writes. Nothing about them reaches the
parameter heap. That is exactly what `GL-IMPLEMENTATION.md` found by diffing
heaps (0 dwords differ across `ONE/ONE` vs `SRC_ALPHA/x` vs `MIN`).

Atom 6, `build_ckey()` in `psb_state_fragprog.c`, is the outer 60-byte key:
per-unit texture formats, `GL_TEXTURE_COMPARE_MODE`/`CompareFunc` for shadow
samplers, and a 3-bit per-unit field recording which of `WrapS`/`WrapT`/`WrapR`
is `GL_CLAMP_TO_BORDER` (`0x812D`, `0x2CA95..0x2CABD`). So **border clamp is
emulated in the fragment program too.**

Atom 6 also recognises a no-op blend and elides it (`0x2C930`):

```
blend_needed = BlendEnabled &&
               !(srcRGB==GL_ONE && srcA==GL_ONE && dstRGB==GL_ZERO &&
                 dstA==GL_ZERO && eqRGB==GL_FUNC_ADD && eqA==GL_FUNC_ADD)
```

which is `GL-IMPLEMENTATION.md`'s "`0` = blend eliminated" case for
`heap+0x344`.

### 4.2 The USSE encoders — factor to instruction bits

`0x3576E` first **canonicalises the pair** so both factors address the same
operand register: if factor 1 is one of `SRC_COLOR..DST_ALPHA`,
`SRC_ALPHA_SATURATE` or `CONSTANT_*`, factor 2 is rewritten
`SRC_ALPHA→SRC_COLOR`, `DST_ALPHA→DST_COLOR`,
`ONE_MINUS_SRC_ALPHA→ONE_MINUS_SRC_COLOR`,
`ONE_MINUS_DST_ALPHA→ONE_MINUS_DST_COLOR`,
`CONSTANT_ALPHA→CONSTANT_COLOR`,
`ONE_MINUS_CONSTANT_ALPHA→ONE_MINUS_CONSTANT_COLOR`; and `GL_ONE` opposite
`SRC_ALPHA_SATURATE` becomes the internal enum `0x309` ("complement of
saturate").

| GL factor | `0x35821` CSEL1/CMOD1 | `0x358FB` CSEL2/CMOD2 | `0x359CB` ASEL1/AMOD1 | `0x35A81` ASEL2/AMOD2 |
| --- | --- | --- | --- | --- |
| `GL_ZERO` | `0x00000000` | `0x0000` | `0x000000` | `0x000` |
| `GL_ONE` | `0x01000000` | `0x8000` | `0x000800` | `0x004` |
| `GL_SRC_COLOR` | `0x00000040` | `0x0008` | `0x100000` | `0x200` |
| `GL_ONE_MINUS_SRC_COLOR` | `0x01000040` | `0x8008` | `0x100800` | `0x204` |
| `GL_SRC_ALPHA` | `0x000000c0` | `0x0018` | `0x100000` | `0x200` |
| `GL_ONE_MINUS_SRC_ALPHA` | `0x010000c0` | `0x8018` | `0x100800` | `0x204` |
| `GL_DST_COLOR` | `0x00000080` | `0x0010` | `0x200000` | `0x400` |
| `GL_ONE_MINUS_DST_COLOR` | `0x01000080` | `0x8010` | `0x200800` | `0x404` |
| `GL_DST_ALPHA` | `0x00000100` | `0x0020` | `0x200000` | `0x400` |
| `GL_ONE_MINUS_DST_ALPHA` | `0x01000100` | `0x8020` | `0x200800` | `0x404` |
| `GL_SRC_ALPHA_SATURATE` | `0x00000140` | `0x0028` | `0x000800` | `0x004` |
| internal `0x309` | `0x01000140` | `0x8028` | `0x000800` | `0x004` |

Reading the field positions straight off:

```
CSEL1 = hi[8:6]    CMOD1 = hi[24]
CSEL2 = hi[5:3]    CMOD2 = hi[15]
ASEL1 = hi[21:20]  AMOD1 = hi[11]
ASEL2 = hi[10:9]   AMOD2 = hi[2]
CSEL enum: 0 zero, 1 src, 2 dst, 3 src.a, 4 dst.a, 5 asat
ASEL enum: 0 zero, 1 src.a, 2 dst.a
```

**Every one matches `GL-IMPLEMENTATION.md`'s SOP2 table exactly**, including
`GL_ONE = ZERO + complement` and `SRC_ALPHA_SATURATE`'s own select code. Their
table came from 146 captures plus Imagination's decoder; this is a third,
independent derivation from the driver's own encoder, and it agrees bit for
bit.

Blend equation, `translateblendeqsop2` at `0x3631B` (`psb_use_blend.c:131`,
jump table at `0x259388`, index `enum - 0x8006`):

| equation | code |
| --- | --- |
| `GL_FUNC_ADD` (0x8006) | 0 |
| `GL_FUNC_SUBTRACT` (0x800A) | 1 |
| `GL_MIN` (0x8007) | 2 |
| `GL_MAX` (0x8008) | 3 |
| `GL_FUNC_REVERSE_SUBTRACT` (0x800B) | 1 (plus an operand swap) |

Index 3 (`0x8009`) reaches `__assert_fail`. `translateblendeqsop3` at
`0x36487` (`psb_use_blend.c:148`) returns only `0` for `ADD` and `1` for
`SUBTRACT`/`REVERSE_SUBTRACT`, asserting on `MIN`/`MAX` — the SOP3 form cannot
express min/max, which is exactly the fallback `GL-IMPLEMENTATION.md` observed
("`GL_MIN`/`GL_MAX` combined with a constant factor fall back to the normal
single-instruction path and ignore the factors").

Instruction assembly:

* **SOPWM**, `0x3638F`:
  ```
  363a5: hi = (writemask << 11) | 0x90800001
  363c1: hi |= eq(argA) << 20        ; COP at hi[21:20]
  363ca: hi |= eq(argB) << 9         ; AOP at hi[10:9]
  ```
* **SOP2**, `0x36805`:
  ```
  36814: lo = 0x80800000
  3681d: lo |= eq(colour) << 18      ; COP at lo[19:18]
  3682a: lo |= eq(alpha)  << 16      ; AOP at lo[17:16]
  ```

Both positions are exactly as `GL-IMPLEMENTATION.md` records them.

### 4.3 `glColorMask` is the SOPWM channel write mask

The `writemask` argument to `0x3638F` is `-0x94(%ebp)` inside
`psbGenerateBlendCode`, compared against `0xF` at `0x367CD`, `0x36DC2`,
`0x36E83` and `0x36EA2` to decide whether the masked instruction is needed. It
lands in **`hi[14:11]`**.

> **Extension of `GL-IMPLEMENTATION.md`.** That document calls `hi[14:11]`
> "a 4-bit channel write mask, constant `0xF` because all four channels are
> written". It is constant `0xF` in their captures because `glColorMask` was
> never varied. **`glColorMask(r,g,b,a)` drives it**, as the nibble
> `R=8 G=4 B=2 A=1` used identically in the ISP atom at `0x2C973`. The
> *channel order inside* `hi[14:11]` is **not determined** — the driver's
> nibble is R-high, but whether the USSE field is RGBA or ABGR was not
> established. One `glColorMask(GL_TRUE,GL_FALSE,GL_FALSE,GL_FALSE)` capture
> settles it.

### 4.4 The blend constant

Atom 15 (`0x2CE16`) reads `Color.BlendColor[0..3]` (`Color+0x54..0x60`) and
packs `A<<24 | R<<16 | G<<8 | B` into the MTE state block at offset `0x14C`.
The float→byte conversion is the magic-number trick:

```
2ce4a: fmuls 0x2581C4   ; 255.0/256.0 = 0x3f7f0000
2ce50: fadds 0x2581C8   ; 32768.0     = 0x47000000
2ce56: fstps ; take the low byte
       plus x < 0 -> 0x00,  x > 0x3f7effff -> 0xff
```

i.e. saturating `round(c * 255)`. Byte order and rounding both match
`GL-IMPLEMENTATION.md`'s `heap+0x380` finding.

---

## 5. Alpha test — hardware, and now located

The alpha test's *enable* is a shader-key bit (§4.1) and drives the ISP object
type (§3.2), but the **function and reference are hardware state**, carried in
the 0x150-byte MTE state block that atom 15 hands to `psb_scene_state.c`
(`0x28559`, which `memcmp`s and then `rep movsl`s `0x54` dwords into
`scene_state+0x38`, sets `scene_state+0x554 |= 1`, and calls the state-program
builder at `0x39EA0`).

Block layout, from the stack offsets in atom 15 (base `-0x168(%ebp)`):

```
+0x000        selected blend variant (ctx[0x13eb0])
+0x004        fragment program field [0x1238]
+0x008..0x117 17 x 16-byte uniform slots, copied from ctx+0x13d80[]
+0x128        last used uniform slot index
+0x12c..0x140 the six ISP words (copies of ctx+0x14128..0x1413c)
+0x144        alpha test function code
+0x148        alpha test reference, 8 bits
+0x14c        blend constant, ARGB8888
```

Alpha function encoding (`0x2CD4D`, jump table at `0x258584`, index
`GLenum - 0x200`, seven entries, `GL_ALWAYS` and "test disabled" both falling
through to the default):

| `glAlphaFunc` | code |
| --- | --- |
| `GL_NEVER` | 0 |
| `GL_LESS` | 1 |
| `GL_EQUAL` | 2 |
| `GL_LEQUAL` | 3 |
| `GL_GREATER` | 4 |
| `GL_NOTEQUAL` | 5 |
| `GL_GEQUAL` | 6 |
| `GL_ALWAYS` / disabled | 7 |

The same GL ordering as depth and stencil. The reference is
`round(AlphaRef * 255)` through the same magic-number path.

**Where those two bytes end up: the fragment program's constant block, not a
hardware register.** (Corrected — this section previously said "not determined
… the values are hardware state, not shader constants".) The MTE block is
handed to `0x39EA0`, which reserves the fragment program's constant array

```
3a16d: size = (nconst + 1 + fp->[0x70] + fp->[0x72]) * 4
3a1b0: dst  = heap_reserve(heap, ..., size, nconst+1, align 4, &desc)
3a1e2: for each of fp->[0x1d4] constants: dst[i] = <uniform value>
```

and then packs pipeline state into extra slots at index `fp->[0x6f]`
(`0x3A343`-`0x3A47A`):

```
dst[fp[0x6f]+0]  [2:0] depth func   [3] depth write disable
                 [6:4] zpass  [9:7] zfail  [12:10] sfail  [15:13] stencil func
                 [23:16] stencil reference        [31:24] stencil compare mask
dst[fp[0x6f]+1]  [11:0]  the same four stencil fields for the second face
                 [15:13] ALPHA TEST FUNCTION      (block+0x144)
                 [23:16] stencil write mask
                 [31:24] ALPHA TEST REFERENCE     (block+0x148)
dst[fp[0x6f]+2]  1, or (ISP word B [2:0] != 0) when ISP word B [3] is clear
dst[fp[0x71]]    blend constant (block+0x14c), when fp->[0x72]  — §4.4
```

The field extraction is **disassembled**; that `dst` is the `sa` constant block
is **inferred**, from the same array being filled from the shader's own
constant descriptor list (`fp->[0x20]` / `fp->[0x1d4]`) at the indices below
`fp->[0x6f]`, and from the already-settled blend constant landing in it.

So alpha test is delivered to the shader as a uniform, in the same block as the
blend constant — consistent with "there is no blend unit". The encoding above is
unchanged; only its destination moves. The alpha function still does **not**
appear in either shader key, so it is not a recompile. That depth and stencil
state is handed to the shader too is unexplained; it is presumably for the
punch-through / `discard` object types of §3.2. See
[`../work/gl-re-followup/`](../work/gl-re-followup/README.md) §5.

---

## 6. Rasterisation state

### 6.1 Cull, front face and shade model — atom 11, `0x2BC07`

The whole atom, transcribed:

```
2bc2f: v = 0;
       if (ctx->Polygon.CullFlag) {                       ; Polygon+0x0d
2bc41:    flip = psb_target_is_yflipped(ctx->DrawBuffer); ; 0x4981F
2bc4f:    v = (ctx->Polygon.FrontFace != GL_CCW) + 1;     ; Polygon+0x00
2bc5e:    if ((ctx->Polygon.CullFaceMode == GL_FRONT) != flip)
2bc72:        v ^= 3;                                     ; swap 1 <-> 2
       }
2bc7e: if (ctx->Light.ShadeModel == GL_FLAT) v |= 0x60000;
2bc90: if (ctx[0x14108] == 0) v |= 0x10000; else ctx[0x14108] = 0;
2bcab: if (ctx[0x1419c] != v) { ctx[0x1419c] = v;
2bcca:     psb_scene_state_set_cull(ctx[0x13c78], v);     ; 0x28691 -> state+0x48c
2bcd2:     dirty |= 0x80000; }
```

Path to the hardware: `ctx+0x1419c` is staging offset `+0x78`, presence bit 12,
mirrored at `state+0x48c`, emitted as the bit-12 dword of the state stream — in
a block that carries every group, `block+0x38`, which is where
`GL-IMPLEMENTATION.md` §3 records `0x00010001`. Same word.

* **`[1:0]` = 0 no cull, 1 / 2 = discard one device-space winding.** The value
  is *not* a copy of `glCullFace`; it is `glFrontFace` XOR `glCullFace` XOR the
  render-target y-flip, resolved into "which winding does the rasteriser throw
  away". An open driver must do the same XOR or culling inverts on FBOs.

  The polarity, **derived** from the arithmetic above plus GL semantics: with
  `w = (FrontFace == GL_CW)`, `f = (CullFaceMode == GL_FRONT)` and `F` the
  atom's flip predicate, the code is `v = 1 + (w XOR f XOR F)`. The viewport
  transform flips y exactly when `F == 0` (see §7.1), so device-space winding
  is the inverse of GL window-space winding exactly when `F == 0`; writing `C`
  for the device-space winding of the faces GL asks to discard, both cases
  collapse to **`v = 1 + C`**, `C = 1` meaning clockwise. Hence

  | `[1:0]` | discards |
  | --- | --- |
  | 0 | nothing |
  | 1 | triangles with **positive** device-space signed area — counter-clockwise with y increasing downward |
  | 2 | triangles with negative device-space signed area — clockwise with y down |
  | 3 | not reachable from this driver |

  Anchor: default GL state in a window is `w = f = F = 0` → `v = 1`, and the
  only capture of an enabled cull in the tree is `0x00010001`.
* `psb_target_is_yflipped` (`0x4981F`) reads the colour renderbuffer
  (`fb->_ColorDrawBuffers[0]`, else `fb->_DepthBuffer->[0x4c]`) and returns its
  private flag at `rb+0x84`. **The name inverts the sense** — see §7.1: the
  flag means "this renderbuffer wraps a texture", which is the case that is
  *not* y-flipped.
* `glCullFace(GL_FRONT_AND_BACK)` (`0x408`) is *not* expressible here — the
  comparison is only against `GL_FRONT`, so it takes the `GL_BACK` arm. It is
  handled instead on the CPU: §6.4 shows atom 1 setting
  `clip_state.cull_mode = WINDING_BOTH` **and** `force_prim_pipe`, which routes
  the draw through `clip/clip_pipe_cull.c`.
* **`[18:17]` is the shade model and `[16]` is a separate flag** — they are not
  one three-bit field. `GL_FLAT` ORs `0x60000` and nothing clears it, so
  `[18:17]` = 0 for `GL_SMOOTH`, 3 for `GL_FLAT`.

  `GL_FLAT` is `0x1D00` and `GL_SMOOTH` is `0x1D01` (verified in the shipped
  `include/GL/gl.h`). Corroboration from a code path never parameterised: the
  driver's meta-op helper at `0x51C28` writes `GL_FLAT` into
  `ctx->Light.ShadeModel` before a clear, which is what a clear wants.

  Bit 16 is set when `ctx[0x14108] == 0`, and clears the flag when it was set.
  `ctx+0x14108` is one of the three per-draw driver flags `0x14104`/`8`/`c`:
  zeroed at context creation (`0x37260`) and set to 1 at `0x52F1F`, immediately
  before the hardware-TCL call at `0x52F57`. So **bit 16 means "the vertices
  were transformed on the CPU"** — set on the software TNL path, clear on the
  hardware TCL path. Every capture in this tree except `work/tcl-capture/` is
  software, which is why the field always read as 1 (smooth) or 7 (flat);
  `GL-IMPLEMENTATION.md`'s `[18:16] shading: 1 = smooth, 7 = flat` is that
  reading, and is correct only for the software path.

  **Confirmed on hardware.** `work/tcl-capture/heap-{sw,hw}-4400.bin`, same
  scene and frame, culling disabled and smooth shading in both:

  ```
  software  0x451c: 00004f41   bits 0,6,8,9,10,11,14      14 words, trailer 81c0000e
  hardware  0x451c: 00005f41   bits 0,6,8,9,10,11,12,14   15 words, trailer 81e0000f
                    ^ bit 12 appears, and its word is 00000000
  ```

  On the software path the cull word is `0x00010000` and unchanged, so the
  delta mask (§7) drops it; on the hardware path it becomes `0x00000000`,
  changes, and appears. That is bit 16 flipping and nothing else.

### 6.2 Polygon offset

Two independent mechanisms:

* Hardware: word B of the ISP group (§3.4), truncated 5-bit factor and units,
  triangles only.
* CPU: atom 1 also fills `clip_state.offset_slope` and `offset_global` for
  `clip/clip_pipe_offset.c`:
  ```
  2b89c: mrd = ctx->DrawBuffer->_MRD          ; fb+0x118 (1.0 with no fb)
  2b8ad: offset_slope  = mrd * ctx->Polygon.OffsetFactor
  2b8b3: offset_global = ctx[0x13bfc] * ctx->Polygon.OffsetUnits * mrd
  ```
  `ctx+0x13bfc` is a driver constant set to `0x34000001` at context creation
  (`0x48C71`), approximately `2^-23` — a depth-unit scale.

Which of the two is live on a given draw depends on whether the primitive
pipeline is engaged; **not determined**.

### 6.3 Scissor — atom 16, `0x2D1A8`

```
2d1ce: h = ctx->DrawBuffer->Height          ; fb+0xfc
2d1ea: ctx[0x141ac] = ctx->Scissor.Enabled  ; zero-extended byte
2d1f0: ctx[0x141b0] = fb->_Xmin             ; fb+0x100
2d1fc: ctx[0x141b4] = fb->_Xmax             ; fb+0x104
2d1f9: ctx[0x141b8] = h - fb->_Ymax         ; fb+0x10c
2d205: ctx[0x141bc] = h - fb->_Ymin         ; fb+0x108
2d269: psb_scene_state_set_scissor(...)     ; 0x28797 -> state+0x49c..0x4ac,
                                            ;            state+0x554 |= 2
```

Two consequences. The driver uses Mesa's **already-intersected** bounds
(`_mesa_update_draw_buffer_bounds` computes viewport ∩ scissor), so the
rectangle the hardware sees is never just the `glScissor` box. And the y-flip
is `y_top = fbHeight - _Ymax`, `y_bot = fbHeight - _Ymin`, which is
`GL-IMPLEMENTATION.md`'s `y_top = window_height - (gl_y + gl_h)` exactly. This
block is not part of the presence-mask stream; it is the source of the clip
rectangle that becomes a four-vertex quad plus an extra draw block, as that
document describes.

### 6.4 Point size, line width, stipple, polygon mode, clip planes — CPU

Atom 1 (`psb_state_clip.c`) assembles a **32-byte block** at `ctx+0x13ba4` and
passes it to `clip_set_state()`. Because `mesa/src/mesa/clip/clip_context.h`
is shipped as source, that block is `struct clip_state` and every field is
named:

```c
struct clip_state {                  /* offset 0x00, one bitfield word */
   GLuint flatshade:1;               /* bit 0  : ShadeModel == GL_FLAT      */
   GLuint light_twoside:1;           /* bit 1  : Light.Enabled &&
                                                 Light.Model.TwoSide, or VP */
   GLuint front_winding:2;           /* bits 3:2  WINDING_CW=1 CCW=2        */
   GLuint cull_mode:2;               /* bits 5:4                            */
   GLuint fill_cw:2;                 /* bits 7:6  FILL_POINT/LINE/TRI       */
   GLuint fill_ccw:2;                /* bits 9:8                            */
   GLuint offset_cw:1;               /* bit 10                              */
   GLuint offset_ccw:1;              /* bit 11                              */
   GLuint use_vertex_pointsize:1;    /* bit 12                              */
   GLuint point_sprite:8;            /* bits 20:13, one per texture unit    */
   GLuint point_sprite_invert:1;     /* bit 21                              */
   GLuint force_prim_pipe:1;         /* bit 22                              */
   GLuint line_passthrough:1;        /* bit 23                              */
   GLuint line_stipple_factor:8;     /* bits 31:24                          */
   GLuint line_stipple_pattern:16;   /* offset 0x04                         */
   GLfloat offset_slope;             /* offset 0x08                         */
   GLfloat offset_global;            /* offset 0x0c                         */
   GLfloat line_width;               /* offset 0x10                         */
   GLfloat point_size;               /* offset 0x14                         */
   GLfloat point_size_min, point_size_max;  /* 0x18, 0x1c                   */
};
```

and the atom fills it as:

| field | source | site |
| --- | --- | --- |
| `front_winding` | `WINDING_CW` by default; `WINDING_CCW` when `DrawBuffer->Name != 0` (FBO); XORed by `Polygon.FrontFace != GL_CCW` | `0x2B682`, `0x2B69C`, `0x2B6C0` |
| `flatshade` | `Light.ShadeModel == GL_FLAT` | `0x2B6CD` |
| `light_twoside` | `Light.Enabled && Light.Model.TwoSide`, or the vertex-program condition at `0x2B6FB` | `0x2B6E6` |
| `cull_mode` | `GL_FRONT_AND_BACK` → `WINDING_BOTH` **and** `force_prim_pipe`; `GL_FRONT` → `front_winding`; `GL_BACK` → `front_winding ^ 3` | `0x2B71A` |
| `fill_cw` / `fill_ccw` | `translate_fill(Polygon.FrontMode / BackMode)` (`psb_state_clip.c:43`) | `0x2B76D` |
| `offset_cw` / `offset_ccw` | `get_offset_flag()` (`:54`) → `Polygon.OffsetPoint/OffsetLine/OffsetFill` for the matching fill mode | `0x2B821`, `0x2B856` |
| `use_vertex_pointsize` | set only while `RenderMode == GL_RENDER` | `0x2B8D4` |
| `point_sprite` | `Point.CoordReplace[i]` for `i < ctx->Const.MaxTextureCoordUnits` | `0x2B8F6` |
| `point_sprite_invert` | `Point.SpriteOrigin == GL_UPPER_LEFT` (`0x8CA1`) | `0x2B946` |
| `line_passthrough` | `RenderMode != GL_RENDER`, or `Const.MaxLineWidthAA > 1.0 && Line.SmoothFlag` | `0x2BA42` |
| `line_stipple_factor` / `_pattern` | `Line.StippleFactor - 1`, `Line.StipplePattern`, only when `Line.StippleFlag` | `0x2BA10` |
| `line_width` | `Line.Width` | `0x2BA33` |
| `point_size`, `_min`, `_max` | `Point.Size`, clamped to `Const.Min/MaxPointSize` (`0x410`/`0x414`) or the AA pair (`0x418`/`0x41c`) when `Point.SmoothFlag` | `0x2B95F`, `0x2B979` |

Atom 3 feeds `ctx->Transform.EyeUserPlane[i]` (`Transform+0x64+16*i`, mask at
`Transform+0xc4`, six planes) to `clip_set_userclip()`.

**None of `glPointSize`, `glLineStipple`, `glPolygonMode`, point sprites,
two-sided lighting or `glClipPlane` produces any hardware state.** They select
CPU stages in `clip/clip_pipe_wide.c`,
`clip_pipe_stipple.c`, `clip_pipe_unfilled.c`, `clip_pipe_twoside.c`,
`clip_pipe_cull.c`, `clip_pipe_offset.c`, `clip_pipe_flatshade.c` and
`clip_pipe_clip.c` — all shipped as readable source. This names the mechanism
behind `GL-IMPLEMENTATION.md`'s "30 features produce no mask change at all".

**`glLineWidth` is the exception** (corrected — this section previously listed
it with the others). The scene-state flush at `0x29251`, before the differ
runs:

```
2926e: if (*g_hwtnl == 0) goto out                     ; GOT slot -0x2c4(%ebx)
2927f: W = ctx->Line.Width                             ; ctx+0xab28
29285: if (W <= 1.0f) goto out
29294: n0 = (long long)(W * 10.0f)   [round toward zero]
292b7: n  = (long long)W + (n0 % 10 > 4 ? 1 : 0)       ; i.e. n = round(W)
292ee: if ((double)n > ctx->Const.MaxLineWidth)        ; ctx+0x428
292f9:     n = (long long)ctx->Const.MaxLineWidth
2931b: state->[0x418] |= (n - 1) << 28                 ; ISP word A, presence bit 0
```

so **ISP word A `[31:28]` = `min(round(Line.Width), trunc(MaxLineWidth)) - 1`**,
a 4-bit field covering widths 1..16, left at 0 for width ≤ 1. Two riders: the
guard is `*g_hwtnl`, which starts non-zero and is only ever *cleared* (at the
`0x52EB9` absorbing exit), so this is live on the ordinary software path too;
and it is `|=` into `state+0x418` and never cleared there, so lowering the line
width without also changing depth/stencil state — which is what rewrites
`0x418` through `psb_scene_state_set_isp` — leaves the old value OR'd in. That
is a bug. **disassembled**, not observed.

`ctx->PolygonStipple` (`ctx+0xad44`) is cached at `ctx+0x13ab0` and then
**never read anywhere in the binary**. `glPolygonStipple` only flips the
`0x3f0` bits of `ctx+0x13bc8`, a per-primitive-class "must go through the
software pipeline" mask (`0x3f0` covers the triangle classes, `0xE` the line
classes; atom 2 tests it against the draw's class mask `ctx+0x13bd4` and picks
`ctx[0x13b80]` or `ctx[0x13b84]` as the `clip_render`).

Caveat from §0.5: all of this is the software path. Line width does have real
hardware state, and its `*g_hwtnl` guard is satisfied on both paths, so it is
not a hardware-TCL-only field. Whether the hardware TCL path at `0x4626C` has
real *point-size* state is still **not determined**.

---

## 7. The per-draw staging block, `ctx+0x14124`

`psbInitAtoms` zeroes `0x22` dwords from `0x14124` and seeds three slots:

```
2b4cd: ctx[0x14124] = 0x00005fc0    ; initial presence mask
2b4b9: ctx[0x14198] = 0x358637bd    ; ~1e-6f
2b4c3: ctx[0x14190] = 0
2b4a5: ctx[0x14170] = ctx[0x14174] = 0
```

`0x358637bd` is precisely the constant `GL-IMPLEMENTATION.md` records for
**presence bit 11**, and `0x14190` is its "bit 9, always 0".

**The struct is exactly 34 dwords** — mask plus 33 words, `0x14124 … 0x141a8`
inclusive — proven three ways: the `0x22`-dword zeroing above; the `0x22`-dword
shadow copy in `psb_diff_mte_states` (§7.0); and `emit_mte_state`'s arms, which
include one for bit 15. So **the stream is 16 bits wide**, not 15 as this
document previously concluded and not 32.

### 7.0 The mask is a *delta*, not a presence mask

Two functions in `psb_scene_state.c`, both named by their asserts:

| address | name | evidence |
| --- | --- | --- |
| `0x28FFF` | `psb_diff_mte_states` | `assert(0)`, `psb_scene_state.c:976`, at `0x29181` |
| `0x287FF` | `psb_upload_state_program`, `emit_mte_state` inlined at its head | `assert(present)` `:77` at `0x28895`; `assert(dwords <= 24)` `:799` at `0x28C3D` |

`psb_scene_state_create` (`0x27060`) copies **40 dwords** from `ctx+0x14124` to
`state+0x414` (`0x270DE`), so staging offset *n* is `state+0x414+n` throughout;
the copy also covers the scissor block and `0x141c0`, which are outside the
mask stream. The flush at `0x29251` then runs:

```
29330: if (state->[0x554] & 2) psb_emit_scissor(state, &state->[0x49c])    ; 0x2A2F6
2934b: if (state->[0x554] & 1) psb_diff_mte_states(state, &state->[0x414]) ; 0x28FFF
2936e: if (nothing failed) state->[0x554] = 0
```

and `psb_diff_mte_states` compares the block against a **shadow of the last
successfully emitted block at `state+0x4b4`**:

```
29013: changed  = P[0]                      ; the staging mask
2901b: common   = P[0] & state->[0x4b4]     ; bits set in old and new
29026: new_bits = P[0] & ~common
       per group: keep it if newly present; else if present in both and the
                  words are unchanged, changed &= ~(1 << bit)
291f0: if (changed == 0) return              ; no state block is emitted at all
29211: emit_mte_state(state, P, changed, &out)
29236: on success: memcpy(state+0x4b4, P, 0x22 dwords)
```

`emit_mte_state` writes `changed` as word 0 and appends only those groups. **So
the mask a capture shows is "what changed since the last block of this scene
state", not "what state exists".** Three consequences:

* A block is emitted only when something changed — the mechanism behind
  `GL-IMPLEMENTATION.md`'s "one 28-byte block per state break".
* The first block against a freshly created scene state carries the full
  staging mask, because the shadow is still zero (`_mesa_calloc` at `0x27077`)
  so `common` is zero and no arm can clear anything. Scene states are pooled,
  so "first" means first since that pool entry was created.
* **The hardware retains MTE state between blocks.** An open driver may emit
  the full set every time; a superset is always legal.

### 7.0.1 Layout, with slot sizes

Boundaries proven by `psb_diff_mte_states`' per-group `memcmp` lengths and by
`emit_mte_state`'s reads; the two agree word for word.

| bit | staging | shadow | emits | slot | filled by |
| --- | --- | --- | --- | --- | --- |
| — | `0x14124` | `+0x4b4` | mask | 1 | `psbInitAtoms` (`0x5fc0`) + atom 10, **bits 0-5 only** |
| 0 | `0x14128` | `+0x4b8` | 1 | 1 | atom 10 — ISP word A, face 1 |
| 1 | `0x1412c` | `+0x4bc` | 1 | 1 | atom 10 — depth bias, face 1 |
| 2 | `0x14130` | `+0x4c0` | 1 | 1 | atom 10 — stencil, face 1 |
| 3 | `0x14134` | `+0x4c4` | 1 | 1 | atom 10 — ISP word A, face 2 |
| 4 | `0x14138` | `+0x4c8` | 1 | 1 | atom 10 — depth bias, face 2 |
| 5 | `0x1413c` | `+0x4cc` | 1 | 1 | atom 10 — stencil, face 2 |
| 6 | `0x14140..0x1416c` | `+0x4d0`, `0x30` bytes | **3** | **12** | §7.0.2 |
| 7 | `0x14170..0x14174` | `+0x500` | 2 | 2 | nothing — always zero |
| 8 | `0x14178..0x1418c` | `+0x508`, `0x18` bytes | 6 | 6 | atom 12 — viewport floats |
| 9 | `0x14190` | `+0x520` | 1 | 1 | constant 0 |
| 10 | `0x14194` | `+0x524` | 1 | 1 | atom 8 — output select |
| 11 | `0x14198` | `+0x528` | 1 | 1 | constant `0x358637bd` |
| 12 | `0x1419c` | `+0x52c` | 1 | 1 | atom 11 — cull / shade / TCL flag |
| 13 | `0x141a0` | `+0x530` | 1 | 1 | nothing; `assert(0)` in the differ |
| 14 | `0x141a4` | `+0x534` | 1 | 1 | atom 8 — texcoord-set widths |
| 15 | `0x141a8` | `+0x538` | 1 | 1 | nothing; broken differ arm |

Outside the stream: `0x141ac..0x141bc` scissor (atom 16), `0x1411c`/`0x14120`
vertex stride/size, `0x141c0` vertex dwords. The whole MTE block is separately
mirrored at `state+0x38` (§5).

**Bits 13 and 15 can never be set.** The mask is written in exactly two places
— `psbInitAtoms` `0x2B4CD` (`0x5fc0` = bits 6,7,8,9,10,11,12,14) and atom 10
`0x2C584` (`mask = (mask & ~0x3f) | isp_bits`), mirrored the same way by
`psb_scene_state_set_isp` `0x28712` — so only bits 0-5 ever change after
initialisation, and `0x141a0`/`0x141a8` are never written by anything. The
vendor agreed: bit 13's differ arm is `assert(0)`, and `assert(dwords <= 24)`
in `psb_upload_state_program` is one dword short of what a full 16-bit mask
would need (`1+6+3+2+6+7 = 25`). **What the hardware would do with them is not
determinable from `psb_dri.so`** — it would need the DDK's MTE header or an
`Xpsb.so`-side capture that sets one.

Bit 15's de-duplication arm is a **copy-paste bug**: it compares bit 14's word
and clears bit 14's flag.

```
291ab: test $0x40,%dh          ; bit 14 in common
291b3:   if (state->[0x534] == P[0x80]) changed &= ~0x4000
291cb: test %dx,%dx ; jns      ; bit 15 in common
291d3:   if (state->[0x534] == P[0x80]) changed &= ~0x4000   ; should be 0x538 / P[0x84] / ~0x8000
```

Latent, because bit 15 is unreachable.

**Bit 7 is not "the clear descriptor".** Its two words are written in exactly
one place — `psbInitAtoms` `0x2B4A5`/`0x2B4AF`, to zero — and nothing else ever
touches them. Bit 7 is in the initial mask and never cleared, so the group is
emitted exactly once per scene-state object, as two zero words, purely because
the shadow is zero on the first comparison. The clear happens to be the first
draw. The group carries no information in this driver.

### 7.0.2 The bit-6 group

Twelve staging dwords, three emitted (`emit_mte_state` `0x288F5`-`0x28B3E`):

```
288ff: if (P[0x1c] == 0) emit three zero dwords
       else {
28a84:   reloc(dest+0, bo=P[0x34], off=P[0x38], shift=4, mask=0xffffff,
                extra=(P[0x40] << 24) & 0xfc000000)          ; 0x37854
28ac9:   dest+4 = P[0x2c] | (((4*P[0x44] + 127) << 11) & 0x01fc0000)
                          | ((tmp_count - 1) << 16)
                          | ((part_count << 25) & 0x3e000000)
                          | (P[0x44] >= 1 ? 0x8000 : 0)
28b39:   reloc(dest+8, bo=P[0x1c], off=P[0x20], shift=4, mask=0xffffff,
                extra=(P[0x28] << 24) & 0xfc000000)
       }
```

`tmp_count` / `part_count` are the USE temporary and partition split, derived at
`0x28927`-`0x28A1C` from `P[0x2c]`, `P[0x30]` and `P[0x44]` and clamped to 4 and
`0x20`. Six of the twelve dwords — `+0x1c … +0x30` — are written by the
scene-state setter at `0x284F3`, which copies `node+0x128 … node+0x13c` of the
fragment-program / state-program cache node (a linked list keyed on `0x128`
bytes, `0x28471`, built by `0x25970`) into `state+0x430 … state+0x444`.

`+0x34 … +0x48` — the buffer object, offset and extra word for the *first*
emitted dword — has **no immediate-displacement writer anywhere in the binary**,
and no scene-state setter touches `state+0x448 … state+0x464`. It is filled
through a computed pointer. **Not determined.** What would settle it: one
capture of two consecutive textured draws with the relocation list dumped,
identifying the buffer object behind that dword.

### 7.0.3 Where the block lands in the parameter heap

No fixed position — `psb_upload_state_program` bump-allocates it:

```
2884d: p = heap_reserve(psb->[4]->[0x6c], name, size=0xa0, kind=2, align=4, &desc)
       ... write mask + groups, edi walks forward ...
28c06: heap_commit(psb->[4]->[0x6c], edi)         ; 0x384AB
28c0b: dwords = desc.len >> 2 ; assert(dwords <= 24)
28c45: prog = state->[0x18c + 4*dwords]           ; cache of 25 PDS state programs,
28c5e: if (!prog) build one                       ;   one per stream length
```

The allocator is `0x38762`, a bump allocator over the parameter buffer. It
reserves `0xa0` bytes — the staging struct's full size, generous for a 24-dword
maximum — and commits the real length, which is why `GL-IMPLEMENTATION.md`
observed the descriptor at `previous_descriptor + 0x3c`. The state stream
reaches the MTE through the cached PDS program, emitted in 16-dword `DOUTD`
chunks (`0x28CCF` loop, `0x30E22`) with a `0x30A09` tail.

The same words are mirrored into `psb_scene_state`: presence mask at
`state+0x414`, ISP words at `state+0x418..0x42c`, cull word at `state+0x48c`,
scissor at `state+0x49c..0x4ac`, and the whole MTE block at `state+0x38`.
`state+0x554` is the scene-state dirty mask: `0xFFFFFFFF` at creation, `|= 1`
from the ISP/cull/MTE setters, `|= 2` from the scissor setter.

### 7.1 Viewport — atom 12, `0x2BE59`

```
2be88: fb = ctx->DrawBuffer ; m = ctx->Viewport._WindowMap.m
2bea8: invz = 1.0f / fb->_DepthMaxF              ; fb+0x114
       if (fb->Name == 0)        { T = (float)fb->Height; S = -1.0f; }
       else if (colour rb is a psb rb && !rb->[0x84])
                                 { T = (float)rb->Height; S = -1.0f; }
       else                      { T = 0.0f;  S = +1.0f; }

2bf79: ctx[0x14178] = m[12]                ; x + w/2
2bf7f: ctx[0x1417c] = m[0]                 ; w/2
2bf88: ctx[0x14180] = T + S * m[13]        ; fbHeight - (y + h/2)
2bf91: ctx[0x14184] = S * m[5]             ; -h/2
2bf9a: ctx[0x14188] = invz * m[14]         ; (n+f)/2
2bfa3: ctx[0x1418c] = invz * m[10]         ; (f-n)/2
```

`_WindowMap` is Mesa's viewport matrix, so `m[0] = w/2`, `m[5] = h/2`,
`m[12] = x + w/2`, `m[13] = y + h/2`, and `m[10]`/`m[14]` carry `glDepthRange`
scaled by `fb->_DepthMax`; dividing by `_DepthMaxF` undoes that, giving
`(f-n)/2` and `(n+f)/2` in [0,1] — matching `GL-IMPLEMENTATION.md`.

> **Disagreement with `GL-IMPLEMENTATION.md`.** That document gives the third
> float as `H/2 - y`. The code computes `fbHeight - y - h/2`. The two agree
> only when `fbHeight == h`. Their cited check,
> `glViewport(8,16,64,32) → (40, 32, 0, -16)`, needs `fbHeight == 32` under the
> disassembled formula. One capture of `glViewport(8,16,64,32)` in a 128×128
> window separates them: this document predicts `96.0`, theirs `0.0`.

Atom 4 (`0x2ED5C`) computes the same six values as a
`clip_set_viewport(clip, scale[4], trans[4])` pair for the CPU transform, but
chooses the flip from `psb_target_is_yflipped(fb)` rather than from `fb->Name`.

**That is not a discrepancy** (this paragraph previously flagged it as one).
`psb_target_is_yflipped` (`0x4981F`) is misnamed:

```
49829: rb = psb_renderbuffer(fb->_ColorDrawBuffers[0])          ; fb+0x360
4983b: if (!rb && fb->_DepthBuffer) rb = psb_renderbuffer(fb->_DepthBuffer->Wrapped)
4985e: return rb ? (rb->[0x84] != 0) : 0
```

`psb_renderbuffer` (`0x497B0`) is a downcast check on the magic `0x12345678` at
`rb+0x1c`. Exactly three constructors write that magic — `0x49B95` (window
system), `0x49C4E` (texture wrapper, the `glFramebufferTexture2D` path) and
`0x4A3B6` (`glRenderbufferStorage`) — and **only the texture wrapper sets
`rb+0x84 = 1`**, at `0x49D15`, the single byte store to `+0x84` in the whole
binary. So the function returns "**the colour target is a texture**", which is
precisely the case that is *not* y-flipped:

| target | atom 12 (`fb->Name`, then `rb+0x84`) | atom 4 (`0x4981F`) | atom 11's `F` |
| --- | --- | --- | --- |
| window (`Name == 0`) | flip | flip | 0 |
| FBO + renderbuffer object | flip | flip | 0 |
| FBO + texture | no flip | no flip | 1 |

Atoms 4, 11 and 12 agree in every case a GL program can produce; atom 12 merely
short-circuits `Name == 0` to avoid the downcast. They diverge only for a
framebuffer whose colour attachment is not a `psb_renderbuffer` at all, which
this driver cannot render to.

**Atom 1 does not agree, and that is a bug.** `clip_state.front_winding` uses a
third predicate:

```
2b682: front_winding = WINDING_CW
2b69c: if (fb && fb->Name != 0) front_winding = WINDING_CCW
2b6c0: if (ctx->Polygon.FrontFace != GL_CCW) front_winding ^= 3
```

`fb->Name != 0` is true for *both* FBO cases, but only the texture case is
un-flipped. For an FBO whose colour attachment is a renderbuffer object, the
CPU primitive pipeline therefore believes the front face is CCW in device space
while the viewport transform and the hardware cull word say CW. Everything
routed through `clip_pipe_cull.c`, `clip_pipe_twoside.c`,
`clip_pipe_unfilled.c` and `clip_pipe_offset.c` — `glCullFace(GL_FRONT_AND_BACK)`,
`glPolygonMode`, two-sided lighting, polygon offset on non-fill modes — gets
the winding backwards on such a framebuffer. **disassembled**, not observed.

### 7.2 Output-select and texcoord words — `psb_calculate_vertex_format`, `0x2DAAD`

```
2e156: ctx[0x14194] = (vertex_dwords << 24) | flags   ; presence bit 10
2e229: ctx[0x141a4] = texcoord_word                   ; presence bit 14
2e235: ctx[0x141c0] = vertex size
```

The texcoord word is three bits per set, shifted by `3 * set`
(`lea (%esi,%esi,2),%ecx ; shl %cl` at `0x2DEB1`). The 2-bit class comes out of
the *compiled shader variant* (`variant+0x1bc`, indexed via `variant+0x90+attr`),
not out of GL state:

| class | code | bytes in the vertex |
| --- | --- | --- |
| 0 | 1 | 8 (2 floats) |
| 1 | 3 | 12 (3 floats) |
| 2 | 5 | 12 (3 floats) |
| 3 | 7 | 16 (4 floats) |

`GL-IMPLEMENTATION.md` records `0b101 = 2-component` and
`0b111 = 3-component`. Those are the same codes 5 and 7 — the naming differs
because that document counts GL components while the hardware counts floats in
the vertex record (an ordinary 2D texture ships `s,t,q`). **Not a
contradiction**; codes 1 and 3 are cases their captures never reached.

---

## 8. Fog, logic op, dither

| GL state | where it goes |
| --- | --- |
| `glLogicOp` | fragment-shader key halfword at +14 (atom 7); `_LogicOpEnabled` is key bit 7; compiled into the program |
| fog | never read by any atom |
| dither | never read anywhere |

**Fog.** `ctx+0x13a98` (`&ctx->Fog`) is cached and then read at exactly one
address, `0x522B5`, inside the driver's meta-operation state save/restore
block — not in any emit path. No atom's `_NEW_*` mask contains `_NEW_FOG`
(`0x100`). Fog therefore reaches the hardware only through Mesa's own
fixed-function fragment-program generation (`ctx->FragmentProgram._Current`,
which `texenvprogram.c` builds including fog) and from there through the
driver's USSE compiler. **`glFog*` is a shader recompile via Mesa, invisible
to the driver's own state model.**

**Dither.** `ctx->Color.DitherFlag` (`ctx+0xcab`) is read only inside core
Mesa (`_mesa_init_debug`'s `MESA_NO_DITHER` handling at `0x5AD94` and the
`glGet` / attrib-stack paths above `0x149000`). The driver never looks at it.
`glEnable(GL_DITHER)` is **silently ignored**.

---

## 9. Multisample — absent

`ctx->Multisample` (`ctx+0xab30..0xab3c`) is written once, by core Mesa's
`_mesa_init_multisample` at `0x9C2A2`, and read only by `glGet` and the
attribute stack. **No driver code reads it**, no atom carries
`_NEW_MULTISAMPLE` (`0x2000000`), and `psbCreateBuffer` (`0x4BB8B`) never
inspects `Visual.sampleBuffers` / `Visual.samples`.

`GL_ARB_multisample` appears in the binary's string table, but that is Mesa's
complete extension-name table; the only `_mesa_enable_extension` calls this
driver makes are for `GL_EXT_texture_compression_s3tc`, `GL_S3_s3tc` and
`GL_3DFX_texture_compression_FXT1`, gated on a screen flag (`0x48D7C`,
`0x48DAE`, `0x725E9`).

This agrees with `GL-IMPLEMENTATION.md`'s finding that `GL_MULTISAMPLE` and
alpha-to-coverage produce no presence-mask change. **Multisample must be
treated as unavailable**, not as something still to be found.

---

## 10. What this means for an open driver

1. **Do not build a per-entry-point state model.** The binary proves it
   unnecessary and the hardware does not want it. One dirty word plus a
   validate-time atom list is the whole design. Concretely: reproduce
   `psbInitAtoms` (`0x2B3D4`) plus `psbValidateState` (`0x4F3EF`) plus the
   seventeen emitters — **not** `intelInvalidateState`, which does nothing but
   OR two integers, and not 26 `dd_function_table` callbacks, which do not
   exist.
2. **Depth, stencil, polygon offset, cull, shade model, line width, viewport
   and scissor are the only classical pipeline state that reaches the
   hardware** — nine dwords of the state stream, one cull word and a
   five-dword scissor block. The alpha-test function and reference travel with
   them but end up as a *fragment-program constant*, not a register (§5).
   And the state stream is a **delta**: word 0 says what changed since the
   last block, not what is present (§7.0).
3. **Blending is a shader-compilation problem**, and so are colour mask, logic
   op, alpha-test enable, texture border clamp, fog and all texture env
   combining. The blend/mask/logic-op variant key is 16 bytes and the
   texture/env key 60; both are looked up in linear lists (a real driver wants
   a hash), but the *key contents* above are directly reusable.
4. **Point size, line width, line stipple, polygon mode, polygon stipple,
   point sprites, two-sided lighting and user clip planes are CPU work**, done
   by `mesa/src/mesa/clip/` — which is shipped source, MIT-licensed, and can
   simply be kept.
5. **Multisample and dither do not exist.** Sub-1.0 polygon offset truncates
   to zero.
6. **All of the above describes the software-TNL path.** The hardware TCL path
   at `0x4626C` is unreversed; conclusions of the form "state X is unused" are
   only safe for that path.

---

## 11. Summary table

Confidence key: **disassembled** = read off instructions in `psb_dri.so` in
this document; **captured** = established in `GL-IMPLEMENTATION.md` from
hardware captures; **both** = independently agreed; **source** = read from
shipped Mesa/`clip` source; **inferred**; **unknown**.

| GL state | Hardware location | Confidence |
| --- | --- | --- |
| every per-state `dd_function_table` hook (`DepthFunc`, `BlendFunc*`, `CullFace`, `Scissor`, `ShadeModel`, `ColorMask`, `AlphaFunc`, `StencilOp*`, `TexEnv`, …) | not installed; nothing to reproduce | disassembled + `binary-map.md` §3.3 |
| `glEnable(GL_VERTEX_PROGRAM_ARB` / `GL_FRAGMENT_PROGRAM_ARB)` | `Enable` hook `0x397B0`, sets private dirty bit `0x400` / `0x200`; all other caps ignored | disassembled |
| `glDepthFunc` | ISP word A `[24:22]`, GL order NEVER=0 … ALWAYS=7 | both |
| `glDepthMask(GL_FALSE)` | ISP word A bit 20 | both |
| `glEnable(GL_DEPTH_TEST)` off | ISP word A = `ALWAYS<<22 \| bit20`; also forced off if `Visual.depthBits == 0` | both |
| `glDepthRange` | viewport floats 5 and 6, `(n+f)/2`, `(f-n)/2` | both |
| `glEnable(GL_STENCIL_TEST)` | ISP word A bit 8 + presence bit 2; forced off if `Visual.stencilBits == 0` | both |
| `glStencilFunc` func | ISP word C `[27:25]`, GL order | both |
| `glStencilFunc` ref | ISP word A `[7:0]` | both |
| `glStencilFunc` mask | ISP word C `[15:8]` | both |
| `glStencilMask` | ISP word C `[7:0]` | both |
| `glStencilOp` sfail / zfail / zpass | ISP word C `[24:22]` / `[21:19]` / `[18:16]` | both |
| stencil op codes incl. `INCR_WRAP=6`, `DECR_WRAP=7` | §3.5 table | disassembled |
| two-sided stencil | ISP words D/E/F, presence bits 3/4/5; face index = `FrontFace == GL_CCW` | both |
| `glPolygonOffset` factor / units | ISP word B `[24:20]` / `[19:15]`, `trunc(x) & 0x1f` | both |
| `glPolygonOffset` sub-1.0 values | truncated to zero | disassembled |
| `glPolygonOffset` CPU stage | `clip_state.offset_slope` / `offset_global` → `clip_pipe_offset.c` | source |
| occlusion query active | ISP word B bit 3, index `[2:0]` | both |
| ISP object type (blend / logic op / partial colour mask) | ISP word A `[27:25]` = 1 | disassembled — contradicts "bit 25 = blend enable" |
| alpha test or `discard` — ISP side | ISP word A `[27:25]` = 2 or 4 | disassembled |
| fragment program writes depth | ISP word A `[27:25]` = 5 | disassembled |
| all four colour channels masked | ISP word A bit 21 | disassembled |
| primitive class | ISP word A `[19:15]`, `psb_translate_isp_prim` | disassembled |
| `glAlphaFunc` function | MTE state block `+0x144` → fragment-program constant `dst[fp[0x6f]+1] [15:13]`, GL order NEVER=0 … ALWAYS=7 | disassembled (destination inferred, §5) |
| `glAlphaFunc` reference | MTE state block `+0x148` → same constant `[31:24]`, `round(ref*255)` | disassembled (destination inferred, §5) |
| MTE block position in the parameter heap | none — bump-allocated per block by `psb_upload_state_program` (`0xa0` reserved, 4-byte aligned, committed at the real end); reaches the MTE through a PDS state program cached by dword count at `state+0x18c` | disassembled, §7.0.3 |
| `glBlendFunc` / `glBlendFuncSeparate` | USSE SOP: CSEL1 `hi[8:6]`, CMOD1 `hi[24]`, CSEL2 `hi[5:3]`, CMOD2 `hi[15]`, ASEL1 `hi[21:20]`, AMOD1 `hi[11]`, ASEL2 `hi[10:9]`, AMOD2 `hi[2]` | both |
| `glBlendEquation*` | SOPWM `hi[21:20]`/`hi[10:9]`; SOP2 `lo[19:18]`/`lo[17:16]`; ADD=0 SUB=1 MIN=2 MAX=3, RSUB = SUB + operand swap | both |
| `GL_MIN`/`GL_MAX` with a constant factor | SOP3 cannot express them (`translateblendeqsop3` asserts) | disassembled |
| `glBlendColor` | MTE block `+0x14c` / heap `+0x380`, `A<<24\|R<<16\|G<<8\|B`, `round(c*255)` | both |
| default blend state | recognised and eliminated (no instruction emitted) | both |
| `glColorMask` | SOPWM write mask `hi[14:11]`; also ISP object type | disassembled — extends "constant 0xF" |
| `glColorMask` channel order inside `hi[14:11]` | — | unknown |
| `glLineWidth` | ISP word A `[31:28]` = `min(round(width), trunc(MaxLineWidth)) - 1`, only for width > 1 | disassembled, §6.4 — contradicts "no hardware state" |
| `glLogicOp` | fragment-shader key +14; compiled into the program | disassembled |
| `glCullFace` + `glFrontFace` | cull word `[1:0]` = winding XOR cull face XOR target y-flip; `v = 1 + C`, so 1 discards positive and 2 negative device-space signed area (y down) | disassembled + derived, §6.1 |
| `glCullFace(GL_FRONT_AND_BACK)` | `clip_state.cull_mode = WINDING_BOTH` + `force_prim_pipe`; CPU `clip_pipe_cull.c` | source |
| `glShadeModel` | cull word `[18:17]` — 0 smooth, 3 flat. Bit 16 is a *separate* field | disassembled |
| software-TNL flag | cull word bit 16, from `ctx+0x14108`; set on the software path, clear on hardware TCL | disassembled + captured (`work/tcl-capture/`) |
| `glViewport` | six floats at staging `0x14178`; third = `fbHeight - y - h/2` | disassembled — contradicts "H/2 - y" |
| `glScissor` | five dwords at staging `0x141ac` / `state+0x49c`, from Mesa's *intersected* `fb->_Xmin/_Xmax/_Ymin/_Ymax`, y-flipped | both |
| `glDrawBuffer` / `glReadBuffer` | `psbUpdateDrawBuffer` `0x473BD`; >1 colour buffer → software | disassembled |
| front/back selection | via the framebuffer's colour renderbuffer and `rb+0x84`, which means "wraps a texture" (i.e. *not* y-flipped) — set only at `0x49D15` | disassembled, §7.1 |
| `glLineWidth`, `glLineStipple`, `glPointSize`, point sprites, `glPolygonMode`, two-sided lighting, `glClipPlane` | `struct clip_state`; CPU stages in `mesa/src/mesa/clip/`; no hardware state | source |
| `glPolygonStipple` | never read; only forces the software pipeline for triangle classes | disassembled |
| `glFog*` | folded into Mesa's generated fragment program; no driver state | disassembled |
| `glEnable(GL_DITHER)` | ignored entirely | disassembled |
| multisample, alpha-to-coverage, sample coverage | not implemented | both |
| texture border clamp | fragment-shader key; emulated in the program | disassembled |
| texture compare mode / shadow | fragment-shader key (`CompareMode`, `CompareFunc`) | disassembled |
| presence-bit-6 staging slot | 12 dwords `0x14140..0x1416c`, emitting 3; `+0x1c…+0x30` from the state-program cache node | disassembled, §7.0.2 |
| presence-bit-6 slots `+0x34…+0x48` | no immediate-displacement writer exists | unknown |
| presence-bit-7 staging slot | 2 dwords `0x14170..0x14174`, permanently zero; emitted once per scene-state object as a delta-encoding artefact | disassembled, §7.0.1 |
| presence-mask width | 16 bits; bits 13 and 15 have slots but cannot be set — the mask's only writers touch bits 0-5 | disassembled, §7.0.1 |
| what presence bits 13 / 15 mean to the hardware | — | not determinable from `psb_dri.so` |
| any of the above on the hardware TCL path (`0x4626C`) | — | unknown |
