# The shader compiler inside `psb_dri.so`

Copyright (C) 2026 Rene Rebe <rene@exactco.de>

Target: `upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/dri/psb_dri.so`
— 2.8 MB, ELF32 i386, stripped of local symbols, 1741 dynamic symbols.
Mesa 7.4 (`MESA_VERSION_STRING "7.4"`, `OPENGL_VERSION_STRING "2.1"`) plus a
closed PowerVR back end.

Everything below is from disassembly I ran (`objdump -d`), `.rodata` I dumped,
Mesa source shipped in the same tree at `../mesa/`, or output I produced with
Imagination's own Series5 compiler through the shims in `tools/`. Addresses are
file offsets, which equal virtual addresses in this object for everything up to
`.data`. Where something is inferred it says so and says what would settle it.

Throughout, `_GLOBAL_OFFSET_TABLE_` = **0x2BAFF4**, so a PIC string reference
`lea -0xNNN(%ebx),%eax` names the string at `0x2BAFF4 - 0xNNN`. This was
established, not assumed: the first `__assert_fail` call site in the binary
(0x20FA1) resolves under that base to the triple
*("priv->swap_interval != (unsigned)-1", "../common/vblank.c",
"driGetVBlankInterval")*, which is the literal text of the assertion in
`../common/vblank.c`. All 845 assert call sites resolve the same way, and this
is what recovers function names from a binary with no local symbol table.

**Address convention.** `foo at 0xNNNNN` is a *code* address — I located the
function body. `foo, named at .rodata 0xNNNNNN` means only the name string was
recovered from an assert; the function body was not located. The two are never
interchangeable and are kept distinct throughout.

---

## 1. The first anchor is a false lead — and that is the most useful thing about it

`MAX_FOR_LOOP_UNROLL_ITERATIONS`, `MAX_FOR_LOOP_UNROLL_BODY_SIZE` and
`MAX_FOR_LOOP_UNROLL_COMPLEXITY` are exported at 0x2A389C, 0x2A38A0 and
0x2A38A4, four bytes each, in `.rodata`. They are **not** Imagination's USSE
compiler tunables. They are Mesa's, and their definitions ship in the same
tarball:

```
mesa/src/mesa/shader/slang/slang_codegen.c:61:  const GLuint MAX_FOR_LOOP_UNROLL_ITERATIONS = 32;
mesa/src/mesa/shader/slang/slang_codegen.c:64:  const GLuint MAX_FOR_LOOP_UNROLL_BODY_SIZE  = 50;
mesa/src/mesa/shader/slang/slang_codegen.c:71:  const GLuint MAX_FOR_LOOP_UNROLL_COMPLEXITY = 256;
```

used at `slang_codegen.c:2570`, `:2581`, `:2589`. They are non-static globals so
the linker exported them; nothing in the closed back end reads them.

That is informative rather than disappointing. It says the loop-unrolling
decision — and by extension the whole GLSL front end — is **Mesa's `slang`
compiler**, running before the PowerVR back end ever sees the program. The
binary confirms this directly: 60-odd `slang_*` symbols are exported
(`slang_operation_copy`, `_slang_compile`, `slang_atom_pool_destruct`, …), and
`shader/slang/slang_ir.c`, `shader/slang/slang_label.c`,
`shader/slang/slang_builtin.c`, `shader/prog_print.c` all appear as assert
filenames in `.rodata` around 0x2A5558–0x2A6D80.

So the search for "the compiler" has to start somewhere else. It did.

---

## 2. What is actually in the binary: two compilers, not one

### 2.1 The psb back end — recovered file list

`.rodata` 0x257DE7–0x25A100 is a solid run of assert *(expression, file,
function)* triples for the closed driver. The files:

```
psb_background_object.c  psb_paramblock.c     psb_state_texctrl.c
psb_batchpool.c          psb_query.c          psb_state_vertex.c
psb_bufmgr.c             psb_render.c         psb_state_vertprog.c
psb_cb_program.c         psb_scene*.c (8)     psb_swapbuffers.c
psb_drmpool.c            psb_state_clip.c     psb_ta.c
psb_ioctl.c              psb_state_fragprog.c psb_tex_layout.c
psb_outbuf.c             psb_state_mteusse.c  psb_twiddling.c
psb_ps_clear.c           psb_use.c/.h         psb_vb.c
psb_ps_copy.c            psb_use_blend.c      psb_vs.c
psb_ps_primary.c         psb_use_compiler.c
psb_ps_secondary.c       psb_use_mesa.c
                         psb_use_mesa_fp.c
                         psb_use_mesa_vp.c
```

The shader-relevant ones are the `psb_use_*` family plus
`psb_state_fragprog.c` / `psb_state_vertprog.c`. **There is no
`psb_texenv*.c`, no `psb_ff*.c` and no other file that could synthesise a
program from GL state.** That negative result matters in §4.

### 2.2 Imagination's UniFlex Shader Compiler is statically linked

`.rodata` 0x2A713C onwards is a second, much larger run of assert triples whose
filenames are:

```
usc/usc.c      usc/asm.c       usc/bitops.h   usc/dce.c       usc/dgraph.c
usc/dualissue.c usc/efo.c      usc/f16opt.c   usc/finalise.c  usc/groupinst.c
usc/hw.c       usc/icvt_c10.c  usc/icvt_core.c usc/icvt_f16.c usc/icvt_f32.c
usc/indexreg.c usc/intcvt.c    usc/iregalloc.c usc/iselect.c  usc/precovr.c
usc/pregalloc.c usc/regalloc.c usc/regpack.c  usc/reorder.c   usc/ssa.c
```

This is the **UniFlex Shader Compiler (USC)** from Imagination's Eurasia DDK,
compiled in whole. It is a real optimising compiler: SSA construction
(`ssa.c`), a dependency graph (`dgraph.c`), dead-code elimination (`dce.c`),
instruction selection (`iselect.c`), graph-colouring register allocation for
temporaries (`regalloc.c`), predicates (`pregalloc.c`) and internal registers
(`iregalloc.c`), register packing (`regpack.c`), scheduling/reordering
(`reorder.c`), MOE repeat-group formation (`groupinst.c`), dual-issue pairing
(`dualissue.c`), EFO formation (`efo.c`), F16 optimisation (`f16opt.c`), and
final hardware emission (`hw.c`, `asm.c`, `finalise.c`).

Its data model is visible in the assert texts: `psState`, `psInst`,
`psBlock`, `psDepState`, `USEASM_REGTYPE_TEMP`, `USEASM_REGTYPE_OUTPUT`,
`USEASM_REGTYPE_FPINTERNAL`, `USEASM_INTSRCSEL_SRC1ALPHA`,
`UF_REGFORMAT_{F32,F16,C10,U8}`, `EURASIA_USE_INDEX_MAXIMUM_OFFSET`,
`SGX_FEATURE_FLAGS_EXTENDED_USE_ALU`, `NUM_INTERNAL_REGISTERS`.

The intermediate opcode name table is at 0x2A72DE–0x2A76C0, 128 entries from
`Invalid` through `IFMOV IFADD IFSUB IFMUL IFMAD IFADM IFMSA IFDP IFDDP IFFRC
IFRCP IFRSQ IFLOG IFEXP IFDSX IFDSY IFMIN IFMAX IFSUBFLR IEFO ILDAB … ISOP2
ILRP1 IFPADD8 … IMOVC IMOVC_C10 IFMOV16 IFADD16 IFMUL16 IFMAD16 IFMINMAX
IFMAXMIN IFSSQ IFSIN IFCOS IIMA32 IIDIV32 ILDARRF32 … ILSTARRC10` to
`Invalid_Max_Arg`. These are USC's *intermediate* opcodes (`I` prefix), one
level below UniFlex input (`UFOP_*`) and one above USSE.

**Entry point: `PVRUniFlexCompileToHw` at 0x1C6B56.** Identified by its error
string: both `psbCompileProgusc` and `psbCompileVPProgusc` test its return value
and on failure call `_mesa_problem(NULL, "PVRUniFlexCompileToHw failed")` — the
string is at 0x2590F5. It takes **12 stack arguments**; the frame is decoded in
§8.

---

## 3. The pipeline

```
                  fixed function            ARB_vertex_program /          GLSL
                  GL state                  ARB_fragment_program          shaders
                       |                            |                        |
      Mesa main/texenvprogram.c            Mesa shader/arbprogparse.c   Mesa slang
      Mesa main/ffvertex_prog.c                     |                (MAX_FOR_LOOP_*)
                       |                            |                        |
                       +----------------------------+------------------------+
                                             |
                             struct gl_program  (Mesa IR: prog_instruction[],
                             64 bytes per instruction, ARB register files)
                                             |
                  psb_state_fragprog.c : build_ckey          (0x2C852)
                  psb_state_vertprog.c : vertex key + cache  (0x2E864,
                                         position_invariant inlined at 0x2EA84)
                                             |
                  psb_use_mesa_fp.c   (0x33490)   psb_use_mesa_vp.c (0x3441E)
                  psb_use_mesa.c      mesaInstToUF (0x31381)
                                             |
                             UNIFLEX_INST[]  (132 bytes per instruction)
                                             |
                  psb_use_compiler.c : psbCompileProgusc   (0x3503D)
                                       psbCompileVPProgusc (0x34CE4)
                                             |
                             PVRUniFlexCompileToHw          (0x1C6B56)
                             usc/*.c  ->  UNIFLEX_HW (0x4E0 bytes)
                                             |
                  psb_ps_primary.c / psb_ps_secondary.c / psb_vs.c
                             USE code buffer + PDS primary + PDS secondary
```

Verified call graph (each edge is a `call` instruction I read):

```
build_ckey        0x2C852 --0x2CBAE--> 0x33490  (psb_use_mesa_fp.c entry)
0x33490           --0x33ABE--> mesaInstToUF 0x31381        (per instruction)
0x33490           --0x33BA7--> psbCompileProgusc 0x3503D
psbCompileProgusc --0x3527E--> PVRUniFlexCompileToHw 0x1C6B56

0x2E864 (vertex key + cache, psb_state_vertprog.c)
0x34746 (unnamed) --0x34830--> translateMesatoUniflexVP 0x3441E
                  --0x3486A--> psbCompileVPProgusc 0x34CE4
psbCompileVPProgusc --0x34E67--> PVRUniFlexCompileToHw 0x1C6B56
```

`psbSetupProgStateVP` is at **0x34269** (its own assert name reference is at
0x342CA); it is *not* the function that calls the two above, which is at
0x34746 and whose name is not recoverable — it contains no assert.

---

## 4. The fixed-function path — Mesa's generators, a psb cache on top

### 4.1 The generator is Mesa's, and it is switched on unconditionally

`main/texenvprogram.c` and `main/ffvertex_prog.c` are compiled in — their
assert filenames are at 0x274440 and 0x271C33, and `texenvprogram.c`'s own
diagnostics `"Invalid texBaseFormat in calculate_derived_texenv"` /
`"Invalid texture env mode in calculate_derived_texenv"` are at 0x275CF0 and
0x275D24. `_mesa_UpdateTexEnvProgram` is at 0xAB9AF and calls
`_mesa_get_fixed_func_fragment_program` at 0xAB557.

Combined with the negative result in §2.1 — no psb file could generate a
program — the fixed-function generator **is** Mesa's `texenvprogram.c`.

Two field offsets pin the switch. Inside `_mesa_UpdateTexEnvProgram`:

```
ab9cc:  mov    0x12e38(%edi),%eax     ; ctx->FragmentProgram._Current
ab9d5:  cmpb   $0x0,0x12e31(%edi)     ; ctx->FragmentProgram._Enabled
ab9de:  mov    0x136ec(%edi),%eax     ; ctx->Shader.CurrentProgram
ab9e8:  cmpl   $0x0,0x20(%eax)        ;   ->FragmentProgram
ab9f1:  call   ab557 <_mesa_get_fixed_func_fragment_program>
```

`_Current` at `ctx+0x12E38`, and `Parameters[MAX_PROGRAM_ENV_PARAMS=128][4]`
follows it, so `_MaintainTexEnvProgram` lands at `0x12E3C + 0x800 = 0x1363C`.
That offset is written in exactly three places:

| site | what it is |
| --- | --- |
| `577BC: setne 0x1363c(%esi)` | stock `_mesa_initialize_context`, from `getenv("MESA_TEX_PROG")` |
| `577E0: movb $0x1,0x1363c(%esi)` | stock, the `MESA_TNL_PROG` implies-TexEnv branch |
| **`48B22: movb $0x1,0x1363c(%ecx)`** | **the psb driver, unconditional** |

0x48B22 is inside the driver's context-creation function — the nearest asserts
either side name `intelDestroyContext` (0x48432) and `intelInvalidateState`
(0x49142), and six instructions later it calls `driParseConfigFiles` with the
driver name string `"psb"` (0x25A773). So:

> **`ctx->FragmentProgram._MaintainTexEnvProgram = GL_TRUE` always.**
> Every fixed-function draw runs through a Mesa-generated fragment program,
> which the psb back end then compiles to USSE.

The vertex side is different:

> **`_MaintainTnlProgram` (`ctx+0x12E14`) is written only at 0x577D6, from
> `getenv("MESA_TNL_PROG")`.** The driver never sets it.

`ctx+0x12E14` is read at 0x46229, 0xA4A73, 0xA50FC, 0xE1719 and 0xE18A2, and
written nowhere else. At 0x46229 it gates one of the two pointer assignments
that stock `main/state.c:270-277` makes inside
`else if (ctx->VertexProgram._MaintainTnlProgram)`:

```
461f8:  edi = ctx->0x12510
4621e:  call _mesa_get_fixed_func_vertex_program(ctx)
46223:  ctx->0x12510 = eax                      ; hoisted out of the branch
46229:  cmpb $0x0,0x12e14(%esi)                 ; _MaintainTnlProgram
46232:  ctx->0x12e18 = eax                      ; still gated
46238:  if (ctx->0x12510 != edi && ctx->0x1c4)
46250:      ctx->0x1c4(ctx, 0x8620 /* GL_VERTEX_PROGRAM_ARB */, ctx->0x12510)
```

**Honest limit on this.** By struct order `_TnlProgram` is `_MaintainTnlProgram
+ 4 = 0x12E18`, which would make the *gated* store `_TnlProgram` and the
hoisted one `_Current` — i.e. fixed-function vertex programs would be used
after all. But `_Current` should then be at `0x12E14 - 0x800 - 4 = 0x12610`,
and the code uses `0x12510`, 0x100 lower. I could not reconcile that, so
**which of the two pointers is `_Current` is unresolved** and the flag alone
does not settle whether a fixed-function vertex program is compiled.

What does settle it is evidence from two other directions, and both say the
same thing:

* **Captures.** Every non-pixel program across all 79 captured code buffers —
  1677 instructions — is `mov`, `emit`, `ptoff` or `nop`
  (`GL-IMPLEMENTATION.md` §4). No generated vertex arithmetic reaches the
  hardware on the captured path.
* **The submission path.** The parallel vertex-pipeline track reports that
  draws of **≤ 4999 vertices go down Mesa's software TNL** (stage 0 at
  0x52DA0) and that the hardware TCL path at **0x4626C** is unreversed; every
  capture in this tree is the software path. `psb_state_vertex.c`'s
  `psb_calculate_vertex_format` emits position as `EMIT_4F_VIEWPORT` on that
  branch, so the CPU applies the viewport transform — which is independently
  why perturbing the hardware viewport state in the live stream produces
  byte-identical output (`GL-IMPLEMENTATION.md` §"Vertex data reaches the TA
  in screen space").

> So: on the path every capture exercises, fixed-function transform, lighting,
> texgen and fog run on the **CPU** and the vertex program is a data mover.
> Whether the hardware TCL path at 0x4626C compiles a fixed-function vertex
> program is **not established**, and anything that looks like dead
> vertex-compile code should be checked against that threshold before being
> called dead.

### 4.2 The state key — `build_ckey`, 0x2C852

Mesa already caches its generated fragment program by texenv state
(`ctx->Texture.env_fp_cache`). The psb key is a *second* cache, hung off the
Mesa program, keyed on the hardware-visible state that the Mesa program does
not encode. It is a **60-byte (0x3C) packed struct** built on the stack
(`lea -0x4c(%ebp),%edi; mov $0xf,%ecx; rep stos`) and compared with
`repz cmpsb` over `$0x3c` bytes.

```c
struct psb_fp_ckey {                    /* 0x3C bytes */
    uint8_t  flags;                     /* +0x00, three bits, below       */
    uint8_t  texformat[8];              /* +0x01 .. +0x08, one per unit   */
    uint8_t  pad;                       /* +0x09                          */
    uint16_t shadow_func[8];            /* +0x0A .. +0x19, one per unit   */
    uint16_t pad2;                      /* +0x1A                          */
    uint32_t border_wrap[8];            /* +0x1C .. +0x3B, one per unit   */
};
```

Per unit `u` in 0..7, over an array whose stride is **0x1B8 = 440 bytes**
(`imul $0x1b8,%ecx,%eax`), i.e. `struct gl_texture_unit`:

* **`texformat[u]`** (`mov %al,0x1(%edi,%ecx,1)`, 0x2CA6D) — for a normal
  texture, `image->TexFormat->MesaFormat` (a byte, loaded via
  `texObj->Image[0][texObj->BaseLevel]`, then `+0x44` then `movzbl (%eax)`).
  For a depth texture (`texObj+0x1EC` non-zero) the depth-bit count is folded
  to a small code: **24 → 4, 16 → 6, 32 → 2**, anything else hits
  `assert(0)` at line 148 of `psb_state_fragprog.c` (0x2CA5F). This field
  exists because UniFlex needs `asTextureUnpackFormat[]` — the compiler emits
  the unpack sequence inline, so a format change is a recompile.

* **`shadow_func[u]`** (0x2CA88) — written only when
  `texObj+0x74 == 0x884E` (**`GL_COMPARE_R_TO_TEXTURE`**) and
  `image->InternalFormat == 0x1902` (**`GL_DEPTH_COMPONENT`**); the value is
  `texObj+0x78`, the compare function. `psb_use_mesa_fp.c` has a matching
  helper `glFuncToUFCompOp` (named at .rodata 0x258FEC) and `mesaFPAddShadowDepthComp`
  (named at .rodata 0x258FD3), so the shadow compare is **synthesised into the shader**.

* **`border_wrap[u]`** (0x2CA8D..0x2CABD) — three bits, set when WrapS / WrapT /
  WrapR (`texObj+0x3C/0x40/0x44`) equal **0x812D = `GL_CLAMP_TO_BORDER`**. The
  hardware sampler has no border mode (`xpsb_pixel.h`'s `xpsb_addr_code[3] =
  {repeat, clamp, clampGL}`), so the border test is emulated in the shader.

The three GLenum constants `0x884E`, `0x1902` and `0x812D` identify these
fields beyond reasonable doubt.

**`flags` (byte 0)** — read against an uninstrumented psb context, so the
*meaning* is inference from the constants, and I mark it as such:

| bit | condition (offsets in the psb context) | reading |
| --- | --- | --- |
| 0 | three paired dwords at `[ctx+0x13AB8]+0x38/0x3C`, `+0x44/0x48`, `+0x50/0x54` differ | separate RGB/A state differs (*inferred*) |
| 1 | `[ctx+0x13A90]+0x2C != 0`  or  `fp+0x11DC != 0`  or  `(fp+0x20 >> 2) & 1` | *not established* |
| 2 | `[ctx+0x13A90]+0x38` (blend enable) and **not** (`+0x3C==1 && +0x44==1 && +0x40==0 && +0x48==0 && +0x4C==0x8006 && +0x50==0x8006`), **or** colour mask bytes `+0x18..+0x1B` are not all 1 | **blend / colour-mask code must be generated** |

`0x8006` is **`GL_FUNC_ADD`** and 1/0 are `GL_ONE`/`GL_ZERO`, so bit 2 reads
"blending is enabled and is not the identity `(ONE, ZERO, ONE, ZERO, ADD, ADD)`,
or the colour mask is not `RGBA`". That is exactly right for this hardware,
where the blend equation lives in the fragment shader
(`psb_use_blend.c`: `psbGenerateBlendCode`, `translateblendeqsop2`,
`translateblendeqsop3`, `setDstReg`; `GL-IMPLEMENTATION.md` §"Blending —
decoded; the equation lives in the shader"). **Blend state is part of the
shader key.**

### 4.3 The cache itself

```
2CAE7:  edi = cache_head = fp->0x1254            ; list head hangs off the Mesa program
2CAED:  compare 0x3C bytes at node+0x14 against the key   (repz cmpsb)
2CB0E:  node = node->0x08                        ; next pointer
2CB18:  miss: _mesa_calloc(0x5E8)                ; 1512-byte node
2CB33:  node->0x08 = old head ; fp->0x1254 = node
2CB36:  copy 15 dwords of key to node+0x14 .. node+0x4F
2CBAE:  call 0x33490                             ; compile
2CBC1:  ctx->0x13EA8 = fp        ; remember current Mesa program
2CBD5:  ctx->0x13EAC = node      ; remember compiled variant
2CBDE:  ctx->0x13AF0 |= 0x02000000               ; dirty bit
```

A singly-linked list, unbounded, per Mesa program, never pruned. The compiled
result occupies 0x5E8 bytes; the offsets `+0xA8..+0xC0`, `+0xC4..` and
`+0x1C0..+0x1DC` are filled in by `psbCompileProgusc` (§8).

---

## 5. Worked example — one texture unit, `GL_TEXENV_MODE = GL_MODULATE`

### 5.1 What Mesa generates

From `mesa/src/mesa/main/texenvprogram.c`. `translate_mode()` maps
`GL_MODULATE` to `MODE_MODULATE = 1` (line 190), and `emit_texenv()` at line
792:

```c
   case MODE_MODULATE:
      return emit_arith( p, OPCODE_MUL, dest, mask, saturate,
                         src[0], src[1], undef );
```

so for one RGBA unit, no fog, no alpha test, the generated ARB program is

```
!!ARBfp1.0
TEX     T0, fragment.texcoord[0], texture[0], 2D;
MUL_SAT result.color, T0, fragment.color.primary;
END
```

three `prog_instruction`s of 64 bytes each. `psb_use_mesa_fp.c` turns that into
three `UNIFLEX_INST` of 132 bytes each (§6), and `PVRUniFlexCompileToHw`
compiles it.

### 5.2 What the Series5 compiler emits for the same expression

I cannot invoke `PVRUniFlexCompileToHw` inside `psb_dri.so` without
reconstructing twelve DDK structures, so the reference compiler is the oracle.
`tools/PVRShaman/.../GLSLESCompiler_Series5` contains the same USC generation,
retargeted to **SGX535 rev 1.2.1** by `tools/usse-core.so` and dumped by
`tools/usse-dump.so`:

```glsl
uniform sampler2D tex0;
varying mediump vec4 vCol;
varying mediump vec2 vTex;
void main(void) { gl_FragColor = texture2D(tex0, vTex) * vCol; }
```

```
$ LD_PRELOAD=tools/usse-core.so:tools/usse-dump.so USSE_OUT=f_modulate \
      GLSLESCompiler_Series5 f_modulate.frag out -f
usse-core: retargeted slot 17 to slot 10 (flags=0x40128f80 core=0x82d2800)
Success.
usse-dump: USP container 394 B; code +0x16e..0x186 = 3 instructions
```

and the 24 bytes, disassembled by **this project's own** `usse-dis` — not by
Imagination's — which reproduces the vendor output word for word:

```
0: 0x30A1100290000030  fmad16.skipinv.repeat2 pa0, r0, pa0, c48
1: 0x40801A1AA0060000  pcku8f16.skipinv.scale pa0.bytemask0110, pa0.2, pa0.0, nearest
2: 0x40801A26A0048081  pcku8f16.skipinv.scale pa0.bytemask1001, pa1.0, pa1.2, nearest
```

Reading it:

* **The texture fetch is not an instruction.** The sampled texel arrives
  already in registers. This is the single most important structural fact
  about fragment shading on this part and it is corroborated from the other
  direction by the capture corpus: across 79 captured code buffers exactly two
  contain an `SMP` at all, and both are `GL_TEXTURE_RECTANGLE`
  (`GL-IMPLEMENTATION.md` §4). The PDS primary program issues `DOUTI`
  (iterate) and `DOUTT` (texture) and the TAG delivers the result; the shader
  only combines.
* `fmad16.repeat2 pa0, r0, pa0, c48` — one F16 multiply-add covering **four
  channels in two instructions' worth of registers**: `repeat2` runs the
  operation twice with the MOE increment, `r0`/`r1` hold the texel as four F16
  halves, `pa0`/`pa1` the iterated colour, and `c48` is the hardware constant
  **0.0**, so this is `dst = tex * col + 0`.
* Two `pcku8f16` pack the four F16 halves into one U8 dword. `bytemask0110`
  writes bytes 1 and 2, `bytemask1001` bytes 0 and 3 — the two halves of the
  RGBA dword, in the order the compiler chose.

Three instructions for `MUL_SAT` of a texel by a colour, one of which does the
whole vec4 arithmetic. A naive back end emitting one instruction per Mesa
`prog_instruction` per component would emit twelve. The `.repeatN` /
MOE mechanism is not an optimisation here, it is the normal form.

### 5.3 Two more, to show the shape of the register convention

```glsl
void main(void) { gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }
```
```
0: 0x28811002E0000480  mov.skipinv pa0, sa9
```

The literal `vec4(1,0,0,1)` is pre-packed to a single U8 dword and placed in a
**secondary attribute**, `sa9`. Constants do not become immediates; they become
secondary attributes, which the PDS secondary program DMAs in (`DOUTD`) or
writes directly (`DOUTA`).

```glsl
uniform sampler2D tex0, tex1;   /* two units, modulate chain */
gl_FragColor = texture2D(tex1,vT1) * (texture2D(tex0,vT0) * vCol);
```
```
0: 0x30A1100690008030  fmad16.skipinv.repeat2 pa0, pa2, pa0, c48
1: 0x30A1100610000030  fmad16.skipinv.repeat2 pa0, pa0, r0, c48
2: 0x40801A1AA0060000  pcku8f16.skipinv.scale pa0.bytemask0110, pa0.2, pa0.0, nearest
3: 0x40801A26A0048081  pcku8f16.skipinv.scale pa0.bytemask1001, pa1.0, pa1.2, nearest
```

One texture in `pa2/pa3`, the other in `r0/r1`, the varying colour in
`pa0/pa1`, result accumulated in `pa0/pa1` and packed in place. **Adding a
texture unit costs exactly one instruction.** That is the cost model an open
back end has to match.

**A caveat on the destination register.** These containers are USP
(Universal Shader Patching) output, in which the final destination and the
sample blocks are patched at load time, so the `pa0` destination here is the
offline convention, not necessarily what `PVRUniFlexCompileToHw` emits for the
DRI driver. The captured driver programs and the `drmquad` corpus write `o0`
(`mov.skipinv.end o0, pa0` at USE offset 0x60), while the pixel-emit program at
USE offset 0 reads `pa0..pa3`
(`emitpix2.end.freep #0, pa0, pa1, r0, #0x204`). Both conventions exist in the
corpus and I have not reconciled them. **What would settle it:** capture the
USE code buffer of `psb_dri.so` running a textured `GL_MODULATE` draw and read
the destination bank of the final `pcku8*`.

---

## 6. The Mesa IR → UniFlex translation layer

### 6.1 The `UNIFLEX_INST` record is 132 bytes

From `translateMesatoUniflexVP` (0x3441E), the allocation at 0x34452:

```
n    = prog->NumInstructions          ; gl_program+0x1198
cap  = 2 * (n + 15)                   ; stored at ufprog+0x48
size = 264 * (n + 15)                 ; = cap * 132
_mesa_calloc(size) -> ufprog+0x00
```

and the per-instruction address computation at 0x3453A:

```
edx = ufprog->count (+0x44)
edx = (edx << 7) + edx * 4            ; = edx * 132
edx += ufprog->insts (+0x00)
```

`sizeof(UNIFLEX_INST) == 132`. The container `ufprog` (reached as
`psb->0xFC`) has `insts` at +0x00, `count` at +0x44, `capacity` at +0x48, and
the program target (`0x8620 = GL_VERTEX_PROGRAM_ARB`) is stashed at +0x08 of a
separate state block. The assert string `"ufprog->UFInsts"` at 0x25901D
confirms the field name.

Field offsets observed while two instructions are appended at 0x34547 and
0x3459C:

| offset | field |
| --- | --- |
| +0x00 | opcode (`UFOP_*`) |
| +0x04 | destination register number |
| +0x08 | destination register type |
| +0x10 | destination write mask (1 = x, 0xF = xyzw) |
| +0x12 | a per-destination byte flag |
| +0x1C | source 0 register number |
| +0x20 | source 0 register type |
| +0x28 | source 0 swizzle, 16-bit |

### 6.2 The UniFlex swizzle encoding — 3 bits per channel, identity 0x688

The literal `movw $0x688,0x28(%edx)` at 0x345BE is the identity swizzle.
`0x688 = 0 | (1<<3) | (2<<6) | (3<<9)`. This is confirmed independently by an
assert in `psb_use_mesa.c` (`convert_mesa_uf_swizzle`, 0x258E43), whose text at
0x258E5C is literally

```
coordreg->Swizzle == (((0)<<0) | ((1)<<3) | ((2)<<6) | ((3)<<9))
```

So both Mesa's `prog_src_register.Swizzle` and UniFlex's use 3 bits per
channel, and `convert_mesa_uf_swizzle` is a remap of channel *values*, not of
the packing.

### 6.3 Opcode dispatch — `mesaInstToUF`, 0x31381

A lazily-initialised table lives in `.bss` at **0x2C9E20** (= 0x2BAFF4 +
0xEE2C), 93 entries of 8 bytes indexed by `gl_inst_opcode`, guarded by
`cmpl $0x0,0xee0c(%ebx)` at 0x31398. The initialiser at 0x313A5 fills every
entry with `{ 0, 0x4E }` and then patches 65 of them. `0x4E` is USC's
`INVALID_MAXARG` sentinel (the last entry of the intermediate-opcode name
table at 0x2A76C0 is `Invalid_Max_Arg`).

The dispatch, read at 0x31956 and 0x31981:

```
31956:  ecx = table[inst->Opcode].field0            ; +0x00, meaning not established
31981:  eax = inst->Opcode - 8
31984:  cmp $0x4b,%eax ; ja 32809                   ; opcodes 8..83 -> jump table
3198d:  eax = *(0x258CBC + eax*4) + ebx ; jmp *eax  ; explicit case per opcode
32809:  eax = table[Opcode].ufop                    ; +0x04, opcodes 0..7 and 84..93
32818:  cmp $0x4e,%eax ; je -> _mesa_problem("Unhandled opcode %d!")
```

So **Mesa opcodes 8..83 are handled by 76 hand-written cases** in a jump table
at `.rodata` 0x258CBC, each of which stores a literal UniFlex opcode plus extra
per-opcode fields (e.g. `movl $0xB,(%edx)`, `movl $0x29`, `movl $0x35`,
`movl $0x47`) and possibly emits more than one `UNIFLEX_INST`. Only the ends of
the enum go through the table's opcode field. The complete correspondence is
therefore *not* the `.bss` table; the values I can read from it directly and
trust are:

| Mesa opcode | UniFlex opcode |
| --- | --- |
| `OPCODE_NOP` (0) | 0x47 |
| `OPCODE_ABS` (1) | 0x17 |
| `OPCODE_ADD` (2) | 0x00 |
| `OPCODE_ARL` (5) | 0x49 |
| `OPCODE_TXP_NV` (85) | 0x0E |
| `OPCODE_XPD` (92) | 0x15 |

The entries the initialiser writes for opcodes 8..83 are present but the opcode
field is dead for those; I do not report them, because reading them as the
mapping is exactly the kind of guess this document is not allowed to make.
**What would settle the full table:** decode the 76-entry jump table at
0x258CBC case by case; each case is short and stores its opcode as a literal.

Helpers named by asserts in `psb_use_mesa.c`: `mesaInstToUF`, `getSetUFLabel`,
`compopToUF`, `addTexProjection`, `convert_mesa_uf_swizzle`; and the
`"Unhandled opcode %d!"` diagnostic at 0x258C8B, reached through
`_mesa_problem`, means unsupported constructs degrade to a message rather than
a fallback.

### 6.4 Fragment inputs — `makeFPInputMap` (inlined at 0x33490)

```
3353B:  for i in 0..7:                       ; texture image units
            t = fp->TexturesUsed[i]          ; gl_program+0x124 + 4i
            if t: dims[i] = switch(t) { 1,2,0x10 -> 2 ; ... -> 3 }   ; else assert(0)
            samplers[i]  = ckey->shadow_func[i]      ; from the state key
            wrapflags[i] = ckey->border_wrap[i]

335EA:  n = 0
        for b in 4 .. 0x13:                  ; FRAG_ATTRIB_TEX0..TEX7, VAR0..VAR7
            if fp->InputsRead & (1<<b): inputmap[b] = n++;
33615:  if (extra flag):
            if InputsRead & 2: inputmap_col0 (result+0xA4) = n++    ; FRAG_ATTRIB_COL0
            if InputsRead & 4: inputmap_col1 (result+0xA5) = n++    ; FRAG_ATTRIB_COL1
33650:  assert(n <= 10)                      ; "inputRegNr <= 10"
```

`inputmap` is a byte array at `result+0x90`, indexed by Mesa `FRAG_ATTRIB_*`.
The assert text is `inputRegNr <= 10` (0x258EAF) — **at most ten iterated vec4
inputs**: eight texture coordinate / varying sets plus two colours. Note the
ordering: texture coordinates and varyings are assigned register slots
*first*, colours last. `mesaToUFTexDims` (named at .rodata 0x258FB4) reduces the Mesa texture
target bitmask to UniFlex's 2 or 3 dimensions, and USC itself refuses anything
else — `"Uniflex only supports texture dimensions of 2 or 3"` at 0x2AC594,
`"Texture dimensionality must be 1, 2, or 3"` at 0x2AC628.

---

## 7. The vertex program path

Nothing on this hardware had been reversed on the vertex side. Here is what I
can establish.

### 7.1 What runs on the GPU at all

Per §4.1, on the software-TNL path — which is every capture — the emitted
vertex program is the two-instruction `mov.repeatN o0, pa0 ; emitvtx/emitst`
data mover. `psb_calculate_vertex_format` (named at `.rodata` 0x258716,
`psb_state_vertex.c`) computes the vertex layout for it, and emits position as
`EMIT_4F_VIEWPORT` so the CPU does the viewport transform.

A **real** vertex program is compiled when the application supplies one —
`GL_ARB_vertex_program` or a GLSL vertex shader — and possibly also for fixed
function on the unreversed hardware TCL path (§4.1). The compile chain is the
function at 0x34746, which calls `translateMesatoUniflexVP` (0x3441E) at
0x34830 and `psbCompileVPProgusc` (0x34CE4) at 0x3486A.

### 7.1a The vertex state key and cache — 0x2E864

`psb_state_vertprog.c` mirrors `build_ckey` exactly, with different sizes:

| | fragment (0x2C852) | vertex (0x2E864) |
| --- | --- | --- |
| key size | 0x3C bytes | **0x40 bytes** (`rep stos` ×0x10, `repz cmpsb $0x40`) |
| cache list head | `fp+0x1254` | **`vp+0x1314`** (linked at 0x2EA7B) |
| key stored at | `node+0x14` | **`node+0x50`** |
| node size | 0x5E8 | 0x5E8 |
| per-unit texture format | `key+0x01+u` | `key+0x06+u` |
| per-unit shadow compare | `key+0x0A+2u` | `key+0x0E+2u` |
| per-unit border wrap | `key+0x1C+4u` | `key+0x20+4u` |

Same three GLenum tests (`0x884E`, `0x1902`, `0x812D`), same 0x1B8 stride over
`gl_texture_unit`, same `_mesa_calloc(0x5E8)`-and-link on miss. The head of the
vertex key adds a dword from `[ctx+0x13AC8]+8 → +4`, a byte from
`[ctx+0x13AC0]+0xC4`, and `vp+0x11D9` — the last being
`gl_vertex_program.IsPositionInvariant` (see §7.1b).

Note `[ctx+0x13AC8]` (vertex) versus `[ctx+0x13ACC]` (fragment): two adjacent
psb-context pointers, one per stage.

### 7.1b `position_invariant` — a four-instruction MVP prologue

Inlined into the above at 0x2EA84, and named by its own assert at 0x2ECAB
*("vpi->Opcode == OPCODE_END", "psb_state_vertprog.c", "position_invariant",
line 143)*:

```
2ea84:  if (!vp->0x11D9) return;                  ; IsPositionInvariant
2ea91:  state[5] = { 0x71, 0, 0, 0, 0x76 }
2eabd:  n = vp->NumInstructions + 4               ; gl_program+0x1198
2eac9:  newinsts = _mesa_alloc_instructions(n)
2eae4:  _mesa_init_instructions(newinsts, n)
2eaf7:  for (i = 0; i < 4; i++) {                 ; four matrix rows
2eafd:      state[1] = state[2] = i
2eb13:      p = _mesa_add_state_reference(vp->Parameters, state)
            ... build one 64-byte prog_instruction ...
2ec20:      inst += 0x40
        }
2ec4c:  _mesa_copy_instructions(newinsts + 4, vp->Instructions, vp->NumInstructions)
2ec5a:  free(old)
2ec80:  assert(last->Opcode == 0x19 /* OPCODE_END */)
```

So `OPTION ARB_position_invariant` is implemented by **rewriting the Mesa
program** — prepending four instructions that compute `result.position` from
the MVP matrix — before translation to UniFlex, not by anything in the back
end. Corroborating detail I read directly: the constant `0x3440000` OR'ed into
the source words at +0x0C and +0x1C is `0x688 << 15`, i.e. the **identity
swizzle** of §6.2 placed in bits [26:15] (the surrounding
`and $0xf8007fff` clears exactly that field); and the value built at 0x2EBD0,
`(i | i<<3 | i<<6 | i<<9) & 0xFFF`, is a **channel-replicated swizzle** of the
loop index. One identity-swizzled source, one replicated-swizzle source, four
iterations over matrix rows — the shape of four `DP4`s. The parallel
vertex-pipeline track independently reads the opcode as `DP4`; I did not
capture the opcode literal itself, so the identification is theirs and the
structure above is my corroboration.

The state token `{0x71, i, i, 0, 0x76}` is worth flagging: 0x71 = 113 is beyond
the 59 `gl_state_index` values in the shipped `prog_statevars.h`, so — like the
token 109 in §7.2 — **the driver has extended Mesa's state-parameter
enumeration**, in sources not shipped here.

### 7.2 What `translateMesatoUniflexVP` does at the end of the program

The loop at 0x344B5 walks `prog->Instructions` with stride **0x40**
(`sizeof(struct prog_instruction) == 64`) and calls `mesaInstToUF` per
instruction. When it reaches `Opcode == 0x19` — verified to be
**`OPCODE_END`** by parsing the shipped `prog_instruction.h`, and corroborated
by the assert `vpi->Opcode == OPCODE_END` at 0x258747 in
`psb_state_vertprog.c` — it appends up to two synthetic instructions *before*
translating `END`:

```
344D0: if !(prog+0x21 & 0x10) && !ctx->0x13B7C && (ctx->0x13BD4 & 1):
           param = _mesa_add_state_reference(prog->Parameters,
                                             (gl_state_index[5]){ 109,0,0,0,0 })
           emit UNIFLEX_INST { op=0x48, dst=psb->0x110, dsttype=0x10,
                               mask=0x1, flag=1, src0=param, src0type=3, swiz=0 }
3457C: if (prog+0x20 & 2):
           r = psb->0x105
           emit UNIFLEX_INST { op=0x48, dst=r, dsttype=0x10,
                               mask=0xF, flag=1, src0=r, src0type=0x10, swiz=0x688 }
```

The first writes a **single channel** (mask 1) of a vertex output from a
Mesa state parameter; the second copies a full vec4 output register through
itself with the identity swizzle and a flag byte set. Given the write masks
and the fact that both are guarded by program flags, the first is almost
certainly the point-size fallback and the second an output fixup/clamp, but
that is **inference**. The `gl_state_index` value 109 is beyond the 59 tokens
in the shipped `prog_statevars.h` enum, so it is a **driver-added state token**;
`_mesa_add_state_reference` is Mesa's, so the driver has extended
`prog_statevars.c` as well. **What would settle it:** diff this tree's
`prog_statevars.h` against stock Mesa 7.4 — but the psb `mesa/` tree here is
stock, so the extension lives only in the unshipped `dri/psb/` directory.

### 7.3 The vertex output register convention — measured

This is the piece that had never been established, so I measured it rather than
reasoning about it. Three GLSL ES vertex shaders through the SGX535-retargeted
reference compiler, disassembled with this project's `usse-dis`:

```glsl
attribute vec4 aPos; attribute vec4 aCol; attribute vec2 aTex;
varying vec4 vCol;   varying vec2 vTex;   varying float vFog;
void main(void) {
    gl_Position = aPos;  vCol = aCol;  vTex = aTex;  vFog = aPos.z;
}
```
```
0: 0x28A19001A0000000  mov.skipinv.repeat10 o0, pa0
1: 0x2881100161400100  mov.skipinv o10, o2
```

Two instructions. `mov.repeat10 o0, pa0` copies **pa0..pa9 to o0..o9** in one
instruction. `mov o10, o2` writes `vFog` from `o2`, which already holds
`aPos.z`. Therefore:

> **Vertex attributes arrive in the primary-attribute bank, packed
> contiguously by scalar component, in attribute-index order:
> `pa0..pa3 = aPos`, `pa4..pa7 = aCol`, `pa8..pa9 = aTex`.**
>
> **Vertex outputs are written to the output bank, packed contiguously by
> scalar component, `gl_Position` first: `o0..o3 = gl_Position`,
> `o4..o7 = vCol`, `o8..o9 = vTex`, `o10 = vFog`.**
>
> One `o` register is one 32-bit scalar, not a vec4. The number of `o`
> registers written is the vertex output dword count.

That last point ties straight into the established hardware side: the per-draw
state bit-10 field `[28:24]` is "vertex output dwords, 8 base, +3 per texture
unit" and the observed vertex is `{x,y,z,w, r,g,b,a, u,v,q}` = 11 dwords
(`GL-IMPLEMENTATION.md` §3). Eleven `o` registers, eleven dwords, and the
capture corpus's `mov.skipinv.repeat11 o0, pa0` at USE offset 0x00E0 is exactly
this shape with the arithmetic removed.

A transforming vertex shader confirms the constant side:

```glsl
uniform mat4 uMVP;  void main(void) { gl_Position = uMVP * aPos; ... }
```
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

* The **matrix is in secondary attributes** `sa10..sa25` — sixteen scalars,
  four per row, `sa10/sa11`, `sa12/sa13`, `sa16/sa17`, `sa20/sa21`,
  `sa24/sa25` paired into the EFO's two multiplier inputs.
* `smlsi` programs the MOE (increment mode, source strides 0/1/4/4) so the
  `repeat4` on the following `fddp` walks the matrix and the vector correctly.
  **A back end that does not emit `smlsi` cannot use `.repeatN` on anything
  but stride-1 operands.**
* Five of seven instructions are **EFO**. A 4×4 matrix-vector product on this
  part is six instructions because EFO computes two multiplies and two adds
  per issue and forwards through the internal registers `i0..i2`. `tools/isa-usse`
  README §2.5 documents the EFO routing fields; this is the shape they were
  documented for.
* Outputs land in `o0..o3`, consistent with the measurement above.

No `emitvtx` is present — the emit is appended by the loader in the USP path,
and by `usc/hw.c` in the driver path (`"Failed to alloc space for USSE code"`,
0x2ABE2C).

### 7.4 The vertex-side hardware wiring

`psb_vs.c` names `upload_vs_pds_primary` (named at .rodata 0x259F68), `upload_vs_pds_primary_hw`
(named at .rodata 0x259F42) and `use_set_rcnt` (named at .rodata 0x259F5B). The distinction between "primary" and
"primary_hw" mirrors the fragment side's `psb_emit_ps_primary_compiled`
(named at .rodata 0x257ECC) versus the fixed programs in `psb_ps_clear.c` / `psb_ps_copy.c`:
one path for a compiled program, one for a canned one.

---

## 8. Register allocation, limits, constant placement

### 8.1 The `PVRUniFlexCompileToHw` call frame

Both compile entries build the same twelve-argument call. Fragment
(`psbCompileProgusc`, 0x3521B..0x3527E) and vertex (`psbCompileVPProgusc`,
0x34E00..0x34E67) differ in only two slots:

| esp | fragment | vertex |
| --- | --- | --- |
| +0x00 | `[ebp+0x08]` (context) | `[ebp+0x0C]` |
| +0x04 | `psb+0x54` | `psb+0x54` |
| +0x08 | `*(psb+0xFC)` — the `UNIFLEX_INST` array | same |
| +0x0C | `psb+0x0C` | same |
| +0x10 | `&{ psb+0xF0, &constmask[0x40], texformats }` | `&{0,0,0}` (bzero'd, 12 bytes) |
| +0x14 | `&sa_offsets` (200 bytes, §8.2) | same |
| +0x18 | 0 | 0 |
| +0x1C | `&texstate` (0x288 bytes, 8 × 0x24) | same |
| +0x20 | 0 | 0 |
| +0x24 | `1` if the program uses a certain feature, else 0 | `0` |
| +0x28 | **0x1F** | **0x0A** |
| +0x2C | `&uf_hw` (0x4E0 bytes, zeroed) | same |

The 0x1F / 0x0A distinction is the only shader-type discriminator in the frame.
It is **not established** whether it is a program-type enum or a flags word;
USC's own `.rodata` names `UF_GLSL`, `UF_CONSTRANGES`, `UF_MSAATRANS`,
`UF_MAX_NESTING` and `UF_OK` but no numeric table. **What would settle it:**
the DDK's `uniflex.h`, which is not in this tree.

The 0x288-byte texture-state block is 8 entries of 0x24 bytes, filled by a call
to **`psb_translate_texform_uf` at 0x348A5** (called from both compile entries,
at 0x35120 and 0x34DBC; it contains its own assert name reference at 0x34CB4)
from the per-unit texture format in the cache key. USC asserts on it:
`uf_hw.uTextureStateSize == 3` (0x259113),
`uf_hw.asTextureUnpackFormat[i].eFormat == UNIFLEX_TEXTURE_UNPACK_FORMAT_NATIVE`
(0x2592A0) and `uf_hw.asTextureUnpackFormat[i].bNormalise == 0x0` (0x2592F0)
— so the psb driver only ever asks for native, non-normalising unpack.

The 0x40-byte array at `-0x58(%ebp)` (fragment only) is built at 0x3514C:

```
for i in 0 .. paramList->NumParameters-1:                ; stride 0x2C
    if paramList->Parameters[i].Type == 7:               ; PROGRAM_CONSTANT
        constmask[i>>3] |= 0xF << ((i & 7) * 4)
```

0x2C = 44 = `sizeof(struct gl_program_parameter)` in this Mesa (Name, Type,
DataType, Size, Used/Initialized, Flags, `StateIndexes[5]`), `+0x04` is `Type`,
and 7 is `PROGRAM_CONSTANT` in the `register_file` enum. Four bits per
parameter, 0x40 bytes = **128 vec4 parameters**: a per-parameter, per-channel
mask telling UniFlex which uniforms are compile-time literals and can be
folded, versus which are live state.

### 8.2 The secondary-attribute budget

Both entries build a 200-byte `PUNIFLEX_SAOFFSETS` on the stack
(`lea -0x120(%ebp)`, `rep stos` × 0x32). The name is USC's own — `usc/*.c`
asserts reference `psState->psSAOffsets->uIndexableTempArrayCount` (0x2AC530).
Fields written:

```
+0x04..+0x14   0xFFFFFFFF ×5 (fragment) / +0x14 only (vertex)
+0x18          psb->0xEC          (a byte: secondary attributes the driver reserves)
+0x1C          0x80 - psb->0xEC   (what UniFlex may use)
+0x88          1                  (fragment only)
+0x8C, +0x90   3, 3               (fragment, when a program flag bit 1 is set)
+0x94          0x60
+0xAC          3
+0xB0          0x6F
+0xB4, +0xB8   0xFFFFFFFF         (vertex only)
+0xBC          psb->0xF0
```

with, on the fragment path only,

```
351CA:  if (flags & 2) { +0x8C = 3; +0x90 = 3; +0x1C -= 5; }
351F2:  if (flags & 4) { +0x1C -= 1; }
```

> **The secondary-attribute file is 128 registers (0x80).** The driver reserves
> `psb->0xEC` of them for its own use and hands UniFlex the remainder, minus 5
> more if one program feature is active and 1 more for another.

That 128 matches the constant/uniform side of the file. The temporary budget is
not visible in this frame — USC allocates temporaries itself in
`usc/regalloc.c` and reports the count back (§8.3). The project's own
`usse-cc` back end defaults `max_temps` to 64 and records that the real SGX535
limit is not established; nothing in `psb_dri.so` contradicts or confirms that.

### 8.3 What comes back — the `UNIFLEX_HW` result

`psbCompileProgusc` copies seven fields out of the 0x4E0-byte `uf_hw` into the
cached program (0x3533E..0x35395):

| result | uf_hw | plausible meaning |
| --- | --- | --- |
| +0xA8 | +0x0C | |
| +0xAC | +0x04 | |
| +0xB0 | +0x10 | |
| +0xB4 | +0x24 | |
| +0xB8 | +0x00 | the USSE instruction array |
| +0xBC | +0x20 | |
| +0xC0 | +0x2C | **count of texture-load / iteration descriptors** |

then loops `uf_hw+0x2C` times over 0x20-byte descriptors starting at
`uf_hw+0x30`, packing seven bytes of each into `result+0xC4 + 8*i`
(0x353AF..0x354B0), and folding a per-unit 2-bit code into `result+0x1BC`
depending on descriptor byte 0 (`== 0x11`) and byte 3 (dimension 3 or 4).

**This descriptor list is the interface to the PDS.** It is what
`psb_ps_primary.c : psb_emit_ps_primary_compiled` (named at .rodata 0x257ECC) turns into the
`DOUTI` (iterate) and `DOUTT` (texture) instructions of the PDS primary
program. The assert next to it — `result->temp_count <= cpost->temp_count`
(0x257EA4) — is the temporary count feeding the `DOUTU` temp/phase word
(`ds0[1] = temps << 27`).

The vertex path copies three more (0x34F12..0x34F30) and then the
**constant-to-secondary-attribute relocation table** (0x34F65..0x35015):

```
result+0x1D4 = uf_hw+0x420            ; number of constants moved into SAs
assert(that <= 0x7F)                  ; "result->moved_consts_sa < ...saconstsmoved[]"
src = uf_hw+0x424                     ; array, stride 0x0C
for i in 0 .. count-1:
    result[0x1E0 + 8*i + 0] = src[i].dword0      ; 32-bit
    result[0x1E0 + 8*i + 4] = src[i].u16 at +4
    result[0x1E0 + 8*i + 6] = src[i].u16 at +8
```

Eight bytes per entry, at most **127 entries**. This is the table
`psb_ps_secondary.c : emit_saconsts` (named at .rodata 0x259A27) and
`psb_emit_ps_secondary_compiled` (named at .rodata 0x259A08) use to build the PDS secondary
program that DMAs constants into the secondary-attribute bank. It is the
concrete answer to "where do uniforms go": the compiler decides, reports the
placement, and the driver builds a DMA program to match.

---

## 9. Which APIs actually reach the compiler

The extension string is assembled from `.rodata` 0x25A83D–0x25AA70 and
0x259436–0x259500. Relevant entries, all present:

```
GL_ARB_vertex_program        GL_ARB_fragment_program
GL_ARB_vertex_shader         GL_ARB_fragment_shader
GL_ARB_shader_objects        GL_ARB_shading_language_100
GL_ARB_shadow                GL_ARB_depth_texture      GL_EXT_shadow_funcs
GL_ARB_texture_env_crossbar  GL_ARB_texture_non_power_of_two
GL_ARB_multitexture          GL_ARB_texture_env_combine  GL_ARB_texture_env_dot3
```

Renderer string `"Intel(R) GMA500"`, vendor `"Tungsten Graphics, Inc"`
(0x25A800). `__driConfigOptions` (0x25DE60, 9277 bytes) declares only
`fthrottle_mode`, `vblank_mode`, `bo_reuse`, `force_s3tc_enable`,
`allow_large_textures`, `no_rast` — **no shader-related tunables at all**, and
nothing to disable the compiler.

So all four entry paths — fixed function, `ARB_vertex_program`,
`ARB_fragment_program`, GLSL — converge on Mesa's `struct gl_program`, and the
back end translates **Mesa IR**, not GLSL and not ARB text. `psb_cb_program.c`
asserts `functions->ProgramStringNotify == _tnl_program_string` (0x25993C) and
names `psbInitFragProgFuncs` (named at .rodata 0x259972) and `psbNewProgram` (named at .rodata 0x259987): the
driver hooks Mesa's program-object plumbing rather than replacing it.

One consequence worth stating plainly: **there is no second front end to
reimplement.** An open driver that keeps Mesa's IR gets fixed function, ARB
programs and GLSL from one translator.

---

## 10. Where the GL driver agrees with `Xpsb.so`, and where it differs

Comparing against `tools/xpsb-open/disasm/emit-pixel-shader.md`,
`relocations.md` and `xpsb_shader.c`:

**Agreements.**

* Both express the USSE execution address through a **PDS `DOUTU`**, not
  through a register write. The psb driver's own relocation emitters are named
  in `.rodata`: `psbSetUSEOffsRelocation` (named at .rodata 0x2595C9), `psbSetUSERegRelocation`
  (named at .rodata 0x2595E1), `psbSetOffsetRelocation` (named at .rodata 0x2595F8) — the *same three*
  `PSB_RELOC_OP_{OFFSET, USE_OFFSET, USE_REG}` operations, with the same
  naming, as `Xpsb.so`'s `XpsbSetUSEOffsRelocation` / `XpsbSetUSERegRelocation`
  / `XpsbSetOffsetRelocation`. The `USE_REG`-then-two-`USE_OFFSET` triple that
  packs `(use_offset >> 4)` rotated across bits [18:4] applies to both.
  `psb_ioctl.c`'s assert `(pre_add & ((1<<align_shift)-1)) == 0` (0x259594) is
  the same alignment check `XpsbSetOffsetRelocation` makes.
* Both build a **PDS primary** program (`DOUTU` + per-unit `DOUTI`/`DOUTT` +
  `HALT`) and a **PDS secondary** program (`DOUTD`/`DOUTA` + `HALT`) for
  constants. The psb names are `psb_emit_ps_primary_compiled` and
  `psb_emit_ps_secondary_compiled` / `emit_saconsts`.
* Both put the compiled program's constants in the **secondary-attribute
  bank**. `Xpsb.so` does it by hand for fourteen fixed composite shaders;
  `psb_dri.so` does it from the compiler's own relocation table (§8.3).
* Both put **blending in the shader**. `Xpsb.so`'s `xpsb_shader.c` emits the
  `sop2 i0, src, mask ... ; sop2.end o0, i0, o0, cs, cd, add` pair;
  `psb_dri.so` has `psb_use_blend.c` with `psbGenerateBlendCode`,
  `translateblendeqsop2` and `translateblendeqsop3` — the same SOP2/SOP3 split
  by whether the RGB and alpha factors agree that `GL-IMPLEMENTATION.md` §3
  decoded from captures.

**Differences.**

* `Xpsb.so` emits **fixed, hand-written** USSE (fourteen composite shaders, one
  YUV blit, a background object). `psb_dri.so` runs a full optimising compiler
  per state combination and caches the result. Nothing in the GL driver
  corresponds to `XpsbCompositeShader.s`.
* `Xpsb.so` caps at **two texture units** (`XPSB_PDS_NTEX_MAX 2`). The GL
  driver's key and input map are sized for **eight**, and the capture corpus
  confirms eight work end to end.
* `Xpsb.so`'s texture control words are built by `XpsbSetupTextureInfo` from a
  three-entry filter/address table; the GL driver's `psb_state_texctrl.c`
  (`psb_set_texctrl`, `translate_tex_format`) covers the full GL sampler state
  including `GL_CLAMP_TO_BORDER` — which it then emulates **in the shader**
  (§4.2), a mechanism `Xpsb.so` has no equivalent of.
* The GL driver has a whole scene/TA layer (`psb_ta.c`, `psb_scene*.c`,
  `psb_paramblock.c`) and a vertex-side PDS path (`psb_vs.c`) that `Xpsb.so`
  does not exercise at all.

---

## 11. Summary of what is now established

1. There is no bespoke shader compiler in the psb back end. There is
   **Imagination's UniFlex Shader Compiler, statically linked** — 25 source
   files' worth — reached through **one function, `PVRUniFlexCompileToHw` at
   0x1C6B56**, with a twelve-argument frame that is fully mapped.
2. The fixed-function fragment generator is **Mesa's `texenvprogram.c`**,
   forced on unconditionally by the driver at 0x48B22. On the software-TNL
   path — every capture in this tree — fixed-function **T&L runs on the CPU**
   and the vertex program is a data mover; `_MaintainTnlProgram` is never set
   by the driver. Whether the unreversed hardware TCL path at 0x4626C compiles
   one is open (§4.1).
3. The state the psb layer keys its own cache on is a **60-byte struct** of
   texture format, shadow compare function and clamp-to-border flags per unit,
   plus three flag bits of which one is blend/colour-mask — decoded field by
   field in §4.2.
4. **Vertex outputs are scalar `o` registers, `gl_Position` in `o0..o3`,
   varyings packed contiguously after it; vertex attributes arrive packed
   contiguously in `pa`.** Measured, not inferred.
5. Uniforms live in the **secondary-attribute bank**, 128 registers minus a
   driver reservation, with the compiler reporting a **127-entry
   constant-to-SA relocation table** that the PDS secondary program consumes.
6. Texture sampling for ordinary 2D textures is **not a shader instruction** —
   the PDS/TAG delivers pre-sampled texels into primary attributes. Adding a
   texture unit costs one `fmad16`.

---

## 12. What an open implementation would have to write

### 12.1 What can be lifted

* **The whole front end.** Mesa's `texenvprogram.c`, `ffvertex_prog.c`, the ARB
  program parser and the GLSL compiler are all still in Mesa today, still
  produce `gl_program`, and are all GPL-compatible open source. A modern driver
  would use NIR instead, but the same argument holds: one IR, four APIs.
* **The USSE encoder.** `tools/isa-usse/usse-as` already assembles 53 of 59
  decoded opcodes and round-trips every word in a 21504-case corpus. The
  disassembler in this repository reproduced every instruction Imagination's
  compiler emitted in §5 and §7.3 exactly, so the encoder is trustworthy for
  everything those examples used.
* **The hardware-side plumbing.** The PDS program shapes, the `DOUTU` execution
  word, the three-relocation USE-address triple, the PDS data-segment bank
  interleave and the texture control words are decoded and *verified on
  silicon* in `tools/xpsb-open/` and `GL-IMPLEMENTATION.md`. A compiler back end
  can emit into that without redoing any of it.
* **The state key.** §4.2 is a complete, implementable specification of what a
  fragment-shader cache must be keyed on for this hardware. It is the sort of
  thing that takes a long time to rediscover by trial and error.
* **The register conventions.** §7.3 and §6.4 give the input and output
  register layouts for both stages, measured, with the ten-input limit and the
  contiguous-scalar packing rule.

### 12.2 What must be reimplemented

* **Instruction selection.** The 76-case Mesa-opcode dispatch at 0x258CBC has
  to be rewritten. That part is mechanical.
* **`.repeatN` and the MOE.** This is the hard part and it is not optional.
  Every example in this document does four channels in one or two instructions
  via `.repeatN`, and `smlsi` programs the per-source strides that make it
  legal. A back end that emits scalar instructions will be roughly 4–6× off on
  instruction count, and instruction count is the whole cost model on a
  tile-based part with a small code buffer.
* **EFO formation.** Five of the seven instructions in a 4×4 transform are EFO.
  `usc/efo.c`'s asserts show it is a real pass with dependency groups, a
  self-containment property and internal-register liveness — not peephole
  matching. `tools/isa-usse/README.md` §2.5 has the routing fields, recovered
  by bit-probing and validated against 93 real instances, so the *encoding* is
  known; the *pass* is not written.
* **Register allocation across four banks.** Temporaries (`r`), internal
  registers (`i0..i3`, which alias the top of the temp bank), primary
  attributes and secondary attributes are separate resources with separate
  pressure. USC dedicates `regalloc.c`, `iregalloc.c`, `pregalloc.c` and
  `regpack.c` to this. The known SGX535/SGX540 divergence — SGX535 spilling
  `normalize()` into the primary-attribute bank where SGX540 uses temporaries
  (`tools/README.md` §Validation) — is direct evidence that the temp budget is
  tight enough to matter.
* **The fixed-function emulation the hardware lacks:** clamp-to-border,
  shadow compare, non-native texture unpack, and blending. All four are
  shader-synthesised on this part, and all four are in the state key.
* **The constant pool and its PDS secondary program.** The compiler has to
  decide secondary-attribute placement and emit a table the driver can turn
  into a DMA program. §8.3 gives the table format the vendor uses.
* **F16 and C10 arithmetic.** `usc/f16opt.c`, `usc/icvt_f16.c`,
  `usc/icvt_c10.c`. The `fmad16` in §5.2 and the `sop2 ... .c10` in the
  pass-through example are not exotic paths; they are the normal ones for
  8-bit render targets. A back end that stays in F32 will work and will be slow.

### 12.3 What is still unknown

* **The `UFOP_*` opcode numbering**, beyond the six values readable from the
  `.bss` table. Settled by decoding the 76-case jump table at 0x258CBC.
* **The 0x1F / 0x0A argument** to `PVRUniFlexCompileToHw`, and the meaning of
  the other zero-valued slots. Settled by the DDK's `uniflex.h`, which is not
  in this tree.
* **The fragment result register.** The offline USP path writes `pa0`; the
  captured driver programs write `o0`. Settled by capturing a
  `psb_dri.so` USE code buffer for a textured draw.
* **The two synthetic instructions appended at `OPCODE_END`** (§7.2) and the
  driver-added `gl_state_index` tokens **109** (§7.2) and **113** (§7.1b).
  Settled by the unshipped `dri/psb/` sources, or by instrumenting a vertex
  program that omits `gl_PointSize`.
* ~~**Whether fixed-function vertex programs are compiled on the hardware TCL
  path at 0x4626C.**~~ **ANSWERED — yes.** See
  [`hw-tcl-vertex-program.md`](hw-tcl-vertex-program.md). Mesa's own
  `main/ffvertex_prog.c` is statically linked and complete, and the whole chain

  ```
  0x52EF4 (hardware branch of stage 0)
    -> 0x2E864  VP state atom, psb_state_vertprog.c
       -> 0x2E8A4 -> 0x34246 -> 0x3425E -> 0x461F8 -> 0x4621E
            -> _mesa_get_fixed_func_vertex_program  0x79BF5
       -> 0x2ECD1 -> 0x34746 -> translateMesatoUniflexVP 0x3441E
                              -> psbCompileVPProgusc    0x34CE4
                              -> PVRUniFlexCompileToHw  0x1C6B56
  ```

  hangs off the hardware branch, every link with **exactly one call site**
  (verified exhaustively). `_mesa_get_fixed_func_vertex_program` has three
  callers total: `0x4621E` above, and Mesa's own `0xA5108` / `0xF1C9E`, both
  gated on `_MaintainTnlProgram` at `ctx+0x12E14`, which is written only from
  `getenv("MESA_TNL_PROG")`.

  **The corollary corrects §7 and the "1677 instructions" figure:** on the
  software path the vertex compiler is *never entered*. The captured buffers
  hold only `mov`/`emit`/`ptoff`/`nop` because nothing ran — not because the
  compiler emits movers. `ctx+0x12510` is `VertexProgram._Current`, `+0x12E18`
  is `_TnlProgram`, which also closes §4.1's blocker.

  Also: `position_invariant` (`0x2EA84`) emits **MUL + 3×MAD against the
  transposed MVP**, not four `DP4` — the opcode immediates `0x2C`/`0x28` are
  written directly at `0x2EB21`/`0x2EB3F`.
* **The three flag bits of the state key**, of which only bit 2 is
  confidently read. Settled by running the driver under a debugger with the psb
  context struct known.
* **The real temporary-register budget** on SGX535 rev 1.2.1. Nothing in
  `psb_dri.so` states it; USC learns it from the core descriptor.
* **The vertex output *contract*** — which output dword the tile accelerator
  interprets as position, colour, texture coordinate. §7.3 establishes *where*
  the shader writes; it does not establish what the hardware does with each
  slot beyond the observed 11-dword layout. This remains, as
  `GL-IMPLEMENTATION.md` already noted, the largest single gap on the vertex
  side, and it cannot be closed from `psb_dri.so` alone because the driver's
  own vertex programs are pure data movers.
