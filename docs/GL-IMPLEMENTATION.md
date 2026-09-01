# What a full OpenGL driver for GMA500 / SGX535 needs

Consolidated reference: everything established so far, and precisely what is still
missing. Written against a working freestanding renderer (`test/drmquad.c`), so the
"known" column means *demonstrated on hardware*, not inferred.

Copyright (C) 2026 René Rebe <rene@exactco.de>

Companion documents: `BINARY-STACK-INVENTORY.md` (what is proprietary),
`upstream/SOURCES.md` (open sources), `upstream/USSE-ISA.md` (shader ISA),
`test/DRM-TRACE.md` (kernel interface observed), `test/DRM-3D.md` (the renderer),
`tools/README.md` (shader toolchain).

## Status at a glance

| Area | State |
| --- | --- |
| Kernel interface, buffers, submission, fencing, scenes, relocations | **complete** |
| Draw blocks, index buffers, primitive assembly | **complete** |
| Vertex format | **complete** |
| Texture size, format, filter, wrap | **complete** |
| Depth test, depth write, stencil (all funcs and ops) | **complete**, and enabled in our own renderers |
| Face culling | **complete** — full path, the `v = 1 + (w XOR f XOR F)` rule, and the device-space polarity |
| Blending: enable, factors, equations | **complete** (equation is in the shader) |
| Scissor | **complete** |
| USSE opcode execution evidence | **all 22 previously-unexecuted opcodes resolved** — 16 executed on hardware (ASR with its semantics confirmed against a prediction), 5 stall the raster pass for an identified reason, and SETM is not an instruction on any Series5 core. See `work/usse-hwexec/` |
| Shader ISA | **complete** — **73 of 75** to full operand text, and every opcode group now matches Imagination's own decoder *exactly* on uniformly random encodings, not just on real code. The 75 are the USP library's enumeration, not the instruction set: `statomic` exists on every Series5 core with no `USP_OPCODE` entry |
| Constant-colour blend factors | **complete** |
| Per-draw state block internals | **complete** — a **delta** mask 16 bits wide, of which 14 are usable; bits 13 and 15 have staging slots but no writer can set them |
| Mipmaps, texture targets, 8 texture units | **complete** |
| FBO / render-to-texture | **complete** |
| PDS: descriptors, program layout, instruction encoding | **complete** + toolchain |
| PDS instruction *semantics* | **executed on hardware** — 26 of 28 opcodes, values read back |
| USSE assembler / disassembler | **complete** — the disassembler matches Imagination's own decoder on random encodings for every valid group, and hides exactly the same bits it does; the assembler re-encodes 21503/21504 of the reference corpus, with zero rejects and zero silent mis-encodings across ~480,000 random words |
| USSE bits nothing renders | **mapped** — 982 always-silent bits across 73 opcodes; none is ever set in 11,379 real instruction words. See `work/usse-unrendered-bits/` before emitting hand-written USSE |
| GLSL ES to USSE compiler | **working** — 38/38 corpus, 0 failures |
| Fixed-function shader generation | fragment verified against the driver; vertex **transform and colour verified against the hardware-TCL capture**, the rest against the driver's own `ffvertex_prog.c` only — see `work/ffgen-vertex/` |
| Shader varying binding | **closed** — `pa0` colour, `pa[1+u]` unit *u*, measured on a two-unit frame |
| Shader uniform ABI (literal pool) | **closed, both halves** — `uir_codegen()` returns the pool, and a secondary PDS program puts constants in the `sa` bank where the shader reads them, verified on hardware with four arbitrary values. See `work/literal-pool/` and `work/uniform-abi/` |

Everything marked complete was swept across its value range and, where noted,
validated by *predicting* an unseen encoding and confirming it bit-exactly.

### What actually runs today

Two freestanding programs drive the hardware with no libGL, libX11, libdrm or
DRI driver — libc and the kernel only:

- **`test/drmquad.c`** — a textured, rotating quad; the program that established
  the submission protocol. `-F prog.usse` loads a fragment program from a file,
  which makes it a shader test rig on real silicon.
- **`test/drmgears.c`** — the glxgears scene: three gears at glxgears' own
  parameters, positions, rotation rates and colours, **720 triangles per frame**,
  Gouraud shaded, animating on screen.
- **`test/drmcube.c`** — a spinning cube with a different texture on each of six
  faces, from a single sampler via a 64x384 atlas.

Both generate every buffer — parameter heap, rastgeom, command streams, draw
records — with **nothing replayed**, take a render size with `-s`, and present
natively to the panel with `-fb`. Verified at 128, 256, 512 and 640.

`test/probe/` holds four small diagnostics: `drmmaps` (DRM map table),
`sarea` (scanout buffer ID), `boref` (reference a BO by ID) and `fbscan`
(locate a colour in the scanout, bypassing X).

And a compiler, `tools/usse-cc/`, that turns GLSL ES 1.00 into SGX535 machine
code — every emitted word decoding under Imagination's own disassembler.

The shader input ABI is no longer the boundary it was. `work/uniform-abi/demo-hw.sh`
runs the whole uniform path in one command — GLSL in, the compiler's literal pool
uploaded to the secondary attribute bank through a secondary PDS program, and the
constant read back off the screen by a shader on real hardware. Compiled shaders
are still not *wired into* the renderers, but that is now plumbing rather than an
unknown. See the ABI note in
section 4.

---

## 1. Kernel interface — **complete**

All from the GPL `psb-kernel-source` ABI. A driver needs nothing else here.

### Device and authentication
- `/dev/dri/card0`, DRM 1.1.0 (pre-GEM, TTM era). No render nodes.
- Root is auto-authenticated: `priv->authenticated = capable(CAP_SYS_ADMIN)`
  (`drm_fops.c:262`). Non-root needs the DRI1 magic exchange with X.

### Buffer objects (TTM)
```
BO_CREATE 0xcd   BO_MAP 0xcf   BO_UNMAP 0xd0
BO_REFERENCE 0xd1  BO_UNREFERENCE 0xd2  BO_SETSTATUS 0xd3
BO_INFO 0xd4  BO_WAIT_IDLE 0xd5
FENCE_CREATE 0xc4 … FENCE_WAIT 0xca, FENCE_UNREFERENCE 0xc7
```
Three things that are easy to get wrong and cost real time:

1. **`mmap64`, not `mmap`.** The map token (`arg_handle` from the *create* reply)
   exceeds 32-bit `off_t` on i386 — observed `0x1_03c46000`. Map length is
   `size + buffer_start`; the usable pointer is `base + buffer_start`.
2. **CPU access must be bracketed by the `BO_MAP` / `BO_UNMAP` ioctls**, separately
   from the mmap. Without it, validation fails with *"Timed out waiting for buffer
   unmap"*. The mmap itself stays in place across the pair.
3. **Placement flags matter.** `DRM_BO_FLAG_MEM_LOCAL/TT/VRAM` plus the psb private
   classes on `DRM_BO_MEM_PRIV1..4` — `DRM_PSB_MEM_MMU`, `MEM_PDS`, `MEM_APER`,
   `MEM_RASTGEOM`.

### Submission
`DRM_PSB_CMDBUF` (`DRM_COMMAND_BASE + 0x00`) with `struct drm_psb_cmdbuf_arg`.

- **`ta_size`, `cmdbuf_size`, `oom_size` are DWORD counts, not bytes.**
  `psb_submit_copy_cmdbuf()` computes `cmd_end = cmd_offset + (cmd_size << 2)`.
  Getting this wrong walks the kernel into zeroed memory and yields `-EPERM`.
- Engines: `PSB_ENGINE_2D 0`, `VIDEO 1`, `RASTERIZER 2`, `TA 3`, `HPRAST 4`.
- A frame is **two submissions**: TA (`engine 3`) then rasteriser (`engine 2`).
- In the TA submission, `ta_*` is the TA stream and `cmdbuf_*` is the *rasteriser*
  stream (`psb_schedule.c` passes them that way round).
- `ta_flags = PSB_TA_FLAG_FIRSTPASS | LASTPASS` (3) for a single-pass scene.
- `fence_arg` is a **user pointer** the kernel copies a `drm_fence_arg` into.

### Validation list
`buffer_list` is a `drm_bo_op_arg` chain terminated by `next == 0`.
`psb_validate_buffer_list` is a do/while — it dereferences before testing, so the
list is mandatory even for one buffer. **Relocation `buffer`/`dst_buffer` indices
are positions in this list**, so ordering is part of the ABI.

### Scenes
`struct psb_scene` carries an opaque `hw_cookie` computed by the X-side blob over
the `PSB_XHW` channel. **The way through:** pass `scene.handle_valid = 0` and the
kernel allocates the pool itself (`psb_sgx.c:1364`), returning a handle. Supply
only `w`, `h`, `num_buffers`. Reuse the returned handle for later frames.

*Constraint:* an X server with `Xpsb.so` loaded must be running, because the
kernel's XHW channel terminates there. It need not be a logged-in session — the
GDM login screen suffices, and the client never speaks X protocol.

### Relocations
`struct drm_psb_reloc`, 40 bytes. `where` is a **dword index** into `dst_buffer`.
Ops:
```
OFFSET 0       val = bo->offset + pre_add
2D_OFFSET 1    … - dev_priv->mmu_2d_offset
PDS_OFFSET 2   … - PSB_MEM_PDS_START
USE_OFFSET 4 / USE_REG 5   via psb_grab_use_base()
```
`USE_*` are the important ones: **the kernel allocates the `USE_CODE_BASE0..15`
registers itself**, so shader *binding* is not the driver's problem — only shader
*content*. They come in triplets at one `where`: `USE_REG` (mask `0xf`, register
index) plus two `USE_OFFSET` (masks `0xf0` and `0x7ff00`, the offset). `arg1` is
the data master and is validated: `_PSB_CUC_DM_VERTEX 0`, `_PSB_CUC_DM_PIXEL 1`.

### What userspace may program
`psb_memcpy_check` rejects any register `>= 0x1000` or in a deny-list. Inverting it
gives exactly **104 writable registers**:
```
0x0204, 0x0218, 0x0228-0x022C, 0x0238-0x0244, 0x0250,
0x035C-0x0424 (51), 0x042C, 0x0440-0x0494 (22),
0x04B8-0x04C8 (5), 0x04DC, 0x0800,
0x0A5C-0x0A64, 0x0A84-0x0A9C, 0x0B20-0x0B28, 0x0CB0
```
That bounds the whole search space for state programming.

### Failure mode to design around
A rejected submission leaves the TA queue dead (`psb_cmdbuf_ta: TA task queue job
failed`) and the scheduler never recovers — every client then blocks in
`psb_fence_wait`, including the stock GL stack, until reboot. A driver must
validate aggressively before submitting.

---

## 2. Command streams — **complete for the single-quad case**

Register/value dword pairs. A frame carries four:

| stream | offset | dwords | pairs |
| --- | --- | --- | --- |
| TA | 0 | 14 | 7 — `0x204, 0x218, 0x23c, 0x240, 0x244, 0x250, 0x238` |
| TA-pass rasteriser | 56 | 52 | 26 |
| OOM | 264 | 6 | 3 — `0x4c4, 0x4bc, 0x4b8` |
| rasteriser pass | 131072 | 32 | 16 |

Decoded registers:
- **`0x410` = tile counts**, X in the high 16 bits, Y in the low, `floor(dim/16)`.
  Verified 64×64 → `0x00040004`, 800×600 → `0x00320025`.
- **`0x4c4`** takes an address: `(bo.gpu + 0x1000) & 0x00ffffff | 0x02000000`.
- `0x484`-`0x490` take addresses of the tile/depth buffer.
- `0x0a5c` takes a parameter-heap address.

Everything else in those streams is currently a literal constant carried over from
one working configuration. **This is the largest single gap for a real driver** —
see §6.

---

## 3. Parameter buffer — **partially decoded**

The display list the TA walks. For a one-quad frame the whole 14 MB buffer set
contains only **1185 non-zero bytes**. Known fields:

- **Vertex array**, pointed to by an `OFFSET` reloc at parameter dword `0xe8`,
  `pre_add = 0x45800`. Format is **11 floats / 44 bytes per vertex**:
  ```
  +0x00 x, y      screen pixels (not NDC — the driver does the transform)
  +0x08 z, w      0.5 / 1.0
  +0x10 r,g,b,a   float 0..1
  +0x20 u, v, q   texture coordinates
  ```

  **Correction (2026-08-31, against the DDK and Mesa's own emit): float 3 is
  the RHW plane, and it is what perspective correction rides on.** The vendor
  fills it from Mesa's NdcPtr via `insert_4f_viewport_4` - i.e. with **1/w** -
  and declares it present through bit 12 (the DDK's `WPRESENT`) of the MTE
  output-selects word, which is this project's "group 10" (`heap[0x1153]`,
  whose `[30:24]` is the DDK's `VTXSIZE` - the record dwords field). The part
  builds every iteration plane against it: texture coordinates through the
  iterator word's `TEXPROJ` divide, colours through `USEPERSPECTIVE`. The
  captures all carry 1.0 because they are ortho; writing the draw module's 1/w
  there on real perspective content renders correctly on hardware
  (`driver/test/sgx_egl_persp.c`, and ioquake3's walls stop swimming), with the
  position untouched - the old "sliver trap" note blamed this float and did
  not reproduce. The sets stay **raw** `(u, v, q)`: the DDK's `TEXDIM_UVT`
  layout, q in the T slot, nothing premultiplied (premultiplying by 1/w also
  renders but loses the sky's small coordinates - a recorded negative).

  Two iterator-word fields were misread until the DDK named them: bits
  `[9:8]` are **`TEXPROJ`** (0 none, 1 divide by the RHW plane, 2 by the
  coordinate's last component, 3 by its third), not a coordinate width - the
  "texdim 3" every frame emits is `TEXPROJ 2`, dividing by q; "texdim 2
  stalls" was `TEXPROJ_RHW` waiting for a plane no frame declared. Bit 24 is
  **`USEPERSPECTIVE`**, not a use-enable. And the state-block presence word
  (`heap[0x1147]`) is the DDK's `TACTLPRES`: bit 8 = the viewport group, bit
  12 = the MTE control word (the "cull group"), bit 14 = the coordinate-size
  word ("group 14", whose per-set value 5 is `UV|T` - the three-float
  projected coordinate).
- **Texture surface**, `OFFSET` reloc at parameter dword `0xda`.
- Clipping happens **in the driver, not the hardware**: a quad crossing the
  viewport is clipped and its texture coordinates rewritten, emitting extra
  vertices.

### Draw blocks — **decoded**

Buffer 5 opens with a packed array of **7-dword (28-byte, stride 0x1C) draw
blocks**, ended by a 3-dword terminator. There is no count field.

```
n  contents                                              relocated
0  0x40000000 | ((heap + per_draw_state) >> 4)           yes  mask 0x0fffffff shift 4
1  0x0c02a2NN   literal, NN = 0x01..0x04                 no
2  0x81400000 | index_count                              no
3  heap + index_buffer_offset  (full 32-bit address)     yes  mask 0xffffffff
4  base/first index added to each index                  no
5  (heap + 0x3a0) >> 4   vertex-format/shader state      yes  mask 0x0fffffff shift 4
6  0x04000203 user geometry / 0x02000103 clear & scissor no

terminator: 0x60000000 | ((heap+0x180)>>4), 0x0c02a201, 0xc0000000
```

Every frame carries two fixed leading blocks (clear-related) then one per user
draw. Three real draws:

```
42001030 0c02a203 81400006 200101fc 00000000 02001022 02000103   clear
4200144e 0c02a202 81400006 20014464 00000000 02001448 02000103   clear
42001456 0c02a204 81400003 200103e4 00000000 0200103a 04000203   draw 0
4200145c 0c02a201 81400003 200103ea 00000000 0200103a 04000203   draw 1
42001462 0c02a201 81400003 200103f0 00000000 0200103a 04000203   draw 2
62001018 0c02a201 c0000000                                       terminator
```

The single-draw case found earlier (`buffer5+0x40 = 0x81400000|count`) is just
dword 2 of the third block — `2*0x1C + 8 = 0x40`.

Supporting facts:
- The index buffer is one shared array at heap+`0x3E4` holding **global** vertex
  indices; each block points at its own slice (`0x3E4 / 0x3EA / 0x3F0`). Indices are
  not rebased per draw — dword 4 supplies a base instead.
- Per-draw state blocks live in the heap at `0x4560 / 0x45C0 / 0x4620` — **stride
  0x60**, each costing 4 extra relocations.
- Relocation arithmetic confirms the structure exactly: **+7 relocations per extra
  draw block** (76 → 83 → 90 for 1/2/3 draws), split 3 into buffer 5 and 4 into the
  heap.

**A GL-side caveat that matters for driver design:** Mesa/psb **merges consecutive
same-state draws**. Three separate `glBegin/glEnd` triangle blocks produce *one*
hardware block with `index_count` 3/6/9; triangle strips are converted to
independent triangles and merged the same way. Only a state change between draws
produces separate blocks. So the hardware supports N blocks, but the driver emits a
new one only on a state break. **Quads, strips and fans are all triangulated into
indexed independent triangles** — primitive assembly is entirely the driver's job.

### Render target and FBO — **decoded**

`GL_EXT_framebuffer_object` is present and hardware-accelerated on this stack, so
render-to-texture needs no `glCopyTexImage2D` fallback.

The render target is **validate index 1 with the same placement mask**
(`vflags 0x16000000 / vmask 0xff000000`) whether it is the window or an FBO
attachment. Its base and stride are a two-dword surface descriptor at the very
start of the heap:

```
heap dword 0x000   stride:  (stride_pixels - 1) << 15,  stride = round_up(w, 32)
heap dword 0x001   base address   (reloc #0,  buf=1, mask 0xfffffffc)
heap dword 0x003   (h - 1) << 12 | (stride_pixels - 1)      padded width
                   NOTE: height-first here, unlike the surface descriptor at
                   0x04b and the texture word at 0x34C which are width-first.
                   Both orders verified with a non-square 100x48 target.
heap dword 0x052   base address again (reloc #16, buf=1, mask 0xffffffff)
heap dword 0x04b   0x6C000000 | (w - 1) << 12 | (h - 1)     real width, region clip
```

Stride proven over nine widths (32/33/64/96/100/128/160/200/256 → 32/64/64/96/128/
128/160/224/256) and is **height-independent**. Note `heap dword 0x04b` uses the
**same `0x6C000000 | (H-1)<<12 | (W-1)` form as the texture descriptor** at
heap+`0x34C` — that layout is a generic surface-size descriptor, not texture-specific.

The whole size-driven heap delta between two FBO sizes is just **16 dwords**:
`0x000, 0x003, 0x04b, 0x05a`, twelve IEEE floats holding w/h and the viewport scale
(w/2, h/2). Everything else is bit-exact.

**Tile counts follow the render target, not the window.** Nine further sizes confirm
`0x410 = floor(w/16) << 16 | floor(h/16)` — floor, not ceil (100 → 6, 200 → 12,
33 → 2). A heap shadow at dword `0x05a` holds the *ceil* value, but only `0x410` is
in the submitted stream.

**Depth/stencil registers.** `0x484 = 0x488 = 0x48c = 0x490` all take the same
depth BO address masked `0x0ffffff0`, with `0x0cb0` carrying `addr & 0xF0000000`.
They do **not** vary with target size. With no depth attachment all five are written
as literal 0 and their relocations vanish. `0x480` is the ISP's Z load/store
control, decoded below.

**`0x480`, the ISP's `EUR_CR_ISP_ZLSCTL`.** First mapped by reading the depth BO
back after a render (`SGX_DEPTH_DUMP`) at 64x64, then confirmed field for field
against the DDK's `sgx535defs.h` (`gfx_linux_ddk`, dropped 2026-08-31):

| field | meaning |
|---|---|
| bit 0 | LOADTILED - Z/S in memory is tiled (ours is linear) |
| bit 1 | SLOADEN - master stencil load |
| bit 2 | ZLOADEN - master depth load |
| bit 3 | STORETILED |
| bit 4 | ZSTOREEN - master depth store |
| bit 5 | FORCEZLOAD - load every region, marked or not |
| bit 6 | FORCEZSTORE - store every region |
| bit 7 | SSTOREEN - master stencil store |
| `[15:8]` | ZLSEXTENT in 16-pixel tiles, one less than the width in them |
| `[17:16]` | ZLOADFORMAT: `0` F32Z, `1` I24ZI8S, `2` I16ZI16Z, `3` F32ZI8S1V |
| `[19:18]` | ZSTOREFORMAT, same encoding: stores `0xbe800000`/`0x00400000`/`0xc000c000`/nothing |
| bit 20 | ZONLYRENDER; bit 21 LOADMASK; bit 22 STOREMASK |

The store this driver already does is `ZSTOREEN | FORCEZSTORE` (bits 4 and 6) -
which is why clearing *either* stopped the store. The format pair explains the
vendor's `0x05`/`0x0a`/`0x0f` literals at `psb_dri.so:0x2ab70`: (1,1), (2,2),
(3,3=none). `(w - 3) << 4` is the extent plus the `0xd0` low byte for widths
divisible by sixteen, which is why it matched.

**Solved (2026-08-31): depth now survives a frame split, and there was a depth
load enable all along - the earlier sweep missed it because it is two-level.** A
master bit (`ZLOADEN`) honours the per-region `ZLOAD/ZSTOREENABLE` header bits,
and a `FORCEZLOAD` bit overrides them for every region - so `ZLOADEN` alone
loaded nothing and `FORCEZLOAD` alone loaded nothing, and the single-bit
`work/zls-sweep/` walk never set the pair. `xpsb_ta_raster_set_z_load()` ORs
`ZLOADEN | SLOADEN | FORCEZLOAD` (0x26) into `0x480` on a continuation pass -
what the vendor's GL does after a mid-scene render. `FORCEZLOAD` reads the flat
`ZLOAD_BASE` (0x0484) with the ISP addressing each tile the mirror of how
`FORCEZSTORE` already writes; the per-region-header path is a dead end because
the tiler leaves the region ZLS base (header dword 2) zero. The driver tracks
whether the depth buffer holds a whole picture (`depth_stored`, set by a clearing
pass, dropped by a framebuffer or damage change). On by default; `SGX_NO_ZLOAD`
disables it.

**The one thing beyond the enable: the background object's mask plane must be
off on a load pass.** `EUR_CR_ISP_BGOBJ` (0x04bc) bit 8 is the SPM mask plane,
which this driver set (0x300) for every colour-load-back frame. With it on, the
background object resets the depth the ZLS just loaded and the split oracle
showed the far plane; `set_z_load` now clears it (to 0x200), leaving bit 9
`ENABLEBGTAG` set so the object still runs its colour load-back. With that,
every case of `driver/test/sgx_egl_depth.c` renders on hardware - `split` and
`splitblend` (the shape of ioquake3's `GL_EQUAL` dynamic-light pass) included,
and the `splitfar`/`splitnear` controls - with no MMU faults, and ioquake3
gameplay is unregressed. `FORCEZLOAD` does process empty regions (BRN_23870,
which SGX535 rev 1.2.1 carries per `sgxerrata.h`, needing `IPFMISC.PROCESSEMPTY`
- the stream already sets `0x0414=0x100`); clearing the mask plane is what makes
that safe. The DDK register names above are from `gfx_linux_ddk`.

**An FBO frame is one submission, not two** — there is no engine=2 present blit.
Buffer and relocation counts (8/77 → 7/56) differ *only* because of depth-attachment
presence: adding a depth renderbuffer to the FBO restores 8 buffers and a reloc array
**identical to the window case in all 77 entries**. Nothing in the delta is
attributable to FBO-vs-window.

**Correction to our own tooling:** the render-target BO is allocated
`next_pow2(w) * next_pow2(h) * 4`, so `drmquad`'s "size == scene_w*scene_h*4" test
for identifying the render target fails for non-power-of-two targets.

Not determined: the target pixel-format field (only RGBA8 was exercised; heap dword
`0x002` sits between stride and size and is always 0 — a plausible slot, unproven),
multiple colour attachments, mipmap-level/cube-face attachment, and whether the
depth surface pads like the colour surface.

### Scissor — **decoded**

The scissor is **not a register**. It is a 4-vertex rectangle in the heap plus one
extra draw block inserted before the geometry.

Enabling `GL_SCISSOR_TEST` adds a 28-byte block with `w2 = 0x81400006`,
`w3 = heap+0x4464` (the shared clear index buffer `0,1,2,3,2,1`) and **`w4 = 4`**
(base index 4). Relocation count 76 → 83.

The rectangle lives in a float vertex array starting at heap+`0x43E4`, format
`(x, y, z=1.0, w=1.0)` IEEE-754, in **window coordinates with y measured from the
top**: `y_top = window_height - (gl_y + gl_h)`. Vertices 0..3 are the full-window
quad used by the clear; **vertices 4..7 are the scissor rect**:

```
0x4424, 0x4444   x_min = gl_x            0x4428, 0x4438   y_top
0x4434, 0x4454   x_max = gl_x + gl_w     0x4448, 0x4458   y_bot
```

Verified with three rectangles at 128x128 — e.g. `-Z 10,20,40,50` gives
`10.0, 50.0, 58.0, 108.0`. Two different rectangles differ in **exactly 6 bytes
across the whole 7.5 MB heap**, each byte 2 of one of the six floats that change,
with every changed float accounted for. It genuinely clips geometry, not just the
clear: a quad drawn entirely outside a 16x16 scissor does not appear.

### Textures — **decoded** (sampler, size, format, mipmaps, multi-unit)

`MAX_TEXTURE_UNITS = MAX_TEXTURE_IMAGE_UNITS = MAX_TEXTURE_COORDS = 8`,
`MAX_TEXTURE_SIZE = 4096`.

**Descriptor array at heap+0x348, stride 8 bytes (2 dwords) per texture unit** —
unit 0 at `0x348/0x34C`, unit 1 at `0x350/0x354`, unit 2 at `0x358/0x35C`.

**Word 0 — sampler state**

```
bit 4, 7   [0x0090]  CLAMP_TO_EDGE (cleared = REPEAT)
bit 9      [0x0200]  interpolate BETWEEN mip levels (trilinear)
bit 10     [0x0400]  MIN filter LINEAR within a level
bit 12     [0x1000]  MAG filter LINEAR
bits 20:17           max LOD = (mip level count - 1); 0xF when mipmapping is off
bits 21-25           always set in every capture
```

| `GL_TEXTURE_MIN_FILTER` | mag NEAREST | mag LINEAR |
| --- | --- | --- |
| `NEAREST` | `0x03fe0090` | `0x03fe1090` |
| `LINEAR` | `0x03fe0490` | `0x03fe1490` |
| `NEAREST_MIPMAP_NEAREST` | `0x03ec0090` | `0x03ec1090` |
| `LINEAR_MIPMAP_NEAREST` | `0x03ec0490` | `0x03ec1490` |
| `NEAREST_MIPMAP_LINEAR` | `0x03ec0290` | `0x03ec1290` |
| `LINEAR_MIPMAP_LINEAR` | `0x03ec0690` | `0x03ec1690` |

**Correction to an earlier note in this document:** `0x1400` is not a single
"LINEAR" field — it is two independent bits, `0x0400` (min) and `0x1000` (mag),
verified orthogonal over the full 6x2 filter matrix. Max LOD was swept eight ways
via `GL_TEXTURE_MAX_LEVEL` and chain lengths from 8x8 to 256x256;
`GL_TEXTURE_BASE_LEVEL` re-bases the whole surface.

**Word 1 — format and size. Two layouts, selected by the filter:**

```
non-mipmapped   bits[31:29] = 0b110   fmt<<24   (W-1) << 12 | (H-1)
mipmapped       bits[31:29] = 0b000   fmt<<24   log2(W) << 16 | log2(H)
```

The target class is three bits and the format field five, not two and three — see
"Texture targets" below, which supersedes the field widths given here.

**Correction:** the non-mip form is `(W-1) << 12 | (H-1)` — **width first**, not
height first as recorded earlier. Every previous sample was square so the two were
indistinguishable; a 64-wide x 16-tall texture gives `0x6c03f00f` and the rendered
image confirms 7 colour transitions horizontally against 1 vertically. Independently
corroborated by the render-target region word at heap dword `0x04b`, which uses the
same `(w-1)<<12 | (h-1)` order.

**Mipmapped surfaces are twiddled; non-mipmapped are linear.** Reconstructing the
mipmapped level 0 with a Morton/Z-order interleave of x and y gives **0/4096 texel
mismatches**, against 2048/4096 for a linear read. This co-varies exactly with the
target-class and size-encoding switch, so the stock driver couples twiddling to
mipmapping and the two could not be separated.

**Mip levels need no extra relocations.** There is exactly one address, at
heap+`0x368` (reloc `where=0xda`), and all levels are packed **contiguously** in one
BO at `offset(n) = sum(w_i * h_i * 4, i < n)`, no padding:

```
L0 @0x0000  L1 @0x4000  L2 @0x5000  L3 @0x5400  L4 @0x5500  L5 @0x5540  L6 @0x5550
```

**Texture address list at heap+0x360.** `0x360 = 0x00000020` constant, then
(control, address) pairs at stride 8 from `0x364`, terminated by a zero dword.
Control word `bits[7:0]` = texture unit index, `bit 11` = last-entry flag; the
remaining bits look like PDS instruction words and are not decoded. One relocation
per unit, at `where` = `0x368 / 0x370 / 0x378`.

**The vertex record grows with sampled units** — +12 bytes (3 floats) each, with
texcoord set *n* at byte offset `32 + 12n`:

| units | stride | layout |
| --- | --- | --- |
| 1 | 44 | x,y,z,w, r,g,b,a, s0,t0,q0 |
| 2 | 56 | … s0,t0,q0, s1,t1,q1 |
| 3 | 68 | … s0,t0,q0, s1,t1,q1, s2,t2,q2 |

Relocation counts go 77 → 78 → 80; the non-linear step is the unit-2 address
relocation *plus* one more because the vertex outgrew 16 dwords and the
attribute-fetch descriptor split into a second chunk.

Two harness traps worth knowing: with `GL_REPLACE` on an upper unit Mesa
**dead-codes the unit-0 fetch**, so you get one descriptor and 77 relocations
despite two units being enabled — use `GL_MODULATE`. And the render-state block
carries derived counts: `marker+0x3C` high byte is floats-per-vertex,
`marker+0x18` low byte is 1 + sampled units.

### Texture targets — `bits[31:29]` is a target/mode field

Swept to eight units and across every target this GL exposes:

```
word1 bits[31:29]  target class    0x6 1D/2D/RECT   0x4 cube   0x2 3D   0x0 mipmapped
word1 bits[28:24]  pixel format    5 bits (bit 31 never observed set)

0b11  2D, non-mipmapped     (W-1) << 12 | (H-1)
0b00  2D, mipmapped         log2(W) << 16 | log2(H)      twiddled
0b10  CUBE MAP              log2(W) << 16 | log2(H)      bits[21:16] / [5:0]
0b01  3D                    log2(W)<<16 | log2(D)<<12 | log2(H)
```

The **format field is 5 bits at [28:24]**, not 3 — real formats set bits 24 and 25
(`0x02` RGBA4, `0x05` RGB5, `0x07` LUMINANCE_ALPHA, `0x09` DEPTH_COMPONENT), and the
driver's descriptor builder is a jump table whose arms are literally
`mov $0xNN000000,%eax`. `word0` (0x348) carries no format bits at all — it was
`0x03fe0090` in all 44 non-mip captures regardless of format.

| code | format | B/texel | reachable from GL |
| --- | --- | --- | --- |
| 0x00 | L8 / A8 / I8 | 1 | yes |
| 0x02 | ARGB4444 | 2 | yes |
| 0x04 | ARGB1555 | 2 | yes |
| 0x05 | RGB565 | 2 | yes |
| 0x07 | AL88 | 2 | yes |
| 0x09 | Z16 | 2 | yes |
| 0x0c | ARGB8888 | 4 | yes |
| 0x0d | RGBA8888_REV | 4 | **no** |
| 0x14 / 0x15 / 0x16 | DXT1 / DXT3 / DXT5 | — | **no** |
| 0x1c / 0x1d | YCBCR_REV / YCBCR | 2 | **no** |

Codes 0x0d, 0x14-0x16 and 0x1c-0x1d were read out of the driver's jump table and
**never captured** — the extension string has `GL_ARB_texture_compression` but no
S3TC and no PVRTC (`glCompressedTexImage2D` with DXT1 returns `GL_INVALID_ENUM` and
allocates nothing), and there is no `GL_MESA_ycbcr_texture`. Every other Mesa format
enum hits `__assert_fail`.

`GL_ALPHA`, `GL_LUMINANCE` and `GL_INTENSITY` all share code 0x00 yet render
differently, so **the channel swizzle lives in the fragment program, not the
descriptor**. `GL_BGRA`/`GL_ABGR_EXT` leave the descriptor byte-identical — they are
CPU-side swizzles at upload. Many internal formats are silently promoted (RGB8/10/12/16
and both `COMPRESSED_*` to ARGB8888, RGB4 to RGB565, ALPHA16 to 8-bit). The client
*type* does matter: internalformat 4 gives 0x0c with `UNSIGNED_BYTE`, 0x02 with
`UNSIGNED_SHORT_4_4_4_4`, 0x04 with `UNSIGNED_SHORT_5_5_5_1`.

**There is no pitch field.** Full 7.5 MB heap diffs across 96x64, 100x64, 101x64,
128x64 and 100x32 differ in **only bytes 0x34c-0x34e** — inside `word1`. The width
field holds the true `W-1`; stride is implicit, **`ALIGN(W, 32)` texels**
(corrected — see `gl-re/textures.md` §6.1, settled on hardware).
Mip levels are packed contiguously with no per-level padding: a 7-level 64x64 chain
is exactly `5461 * bpp` rounded up to 4 KiB, and the descriptor carries no level
offsets. The mipmapped form has a third subfield ORed in at bit 12 which was 0 in
every capture — content not determined.

- **Cube maps**: one BO, **one relocation**; six faces contiguous at stride `W*H*4`
  in GL enum order (verified by per-face seed bytes). 64x64 cube = 98304 bytes.
  Face offsets are computed in hardware. Texcoord set is 4 floats.
- **1D has no distinct encoding** — emitted as non-mipmapped 2D with height 1
  (`0x6c03f000` for 64x1).
- **3D** adds a depth field at bits[15:12]; one BO of `W*H*D*4`, one relocation,
  slices contiguous. Texcoord set 4 floats.
- **NPOT 2D is native** — the `(W-1)/(H-1)` form needs no extra machinery. Backing
  storage is padded to the next power of two while the descriptor records the true
  dimensions (48x40 stored as 64x64).

**Wrap is three 3-bit fields, not two bits.** The 3D case exposed one more bit:
`R[2:0]`, `S[5:3]`, `T[8:6]`, with 0 = REPEAT, 2 = CLAMP_TO_EDGE — so the previously
noted "bits 4 and 7" are the S and T fields. The R split is *inferred*: R was never
driven with REPEAT in isolation.

**`GL_TEXTURE_RECTANGLE` takes a different path entirely** (relocs 77 → 81). The
descriptor array is left empty; the texture state becomes **shader constant data**
delivered by an extra PDS DMA, together with `1/W` and `1/H` floats so the shader
normalises unnormalised coordinates (`0x3caaaaab` = 1/48). The state words are the
same non-mip 2D encoding — there is no rectangle target bit, only a different
delivery mechanism. Still hardware, no software fallback.

### Scaling past three texture units

The layout **reorganises** — it is not one flat stride-8 array. Descriptors and the
address list interleave in 32-byte chunks:

```
0x348  descriptors units 0,1,2      0x360  address chunk 0
0x380  descriptors units 3,4,5,6    0x3a0  address chunk 1
0x3c0  descriptor  unit 7           0x3e0  address chunk 2
```

The address list does not move; the descriptor array spills past it. Texture-address
relocation `where` per unit 0..7: `0x368, 0x370, 0x378, 0x3a0, 0x3a8, 0x3b0, 0x3b8,
0x3e0`.

**Vertex stride grows +12 bytes per unit all the way to 8** (44 → 128 bytes), with
texcoord set *n* at byte `32 + 12n` throughout — verified against actual vertex data
at 8 units.

**The attribute-DMA split rule is decoded** — it is not a 16-dword cap:

```
bits[3:0]   burst size - 1 (dwords, max 16)     bits[8:4]  repeat count - 1
bits[15:12] destination attribute offset / 16    bit31      last chunk
total dwords = (burst) * (repeat)
```

So 17, 23 and 29 dwords split (16+1, 16+7, 16+13) precisely because they are **prime
and greater than 16**; 20 = 10x2 and 32 = 8x4 do not. Relocation count is therefore
`76 + units + (1 if split)`. Confirmed independently by an 18-dword cube+2D case
(9x2, single chunk).

Nothing falls back to software at any unit count — 8 descriptors, 8 address entries
and 8 combine instructions in the shader, `glGetError() == 0` throughout. An 8-unit
`GL_MODULATE` chain simply goes dark from `0.5^7` and progressive fixed-point loss.

**Correction to an earlier note in this document:** the claim that
"render-state block marker+0x18 low byte = 1 + sampled units" could **not** be
reproduced — a 128 KB scan across four buffers found no byte tracking that value.
The unit-count-dependent state that *was* located is the vertex stride word and
`bo5+0x50` holding `ceil(vertex_dwords/4)`.

Since resolved by the format and target sweeps above: `bits[31:29]` is a 3-bit
target class over a 5-bit format field at `[28:24]`, and there is **no pitch
field** — stride is implicit at **`ALIGN(W, 32)` texels** (corrected; the
`next_pow2` form was wrong, see `gl-re/textures.md` §6.1).

Not determined: the log2 field widths (only 3..8 observed), LOD bias/min-LOD, the
address-list control word bits that make unit 0 differ positionally, the `0x00000020`
header dword, the mipmapped form's bit-12 subfield (0 in every capture), and the
rectangle path's control words.

### Render-state block — depth, stencil, cull **decoded**

The final render state is a **variable-length register list** pointed at by a
`0x2001<off16>` command word. **Offsets are block-relative, not absolute** — word 0
is a presence mask, and enabling stencil inserts a register at `block+0x08` that
shifts every later word up by 4. For `-m quadflat -w 128 -h 128` the block base is
heap+`0x451C`.

```
block+0x00   presence / enable mask
             bit 2   stencil control register present (absent => later words shift down 4)
             bit 12  face cull enable
             baseline 0x00000F41, with stencil 0x00000F45

block+0x04   depth + stencil reference
             [7:0]    stencil reference value
             [8]      stencil test enable
             [20]     depth WRITE DISABLE (1 = masked off)
             [24:22]  depth compare function, GL order NEVER=0 .. ALWAYS=7
             [27:25]  object type: 0 opaque, 1 read-modify-write, 4
                      punch-through - not a GL_BLEND enable. Bit 25 is
                      the field's low bit, which is why setting it for
                      blending looked like a flag. The vendor selects 4
                      for a shader that discards, or 2 when it is also
                      read-modify-write (psb_dri.so).
             (there is no depth-test-enable bit: "off" is func=ALWAYS + bit20)

block+0x08   stencil control (present only when bit 2 is set)
             [7:0]    stencil write mask      (glStencilMask)
             [15:8]   stencil compare mask    (glStencilFunc mask)
             [18:16]  dppass op
             [21:19]  dpfail / zfail op
             [24:22]  sfail op
             [27:25]  stencil compare function, GL order NEVER=0 .. ALWAYS=7
             [31:28]  always 0 in every capture

block+0x38   front/back face selection when culling (0x00010001)
block+0x48   block trailer: low byte = block length in dwords
             0x81a0000d = 13 words, 0x81c0000e = 14 with stencil
```

Stencil op codes (same table for all three op fields):
`KEEP=0, ZERO=1, REPLACE=2, INCR=3, DECR=4, INVERT=5`.

**Evidence.** All eight depth funcs and all eight stencil funcs swept; reference,
compare mask and write mask each five values; ops six values in three positions
(16 captures). The depth-write bit was isolated with four pairs holding the func
constant, plus a control showing `glDepthMask(GL_TRUE)` is bit-identical to default.
Two **blind predictive captures** setting six fields at once matched bit-exactly
(`0x049C3456` and `0x0B4BCD9E`). Independent corroboration: a
`glClear(GL_STENCIL_BUFFER_BIT)` emits `0x0E92FFFF` = ALWAYS + REPLACE/REPLACE/REPLACE
with ref 0 — exactly a clear-to-zero under this decode, from a code path never
parameterised.

**Methodological fact worth keeping:** the heap is **bit-exact reproducible** — two
captures of identical state differ in 0 dwords out of 7.5 MB. Every single-variable
diff is therefore trustworthy.

**Caveats.** `[31:28]` of the stencil register was never exercised. `GL_INCR_WRAP`
/ `GL_DECR_WRAP` and two-sided stencil are unavailable in this Mesa 5.0.1-era GL, so
their codes and any back-face register are unknown. Bit 8 of `block+0x04` and bit 2
of `block+0x00` were always set and cleared together — the split between "test
enabled" and "register present" is an interpretation, not an observation.

**Diffing hazard:** `glDepthMask(GL_FALSE)` makes Mesa skip the depth clear pass
entirely, dropping the state-block count from 6 to 4 and shifting the whole heap by
0x160 bytes. Align diffs on the last state block, not on raw heap offsets.

### Per-draw state — **decoded** (presence-mask stream)

**Correction to an earlier assumption in this document.** The 28-byte buffer-5
record's dword 0 points at a **primitive descriptor**; the state words are *not*
inside it — they live at the address in `descriptor+0x00`. The allocator happens to
place that at `previous_descriptor + 0x3c`, which is why the last block looked empty
and why a per-draw depth change appeared to land on the wrong draw.

**Primitive descriptor, 0x3c bytes, 4 logical relocations:**

```
+0x00  GPU address of the state-word stream          reloc, buffer 0
+0x04  0x80000000 | (n<<21) | n   n = state dwords   (253/253 captures)
+0x08  USSE fragment program address                 reloc as a USE triplet, buffer 2
+0x0c..+0x2c  zero
+0x30..+0x38  07030223 07042345 af000000             constant in all 253
```

**State-word stream:** word 0 is a bitmask; each set bit contributes a group of
words in ascending bit order. It is a **delta** mask rather than a presence one —
`psb_diff_mte_states` sets a bit only when that group *changed* since the last
emitted block, and emits no block at all when nothing did. The mechanics below
are unaffected; what changes is that a driver need not track deltas, because the
hardware retains MTE state between blocks and re-sending everything is always
legal. Group sizes were validated against the count
field in `descriptor+0x04` over **253 descriptors from 73 captures with 0
mismatches**:

| bit | words | meaning |
| --- | --- | --- |
| 0 | 1 | ISP depth/stencil control |
| 1 | 1 | ISP depth-bias / visibility test |
| 2 | 1 | stencil function and masks |
| 3 | 1 | ISP control, **second face** |
| 4 | 1 | ISP depth-bias, second face |
| 5 | 1 | stencil function and masks, second face |
| 6 | 3 | shader uniform + pixel-shader descriptor (2 pointers, both relocated) |
| 7 | 2 | its two words are written once, to zero, by `psbInitAtoms` and never again — it appears once per scene-state object purely as a delta-encoding artefact |
| 8 | 6 | viewport transform (floats) |
| 9 | 1 | always 0 |
| 10 | 1 | `08001800` untextured / `0b001800` textured / `04001000` clear |
| 11 | 1 | always `0x358637bd` (~1e-6f) |
| 12 | 1 | cull / front face |
| 14 | 1 | texture count: 5 textured, 0 otherwise |

```
bit 0    [24:22] depth compare func (func - GL_NEVER)   [20] depth WRITE DISABLE
         [9]  a depth-bias word (bit 1/4) follows        [11] two-sided: a second
         [8]  stencil test enable                             ISP set follows
         [7:0] stencil reference
bit 1    [24:20] polygon-offset FACTOR, signed 5-bit
         [19:15] polygon-offset UNITS,  signed 5-bit
         [3:0]   visibility-test enable (0x8 while an occlusion query is active)
bit 2    [27:25] stencil compare func (GL enum - 0x0200)
         [24:22] sfail op   [21:19] zfail op   [18:16] zpass op
         [15:8]  compare mask                  [7:0]   write mask
         ops: 0 KEEP 1 ZERO 2 REPLACE 3 INCR 4 DECR 5 INVERT 6 INCR_WRAP 7 DECR_WRAP
bit 8    x + W/2, W/2, H/2 - y, -H/2, (n+f)/2, (f-n)/2      (y-flip)
bit 10   [28:24] vertex output dwords (8 base, +3 per texture unit)
         [12:8]  0x18 base, 0x19 point size, 0x1a fog, 0x1c secondary colour
bit 12   [1:0]   0 = no cull; 1 discards positive device-space signed area
                 (counter-clockwise with y down), 2 discards negative. The
                 value is v = 1 + (w XOR f XOR F): winding, face select, and
                 whether the colour target is y-flipped
         [18:17] shade model: 0 = smooth, 3 = flat
         [16]    set when vertices were transformed on the CPU, not a shading bit
bit 14   3 bits per texture coordinate set, LSB = set 0
         0b101 = 2-component, 0b111 = 3-component (cube / rect / 3D / shadow)
```

Viewport verified against `glViewport(8,16,64,32)` (giving 40, 32, 0, -16) and
`glDepthRange` sweeps, at three window sizes. Polygon offset verified across
factor 1/2/4/-1 and units 1/16/-2; `glPolygonOffset(0,0)` omits the word entirely.

**Two-sided state is selected by winding order, not by GL front/back.** With default
CCW, GL-*back* state lands in bits 0/2 and GL-*front* in bits 3/5; `glFrontFace(GL_CW)`
swaps them exactly. The second face is reached only through `ATI_separate_stencil`
(`glStencilFuncSeparate` and friends) — `GL_EXT_stencil_two_side` is absent from this
libGL, `glActiveStencilFaceEXT` is not exported.

**`descriptor+0x04`'s count field is not authoritative — it saturates.** Two-sided
runs carry `01e0000f` (15) for streams of 16 and 18 words, and one capture carries
`81000018` where the real length is 17. **The mask plus group sizes is the
only reliable length**; a decoder that trusts the count silently drops every
two-sided draw.

This stream is the same structure the render-state section describes. **The mask
is a delta, not a presence map**: `psb_diff_mte_states` compares the staging
block against a shadow of the last emitted one and sends only what changed,
emitting nothing at all when nothing did. That is why offsets shift — and it
means the hardware *retains* MTE state between blocks, so an open driver may
always emit the full set rather than track deltas.

#### The captured state block has no cull group

Worked out from the captured heap in `tools/xpsb-open/xpsb_heap.c:167-172`
while trying to make `glEnable(GL_CULL_FACE)` reach the hardware. The block
that `xpsb_frame.c` builds starts at heap dword `0x1147`:

| dword | value | group |
| --- | --- | --- |
| `0x1147` | `0x00004f41` | the mask itself |
| `0x1148` | `0x01d00000` | 0 — ISP word 0 |
| `0x1149`–`0x114b` | | 6 — shader uniform + pixel-shader descriptor |
| `0x114c`–`0x1151` | `42800000 42800000 42800000 c2800000 3f000000 3f000000` | 8 — viewport, six floats, here for 128×128 |
| `0x1152` | 0 | 9 — always 0 |
| `0x1153` | `0x0b001800` | 10 |
| `0x1154` | `0x358637bd` | 11 |
| `0x1155` | `0x00000005` | 14 — texture coordinate sets |

`0x4f41` is `0100 1111 0100 0001`: groups 0, 6, 8, 9, 10, 11 and 14. **Group 12,
the cull word, is not in it** — the dword that follows group 11 is group 14,
the texture-coordinate-set word, whose `5` is `0b101`: one two-component set,
exactly what this frame's vertex record carries. (`5` is not expressible as a cull word
anyway: the atom builds `v ∈ {0,1,2}` and then ORs `0x60000` for `GL_FLAT` and
`0x10000`, never bit 2.)

So making the driver honour `glCullFace` is not a store into an existing dword.
It needs group 12's bit set in the mask at `0x1147` and its dword inserted
between group 11 and group 14, moving the coordinate-set word up by one, and
the descriptor that DMAs the block (`xpsb_heap.c:232`, `{ 0x01158,
HEAPA(0x0451c), 15, 0 }`) grown from fifteen dwords to sixteen. Everything
downstream that indexes the block by a literal dword has to move with it.

This also means the frame currently rasterises **with no culling at all**,
whatever the caller asked for, and that a client which enables culling submits
roughly twice the geometry the tiler needs — which is parameter memory it did
not have to spend.

Since then the block is laid out from the mask rather than by literal dword:
`xpsb_heap_state_off()` computes a group's position from the groups present
below it (sizes from the DDK's `EURASIA_TACTLPRES_*` emitter,
`opengles2/validate.c:2630-2800`, summing to its
`EURASIA_TACTL_ALL_SIZEINDWORDS` of 23), and `xpsb_heap_state_set()` puts a
group in or takes it out, moving everything above it and the descriptor's
count. The ISP words B (bit 1, under `EURASIA_ISPA_BPRES`) and C (bit 2,
`CPRES`) go in right after A, and a back-face A/B/C set (bits 3–5) after
those under `EURASIA_ISPA_2SIDED`, in the vendor's order
(`validate.c:2644-2677`). Seventeen dwords is all the room between the mask at
`0x1147` and the descriptor at `0x1158`; a block that needs more — a
two-sided stencil, or a stencil test with a cull and a write mask — moves to
`0x1167`, the free run past the descriptor in the same 0x100-byte window, and
the descriptor's pointer follows it (`xpsb_heap_state_base()` tells the two
apart by the descriptor's own dword count). A record's copy of the window is
laid out the same way, so every record carries the ISP words it was opened
with. See `work/feat-stateblock/README.md`.

**29 features produce no mask change at all** — they are handled in the shader, on
the CPU, or ignored: alpha-to-coverage, `GL_MULTISAMPLE`, anisotropic filtering, LOD
bias, `glClipPlane`, `glDrawBuffer(GL_FRONT)`, lighting, line/point smoothing, line
stipple, `glPointSize`, point sprites, dither, `GL_POINTS`/`GL_LINES`,
`glPolygonMode(GL_LINE)`, scissor test and texgen.

`glLineWidth` was on that list and does not belong: it reaches hardware in ISP
word A bits `[31:28]`, as `min(round(width), trunc(MaxLineWidth)) - 1`. It is
`|=`-ed in and never cleared, which is a latent bug in the vendor driver — a
narrower line after a wider one keeps the wider value. A further 33 change word *values*
within the same mask (alpha test, fog, logic op, colour mask, env combine, secondary
colour, FBO, cube/3D/rect/shadow textures) — riding in the ISP control word, the PDS
shader pointer or the output-select word rather than adding a group.

**Bits 13, 15 and 16-31 were never set in any of 297 records.** Eight simultaneous
texture units, 3-component coordinate sets, every texture target, secondary colour,
fog coordinate, stencil wrap, occlusion queries, FBO targets and every fixed-function
toggle the driver advertises all leave them clear. On the evidence **this driver
cannot express them**; reaching them would need ARB assembly programs or direct
command-stream construction. Their meaning is not guessed at here.

**Texture state is not in this stream** — it lives in the pixel-shader descriptor
pointed at by the bit-6 group (base `B` = heap+`0x340` for the first draw):
`B+0x00` USSE program address, `B+0x04` USE task control (see "Blending" below),
`B+0x08` sampler control, `B+0x0c` size, `B+0x28` texture base address (relocated),
`B+0x40` blend constant.

`Xpsb.so` writes the pair at `B+0x24`/`B+0x28` the other way round — address first,
then control — and its PDS program sources the slot it uses, so both orderings are
self-consistent (`tools/xpsb-open/disasm/emit-pixel-shader.md` §2). The order above
is the one this driver's captures show; it is not an error in either.

### Blending — **decoded; the equation lives in the shader**

Only the *enable* is in the heap. `block+0x04` bit 25 (`0x02000000`) turns blending
on — the same dword that carries depth compare and depth write. Baseline
`0x01d00000`, blend-on `0x03d00000`.

**The heap holds no blend factor or equation field at all.** Captures with
ONE/ONE, SRC_ALPHA/x and equation MIN have heaps that differ by **0 dwords**. All
factor and equation state is compiled into the pixel program.

Blending appends one 64-bit instruction at `usse+0x108` and clears two bits in the
instruction before it (`0x28851001` → `0x28811000` at `usse+0x104`) — exactly the
7 changed bytes seen earlier.

```
usse+0x108   0x10000000 normally; 0x40000000 for FUNC_REVERSE_SUBTRACT
             (an operand-order swap)

usse+0x10C   [8:6]    factor-1 select   (multiplies operand 1)
             [24]     factor-1 invert   (1 - x)
             [5:3]    factor-2 select   (multiplies operand 2)
             [15]     factor-2 invert
             [21:20]  colour op: 0=ADD 1=SUB 2=MIN 3=MAX
             [10:9]   alpha op, same encoding
             others   constant 0x9084 7801 across all 41 captures
```

Select is 3 bits: **bit 2** picks the operand register (0 = operand-1, 1 =
operand-2); **bits [1:0]** are `00` zero, `01` alpha-saturate, `10` colour, `11`
alpha. With `+0x108 == 0x10000000`, operand-1 is source and operand-2 destination.

| GL factor | select | invert |
| --- | --- | --- |
| `GL_ZERO` | 0 | 0 |
| `GL_ONE` | 0 | 1 |
| `GL_SRC_ALPHA_SATURATE` | 1 | 0 |
| `GL_SRC_COLOR` | 2 | 0 |
| `GL_ONE_MINUS_SRC_COLOR` | 2 | 1 |
| `GL_SRC_ALPHA` | 3 | 0 |
| `GL_ONE_MINUS_SRC_ALPHA` | 3 | 1 |
| `GL_DST_COLOR` | 6 | 0 |
| `GL_ONE_MINUS_DST_COLOR` | 6 | 1 |
| `GL_DST_ALPHA` | 7 | 0 |
| `GL_ONE_MINUS_DST_ALPHA` | 7 | 1 |

`GL_ONE` really is encoded as "zero, inverted". Confirmed independently in both
factor positions (11 source captures, 10 destination captures).

Equations: `FUNC_ADD` = 0, `FUNC_SUBTRACT` = 1 with factors preserved,
`FUNC_REVERSE_SUBTRACT` = 1 plus the `+0x108` swap, `MIN` = 2, `MAX` = 3.
**MIN and MAX force the factor codes to ONE/ONE regardless of `glBlendFunc`** —
`-bs SRC_ALPHA -bd ONE_MINUS_SRC_ALPHA -be MIN` is bit-identical to `ONE/ONE` MIN.

The reverse-subtract model was **predicted then confirmed**: for
`DST_COLOR / SRC_ALPHA`, SUB was predicted `0x90947b99` and RSUB `0x90947bd1`
(operand roles swapped, selects re-expressed against the swapped registers); both
matched exactly.

**Constant-colour factors — decoded.** They take a second path: **two** 64-bit
instructions at `usse+0x108` (`c0200080 28a00000` loads the constant, bit-identical
in all 36 captures), with the factor word moving to `usse+0x114`. `heap+0x344`
bit 28 marks this path, bit 27 the normal one, 0 no blending.

The selector table extends to all eight codes — bit 2 selects the register bank
{source, destination} or {constant, destination}:

| 0 ZERO | 1 SRC_ALPHA_SATURATE | 2 SRC_COLOR | 3 SRC_ALPHA |
| --- | --- | --- | --- |
| **4 CONSTANT_COLOR** | **5 CONSTANT_ALPHA** | 6 DST_COLOR | 7 DST_ALPHA |

**The blend constant lives at `heap+0x380`, packed ARGB8888** (`A[31:24] R[23:16]
G[15:8] B[7:0]`, each `round(c * 255)`). A full 7.5 MB heap diff between
`glBlendColor(0,0,0,0)` and `(1,1,1,1)` differs in **exactly 4 bytes**, all at
`0x380`. It is not a shader immediate — the USSE words are byte-identical across a
six-value sweep. It is written whenever `GL_BLEND` is on, whether or not a constant
factor is selected.

`GL_MIN` / `GL_MAX` combined with a constant factor **fall back to the normal
single-instruction path and ignore the factors** — driver behaviour or hardware
limitation, not distinguished.

### There are three blend instruction encodings, not one

The "factor word" above is the **high** word of a 64-bit instruction pair, and its
opcode is `hi[31:27]` (the Eurasia `USE1_OP` position):

| `hi[31:27]` | form | selected when |
| --- | --- | --- |
| 0x12 | **SOPWM** — one operand pair for all four channels + write mask | RGB and alpha factors are the same operand |
| 0x10 | **SOP2** — independent colour and alpha operand selects | RGB and alpha factors differ |
| 0x11 | **SOP3** — three sources | any `CONSTANT_*` factor |

Everything documented above is the SOPWM case: `glBlendFunc` forces RGB == alpha
factors, so all 41 earlier captures took that one path. `heap+0x344` refines to
`0x08000000` = SOPWM or SOP2, `0x10000000` = single SOP3, `0x18000000` = SOP3
multi-instruction fallback, `0` = blend eliminated — bits 27 and 28 can be set
together, so they are not two alternatives.

**`heap+0x344` is not a blend field.** It is `B+0x04`, and `Xpsb.so` builds the same
dword as `useRegs << 27`, a DOUTU temp-register / phase count
(`tools/xpsb-open/disasm/emit-pixel-shader.md` §4, `ds0[1] = shinfo[6] << 27`; the
YUV blit passes 4 and the composite path 0). The four values seen here are exactly
0, 1, 2 and 3 in bits[29:27], which fits a count that grows with the number of blend
instructions the shader needs rather than a blend-mode selector. The correlation
with the blend path above is real and usable as a discriminator; the *name* is not —
a decoder must not treat this dword as blend state.

**Probed on hardware, and it does *not* gate temporary registers.** An attempt to
confirm the temp-register reading failed: with `ds0[1] = 0` a fragment program can
write and read back `r0` through `r31` exactly as it can with `4` in bits[31:27].
An earlier run appearing to show otherwise was an artefact of test ordering — the
"garbage" values were leftovers from the preceding measurement, and they vanish
once a known-good frame is run before each test. Whatever this dword does, a
fragment program's access to `r0..r31` in this frame is not it. See
[`work/usse-hwexec/`](work/usse-hwexec/README.md).

**SOP2 field layout** (the separate-factor form):

```
hi[8:6]   CSEL1   colour factor-1 select      hi[24]     CMOD1 (complement)
hi[5:3]   CSEL2   colour factor-2 select      hi[15]     CMOD2
hi[21:20] ASEL1   alpha  factor-1 select      hi[11]     AMOD1
hi[10:9]  ASEL2   alpha  factor-2 select      hi[2]      AMOD2
lo[19:18] COP     0 ADD 1 SUB 2 MIN 3 MAX
lo[17:16] AOP     0 ADD 1 SUB 2 MIN 3 MAX
lo[14]    reverse the alpha subtraction only
lo[30] vs lo[28]  swap the two source registers (this is how RSUB is built)
```

**ASEL is only 2 bits** — there is no colour/alpha distinction on the alpha side,
since a factor's alpha component is the same either way: `0` ZERO/ONE, `1` SRC,
`2` DST, with the complement bit supplying the `1-x` forms. `SRC_ALPHA_SATURATE`
appears as ZERO+complement purely because its alpha component is 1 by definition.

SOP2 uses a **different CSEL enum** from the other two forms: `0 ZERO, 1 SRC1.rgb,
2 SRC2.rgb, 3 SRC1.a, 4 SRC2.a, 5 min(SRC1.a, 1-SRC2.a)`. Under the register swap
the SRC1/SRC2 roles exchange and the driver rewrites the codes to match.

**The select fields reach past the six codes GL exercises, and the two slots are
not one table.** All four fields swept over every value through Imagination's own
Series5 decoder (`tools/usse-disasm.so`, SGX535 rev 121) from three independent
base words:

```
CSEL1 hi[8:6]    0 zero  1 s1  2 s2  3 s1a  4 s2a  5 asat  6 s2scale  7 invalid
CSEL2 hi[5:3]    0 zero  1 s1  2 s2  3 s1a  4 s2a  5 asat  6 zeros    7 invalid
ASEL1 hi[21:20]  0 zero  1 s1a  2 s2a  3 s2scale
ASEL2 hi[10:9]   0 zero  1 s1a  2 s2a  3 zeros
```

Code 5 is the decoder's own `asat`, which confirms the alpha-saturate reading
above by name; its formula is still only the capture-derived inference. The two
slots agree up to code 5 and diverge at the top code, and ASEL's code 3 splits
the same way — so ASEL is a full 2-bit select, not the three-value field the
paragraph above describes. Codes 6 and ASEL code 3 have never appeared in any
captured driver output, GL or X Render, so only their names are established, not
their arithmetic.

X Render exercises code 5 exactly once: `PictOpSaturate`'s blend word in
`Xpsb.so` is `lo 0xd0000000, hi 0x80868945`, which is `CSEL1 = asat` against
`CSEL2 = zero` complemented, i.e. `Fs = asat, Fd = 1` — the Render definition
`Fs = min(1, (1-Ad)/As), Fd = 1`. With the tables above, `tools/isa-usse/usse-dis`
decodes all fourteen of Xpsb.so's blend words identically to the vendor decoder.

SOP3 has yet another alpha layout: `ASEL1 = hi[13:12]` (`0 ZERO, 1 CONSTANT,
2 SRC1.a, 3 SRC2.a`), `AMOD1 = hi[14]`, and **no alpha factor-2 field** — the alpha
destination factor implicitly reuses CSEL2/CMOD2's alpha channel.

**Separate colour and alpha equations work in both forms.** `glBlendEquationSeparate`
is not exported by this libGL and must be reached via
`glXGetProcAddressARB("glBlendEquationSeparateEXT")`. Full 5x5 matrices captured:
SOPWM puts COP at `hi[21:20]` and AOP at `hi[10:9]`; SOP2 at `lo[19:18]` / `lo[17:16]`.
`REVERSE_SUBTRACT` remains a register swap rather than a fifth opcode — and mixed
SUB/RSUB, the one combination a swap cannot express, forces SOP2 and uses `lo[14]`
to reverse the alpha subtraction alone.

**Corrections to earlier notes in this section.** The suspected `bit24`/`bit14`
coupling was a **spurious correlation**: `bit24` is purely CMOD1, while in SOPWM
`hi[14:11]` is a 4-bit channel write mask, constant `0xF` because all four channels
are written. The related "`[13:12]` duplicates `[8:7]`" observation was the same
artefact. `SRC_ALPHA_SATURATE` is **not** an inverted ZERO — it has its own select
code (1 in SOPWM/SOP3, 5 in SOP2) with CMOD1 clear.

Also: **the default GLX visual does have 8 destination alpha bits.**
`GL_ALPHA_BITS` returns 8 with or without `GLX_ALPHA_SIZE`, and destination alpha is
live — `dstRGB=DST_ALPHA` renders identically to `ONE` (Ad=1.0 from the clear) and
`SRC_ALPHA_SATURATE` correctly yields black. The earlier "no destination alpha" note
was wrong; the real reason those bits never varied is that `glBlendFunc` cannot
produce differing RGB/alpha factors.

**Validated**: model-vs-capture over 146 new captures, **0 mismatches** across 73
SOP2, 35 SOPWM and 18 single-instruction SOP3, cross-checked against the ~30 earlier
captures, with pixel readback matching predicted arithmetic to +-1 LSB.

The one genuine limitation: with a constant factor, SOP3 cannot express an alpha
destination factor different from the RGB one, and the driver emits a fallback
(12 captures). **That fallback is now decoded** — it is four instructions, two
`mov`s staging the fragment colour and the blend constant from `sa1`, then one
`SOP3` for RGB and a second for alpha, with `o0` read back as the destination.
See [`work/blendfb/`](work/blendfb/README.md).

Still not determined: the invariant bits (31, 23, 18, 0) of the factor word, the
encoding of the constant-load instruction, SOPWM select codes 4/5 (any constant
factor forces SOP3, so they were never observed), SOP2 code 5's exact formula,
`lo[14]` in SOP3, and whether alpha is physically stored in the back buffer
(`glReadPixels` was `GL_RGB` throughout, so only Ad=1.0 was exercised).

## 4. Shaders (USSE) — **usable now**

- **ISA**: 75 opcodes with bit-level encoding recovered
  (`upstream/usse-docs/USSE_ISA.txt`), validated 16/16 against real microkernel
  code and again against Imagination's own disassembler.
- **Toolchain works**: `tools/usse-disasm.so` disassembles for SGX535 rev 1.2.1;
  `tools/usse-core.so` retargets Imagination's compiler; `tools/usse-dump.so`
  recovers compiled USSE from GLSL. So **GLSL → USSE for the exact core is
  available today**.
- **Layout**: programs sit in **32-byte slots** in the code buffer; the relocation
  `pre_add` values are these offsets. A minimal frame uses 16 programs, each one or
  two instructions:
  ```
  emitpix1/emitpix2   pixel emit          mov o0, #imm      clear colour (LIMM)
  ptoff               per-triangle offset  mov o0, pa0       colour pass-through
  mov.repeatN o0,pa0 ; emitst  #N         state emit, N = 2, 6, 11, 15
  mov.repeatN o0,pa0 ; emitvtx #0         vertex emit, N = 4, 11
  sop2                                     fragment combine
  ```
- **LIMM immediates are 21 bits** (bisected: `0x1FFFFF` works, `0x200000` does
  not). Wider constants need a second instruction.
- Replacing the `sop2` fragment program with `mov o0, pa0` switches from textured
  to interpolated-vertex-colour output — demonstrated.

**The register map is now read off the screen, not inferred.** Replacing the
default fragment program with `mov o0, paN` and looking at the result gives the
binding directly: `pa0` renders uniform white — the iterated vertex colour —
and `pa1` renders the texture, bit-identical to the default frame, while `pa2`
and `pa3` are unbound noise. That confirms what `xpsb_frame.h` claimed.

The binding is **programmed, not conventional**: the PDS primary program issues
a `DOUTI` per iterated quantity, and its payload — one control word, `ds1[1]` at
`heap+0x364` — carries `texissue`, `useissue`, `dim` and two last-issue flags.
Sweeping `useissue` with a shader that displays `pa0` shows what each value
delivers: `10` the vertex colour, `11` and `14` a source that is zero here, `15`
the texture sample, and `0..9`, `12`, `13` nothing at all. So `useissue` selects
the *source*, not the destination register — a value of 10 cannot be reconciled
with the colour arriving in `pa0`.

**Both the record and the `DOUTI` supply a varying; the earlier "an injected
second `DOUTI` is inert" was an artefact of where it was spliced.** The word
has to go at code index 13 — index 12 is the `DOUTU` and 14 the `DOUTT` — and
the per-draw primary-attribute register count has to be raised to cover what
the extra issue claims. Done that way the register map shifts exactly as
predicted: the injected varying takes `pa0`, the colour `pa1`, the texel `pa2`.

`useissue` selects the source: **0..9 are texture coordinate sets TC0..TC9,
delivered as real IEEE-754 floats**, 10 and 11 the packed colours, 15 none. The
earlier sweep read 0..9 as "nothing renders" because it left `usedim` at 4, so
the issue claimed four registers while the per-draw count said two; the same
word with the count raised renders correctly. `usedim` is how many registers an
issue claims, and which register a quantity lands in follows issue order, not
`useissue`. The driver builds these words now — `xpsb_pds_douti()` — rather
than carrying a table of captured ones, and a general `varying vec4` reaches
the fragment program as four floats. Poking the vertex
program's emitted-dword count instead moves the fragment side immediately:
`pa1`'s texture breaks below 11 dwords and `pa0`'s colour below 7. Those
boundaries match `xpsb_vtx_stride(ntex) = 8 + 3 * ntex` exactly — position
`0..3`, colour `4..7`, texture coordinate `8..10` — with the colour surviving to
7 only because the missing dword is its alpha, which an RGB output cannot show.

So the vertex program's record defines which varyings exist, and the fragment
`DOUTI` selects one with `useissue` and has it delivered.

**On samplers: the shader is never told.** The whole fragment program is one
`sop2` with no sampler operand, no unit index and no sampling instruction — the
texel arrives already sampled in a primary attribute, and `mov o0, pa1`
reproducing the frame bit-for-bit says so in one line. A GLSL `sampler2D`
therefore binds to texture-unit state in the heap and to the `DOUTT` that
delivers it, never to anything in the compiled shader; the compiler's only job
for a sampler is to read the right primary attribute.

**The allocation rule is settled on hardware.** A two-unit frame — the
configuration `xpsb_frame_submit()` has always refused, now built by
`sgxtri`'s `SGXTRI_NTEX=2` — with unit 1 given a flat texel deliberately unlike
unit 0's checkerboard, reads back as `pa0` the iterated colour, `pa1` unit 0's
texel, `pa2` unit 1's texel, `pa3` unbound. So

```
pa0        iterated colour
pa[1 + u]  sampled texel of unit u
```

allocated strictly in sequence. A `sampler2D` on unit *u* reads `pa[1+u]`, and
there is nothing to encode in the shader beyond that register number.

**`pa` means two different things, and this is the trap.** The rule above is
the *fragment* bank, filled by `DOUTI` iterators and `DOUTT` texture state. The
*vertex* program's primary attributes are a different bank, filled by a `DOUTD`
DMA straight from the vertex buffer — `DOUTD` loads into attributes, it does not
store to memory, and its control word carries `bsize` in dwords and `ao`, the
destination attribute offset. The vertex-fetch descriptor at `heap+0x3a0` is
one: `0x8140000a` is `bsize = 11, ao = 0` at one texture unit and `0x81a0000d`
is `bsize = 14` at two, tracking `8 + 3 * ntex`, with the one-unit word
appearing verbatim in the vendor corpus. So the vertex program's `pa0` is the
vertex record's first dword — position x — while the fragment program's `pa0`
is the iterated colour.

One thing that frame taught: **a second sampled unit needs the secondary null
program displaced out of `heap+0x380`.** At `ntex = 2` the primary PDS program
grows to a sixteen-dword data segment, so its code starts exactly where that
`HALT` sits. `xpsb_heap_set_ntex()` rebuilds the program but does not move it;
without the displacement the frame does not fault, it *times out*. See
[`work/attrib-binding/`](work/attrib-binding/README.md).

---

### The compiler — `tools/usse-cc/`, working end to end

GLSL ES 1.00 source through `glsl/glslc` to the shared IR, then `backend/usse-cg`
to SGX535 machine code. **38 of 38 corpus shaders compile and every emitted word
decodes under Imagination's own disassembler; 0 failures.**

| check | result |
| --- | --- |
| conformance corpus, GLSL to machine code | **38/38 pass, 0 fail** |
| accept/reject agreement with Imagination's compiler | **150/150** (42 corpus + 108 probes, 53 of them invalid) |
| every generated word, through Imagination's disassembler | **8761/8761 decode as intended** |
| golden SGX535 words re-encoded by the backend | 155 modelled; 104 bit-exact, 51 equivalent, **0 mismatched** |
| cross-check against the independent `isa-usse` encoder | 8712 agree, 49 unmodelled there, **0 disagree** |
| IR round-trip, `uir_print`/`uir_parse` | 21/21 |
| semantic execution in an IR interpreter | 56/56 |
| generated code size against golden | **2.00x** (627 vs 313 words) |

The two independent encoders — the backend's own and `isa-usse`'s — **disagree on
nothing**, which was the point of having them written separately.

**Code size is 2.00x Imagination's, not the 3-4x predicted.** The whole remaining
gap is `EFO` selection: 30% of their output, none of ours. Eleven shaders exceed
2x for understood reasons — loops (they unroll, we emit real branches), the
alpha-test hardware path, and two vertex goldens that are *truncated*, being the
final USP block only rather than the whole shader.

**Not lowered**, named at runtime and errors under `-strict`: `UIR_TEXLOD`
(needs `SMPREPLACE`'s LOD operand) and `UIR_BRC`. Never emitted: `EFO`,
`SOP2/3` from the backend (the driver splices them), `FMAD16` and the integer
forms.

`UIR_KILL` **is** lowered now, and not through `ATST8`. The vendor's front half
is one instruction, recovered from Imagination's own compiler:

```
fadd.skipinv.testpoz.chan0 !c0, p1, rCOND, c48
```

It leaves "this fragment survives" in `p1`, and the write that ends the program
is predicated on it. Measured on hardware: a discarded fragment leaves the
destination in place, at ISP object type 0 as well as 1. That also settles a
question left open here - the pixel back end does not write the output register
regardless of whether the program wrote it.

The `TEST` condition field at `word1[11:7]` **is** resolved: `[11:10]` is the
sign term and `[9:7]` the zero term. `testpoz` (18) is "positive or zero",
which is the survive condition for "kill where the value is negative"; the
shape proposed earlier used `testnoz`, which is the opposite polarity. The full
encoding is in `tools/usse-cc/backend/usse_isa.c`, `case USSE_TEST`.

**Stated as assumptions rather than results**: the branch offset base, fragment
output byte order (BGRA, inferred from two shaders), and one `sa` quad per
sampler. Five golden words "round-trip" only because the same unmodelled field is
dropped in both directions.

#### Executing generated code on hardware

Generated code **runs on real Poulsbo silicon** — `drmquad -F` loaded a
three-instruction compiled fragment program which executed and filled exactly the
quad area, with no hang.

It did not produce the *intended* colour. **The cause is not yet established.**
An attempt to isolate it by running Imagination's own compiled shader as a
control was invalid — that shader is a `sop2` whose `.end` flag (bit 50) is
clear, and a program without `.end` runs on into whatever follows, which is the
documented way to hang this GPU. It very likely did: the next submission failed
and the hardware needed a reboot. Its pixel output is not evidence of anything,
and an earlier draft of this section wrongly drew a conclusion from it.

What *is* established, by reading the generated code rather than by experiment:
a compiled shader expects its constants in a **literal pool in the
secondary-attribute bank**, and `drmquad` uploads none. `gl_FragColor =
vec4(0,1,0,1)` compiles to `mov.repeat4 r16, sa0` plus packing — so the shader
reads whatever happens to be in `sa0..sa3`.

**Corrected:** an earlier draft said `uir_codegen_result` has nowhere to return
that pool. The compiler had been computing it all along — `pool_add()` interned
and allocated the constants; the pool was merely unreachable outside the
backend-private `usse_layout`, so the gap was visibility, not computation. The
pool is now returned by plain `uir_codegen()` as `res.pool[]`, with `sa_base`
and `sa_count` per entry — see [`work/literal-pool/`](work/literal-pool/README.md).
What is still missing is the *upload*: nothing puts those dwords in the `sa`
bank yet, which is the hardware side in
[`work/uniform-abi/`](work/uniform-abi/README.md).

The varying binding is a separate open question: whether `pa0` under `drmquad`
holds what a compiled shader expects has not been determined. Establishing it
needs a control shader that is known to terminate, which means decoding `SOP2`'s
`.end` bit first.

#### Known-good end flag

The `.end` flag is **bit 50** (`word1[18]`) for the `PCKUNPCK` form — determined
by sweeping all 64 bits through the disassembler, not assumed. Bit 26, which
looks plausible, is a predicate field. The backend does not set `.end`; programs
must be finalised before submission, and `drmquad -F` warns when it is missing.

### Fixed-function shader generator — `tools/usse-cc/ffgen/`

Generates vertex and fragment shaders from a 328-byte GL state key: the texture
env chain (all six modes plus the COMBINE space), format swizzle, colour sum,
fog, alpha test and blend on the fragment side; transform, the full lighting
equation (8 lights, directional/positional/spot, two-sided, colour material,
separate specular), texgen, texture matrix, fog coordinate and point size on the
vertex side. Plus a hash cache keyed on the whole struct, since regenerating per
draw would be unacceptable.

**Fragment instruction count against the binary driver, 21 cases with an oracle:
12 exact matches, 6 fewer, 3 more — and each of the 3 is more by exactly one.**
All 72 generated shaders pass `uir_validate()`, under both the local and the
canonical IR implementation.

| | cases |
| --- | --- |
| match | notex, tex-modulate, tex-replace-rgba, multitexture at 2/3/4/8 units, secondary colour, luminance, two blend cases |
| fewer | fog-linear 4 vs 13, fog-exp 5 vs 14, DOT3 5 vs 9, texrect 3 vs 7, alpha test 4 vs 5 |
| more by 1 | tex-replace-rgb, blend-alpha, blend-constant |

Each of the three overruns is one hardware instruction the IR cannot express as a
single op, and each needs one backend peephole: two masked `MOV`s to the same
output collapsing into a `SOP2`; `SUB` then `MAD` collapsing into a `SOPWM` via
the factor-invert bit; and compare-then-`KILL` collapsing into `ATST8`.

The oracle was rebuilt independently rather than taken from this document: the
USSE code BO was fetched from 79 capture directories, the pixel program located
as group 8 of the non-zero 32-byte slots, and disassembled with `isa-usse`.

Verified against captures: env REPLACE and MODULATE at 1/2/3/4/8 units,
COMBINE/DOT3_RGB, formats RGBA/RGB/LUMINANCE, targets 2D and RECT, alpha test
GREATER, fog LINEAR and EXP, several blend factor and equation combinations,
secondary colour, and the zero-instruction shader. Generated but **unverified**:
env DECAL/BLEND/ADD, the rest of the COMBINE space, the remaining formats and
targets, fog EXP2, most of the blend matrix — **and the entire vertex generator**,
which has no oracle because the binary driver has none.

Not implemented: user clip planes, point-sprite coordinate replacement,
per-coordinate texgen modes, and the undecoded constant-as-alpha-destination
blend fallback.

Two things the IR contract cannot express, worked around by convention rather
than by editing the header: naming the destination colour for blending (modelled
as a reserved input slot), and saying "no code needed" when the patched sample
writes the output directly (modelled as an output binding on an otherwise empty
shader).

### USSE toolchain — `tools/isa-usse/`

`usse-dis`, `usse-as` and `usse-cc` (a small expression language), C99, no
libraries, `make check` verifies without a GPU or a vendor binary. The ISA was
recovered by bit-flipping probes through Imagination's own decoder rather than by
trusting the archived table, with the corpora used to *check* the probing.

Measured against all four SGX540 microkernel binaries, 21504 lines:

| | lines | |
| --- | --- | --- |
| identical | 19982 | 92.92% |
| branch rendering | 1512 | 7.03%, a reference-build difference |
| `lock`/`invalid_mutex_number` | 10 | 0.05%, a validity-check change |

**Excluding those two documented build differences: 21504/21504.** The branch case
was confirmed independently — the reference's older build printed `word0[2:0]` as a
*signed 3-bit* value where both the current vendor build and `usse-dis` print the
real 12-bit `word0[11:0]`: `0xF800000000000039` gives `ba #0x00000039` from both.

Round-trip is **21504/21504 (100%)** in `-R` mode; plain-text mode reaches 92.55%,
and every one of the 638 distinct failures is a bit the *vendor syntax* does not
render (a source-2 bank on a plain `mov`, an `ldad` without `.rangeenable`) — an
encoding fact rather than a decode error, which `-R` covers with a `.fix` XOR.

Vendor cross-check via the shim: **all 3612 distinct corpus words 100%**, and
311/313 of the SGX535 compiler corpus. Coverage of the 75 opcodes: 59 decoded to
full operand text, 14 classified but emitted as `.word` (round-tripping exactly),
and `SETM`, which Imagination's own decoder rejects on every Series5 core.

**EFO is decoded** — the gap flagged below as blocking good code generation. All
93 golden instances decode exactly, after correcting internal-register aliasing at
the top of the temp bank; the full routing of both adders, both multipliers, the
source routing and the per-output selection is documented in the tool's README.
`PCKUNPCK` (all 47 instances) and `SOPWM` are done too; `sop2` and `sop3` are the
two remaining golden misses.

Not modelled, opcode identified but operands not decoded: SOP2, SOP3, IMA8, ADIF,
BILIN, FIRV, FIRH, DOT3/4, FPMA and the four SMP variants. `PCKUNPCK` and `SOPWM`
match every real instance but only about half of random words, and no bit
controlling the `PCKUNPCK` rounding mode was found.

**On `USSE_ISA.txt`'s reliability**: the annotation questioning Imagination's
AND/OR discriminator was resolved empirically rather than by picking a reading.
The table's *field* (`word1[3]`) is correct; the annotation describes a quirk in
one vendor routine, not the encoding. `word1[3]=1` disassembles as `or`, confirmed
by both the decoder and the microkernel (`0x5000100802000811` = `or r16, r16,
r17`), and the same bit selects `rol`/`asr` in neighbouring groups. Also recorded:
XOR's group rejects `word1[3]=1`, and the decoder never spells `release` — it
prints `lock` for both.

### What the real instruction mix looks like

Compiling a 42-shader GLSL ES corpus through Imagination's compiler retargeted to
SGX535 gives 313 instruction words, all of which decode cleanly:

```
 93 efo          69 fmad        24 pcku8f32     23 pcku8f16    19 fmad16
 15 mov          14 smlsi        9 fddp          7 movc         6 frsq
  5 fmax          4 fmsa         4 fexp          3 fsubflr      3 frcp
  3 flog          2 sop2wm       2 setfc         2 fmin         1 unpckc10c10
```

**`efo` is 30% of all real code** — two adders, two multipliers, configurable
source routing and a separate choice of which internal result reaches each of the
three outputs. `USSE_ISA.txt` documents only its opcode field and repeat count.
**Now decoded** by `tools/isa-usse/` against all 93 golden instances; a backend
limited to `fmad` would be roughly 3-4x larger than Imagination's on
transform-heavy shaders.

Output packing (`pcku8f32`/`pcku8f16`, 47 words) is unavoidable: every fragment
shader pays it converting float results to the packed 8-bit output format.

`smlsi` sets MOE repeat/swizzle state, which is how the compiler vectorises across
registers — and the driver's own programs lean on it hard: `mov.skipinv.repeat11
o0, pa0` copies eleven registers in one instruction, so the vertex-emit programs
are two instructions regardless of how much data they move.

### Texture sampling is not done by the fragment program

**Correction to an earlier claim in this document.** The 8-unit case was recorded
as emitting "8 SMP instructions in the shader". It does not. Disassembling the
pixel program from the `U_n8` capture's code buffer gives seven `sop2wm` and one
`SOP3`:

```
0x90807182A0200080   sop2wm.skipinv pa1.bytemask0111, pa1, pa0, s2, zero, add, add
0x90807182A0200101   sop2wm.skipinv pa1.bytemask0111, pa2, pa1, s2, zero, add, add
0x89A41005A0020001   SOP3
```

The opcode field `bits[31:27]` of the high word is `0x12` (SOPWM) and `0x11`
(SOP3) — not a sample. Across **79 capture code buffers, exactly two contain an
`SMP` at all**: `M_texrect` and `U_rect`, one each.

So on this hardware **the PDS/TAG samples the texture and delivers the result
pre-sampled into primary attributes**; the fragment program only *combines*
already-sampled values. That holds for 2D, 3D, cube, 1D and mipmapped textures at
up to 8 units. Only `GL_TEXTURE_RECTANGLE` issues a dependent read, which is
consistent with its separate path described in section 3.

This explains several earlier observations at once: why a pure `texture2D` shader
compiles to no code, why texture state travels through a PDS DMA, and why the
sampler descriptors live in PDS memory rather than in the shader.

### The binary driver has no fixed-function vertex shader

Every non-pixel program across all 79 captures — **1677 instructions** — is
`mov`, `emit`, `ptoff` or `nop`. Mesa/psb performs transform, lighting, texgen
and clipping **on the CPU** and feeds the result through as vertex data.

This is a driver choice rather than a hardware limit: the USSE is perfectly
capable of vertex work, and a GLES 2.0 implementation must do it there. But it
means captures provide **no oracle for generated vertex shaders** — only the
fragment path can be validated against the binary driver.

### SOP2 and SOP3 operand encoding — **decoded**

Both were previously opcode-only in `isa-usse`. A single bit-flip sweep of all 64
bits through Imagination's decoder maps each field; the blend-level decode in
section 3 is the same instruction seen from the GL side.

**SOP2** (`word1[31:27]` = 0x10):

```
[5:0]    src2 register     [6]      src2 .c10 format
[12:7]   src1 register     [13]     src1 .c10
[14]     negate result     [15]     asop2 operand-1 complement
[17:16]  AOP   0 add 1 sub 2 min    [19:18]  COP, same encoding
[20]     colour operand complement
[26:21]  destination reg   [27]     dest .c10
[29:28]  src2 bank (pa/sa/r)        [31:30]  src1 bank
[32]     dest indexed (r[il + #n])  [33]     dest bank
[37:34]  alpha src2 select: zero, s1, s2, s2a
[40:38]  colour src1 select: s1, s2, s2a
[42:41]  asop2 src2 select: s1a, s2a   [43] its complement
[46:44]  repeat count      [47]     colour src2 complement
[49:48]  immediate operands
[50]     .end              [51]     dest is an internal register
[53:52]  asop2 src1 select [54]     .nosched
[55]     skipinv           [56]     colour src1 complement
[58:57]  predicate
```

**Opcode 0x11 is a group, not one instruction.** Bits 53 and 42 select between
`SOP3`, `LRP1` and `LRP2` — the golden word `0x89A41005A0020001`, which section 3
calls the constant-blend form, actually disassembles as `lrp1`. Its layout is the
three-source variant:

```
[5:0] src3   [6] .c10      [12:7] src2  [13] .c10    [19:14] src1  [20] .c10
[26:21] dest [27] .c10     [29:28] src3 bank  [31:30] src2 bank  [34] src1 bank
[32] dest bank  [33] dest indexed
[37:35] select: zero, asat, s1, s0     [40:38] second select, with complement
[41] add/sub    [42] LRP1 <-> LRP2     [53] LRP1 <-> SOP3
[43] s0 -> s0a  [45:44] further selects  [46][47][52][56] complements
[49:48] immediates  [50] .end  [51] dest in the constant bank
[54] .nosched   [55] skipinv  [58:57] predicate
```

That closes the gap that stopped the compiler emitting the fixed-function fragment
path: `SOP2`/`SOPWM` are the texture-combine and blend instructions, and their
operands are now fully described. **SOP2 is implemented in `isa-usse`** and
reproduces the vendor decoder's text exactly on every corpus instance, taking the
SGX535 compiler corpus from 311/313 to 312/313.

**The 0x11 group needed a multi-bit sweep**, because its field *meanings* change
between sub-forms — single-bit flips from one base read as noise. Enumerating each
candidate field across all its values gives a shared 8-entry select table,
`{zero, asat, s1, s1a, s0, s0a, s2, s2a}`, and these layouts:

```
LRP1   w1[13] A select {zero,s1}   w1[20] its complement
       w1[12] B select {zero,s2}   w1[14] its complement
       w1[11] C select {s0,s0a}    w1[9]  op add/sub
       w1[8:6] D via the table     w1[24] its complement
       w1[5:3] E via the table     w1[15] its complement

SOP3   w1[8:6]/w1[24]  A           w1[5:3]/w1[15]  B
       w1[20] colour op add/sub
       w1[11:10] alpha form: 0 asop, 1 alrp, 2 arsop, 3 alrp+neg
       alrp form: w1[13] {zero,s1a} comp w1[9]; w1[12] {zero,s2a} comp w1[14]
```

**LRP1 is implemented and matches the vendor decoder on all 34 enumerated
variants.** SOP3 is left raw despite being enumerated, because it is one field
short: its first source decodes as an *internal* register where the SOP2 bank
field would say primary attribute, so the group takes that bank from a different
bit. Shipping a decode wrong on the only real instance would be worse than none.

### The vertex data master — **the mechanism is visible**

Relocations declare which data master each USE task belongs to (`arg1`, validated
by the kernel as `_PSB_CUC_DM_VERTEX 0` / `_PSB_CUC_DM_PIXEL 1`). Splitting the
tables by it partitions the sixteen programs exactly:

| data master | USE offsets | what they are |
| --- | --- | --- |
| VERTEX (0) | 0x80, 0xa0, 0xe0, 0x140, 0x160, 0x180, 0x1a0 | the `emitst` / `emitvtx` family |
| PIXEL (1) | 0x0, 0x20, 0x40, 0x60, 0xc0, 0x100 | pixel emit, ptoff, clear, fragment |

So the vertex path is not missing — it is the same USSE, launched by a different
data master, and the driver's vertex programs are `mov.skipinv.repeatN o0, pa0`
followed by `emitvtx` or `emitst #N`. The PDS DMAs raw attributes into primary
attributes (the burst/repeat descriptor in section 2), the program moves them to
output registers, and the emit hands them to the tile accelerator.

A real vertex shader replaces the `mov` with arbitrary code writing `o0..oN`
before the same emit. What is **not** established is the contract for those output
dwords:

- The driver writes **screen-space** positions into the vertex buffer and its
  programs copy them through unchanged, so the TA is receiving post-viewport
  coordinates in the 11-dword layout of section 2.
- Yet the per-draw state also carries a **real viewport transform** (bit 8:
  `x + w/2, w/2, h/2 - y, -h/2, (n+f)/2, (f-n)/2`), which at 128x128 reads
  `64, 64, 64, -64, 0.5, 0.5` rather than identity.

**Settled on hardware: the viewport group is inert on this path.** Perturbing it in
the live state stream and re-rendering gives byte-identical output every time:

| viewport change | result |
| --- | --- |
| scale x0.5, x2.0, x0.05 | identical |
| bias +40, +400 | identical |
| scale negated | identical |

With a control to prove the stream is actually consumed: changing the **depth**
word in that same state stream at `0x451c` does change the image. So the stream is
live and the viewport group within it simply does not affect rendering — not as a
transform and not, at these magnitudes, as a clip rectangle.

The vertex data reaching the tile accelerator is therefore taken **in screen
space**, exactly as the driver writes it. For a GLES 2.0 implementation that means
a vertex shader must emit screen-space coordinates, folding the viewport into the
projection matrix — which is what a driver would do anyway, and it explains why the
binary driver's own vertex programs are pure `mov` + `emit` with the transform
already done.

What this test does not cover: whether the viewport group is consumed by a path
these captures never take — a computing vertex program, or clipping with geometry
pushed well outside the frustum. It is inert for the emit path, which is the path
that matters for the contract.

### Depth is attached but the test is disabled

**Correction to an earlier claim in this document.** It previously said the
captured frame has *no depth attachment*, on the grounds that no relocation
writes the depth register block. That was wrong: I searched the **TA**
relocation table for a `where` that lives in the **raster** stream. The raster
stream does write them, and with real values:

```
0x0480 = 0x004507d0   ZLS control: load fmt 1, store fmt 1, extent 7, store on
0x0484 = 0x0488 = 0x048c = 0x0490 = 0x004da000   buffer 6, 128*128*4
```

So a depth buffer **is** bound. What actually disables depth testing is the
per-draw ISP word at heap `0x4520`, `0x01d00000`: compare func `[24:22]` = 7 =
`GL_ALWAYS` with depth write-disable `[20]` = 1. GL's own default is depth
testing off, and the capture was made from a program that never enabled it.

**Enabling it is one field.** Setting `[24:22]` to 3 (`GL_LEQUAL`, the GL enum
minus `GL_NEVER`) and clearing the write-disable turns hardware depth testing
on, and the clear draw — which keeps `ALWAYS` with writes enabled — initialises
the buffer each frame. Measured against the software reference:

| | exact pixels |
| --- | --- |
| hardware depth test | **99.3%** |
| CPU painter sort | 99.2% |
| neither | 90.0% |

Confirmed across frames: hardware and sort agree to 99.8-99.9% at frames 30 and
90, so the buffer really is being cleared per frame rather than accumulating.
The remaining 0.7% is the fill-rule difference between a naive software
rasteriser and real hardware, the same floor seen elsewhere.

`drmgears` now uses the hardware test and only sorts under `-nd`. For
`drmcube` the result is bit-identical either way, since back-face culling is
already exact for a convex solid.

### Presenting to the panel — **working**

The raster pass writes its result into a buffer the X server owns. A replayed
frame cannot name it, so a private BO stands in and nothing reaches the screen.
The real one is reachable without any X protocol:

**`struct drm_psb_sarea` (psb_drm.h, GPL) publishes it.** `scanouts[n].buffer_id`
is a DRM buffer object ID, with stride, width and height beside it, and the
SAREA is an ordinary DRM SHM map. Referencing that object and putting it in the
raster validate list in place of the substitute is the whole mechanism:

```
scanout 0: buffer_id 0xbb741404  1600x768  stride 6400  depth 24
referenced: 4915200 bytes at gpu 0x80000000
```

**Neither DRI1 nor DRI2 can serve here**, which is worth recording because both
look like the obvious route:

- DRI1's `XF86DRIGetDeviceInfo` returns `frameBufferSize = 4096` and
  `frameBufferStride = 4096` — the DDX source sets them literally, with the
  comment "pass fake values". `drmmaps` confirms it live: the only
  `_DRM_FRAME_BUFFER` map is 4096 bytes.
- DRI2 is advertised only because X loads its generic module. Neither
  `psb_drv.so` nor `Xpsb.so` registers a DRI2 screen or exports a single DRI2
  symbol.

**The blit's extent is a tile rectangle in the raster stream, not a heap field.**
Registers `0x40c` and `0x410` carry the first and last destination tile, in
16-pixel screen tiles:

```
0x40c = (x0 / 16) << 16 | (y0 / 16)
0x410 = ((x0 + w - 1) / 16) << 16 | ((y0 + h - 1) / 16)
```

Confirmed by capturing the binary stack at two window sizes and diffing — only
26 heap dwords and 8 command-stream dwords change, and the tile pair is among
the latter. At 128x128 placed at (60,80) they read `0x00030005` / `0x000b000c`;
at 256x256 placed at (14,98), `0x00000006` / `0x00100016`. Both are exactly the
origin and opposite corner divided by 16. The window moved between runs, which
is what let position and size be separated.

The heap also carries the destination origin at dword `0x10002`
(`(y << 12) | x`), the extent at `0x10003` (`(y+h-1) << 12 | (x+w-1)`) and the
surface size at `0x10033` (the same `0x6C000000 | (w-1)<<12 | (h-1)` form as the
texture and render-target descriptors) — but none of those bound the blit on
their own.

Verified by reading framebuffer memory directly with `test/probe/fbscan.c`:

```
drmcube  -fb -s 512   ->  x 60..571  y 80..591   (512x512)
drmgears -fb -s 640   ->  x 60..699  y 80..719   (640x640)
```

**A measurement caveat worth repeating.** An earlier round of this appeared to
show the blit landing 3/4 as wide as it should. That was an artifact of reading
`xwd` output at 4 bytes per pixel when its header says `bits_per_pixel = 24` —
real pixel *p* then appears at 3p/4. The value being printed was `bitmap_unit`
(field 8), not `bits_per_pixel` (field 11). Reading the scanout directly avoids
the class of error entirely, which is why `fbscan` exists.

### Shaders that emit no USSE code at all

A fragment shader whose entire body is one texture fetch compiles to **zero USSE
instructions**. Confirmed on both SGX535 and SGX540 with Imagination's own
compiler for three separate cases — `texture2D`, `textureCube` and
`texture2DProj`. The PDS and the iterators do the work, and because USP is a
*patcher* format the sample instruction is filled in later, once the texture
format is known.

This matters for driver structure: the most common fixed-function case — one
texture, `GL_REPLACE` — needs no shader code, so a driver that assumes every draw
carries a USSE program will be wrong on the common path. See
`tools/usse-cc/tests/README.md` for the corpus and the evidence.

## 5. PDS — **decoded, and the instruction set executed on hardware**

**Correction to a premise used earlier in this document.** The three-block buffer I
called "PDS memory" is not. Identify buffers by `create=`, not by list index:

| `create=` | flag | gpu | role |
| --- | --- | --- | --- |
| `0x20000021` | `MEM_PRIV2` = `DRM_PSB_MEM_PDS` | `0x20010000` | **the 7.5 MB heap — this IS PDS memory** |
| `0x8000020000021` | PDS aperture | `0x20790000` | USSE code (target of every `USE_*` reloc) |
| `0x80000021` | `MEM_PRIV4` = `MEM_RASTGEOM` | `0x30080000` | the 3-block buffer, backs `PSB_CR_BIF_3D_REQ_BASE` |

So everything this document calls "the heap" is the PDS data/program memory, and the
state structures decoded above are PDS descriptors.

### PDS state descriptor

The three header dwords are decoded outright by the relocation table:

```
word0 = (secondary_data_addr >> 4) & 0x00ffffff | (size_in_dwords << 24)
word1 = control
word2 = (primary_data_addr   >> 4) & 0x00ffffff | (size_in_dwords << 24)
```

`psb_apply_reloc()` computes `((bo->offset + pre_add) >> 4)` masked to 24 bits and
OR'd with `background` — which is exactly why **no `PSB_RELOC_OP_PDS_OFFSET` is
needed**: the shift and mask already discard the `0x20000000` base. The `0x0c000000`
in word2 is not a tag, it is **size = 12 dwords** in bits [31:24]. The
"word2.low16 == word0.low16 - 4" relation noted earlier is **coincidence** — the two
programs merely sat 0x40 apart; with blending enabled the gap becomes 0x60.

`word1` bits[3:0] = number of iterated varyings besides position (textured 2,
untextured 1). Bits [19:16], bit 15 and bits [29:28] co-vary with blending and
buffer residency but are undetermined.

### Program layout — data segment then code

The descriptor address points at the **data segment**; the **code segment begins at
`data_addr + 4*size`** and ends with `0xaf000000` = **HALT**. A size-0 program is a
bare HALT. Verified 11 times across 4 configurations. (This also explains the
`af000000` words scattered through the heap in earlier analysis.)

Code depends only on **where its operands sit in the data segment**, exactly as
register-operand instructions would — every program whose USE descriptor is at data
dword 2 has code `07030223 07042345 af000000`; at dword 4, `67800070 2f030343
030803e5 af000000`; at dword 0, `07000345 ...`. `07000345` is almost certainly DOUTU
(launch USE task) and `07030223` DOUTD (DMA). That is inference from operand
correlation, not a decoded opcode field.

**Three descriptor kinds inside the data segment:**

- **DMA descriptor** — `{ gpu_address, control }`, `control[7:0] = dword_count - 1`.
  Verified by exact data extent twice.
- **USE task descriptor** — `[3:0]` = `USE_CODE_BASE` register index (kernel-patched
  by `USE_REG`), `[18:4]` = USE code offset (`USE_OFFSET`), `[21:19]` = a 1..4 count
  (1 flat fragment, 3 textured, 2 tile write-out, 4 all vertex programs).
- **Surface state** — the same `0x6C000000 | ... ` descriptor as textures; the render
  target appears as `6c07f07f` at 128x128 in the write-out program.

**13 PDS programs per frame** (6 PIXEL + 7 VERTEX data-master USE tasks), 14 with
blending — **independent of draw count**; the driver reuses one program per state
combination.

### The RASTGEOM blocks

**Correction:** the `(pair, 1.0f)` records are **not half-floats**. They are
screen-space vertices in **unsigned 12.4 fixed point biased by 0x4000** —
`raw = 0x4000 + 16*pixels`, low half-word Y, high half-word X. Decisive case: a
1024-wide target gives `0x8000`, which as an IEEE half would be -0.0. Non-power-of-two
sizes decode exactly (100, 60, 17, 9). So the earlier reading "(2,2) (2,8) (8,2)" is
really **(0,0), (W,0), (0,H)** — the render-target rectangle as three corners.

There are **exactly 2 RASTGEOM blocks per scene**, invariant across primitive type,
draw count, texture size, blending, scissor and depth. They are consumed by SGX
register `0x04C4` = `(rastgeom_addr >> 4) | 0x02000000` — the main command buffer
writes `0x02008000`, the OOM buffer `0x02008005`. A third block seen earlier belonged
to **the X server compositing our window**, not to our frame.

Actual draw geometry never appears here — it is IEEE floats in screen pixels in the
PDS heap, with a 16-bit index list, and `glScissor` rewrites a copy of it.

### PDS instruction encoding — **decoded**

Two independent lines converged: the instruction-set section of Imagination's
user-space DDK (`eurasia/hwdefs/sgxdefs.h` "PDS Instruction Set", plus
`sgxpdsdefs.h` and `codegen/pdsasm/pdsdisasm.c`), and a differential corpus of
**36 captures / 718 code segments / 3241 instruction words yielding 29 distinct
words with 0 invalid decodes**. Note the openpvrsgx kernel tree, the psb sources
and every PVRShaman binary contain **no** PDS ISA data — only heap IDs and
`EUR_CR_PDS_EXEC_BASE`.

```
[31:30] INST   0=MOV  1=ARITH  2=FLOW  3=LOGIC
[29:27] TYPE   (group-dependent)
[26:24] CC     0=p0 1=p1 2=p2 3=if0 4=if1 5=aluz 6=alun 7=always
[23:0]  operands
```

`0xaf000000` reconstructs bit-exactly as `FLOW(2)<<30 | HALT(5)<<27 | ALWAYS(7)<<24`.
The predicate pair `87600000 tstz p0, ds0[48]` / `90000005 p0 bra 0x5` shows CC=0
on the branch against CC=7 on the test, with the branch target landing exactly on
the next code block.

**`DOUT` is not an opcode.** It is `MOVS` with the destination field selecting an
output port:

```
MOVS / MOVSA operands (SGX535 has no PDS_EXTENDED_SOURCES):
[23] SRC1SEL 0=ds0 1=ireg   [22:18] SRC1   [17:13] SRC2
[12:11][10:9][8:7][6:5] SWIZ0..3   (0=s1.l 1=s1.h 2=s2.l 3=s2.h)
[3:0] DEST  0=mr 1=slc 2=douti 3=doutd 4=doutt 5=doutu 6=douta 7=tim
```

Data segment to register file: SGX535 lacks `PDS_DATA_INTERLEAVE_2DWORDS`, so
`NUM_DWORDS_PER_ROW = 8` — memory dwords 0-7 map to `ds0[0-7]`, 8-15 to `ds1[0-7]`,
16-23 to `ds0[8-15]`, and an operand's dword index is `2*SRCn + (swiz & 1)`.

Opcode groups. `✓` = observed in the corpus; `HW` = **executed on the SGX535 and
its computed value read back**, which is a stronger claim and an independent one
— an opcode can be captured but never executed, or executed but absent from
every capture:

```
MOV    MOVS ✓HW  MOV16 HW  MOV32 ✓HW  MOV64 HW  MOV128 ✓!  MOVSA ✓!
ARITH  ADD HW  SUB HW  ADC HW  SBC HW  MUL ✓HW  ABS HW
FLOW   TSTZ ✓HW  TSTN HW  BRA ✓HW  CALL HW  RTN HW  HALT ✓HW  NOP HW  ALUM HW
LOGIC  OR ✓HW  AND ✓HW  XOR HW  NOT HW  NOR HW  NAND HW  SHL ✓HW  SHR HW
```

`!` marks the two that execute but do **not** do what the mnemonic says — see
below. Everything else in the ARITH, FLOW and LOGIC groups is confirmed.

### PDS semantics, confirmed on hardware

Established with the PDS data-store reader — writes to data-store slots 0..47
are invisible to `DOUT*` because the sequencer re-reads them from memory, but
slots 48..63 are the register file and are observable, so a result can be fed to
a `DOUTU` and judged by the frame. `TSTZ`/`TSTN` plus a branch past the `DOUTU`
turns that into a one-bit comparator, and shifting a chosen bit into the sign
turns the comparator into a full 32-bit readout. See
[`work/pds-datastore-reader/`](work/pds-datastore-reader/README.md).

What a driver needs to know:

- **`BRA` and `CALL` targets are absolute dword indices from the start of the
  code segment.** Not `EUR_CR_PDS_EXEC_BASE`, not PC-relative, not the data
  segment. `pds-as` already assumed this; it is now measured. `RTN` returns to
  the instruction after its `CALL`.
- **`ADC` and `SBC` carry the flag from the preceding arithmetic instruction**,
  confirmed in both directions, so multi-word arithmetic composes normally.
  Arithmetic **wraps two's-complement and does not saturate**.
- **`ALUM` selects how a result is interpreted, not how it is computed.** The
  same `sub` reads identically in both modes; what changes is `alun` and `ABS`.
  `ABS` is an absolute value only under `alum signed` — under the default
  unsigned mode it correctly leaves its operand alone.
- **The ALU flags are set by the arithmetic group, not the logic group.** `aluz`
  after `and`/`or`/`shl` producing zero never fires; after `sub`/`add` it always
  does. A conditional that reads a flag set by a logic op will be wrong.
- **There are three independent predicate registers**, `p0`, `p1` and `p2`, each
  set by `tstz`/`tstn` naming it. Predication works on `MOVS` as well as on
  branches, so a `DOUTU` itself can be made conditional.
- **`SHL`/`SHR` counts are not masked mod 32** — `shl 32` gives zero. The
  magnitude is exact, not approximate.
- **`MOV128` moves 64 bits, not 128**, as `pds-as` encodes it:
  `ds0[48+2n], ds0[49+2n] <- ds0[2m], ds0[2m+1]`, with only the low three bits
  of the destination index used and the base at the start of the temporaries.
  Do not emit it expecting four dwords to move.
- **`MOVSA` is not a `MOVS`.** With identical operands a `movs doutu` launches
  the USE task and a `movsa doutu` does not. The corpus only ever pairs it with
  the DMA port, which is consistent with it computing an address, but that is
  not established.

Of the eight condition codes, six are confirmed — `p0`, `p1`, `p2`, `aluz`,
`alun`, `always`. `if0` and `if1` never fire in a freestanding frame regardless
of `p0`, yet the corpus uses `if0` 116 times, so something in the vendor's
context selects them and a driver should avoid both until that is known.

### PDS toolchain — `tools/isa-pds/`

A working assembler, disassembler and generator now exist: `pds-dis` (with `-d`
data-segment resolution and `-V` corpus verification), `pds-as` (labels, `.data` /
`.ds0` / `.ds1` / `.dsize`), and `pds-gen`, which emits the four program shapes a
driver actually needs — null, launch-USE-task, DMA-then-launch, texture-state — from
payload words rather than replayed captures. C99, no libraries, `make check`.

Measured: **4936 corpus words, 29 distinct — 100% decoded, 100% exact round-trip, no
`.word` fallback.** A strided sweep of ~877k words across the defined field space of
all 28 opcodes round-trips exactly, with one correct exception (`TSTZ`/`TSTN` with
predicate 3..7, which has no encoding — only p0/p1/p2 exist). `pds-gen --selftest`
rebuilds three captured programs **byte for byte**, data-segment interleave included;
the `dma` shape differs from its capture in exactly one dead field, where the driver
left a stale `SRC2=24` in the DOUTD word.

`pds_opcode_provenance()` carries the verified/header-only split in the code, and
`pds-dis -V` labels every word — so a caller can never silently rely on an encoding
that was read from a header but never seen on hardware.

**Two corrections to the `pdsdis_pds2.c` prototype**, both cases where it was wrong:
`MUL` sources are **16-bit halves**, not dwords (`ir0.l`, `ds1[0].l` — confirmed by
`MUL_SRC1_IR0L/IR0H`, `SRC1_DS0_LIMIT=0x7f`, and the DDK's own `src>>1` + `.l`/`.h`),
and it discards the stale `SRC2` field in `07030223`, so it cannot round-trip that
word. A decoder defect was also found and fixed during verification: `SHL`/`SHR`
SRCSEL is bits `[23:22]`, not shift 23 — the wrong shift made all 228 shift words
undecodable.

Also recorded rather than guessed: `DOUTU` word 0 bits `[3:0] = 0xc` in every
capture are **undocumented for SGX535** — the `!USE_UNLIMITED_PHASES` branch defines
only COFF`[7:4]` and EXE`[18:8]`.

Three questions stay open and are marked as such in the README: the **BRA target
base** (both corpus instances live in heap-scanned segments with no state descriptor,
so no data-segment size is known — `pds-as` resolves labels code-segment-relative as
a documented assembler *convention*, not a hardware claim); **`MOVS` bit 4**
(undefined on SGX535, zero in every capture, surfaced as a `u4` operand so it
survives round-trip); and the **`ds0`/`ds1` bank size** (header says `PERBANKSIZE=64`,
`TEMPSTART=48`, consistent with observed `ds0[48..51]` writes but not verified on
silicon).

**The decisive evidence was multi-texture.** One texture emits one `07042364`; two
emit a second `07084364` with SRC1 and SRC2 both incremented, resolving to the
second texture's state block at a different address and size (`6c01f01f` 32x32 vs
`6c00f00f` 16x16). That single diff simultaneously proves the SRC fields, the
swizzle encoding and the row-8 `ds0`/`ds1` mapping.

Corroborating details: `DOUTU`'s source decodes with `ITERATORSDEPENDENCY` (bit 19)
set iff varyings are iterated and `TEXTUREDEPENDENCY` (bit 20) set iff a texture is
bound — a single-bit difference between `0x0008102c` and `0x0018102c`. The count of
*distinct* swizzle sources per instruction equals the documented payload length of
its port. The vertex-fetch idiom decodes coherently as
`mul ds1[48], ir0, ds1[0]` (index x stride) then
`movsa doutd, ds0[0], ds0[1], ds1[48]` (auto-increment DMA) then `movs doutu`.

**Independent cross-check:** the SGX540 `pds_init` binary from the sgx540-reversing
project decodes as `mov32 ds1[48], ds0[2]` / `movs doutu, ...` / `halt` — exactly
"copy the patched microkernel address into scratch, launch the USE task, halt",
matching that project's own README description of the file.

Descriptor addresses are relative to **PDS base 0x20000000** (`PSB_MEM_PDS_START`),
not the BO's GPU address. Two descriptor forms exist: the 3-dword form for pixel
programs, and a VDM stream form in the parameter buffer for vertex programs.

**Still open:** the 20-odd instructions the driver never emits are documented but
unexercised; the BRA target base (code-segment-relative in observation, but whether
the hardware counts from `EUR_CR_PDS_EXEC_BASE` is unresolved); `MOVS` bit 4, always
0 here; and the `ds0`/`ds1` register-file size (writes to `ds1[48]` observed, far
beyond the loaded segment).

A working SGX535 PDS disassembler with data-segment resolution is at
`/root/gma500/pdsdis_pds2.c` on the target.

## 6. Gap list for a real GL driver

Ordered by how much is missing, not by GL spec order.

| Feature | State | What is needed |
| --- | --- | --- |
| Buffer/memory management | **done** | — |
| Submission, fencing, sync | **done** | — |
| Scene setup | **done** | — |
| Shader compilation | **feasible now** | wire GLSL→USSE via the toolchain. Binding mechanism resolved: the vertex record defines the varyings, the fragment `DOUTI` selects one with `useissue`, and the register map is measured (`pa0` colour, `pa1` texture). Samplers resolved: the shader is never told, a `sampler2D` on unit *u* reads `pa[1+u]`, measured on a two-unit frame — see `work/attrib-binding/` |
| Vertex data | **done** | arbitrary counts need the primitive encoding |
| Textures | **done** | sampler + size/format words, mipmaps (twiddled, packed), up to 3 units verified |
| Clear | **done** | via the LIMM clear shader |
| Viewport / render size | **complete** | 16 heap dwords + `0x410`; verified 128 to 640. The per-draw viewport group is inert on the emit path |
| Depth / stencil | **done** | full register map, all funcs and ops swept, predictively validated |
| Blending | **done** | enable in heap bit 25; factors/equation fully decoded in the pixel shader |
| Primitive types, index buffers | **done** | 28-byte draw-block array + terminator; driver does all primitive assembly |
| Multiple draw calls per frame | **done** | one 28-byte block per state break, +7 relocs each |
| FBO / render-to-texture | **done** | RT descriptor at heap 0x000-0x003; FBO frame is a single submission |
| PDS programs | **done** | full ISA decoded, assembler/disassembler/generator, and 26 of 28 opcodes executed on hardware with their results read back |
| Multi-context, preemption | **documented** | two hardware scene contexts (fixed in silicon), a free list with reuse and `SETUP_ONLY` fast path, and a high-priority raster queue. **There is no preemption of a running task** — see `gl-re/scene-management.md` §3 |

---

## 7. How to close the gaps

The method that produced everything above, and it keeps working:

1. **Differential capture.** `test/drmcap.c` records every buffer, command stream
   and relocation of a real frame. Change exactly one thing in a GL client, capture
   again, diff. This yielded the tile-count register (4 runs), the texture-enable
   correlation (3 modes), and the entire vertex format (2 runs, 5 changed bytes in
   7.5 MB).
2. **Prove each increment in the freestanding renderer.** `test/drmquad.c` replaces
   replayed bytes with generated ones one category at a time; if it still renders,
   the decode is right. Command streams, relocations, textures, vertices and all 16
   shaders have gone through this.
3. **Use the vendor toolchain as an oracle for shaders** rather than reversing the
   compiler — it targets SGX535 rev 1.2.1 exactly.
4. **Bound searches with the kernel's deny-list** — only 104 registers can matter.

Remaining work — all residual, none blocking:

- **PDS instructions — closed.** What this entry used to describe as the
  blocking problem is solved. The obstacle was real: a write performed from
  inside a PDS program is not visible to the `DOUT*` operands of that same
  program, and `mov32` — a *verified* opcode — behaved exactly like the
  header-only ones, so the obvious readout could not validate PDS ALU semantics
  either way.

  The reason is that data-store slots 0..47 are backed by the data segment and
  the sequencer re-reads them from memory. **Slots 48..63 are the register file
  and are observable.** Writing a result there and pointing the program's own
  `DOUTU` at it makes the frame the readout; `TSTZ`/`TSTN` plus a branch past the
  `DOUTU` turns that into a one-bit comparator, and shifting a chosen bit into
  the sign turns the comparator into a full 32-bit readout.

  **26 of the 28 opcodes now execute with their results read back**, including
  every one of the ten this entry previously listed as merely accepted. The
  arithmetic is verified, not just the encodings: exact 32-bit values for the
  whole logic group and a 16x16 `MUL`, carry and borrow propagation through
  `ADC`/`SBC` in both directions, and shift magnitudes pinned rather than
  bracketed. `BRA`'s target base is settled — an absolute dword index from the
  start of the code segment, which is what `pds-as` already assumed — and the
  `ds0`/`ds1` register file is confirmed to reach at least slot 61, supporting
  the header's `PERBANKSIZE = 64`. Stages 0, 1 and 2 of
  `tools/baremetal/sgxtri` have all run on hardware.

  Two opcodes are **not** claimed, and both are traps for anyone emitting PDS
  code: `MOV128` moves 64 bits rather than 128 as `pds-as` encodes it, and
  `MOVSA` is not a `MOVS` with the same operands. `if0` and `if1` never fire in
  a freestanding frame although the corpus uses `if0` 116 times. See
  [`work/pds-datastore-reader/`](work/pds-datastore-reader/README.md) and
  `tools/isa-pds/README.md`.

- **Texture pixel formats** — ten codes are now exercised on hardware
  (`gl-re/textures.md` §10.1). The **linear-surface pitch field question is
  closed: there is no pitch field**, the hardware derives the row stride as
  `ALIGN(w,32)` from the width alone, demonstrated on hardware in
  `gl-re/textures.md` §6.1. **All texture items in this list are now closed.**
- **Presence-mask bits 13, 15 and 16-31** — resolved structurally rather than by
  probing, and **corrected since**: the stream is **16 bits wide, not 15 and not
  32**. `emit_mte_state` has a bit-15 arm with its own staging word at
  `ctx+0x141a8`, making the struct exactly 34 dwords, proven three independent
  ways. Bits 16-31 have no staging words behind them at all.

  Bits 13 and 15 have slots but **can never be set**: the mask has exactly two
  writers, and only bits 0-5 ever change. Bit 13's differ arm is an `assert(0)`,
  and bit 15's de-duplication arm is a copy-paste bug that compares bit 14's word
  and clears bit 14's flag — latent, since it is unreachable. What they would
  mean to the silicon is not answerable from `psb_dri.so`; it needs the DDK MTE
  header. See `work/gl-re-followup/`.

  Probing these from our side is not informative by construction. The bit
  declares *"this group's words follow in the block"* — it is a delta mask, so
  what it really says is "this group changed and is being re-sent" — and setting
  one without appending the matching words does not reveal its meaning. It makes
  the hardware read the following group's data as if it were this one. Learning
  what bit 13 gates would need the group's size and contents, which is exactly
  what the bit is supposed to tell you. Recorded as **not determinable this way**
  rather than merely untested.
- ~~**Texture format codes 0x0d, 0x14-0x16, 0x1c-0x1d**~~ **driven on hardware.**
  The format code is bits [28:24] of the texture state word; `drmquad -G <code>`
  writes it raw. `0x0d` is confirmed byte-reversed 8888 (free `GL_BGRA` uploads),
  and `0x1c`/`0x1d` are confirmed to do **YUV→RGB conversion in the texture
  unit**. The DXT block decoder is confirmed real: `0x14` consumes 8-byte
  blocks, `0x15`/`0x16` consume 16-byte blocks with the colour half second, and
  an alpha-consuming shader separates them: **`0x15` is DXT3, `0x16` is DXT5**.
  See `gl-re/textures.md` §10.1.
- ~~**The 3-instruction constant-as-alpha-destination blend fallback.**~~
  **CLOSED.** The programs were already in the `AL_*` captures; what was missing
  was an operand model for `SOP3`, which the probe work supplied. It is four
  instructions — `mov r0, pa0` / `mov r2, sa1` / `SOP3` for RGB / `SOP3` for
  alpha — with the blend constant in `sa1` and the framebuffer read back through
  `o0`. Decode and the factor→select correspondence in
  [`work/blendfb/`](work/blendfb/README.md). ~~SOPWM select codes 4/5~~ **CLOSED**: they
  are not unreachable encodings, they are **invalid** ones — Imagination's
  decoder returns `invalid_sopwm_sel1`/`sel2` for both. The select field is
  3 bits with six legal values (`zero`, `asat`, `s1`, `s1a`, `s2`, `s2a`) and the
  combine fields are fully enumerated (`add`/`sub`/`min`/`max`). See
  [`work/sop3probe/`](work/sop3probe/README.md).
- ~~**The 0x11 group's first-source bank field**, and the "operands not
  modelled" list generally.~~ **CLOSED — all fourteen.** The 0x11 source-1 bank
  is `w0[31:30]` (`r`/`o`/`pa`/`sa`), shared with SOP2 and SOPWM. Beyond that,
  bit-flip probing mapped IMA8, ADIF, BILIN, FIRV, FIRH, DOT3, DOT4, FPMA and
  the sampler family. Structurally: **the four `SMP*` opcodes are one
  instruction** with a 2-bit LOD mode orthogonal to a 2-bit dimension;
  ADIF/BILIN/FIRV share group 0x16; DOT3/DOT4 share group 0x18. Full field
  tables and probe files in [`work/sop3probe/`](work/sop3probe/README.md).
- ~~**Whether the viewport group is consumed by any path at all**~~ **CLOSED.**
  It is consumed by the **hardware TCL path**, which had never been exercised
  when that note was written. Captured proof: for the same textured quad, the
  vertex buffer at buffer 5 `+0x45800` holds `12.8 … 115.2` on the software path
  — screen space, because the CPU applied the viewport as `EMIT_4F_VIEWPORT` —
  and `-0.8 … +0.8` on the hardware path, i.e. NDC, with the GPU left to
  transform. `(1±0.8)/2 × 128` is exactly `12.8`/`115.2`. Atom 12 (`0x2BE59`),
  the only writer of the hardware viewport floats, early-outs at `0x2BE79` when
  `*g_hwtnl == 0`, which is why the group looked inert. See
  `work/tcl-capture/README.md`.
- **Multiple colour attachments and texture arrays.**

None of these prevents writing a driver: every path a GL/GLES implementation
actually takes is decoded, and the remaining items are either alternative encodings
of already-decoded fields or features this Mesa cannot express.

---

## 8. What this implies for a GL / GLES driver

The findings constrain the driver's shape more than a register list suggests.

### The driver does primitive assembly and transform

Vertices reach the hardware as **screen pixels**, already transformed, clipped and
triangulated: quads, strips and fans all become indexed independent triangle lists,
and a quad crossing the viewport is clipped in software with its texture
coordinates rewritten. So:

- **GLES 1.1** — the fixed-function pipeline (modelview/projection, lighting, fog)
  is the driver's job on the CPU or in a generated vertex program. There is no
  matrix state in the command stream.
- **GLES 2.0 / GL 2.x** — the `emitvtx` USSE programs *are* the vertex shaders. A
  GLSL ES compiler must target USSE and emit into 32-byte slots; the `mov.repeatN
  o0, pa0 ; emitvtx` shape shows outputs are written to `o#` then emitted. The
  toolchain in `tools/` already compiles GLSL to USSE for this exact core, so this
  is wiring rather than research.

### State is a display list, not a register file

Only ~104 SGX registers are writable and the command streams are almost constant.
Nearly all GL state is **data in the heap** — a chain of `[pointer][tag|count]`
blocks with a variable-length register list per draw. A driver therefore:

- emits one 28-byte draw block per *state break*, not per `glDraw*` call (Mesa
  merges same-state draws; the hardware never sees the difference);
- keeps a per-draw state block (stride 0x60) and patches only what changed;
- must respect that **the state list is variable-length with a presence mask** —
  inserting stencil shifts everything after it, so state must be emitted
  positionally, not at fixed offsets.

### Some pipeline state is compiled, not programmed

Blending factors and equations exist only inside the pixel program; the heap holds
just an enable bit. Constant-colour blending takes a different instruction
sequence again. Practical consequence: **the blend state is part of the shader
key.** A driver must include blend factors/equation in whatever hashes its
compiled-shader cache, exactly as a modern Mesa driver does for lowered
fixed-function state.

The same is true of the clear colour, which is a `LIMM` immediate in a generated
program (21-bit immediate — wider constants need a second instruction).

### Kernel-side is free

Buffer management, fencing, scene allocation and — importantly — **USE code base
register allocation** are all handled by the GPL kernel driver. The driver emits
`USE_OFFSET`/`USE_REG` relocation triplets and the kernel assigns
`USE_CODE_BASE0..15`. That removes a whole class of resource management.

### Practical ordering for a Mesa/Gallium port

1. Kernel winsys (done — see §1) and a scene/buffer allocator.
2. Draw-block and heap-state emission (done — §3).
3. GLSL to USSE via the existing toolchain, with blend state in the shader key.
4. Texture upload paths for the formats in §3, then mipmaps and units.
5. Leave PDS replaying a known-good program until §5 is decoded.

## 9. Reference implementation

`work/uniform-abi/demo-hw.sh` — the shortest complete path through the stack:
a GLSL shader compiled to SGX535, its literal pool uploaded to the secondary
attribute bank by a secondary PDS program, and the constant read back off the
rendered frame. One command, and it exercises the compiler, the assembler, the
PDS binding words and the hardware in sequence.

`test/drmquad.c` — freestanding, libc + libdl only, no GL/X11/libdrm at link time,
no capture files at runtime. Generates vertices, textures, all four command
streams, the relocation tables and all 16 USSE programs; obtains a scene from the
kernel; submits TA + rasteriser; reads back and optionally displays in an X window.
Renders textured quads and Gouraud triangles, static or rotating, verified on
screen against the physical framebuffer.

The 1185 bytes of undecoded parameter-buffer structure it still embeds are exactly
the work item in §6 row 1.

## 10. Open defect: some scenes are black until a full-grid render has happened

At the default 800x600 canvas on a clean boot, most of glmark2 renders. Seven
of ten standard scenes produce output - build, texture, blinn-phong-inf,
pulsar, desktop, conditionals and function - as does glxgears at 800x600 (its
three gears come out with red 25318, green 33643, blue 117618) and every 2D X
client. Three do not: `shading:shading=gouraud`, `bump` and `effect2d`.

The two failures are different things:

- **`bump` is black at every size**, 1279x720 as well as 800x600, so it is a
  scene defect of its own and nothing to do with the canvas.
- **`shading:gouraud` is black only as the first work after a power cycle.**
  Once a render whose tile grid is at least the screen's has completed, it
  renders at 800x600 too (blue 69499). Smaller renders do not confer this even
  when they themselves succeed - build and texture both render at 800x600 and
  gouraud stays black after them.

That reframes the "small windows are black" rule recorded earlier, which was
measured only with gouraud and generalised too far: the size threshold is on
whatever first unlocks the device, not on each client.

While it is black the frame still reaches the buffer. With
`SGX_FORCE_CLEAR=0xff0000` the target comes out 81% red with the red dipping
exactly where the model is - the ISP background object paints the complement of
the geometry, so the primitives were binned and depth-resolved and only their
shaded colour is missing. `sgx_dpm_watch=1` confirms the tiler bins (60 live
region records).

Note that glmark2's shading scene is legitimately blue: `light-basic.vert`
computes `diffuse * MaterialDiffuse.rgb` with the material substituted as a
literal constant, so a model of `(0,0,N)` values is correct output. Build and
shading share `light-basic.vert`/`.frag`; what differs is the constants glmark2
folds in, and the compiled USSE accordingly.

### What the vendor does, checked against the decode

- `xpsb_sgx_initialize`: our one-time init writes the same registers with the
  same values - `BIF_CTRL2 0xc07c`, `DPM_LIMIT_A 0x5188200`, `DPM_THRESH_A
  0x44`, `DPM_THRESH_B 0x0c`, `USE_CTRL`, `TSP_CTRL 0x7c000`, `ALLOC_MODE 0`,
  `MTE_CTRL 0`.
- `xpsb_scene_info`: `sgx_scene_info()` is a line-for-line port, including the
  `pow2 x pow2` region array and `cookie[7]`.
- `emit_scene_setup`: same five registers from the same cookie words, same
  region base.
- Fire flags: the vendor's clean/dirty/setup-only branches match ours.

Three structural differences remain, none yet implemented:

1. The vendor keeps a **pool of scenes per drawable** and cycles `cur_scene`;
   we keep one scene per file.
2. It assigns the two hardware scene contexts **LRU per scene**, so a scene
   keeps its context; we pin one per file (the server takes 0, clients 1).
3. It **frees and reallocates** a scene when its size changes, and re-runs the
   INIT `ta_mem_load` whenever `force_ta_mem_load` is set - the handshake is
   not once-per-boot by design there.

### What is actually missing: the shaded colour, not the frame

Forcing the clear colour (`SGX_FORCE_CLEAR=0xff0000`) shows the frame does
reach the buffer. A "black" 800x600 gouraud client comes out 81% red, and the
red dips exactly where the sphere is - the ISP background object paints the
complement of the geometry, so the primitives were binned, depth-resolved and
masked the background. What never arrives is their shaded colour; those pixels
keep whatever the buffer held.

It is scene-dependent as well as size-dependent. At 800x600 from a clean boot,
in the same locked state:

| scene | result |
|---|---|
| `shading:shading=gouraud` | geometry masks the background, no colour |
| `shading:shading=blinn-phong-inf` | renders |
| `build` | renders |

The same scene at 1279x720 renders, and the frame configuration is identical
either way - `ntex 1 nissue 0 pri_pds 12 nset 1 hwtcl 0` - and identical again
between gouraud and build, so the attribute plumbing is not what separates
them. No draw is refused for the primitive budget in either case, and the
`vs: 45 primary attributes is past the bank` message both print is the
hardware-TCL path declining, after which both use the draw module.

The failing pixels are genuinely zero, not merely dark: the dumped target is a
single colour, `(0,0,0)`. Note that glmark2's shading scene is legitimately
blue - `light-basic.vert` computes `diffuse * MaterialDiffuse.rgb` and the
scene's material is blue - so a sphere of `(0,0,N)` values is correct output,
not a channel being lost.

### Everything comparable is identical

For the same 800x600 gouraud frame, rendering off-screen and black on-screen:

- the submitted frame is byte-identical (`SGX_DUMP_CMD=1`) - TA stream,
  TA-raster stream, every buffer address and size, and the scene cookie;
- the iterator configuration is identical: `ntex 1 nissue 0 pri_pds 12 nset 1`;
- **after** the raster fire every macro-tile, extent and base register holds the
  client's own correct values in both cases - `0208 0701c01c`, `0210 00025031`,
  `0214 00000230` (560), `021c`/`0408 40804000`, `0248 0025731f`,
  `0410 00320026` (50x38 tiles). Before the fire they hold whatever the server's
  frame left, but the fire overwrites them, so that is not the defect;
- the scene's region array holds the same 60 records at the same indices, and
  the parameter pages they point at do not overlap the server's at all
  (client 0x81044de0-0x81044ecb against X 0x810603b0-0x81060bc7);
- the kick preamble matches the vendor's decode - `TA_FLUSH`, `TA_FLUSH2`,
  `USE_CTRL | 0x10000000`, with the BIF flush on the tiler kick only.

The parameter pages' **contents** match too. Sampling sixteen dwords at the
block a region record names, both cases carry the same state sequence
(`02001040 30070004 0c001034 3f800000 ffffffff`) surrounded by float vertex
data - `3f800000`, `3f64c3dd`, `3ed21190` and so on. Nothing about the frame,
its addresses, its registers, its region records or its parameter data differs
between a render that shows its geometry and one that does not.

### Excluded by measurement

A full register-file diff (0x0000-0x0ffc, skipping the event-status window)
between the locked and unlocked states on one boot shows **no configuration
register differs** - only live counters and the DPM allocation pointers, which
move every frame.

Also excluded, each implemented and reverted: padding the kernel scene cookie
to the screen grid; pinning `TA_REGION_BASE` device wide; a one-time
full-screen warm-up frame (it submits, and a clear-only frame does not unlock);
the hardware scene context (forcing every file onto context 0 changes nothing);
depth (`SGX_NO_DEPTH=1` on a full-grid client still unlocks); page flipping
(`Option "PageFlip" "false"`, and 1279x720 - composited, not flipped - renders);
a drain window after end-of-render (2 ms changes nothing); the DPM budget and
the once-per-boot DPM load, which takes only a page count; and the target
stride, which is 800 in both the rendering and the black case.

Further attempts measured null and were reverted: arming every USE code base
register rather than only the ones a file claimed, in case a frame reached into
another client's code heap through one nobody armed - it renders unchanged and
raises no fault, so no frame names an unclaimed register; and deriving the
captured `0x0a64` constant from the target width as `w * 16 - 1`, which is
exactly `0x4fff` for the captured 1280-wide frame but collapses the FB path to
0.3% clear coverage with stalls, so that register is a constant and a 256-wide
target is happy with it.

Two more: arming every entry of the
BIF directory list rather than the two `psb_mmu.c` names, in case a requestor
translated through a slot no one wrote; and padding a small target's scene to
the screen's tile grid, which produced a broken window and two stalls.

Implementing the vendor's scene model - a pool of scenes cycled per file, the
two hardware contexts assigned LRU per scene, and a scene reallocated when its
size changes - does **not** fix it either, though it is what psb_scene.c and
psb_schedule.c do and it handles concurrent clients cleanly (two at once, zero
stalls and zero faults).

The client's own frame is not the cause: under `SGX_DUMP_CMD=1` the TA stream,
the TA-raster stream, every buffer address and size and the whole scene cookie
are byte-identical between an 800x600 client that renders off-screen and one
that is black on-screen. `sgx_dpm_watch=1` shows the black client's tiler does
bin (60 live dwords).

`sgx_mmu_arm()` invalidates on every switch, page directories and page tables
are per-file, and bindings are per-file, so one client cannot disturb another's
mappings. Adding the BIF data-cache flush that `psb_mmu_flush()` does alongside
`INVALDC` is kept as a faithfulness fix but changes nothing here.

### Reproducibility

The failure is deterministic: five consecutive 800x600 runs on one boot are all
black, and a failing run never unlocks the device. That matters because several
apparent fixes during investigation did not replicate - moving the window
off-screen appeared once to make the client render (non-black 0 to 11515) and
then failed to reproduce twice, once from a clean boot. Treat any claimed fix
as unproven until it survives repeated trials and a power cycle.

Both dimensions bound it, not one: 800x720 (grid 50x45, full height) and
1279x600 (grid 80x38, full width) are both black, so the client's extent has to
reach the screen's in x and y together.

Instrument notes: `/dev/fb0` is not X's live scanout - a steelblue root reads
back black through it; use the X GetImage probe (`/root/wbuck x y w h`). And
coverage counts from glmark2 move with frame timing: pure CPU load with no
second GPU client raises an 800x600 run from 9550 to 16846, so a coverage
change is not evidence of cross-client interference.

Diagnostics for continuing this: `SGX_FORCE_CLEAR=0xrrggbb` overrides the clear
colour, which is what separated "the frame never lands" from "only the shaded
colour is missing" and should be the first thing reached for; `sgx_regdump=1`
dumps the register file once; `sgx_pte_watch=1` prints each file's page
directory and the target's PTE; and `SGX_DUMP_CMD=1` dumps one settled frame
with its iterator configuration.

## 11. Performance: the vertex path is the cost

Measured at 800x600 on an idle machine (load 0.18), with the frame-split fix in:

| client | FPS | frame time |
|---|---|---|
| glxgears | 31.5 | 32 ms |
| pulsar | 34 | 30 ms |
| build (7k triangles) | 1 | 1726 ms |
| shading blinn-phong-inf | 1 | 3245 ms |

Geometry-heavy scenes are two orders of magnitude off the fill-bound ones
because **hardware transform never runs**. `sgx_pipe_compile_vs()` refuses a
program whose uniforms do not fit the 32-deep primary attribute bank, and
glmark2's vertex shaders need 45, so every scene falls back to the draw module
and transforms on the CPU.

Routing those uniforms elsewhere lifts it a long way:

| build:use-vbo=false | FPS | frame time |
|---|---|---|
| software TNL (default) | 1 | 1726 ms |
| `SGX_HWTCL=1` alone | 1 | 1724 ms (still refused, still software) |
| `SGX_HWTCL=1 SGX_VTX_SA=1` | 1 | 1367 ms |
| `SGX_HWTCL=1 SGX_VTX_LIMM=1` | **16** | **65 ms** |

Twenty-six times on build, and seven times on blinn-phong-inf (1 to 7 FPS).
It cannot be turned on yet: the colours come out wrong - the shading scene,
which is blue, renders red under it - and build covers fewer pixels than the
software path. So the win is real and the vertex path needs its correctness
closed before it can be taken.

### The heap corruption, and what it was costing

`sgx_vbuf_gather_room()` sized its buffer at a hard-coded 44 bytes a vertex - a
record without a coordinate set - while `sgx_vbuf_draw_elements()` expanded at
`v->vertex_size`, which is 48 when a fragment program is handed a varying as a
coordinate set. Four bytes past the buffer for every vertex.

AddressSanitizer named it exactly: a 48-byte write at the end of a 528-byte
region. It is now sized from the record. What it was costing, measured on a
clean boot before and after:

| | before | after |
|---|---|---|
| glmark2 clients aborting in a sweep | 3 | 0 |
| X surviving a sweep | no | yes |
| stalls / MMU faults | 2 / 1 | 0 / 0 |

X loads the same libgallium for glamor, so the overrun corrupted the server's
heap as well - which is why X had been dying every few client cycles and making
everything else hard to measure.

### Hardware transform: 26x, blocked on one colour swap

With `SGX_HWTCL=1 SGX_VTX_LIMM=1` the part runs the vertex program and build
goes from 1 FPS to 16 (1726 ms to 65 ms); blinn-phong-inf goes 1 to 7. The
geometry is right. What is wrong is the colour: the frame's iterator packs a
varying's floats into an 8888 dword with the first float in the low byte, which
an A8R8G8B8 target reads as blue. The draw module's record is written blue
first for exactly that reason (`sgx_pipe_vbuf.c`), and the hardware path writes
what the shader computed, so a blue model renders red.

The swap has to happen once, on the hardware path only - the software path
already compensates and must not be touched. Swapping the vertex program's
output at TGSI level does not reach the emitted code: immediates are
materialised into registers and the operands are addressed by MOE increments
rather than per-channel swizzles, so permuting either the swizzle or the
immediate values leaves the `fmad` that writes the output unchanged. Finding
where that permutation does land is what stands between this and defaulting to
hardware transform.

### Where hardware transform still goes wrong

With the pack order settled it is correct for some shaders and not others, at
800x600 against the software path:

| scene | hardware transform |
|---|---|
| texture | matches (152627 against 152955 covered) |
| pulsar | matches |
| build | sparser and saturated - 12561 covered against 42471, and 13378 pixels at 255 |
| shading blinn-phong-inf | wrong distribution - 72210 blue against 28586 |

The saturation says the lighting arithmetic is blowing up rather than the
geometry being dropped, which points at the matrix uniforms reaching the shader
wrong. Ruled out so far:

- the vertex data path - VBOs and client arrays give the same wrong result;
- stale uniforms - the output animates, so they are being updated;
- uniform truncation - `SGX_VTX_LIMM` skips the 18-dword cut, and no
  truncation is reported under it;
- draws being dropped - all 155 hardware draws return 0;
- the uniform-change fallback, which never triggers for these scenes.

That leaves how the literal uniforms are materialised: each instruction
re-materialises the uniforms it reads into three scratch quads
(`usse_cg.c:832`), recording a dword index the driver patches afterwards
(`sgx_hwtcl_patch_uniforms`). Anything past the supplied count patches as zero.

The pack order cannot be settled when a program is compiled. Keying it on
whether hardware transform was *asked for* reversed every fragment a context
that fell back had drawn - the feature suite caught it at 14 of 28, with the
wanted and got words byte-reversed (`bf4c40` against `404ec0`). Whether the
draw module or the part fed a frame is a per-frame decision, so the fragment
program has to be selectable per frame - two compiled variants, chosen at
flush - before the pack can follow it. Until then the pack stays on the draw
module's order, which is what every path that renders correctly today uses.

### Why it cannot be defaulted yet

Measured with everything else in place, at 800x600. Note first that a scene
"matching" the software path proves nothing unless it actually ran on the part -
`texture` and `desktop` and `effect2d` never engage it at all, so their match is
the draw module's:

| scene | hardware draws | result |
|---|---|---|
| texture, desktop, effect2d | 0 | never engages |
| pulsar | 6 | close, animated so hard to call |
| build | many | sparse - 12576 covered against 42469 |
| blinn-phong-inf | many | 3313 against 58634 |
| function | 295 | **entirely black** |

Three separate gaps, each a defined piece of work:

- shaders with a **second vertex attribute** render wrong. build and
  blinn-phong-inf both carry position and normal, and their lighting is what
  comes out wrong, which reads as sparse because a grey model going dark falls
  under a black threshold;
- **gl_FragCoord is not fed on that path**. It is fed from the vertex record the
  draw module writes, and the hardware path builds its own record, so `function`
  draws nothing;
- the **pixel pack cannot be chosen statically**, proved above: keying it on
  whether hardware transform was asked for reverses every fragment a context
  that falls back draws.

Turning it on today would take back scenes that render correctly now, so it
stays opt-in until those are closed. What it is worth when they are: 26 times
on build.

Defaulting it was tried rather than assumed. With `c->hwtcl` on unless asked
otherwise - so the part runs any shader that fits its bank and
`sgx_pipe_compile_vs()` refuses the rest - a clean boot gives:

| | default off | default on |
|---|---|---|
| FB path, feature suite | 56.2%, 28 of 28 | 56.2%, 28 of 28 |
| X's root fill | steelblue | **black** |
| glmark2 at 800x600 | 10 of 10 | 9 of 10 (`function` black) |

The server's own 2D shaders are small enough to fit, so they are exactly the
ones that engage it, and they render wrong. That is the answer to whether it
can be defaulted where possible: not today, and the thing it breaks first is
the desktop.

Until that is settled hardware transform stays opt-in: defaulting it would take
build and blinn-phong-inf with it, and the pack order is chosen per context
from whether the part runs the vertex program, so a context that fell back at
run time would carry the wrong pack.

Two other things the profiling turned up:

- The `texture` scene dies with `malloc(): invalid size (unsorted)`, a heap
  corruption in the client, both with and without hardware transform. That is
  what the `Aborted` and `Segmentation fault` exits during a scene sweep are.
- `shading:gouraud`, which is black under the draw module at 800x600, **does
  render under hardware transform** (wrongly coloured, but drawn). Whatever
  makes it black is on the draw-module path, not in the frame the kernel sees.

## 11b. What glmark2 still needs: gl_FragCoord

At 800x600 on a clean boot eight of ten standard scenes render. The two that do
not, `conditionals` and `function`, are the two whose fragment shader computes
its colour from `gl_FragCoord`:

    vec2 FragCoord = gl_FragCoord.xy;
    float d = fract(FragCoord.x * FragCoord.y * 0.0001);
    gl_FragColor = vec4(d, d, d, 1.0);

Nothing supplies it on the Mesa path. The GLSL front-end in tools/usse-cc binds
`gl_FragCoord` as an ordinary input attribute (`glsl/lower.c:480`), which leaves
the driver to fill it; through nir_to_tgsi the fragment program declares an
input with POSITION semantic and the driver treats it as a varying the vertex
program never wrote, so it reads zero and `d` with it. Both scenes draw - one
element, position only, and the draws return 0 - they just draw black.

Lowering it is the way in: the vertex epilogue already computes the window
position for OUT[0], so a copy of it in a spare varying, with the fragment
program's POSITION input renamed to that varying, is `gl_FragCoord`. What makes
it more than a rewrite is that the two stages are compiled apart and would have
to agree on which varying carries it, and the record has four slots.

## 12. Where a frame's time goes

Timed in the kernel around the two fires (`sgx_timing=1`), drawing 32x32 fills
one flush at a time with `xdmg`:

| target | setup | tiler | render |
|---|---|---|---|
| the 1280x720 screen pixmap | 85 us | 1000 us | **9481 us** |
| a 256x256 off-screen pixmap | 21 us | 119 us | **451 us** |

A frame costs about 10.5 ms whatever it draws - 16x16, 32x32 and 128x128 fills
all land within 2% of each other, and only a 512x512 fill adds anything
(13.3 ms). The render pass is 85% of it, and that pass is the wait for
end-of-render, not the kick.

What it scales with is the **target**, not the damage. Fourteen times the
surface costs twenty-one times the render. Holding the tiler and the ISP to the
scissor does reach the hardware - registers 0x040c and 0x0410 read back as a
4x4 tile window during a small fill, with the background object in load-back
mode - and changes the time by about 3%, which is noise. Narrowing the render
chunk's copy of the range as well changes nothing either.

Ruled out as the fixed cost: the per-frame ISP reset in `sgx_fire_raster()`
(skipping it is within noise and the feature suite still passes 28 of 28), and
the scanout being mapped `SGX_PTE_CACHED` where GEM pages are mapped uncached
(5%).

Both passes scale with the scene, and the scene is built from the target: the
tiler goes 119 us to 1000 us and the render 451 us to 9481 us for the same
drawing when the target grows from 256x256 to 1280x720. Nothing that narrows
the *work within* that scene moves it - the tile range in either chunk (3%),
the pixel extent at 0x0248 (8%), the load-back, the depth buffer, the ISP reset
and the scanout's cached mapping were each measured and are each noise.

So the lever for X is not the damaged area within a full-screen scene. It is
the scene itself: glamor binds every operation to the whole screen pixmap, and
a frame costs what its target costs.

### Building the frame for the damage rectangle

That is what the driver now does. The first draw carrying a scissor fixes the
rectangle for the frame; the geometry is moved into it as the vertex record is
written; and the scene handed to the kernel, the pixel extent, the tile range
and the target and depth addresses all follow it. A frame that clears keeps the
whole surface, because a clear has to cover what it was asked for, and so does
one whose draws want different rectangles - the geometry already written was
moved into the first.

| | per fill | setup | tiler | render |
|---|---|---|---|---|
| whole surface | 11.76 ms | 86 us | 973 us | 10198 us |
| damage rectangle | **0.694 ms** | 30 us | 72 us | **191 us** |

Seventeen times, and the render pass fifty. What that is worth end to end
depends on the workload: glxgears in a 320x240 window goes from 67.8 to 74.3
frames a second, and `xrate` does not move at all, because those are bound by
the client and by round trips rather than by the frame. It is the submit cost
that fell.

Correctness on a clean boot with it in: the FB path at 56.2%, the feature suite
at 28 of 28, glxgears right at 640x480+137+93, xterm rendering, seven glmark2
scenes rendering, X surviving a sweep, and no stalls or faults.

## 13. Hardware TCL: where the vertex position stops being right

The one goal item still unmet is defaulting to hardware TCL. Nothing here
changes the default - it stays off - but the defect is now reproducible
without X, and most of the candidate causes are eliminated rather than
suspected.

### The feature suite never exercised it

`SGX_HWTCL=1 sgx-egl-feat` reports 28 of 28, and that number says nothing
about the hardware path: `sgx_hwtcl_can()` refuses a draw whose vertex shader
has no uniforms, and none of the 28 cases has any. The suite engaged the
hardware path zero times. Three cases now do:

| case | shape |
|---|---|
| `pixfan` | one vec2 attribute in pixel coordinates, a vec4 uniform mapping them to clip space, triangle fan - what glamor's solid fill is |
| `ndcfan` | the same fan with the transform already done, so the uniform only tints |
| `ndcstrip` | `ndcfan`'s geometry as a triangle strip |
| `mat4fan` | the same through a mat4 uniform, the shape `SGX_HWTCL_FIXED` needs |
| `ndczw` | a vec4 attribute whose z and w the shader never reads |
| `tri3` | one bare triangle, no fan or strip expansion |
| `winfan` | corners already in window coordinates, for `SGX_VS_NOVP` |
| `twoquad` | two flat quads, to place the written pixels without interpolation |

All three pass on the default path and fail on the hardware path. They are the
first coverage this driver has had of the compiled vertex program running on
the part.

### What the failure looks like

`ndcfan` draws the clip-space rectangle through `glViewport(8, 4, 32, 16)`, so
the scale is 16 by 8 and the translate 24 by 12, and the box has to come out
8,4..39,19. The hardware path draws a clean filled rectangle at 24,4..31,15 -
axis aligned, both triangles present, wrong size and wrong place. The same
happens for a strip, so it is not the primitive.

### What has been ruled out, each by a measurement

- **The record.** `0 0 0 1 | 0 0 0 0 | 16 24 8 12 0.5 0.5` - the positions and
  the viewport the hardware is handed are exactly right.
- **The uniform values.** `0.03125 -1 0.03125 -1` for a 64-wide target is
  2/W and -1: what glamor asks for.
- **How the uniforms travel.** DMA, LIMM literals and in-record copies all
  produce the identical wrong picture, so delivery is not it.
- **The perspective divide.** `SGX_VS_NODIV` drops it - a no-op when w is one,
  which it is here - and the picture does not change.
- **The viewport registers.** Replacing `pa8`..`pa13` with immediates of the
  same values changes nothing, so the epilogue's reads are not it.
- **The primitive corner mapping.** Fan and strip fail identically.
- **The compiled epilogue.** It disassembles to `fmad o0, r0, pa8, pa9`,
  `fmad o1, r1, pa10, pa11`, `fmad o2, r2, pa12, pa13` - the pairs the record
  holds, in the right order.

- **The MTE's record-dword field.** `XPSB_HEAP_STATE_G10` bits [28:24] are
  never written on the hardware path - `xpsb_heap_set_ntex()` sizes the fetch
  and nothing else, so that field keeps the template's eleven while a compiled
  program with no varyings emits four. Swept through 4, 8, 11, 12, 14 and 16
  from `ctx_build_frame()`, where the write certainly runs: everything from 8
  up is identical to the default and 4 renders nothing. It is not what the
  tiler is reading. (The first attempt at this sweep was written into
  `ctx_emit_samplers()`, which returns before it for a program that samples
  nothing and reads no varying - so that sweep never ran at all.)
- **A second launch of the program.** `SGX_VTX_ONE_LAUNCH` halts the draw
  record's program after the fetch; the picture does not change, so the shader
  was only being launched once. `SGX_TA_HALT` binds a program that does
  nothing and then nothing renders at all, which says the launch comes from
  the input-state record's DOUTU.
- **Which bank the uniforms land in.** `SGX_TA_PA_UNI` aims that DMA at the
  primary bank instead; no change.

### It is not a misread of correct vertices

`SGX_TEST_SCALE` shrinks the rectangle and changes nothing else. The software
path follows it exactly - 8,4..39,19 at 1.0, 16,8..31,15 at 0.5, 20,10..27,13
at 0.25. The hardware path draws its wrong 8 by 12 box at 1.0 and **nothing at
all** at 0.5 and 0.25. An affine misreading of correct vertices would shrink
with the input; vanishing means the vertex stream itself is being read wrong,
not the transform applied to it.

### It is the frame, not the vertex program

`mat4fan` draws the same rectangle through a `mat4` uniform, which is the shape
`SGX_HWTCL_FIXED` needs: that swaps the compiled program for the built-in
transform, the one `sgxtri` renders correctly with, and folds the viewport into
its matrix - `16 0 0 24 | 0 8 0 12 | ...` for the same viewport, which is right.
It draws **the identical wrong box**, 24,4..31,15.

So the compiled vertex program is not at fault. Every hardware-path draw lands
in the same place whatever program runs, whichever primitive it is, and whether
the shader works in pixel space or clip space. What is wrong is the frame the
hardware path builds around the program.

Two of that frame's differences from a working one are now measured:

- **The record's width.** `SGX_VTX_NTEX` narrows it from the two-set 14-dword
  shape to the one-set 11-dword shape the built-in transform can run on, since
  that one reads its viewport out of the matrix rather than the record. Nothing
  renders at all, so the wide record is not simply misconfigured.
- **The draw record's granule count.** It was generated with `ntex` 1 - an
  11-dword vertex - while `xpsb_heap_set_ntex()` sized the fetch at 14. The two
  now agree, which is right on principle, but it changes nothing on its own.

### The program runs, and everything the CPU writes is right

Two things settle what is not wrong. `SGX_TEST_XF` shifts the rectangle
through the uniform the vertex program adds; the hardware picture moves with
it, so the program runs and its uniform reaches it. And a dword-level dump of
the frame as it is kicked - `SGX_DUMP_FRAME` - shows the heap, the vertex DMA
control and stride, the draw record and the vertex and index data all exactly
right:

    vtx 0000 -1   -1   0    1
    vtx 0004  0    0   0    0
    vtx 0008 32   32  32   32
    vtx 000c  0.5  0.5

against a 56-byte fetch, `XPSB_DMA_CTL(14)` = `81a0000d`, and a draw record
naming three indices. Diffed against the software path's frame, all 42
differing dwords are accounted for by the wider record and the uniform DMA -
there is no unexplained word.

Three more candidates fall:

- **Which program the record names.** Binding every hardware-path record to a
  copy of the vertex PDS program aimed at the installed transform produces a
  byte-identical picture, so the frame's own program was already reaching it.
- **The fragment side.** It was being built from a fixed two-unit shape
  instead of from the bound fragment program, which left the fragment task's
  texture dependency set for issues its program never asks for. That is now
  driven by the program on both paths and the fetch re-sized afterwards for
  the wider record - correct, and no change to the picture.
- **A stall or a fault.** The kernel log is clean across a hardware-path
  frame.

### What the wrong picture actually looks like

Not a displaced rectangle. It is built of **8-pixel-wide vertical blocks**, and
for the bare triangle they sit at x 0, 16 and 32 - 16 apart, half a tile wide -
each covering a different band of rows. Shrinking the geometry collapses it
fast: the full-screen fan gives two 8 by 64 stripes, at three quarters one 8 by
8 block, at half nothing at all.

So the tiler is receiving the primitive and placing fragments, but into the
wrong parts of the wrong tiles.

### Against sgxtri, which does render

`tools/baremetal/sgxtri` renders a hardware-transformed triangle correctly and
`xpsb_frame_set_ntex()` shows what a change of record width has to carry with
it. Comparing the two, point by point, the driver already does: the two-set
14-dword record, the built-in transform installed at `USSE+0x280`, the uniform
DMA to `pa14`, the row-major matrix with the viewport folded in, and - checked
here, in `sgx_context.c` - the three USE relocations retargeted from
`XPSB_USSE_VTX_OFF` to `SGX_HWTCL_USSE_OFF`, without which the pass-through
would run instead.

Four differences were tried and none of them is it:

- **Describing the record to the tiler.** `ctx_emit_samplers()` returns early
  when nothing is sampled and no varying is read, so on these programs the
  tiler keeps the template's one-set 11-dword description while the fetch is
  14. Letting the hardware path through and describing the real two-set shape
  gives `g10 0e001800`, `g14 0000001b` - 14 dwords, two three-float sets - and
  the picture gets *worse*, 128 covered rather than 1024. sgxtri leaves that
  field at 11 as well, which is what its program emits.
- **Sizing only the fetch.** Replacing `xpsb_heap_set_ntex(heap, 2)` with
  `sgx_hwtcl_set_record()` so the record's width stops dragging the fragment
  side to two texture units renders nothing at all: the primary PDS rebuild is
  load-bearing.
- **The second unit's descriptor.** sgxtri writes one before going to two
  units and the driver never does. Writing it changes nothing.
- **The secondary PDS.** `frame_write_sec_pds()` forces a program at two
  units; the driver binds one whenever the fragment program has uniforms,
  which these do.

### Small primitives are exact; large ones lose three quarters of their pixels

`SGX_VS_NOVP` drops the viewport epilogue, so a caller that already writes
window coordinates drives the hardware path as a pass-through - what the
software path feeds the tiler. Driven that way:

- An **8 by 8 quad at the origin renders pixel-perfect**, and repeats: 64, 64,
  64 across runs.
- A full-height quad **8 pixels wide covers 512 of 512**, exactly.
- A full-surface quad covers about a quarter to two thirds, and **the same run
  repeated gives 1664, then 2048, then 2688**.

So the record, the fetch, the program, the uniforms, the tiler, the ISP, the
fragment task and the write all work - a small primitive comes out right, with
the right colour, and `glColorMask` on it is honoured. What fails is large
primitives, non-deterministically, with **nothing in the kernel log**: no
fault, no out-of-memory recovery, no stall.

### The pattern: eight columns written of every thirty-two

At the reference surface size the picture is exact and repeatable. A
full-surface quad at 640x400 covers **64000 of 256000**, three runs running,
and a 500 ms sleep after `glFinish` changes nothing - so it is not the
readback racing the render. Row 200 reads:

    ########........................########........................

Eight columns written, twenty-four skipped, period thirty-two, identical on
every row. The arithmetic closes exactly: 640/32 = 20 blocks, 20 x 8 x 400 =
64000. At 64x64 the same pattern gives 2 x 8 x 64 = 1024, which is what the
fan reports.

The period is an absolute 32 pixels at every surface width tried - 16, 32, 48,
64, 128 and 640. So the destination advances 32 pixels for every 8 it writes,
in each row independently; a wrong row stride would shear the picture instead,
and it does not.

Some 64x64 runs did vary - the same configuration giving 1664, 2048 and 2688 -
which is why an intermediate revision of this section retracted the pattern
altogether. That retraction went too far: the pattern holds and the arithmetic
confirms it at two surface sizes. The variation is GPU state drifting across
back-to-back runs, the same hazard the DPM note describes, and measurements
here have to be taken close to a boot to be worth anything.

### What the suite with SGX_HWTCL=1 does *not* show

Running the whole suite with `SGX_HWTCL=1` gives 25 passed, 12 failed, and it
is tempting to read the 25 as hardware-TCL frames whose draws merely fell back
- which would place the defect in the draw rather than the frame. **It does not
show that.** `sgx_pipe_draw_vbo()` does not only refuse the draw when
`sgx_hwtcl_can()` says no; it calls `sgx_set_hwtcl(&c->ctx, 0)` and puts the
whole frame back to the narrow record. Checked directly: `t_solid` under
`SGX_HWTCL=1` prints `bind vs: on the part` but never reaches
`ctx_upload_vs()`, so no hardware-TCL frame is built at all.

The 25 that pass are ordinary software frames. Nothing about the hardware-TCL
frame's clear, raster setup or pixel back end follows from them, and an
earlier revision of this section that claimed otherwise is wrong. This is the
same trap as the suite never engaging the path in the first place: a pass that
measured something other than what it looked like.

### The primary PDS matches too, and the register footprint is not it

Dumped post-relocation from both sides at `heap+0x340`, the primary PDS data
segment agrees on every word that is not a consequence of running different
programs. Two apparent differences went the same way as the rest:

- **The second texture unit's descriptor.** The reference bakes two pairs into
  the program (`0x348/0x34c` and `0x350/0x354`); the driver had one and zeros,
  because it binds no texture and `heap_set_pri_pds()` bakes in whatever the
  heap's unit slots hold. Filling the second pair in makes the dump match and
  changes the picture not at all.
- **`0x344`**, `a0000000` against `0`. Bits [31:27] are a temporary count: 20,
  which is exactly what the fragment program uses (`r16..r19`). The reference's
  fragment program uses none.

That second one suggested the combined register footprint - the reference runs
0 vertex and 0 fragment temporaries, the driver 12 and 20. `mat4flat` takes
that away: a mat4 vertex uniform so `SGX_HWTCL_FIXED` can swap in the built-in
transform, and a constant fragment colour so neither program needs a
temporary. It still covers 1024 of 4096, twice running. The footprint is not
it either.

## 13b. The defect: a HALT written over the secondary PDS program

Three probes take the hardware transform out of the picture one piece at a
time while leaving the frame as the hardware path shapes it - the vertex task
on the frame's own pass-through, no transform installed, and the draw through
the draw module. With all three the frame differs from an ordinary software
frame only in what the hardware path does to the heap, and the steps can be
added back one at a time:

| frame | covered |
|---|---|
| plain software | **4096 of 4096** |
| \+ the wide fourteen-dword record | **4096 of 4096** |
| \+ the secondary PDS move | **1024 of 4096** |
| \+ the transform and its uniform DMA | 1024 of 4096 |
| \+ `ctx_upload_vs()` | 1024 of 4096 |

The wide record was never the problem. Splitting the secondary PDS move into
its two writes settles it: binding the secondary program at `heap+0x400`
renders 4096, and writing a bare `XPSB_PDS_HALT` at `heap+0x400` renders 1024.

**heap+0x400 already holds a real secondary PDS program.** Dumped with the
move suppressed:

    +0x400 20010600   the DOUTD's source, heap+0x600
    +0x404 80600003   its DMA control, four dwords
    +0x408 07030223   the DOUTD itself
    +0x40c af000000   its own HALT

`ctx_sec_pds()` builds it, and its DOUTD feeds the fragment task its
constants. The hardware path stamped a HALT over its first word, so the
fragment task started on a halt instruction, and three quarters of every
primitive's pixels were lost.

`sgxtri` writes that HALT because on bare metal nothing else is at `0x400`;
the driver inherited the write along with the rest of the recipe. The binding
is still needed - at two coordinate sets the primary PDS code runs to `0x394`
and would overwrite the null program the template keeps at `0x380` - so the
fix keeps the binding and drops the HALT.

### Hardware transform is now the default

Three things had to go with the fix before it could be turned on.

**A gate on what the part can actually do.** `sgx_pipe_settle_hwtcl()` decides
once, at either shader bind, whether this pair of programs suits the hardware
path, and both the frame and the per-draw test read that one decision. It
refuses a fragment program that reads anything interpolated -
`attribs.nset || nprimattr`, the second term because a program reading an
interpolated colour has no coordinate set of its own and slips past a test on
those alone - and `SGX_HWTCL_MAX_IN` is down to one attribute, because a draw
with a second one still comes out wrong and glmark2's `build` scene is the
case that shows it. Everything refused goes back through the draw module.

**No mid-frame switch.** Changing the record width rebuilds the frame, so
switching once a frame has geometry threw that geometry away - which is what
left every X client window black. Both fallback paths now flush first.

**Per-record uniform sets, on by default.** Without them a caller that changes
its uniforms inside a frame drops the whole context back to the draw module
mid-frame. `sgx_hwtcl_limm_uniforms()` compiles each uniform set into its own
copy of the program instead, and a uniform change opens a record rather than
abandoning the path.

| | before | with hardware transform by default |
|---|---|---|
| framebuffer clear coverage | 56.2% | 56.2% |
| feature cases | 39 of 39 | **38 of 39** |
| glmark2 `--validate` at 800x600 | Success 2 | **Success 2** - same scenes as softpipe |
| X root fill | correct | **correct** |
| xterm | correct | **correct** |
| glxgears at 640x480+137+93 | correct | **correct**, 46.6 and 50.9 FPS |

The one case that regresses is `twoquad`, two draws whose fragment uniforms
differ: the driver already opens a record per state change, and on the
hardware path the two still come out the last colour. `SGX_HWTCL=0` turns the
whole thing off.

### What the hardware path renders now

| | default path | `SGX_HWTCL=1` |
|---|---|---|
| feature cases | 39 of 39 | **34 of 39** |

Every case that exercises the hardware vertex program directly now passes:
`pixfan` and `mat4flat` at 4096 of 4096, `ndcfan`, `ndcstrip` and `mat4fan`
with the exact box, `tri3` at 256. What still fails under `SGX_HWTCL=1` is
varyings and texturing - `varying`, `twounits`, `discard`, `mat4tex` - which
is the gap section 13 opened with, and an ordinary feature gap rather than a
mystery.

### A second, separate gap: the scissor

The scissor is not applied on the hardware path at all - a full-surface draw
with `glScissor(32, 0, 32, 64)` still writes the block at x 0. It is not a
mystery: nothing in the reverse-engineered register set is a scissor, so the
driver applies it by clipping the geometry in `sgx_vbuf_scissor_tris()`, and
the hardware path does not go through the vbuf module. Hardware TCL needs its
own clip before it can be correct, independently of the write pattern above.

### The tiler bins identically; its primitive blocks do not

`sgx_regdump` dumps the region array and the parameter memory it points at,
but only for a scene the kernel has mapped - which an offscreen test frame is
not, so this has to be run under X against a glamor fill, with `SGX_NO_DAMAGE`
so both paths submit a whole surface.

The **region array is structurally identical**: 80 entries, the same tile
indices in the same order, differing only in the base address the lists sit
at. Whatever else is wrong, the tiler bins the primitives into the same tiles
on both paths.

The **primitive blocks differ**. The header dword's low half is `0701` on the
software path and `0b02` on the hardware one, and the vertex data behind it is
laid out differently - the software path repeats a clean eight-dword pattern
(`0 0 1.0 1.0`, a packed colour, `0 0 1.0`), the hardware one a two-dword one
where every other dword is a float just under 1.0 and the dword between it is
large.

That is the first time this defect has been visible in the hardware's own
output rather than inferred from pixels. It is **not yet evidence of a bug**:
the two paths hand the tiler genuinely different vertex layouts, so different
packing is expected, and floats just under 1.0 are plausible normalised
coordinates for a fill near the right edge of a 1280-wide screen. What it
gives is a place to look with a known-good and known-bad pair in hand, which
is what decoding the block format needs.

### An eight-pixel-wide quad renders perfectly

Sweeping a full-height quad's width at x 0, with the pass-through epilogue:

| width | covered |
|---|---|
| 6 | 384 of 384 |
| 7 | 448 of 448 |
| 8 | **512 of 512** |
| 9 | 512 of 576 |
| 10, 12, 14, 16 | 512 of whatever is asked |

Up to eight pixels wide the hardware path is exact; past that it writes 512
pixels and no more, which is eight columns times the full height. That is not
a general law though - moving the same eight-wide quad along x gives 512 at
x 0, 256 at x 4, nothing at x 8, 128 at x 16 and nothing at x 32, so position
matters as much as width and neither a span-length clamp nor a fixed window
accounts for both. Sampling a single row is what made this look like a clean
law earlier; coverage over the whole surface does not support one.

### sgxtri renders hardware TCL on this machine - the recipe

`tools/baremetal/sgxtri` **does** render a hardware-transformed 1200-triangle
scene here, in 3.38 ms at 640x400. Getting there took three things, any one of
which missing looks like a lock-up:

1. **A fresh DPM.** The parameter heap load is once per boot, so sgxtri has to
   be the first thing to submit - reboot, unbind the framebuffer console,
   `rmmod gma500_gfx`, then run. Anything that rendered earlier, including the
   feature suite, takes the load and sgxtri then locks.
2. **`SGXTRI_HOLE=37000000:764d000`**, which matches `mem=880M`. This is
   correct and unchanged.
3. **`SGXTRI_PDS_RELOC_SEC=1`**, which moves the secondary null program out of
   the primary program's way after the relocations are applied. Without it the
   two-unit primary PDS grows over it and the frame is lost. This is what a
   first attempt missed, and the failure looked like a stale memory hole.

    for v in /sys/class/vtconsole/vtcon*/bind; do
        case "$(cat ${v%bind}name)" in *frame*) echo 0 > $v;; esac
    done
    rmmod gma500_gfx
    SGXTRI_HOLE=37000000:764d000 SGXTRI_NTEX=2 SGXTRI_PDS_RELOC_SEC=1 \
        ./sgxtri gears --hwtcl -G 3 -t 20 --offscreen -n 1 -S 1.7 \
        -o /root/g_hw.ppm --yes-i-can-power-cycle

A lock-up here recovered with `systemctl reboot -f`; no power cycle was
needed. `SGXTRI_HEAP_DUMP_LATE=<byte off>:<count>` then dumps up to 64 heap
dwords **after** the relocations - what the GPU actually ran.

### The driver's state block matches the working reference

`SGX_DUMP_STATE` reads the same words back after the submit, so both sides are
post-relocation:

| word | sgxtri, renders | driver, hardware path |
|---|---|---|
| `0x1147` state | `00004f41` | `00004f41` |
| `0x1149` secondary PDS | `00001040` | `00001040` |
| `0x114a` PDS control | `30030003` | `30070003` |
| `0x114b` PDS primary | `10001034` | `10001034` |
| `0x1153` record dwords | `0b001800` | `0b001800` |
| `0x1155` group 14 | `00000005` | `00000005` |

Only the secondary-attribute block count in `0x114a` differs, bits [19:18],
and forcing it to 0, 1 or 2 changes nothing. The `0x1148` ISP word differs
too and legitimately so - it is depth and blend state. The state block is not
where the difference lives.

### Reading the hardware back

`sgx_regdump` dumped either side of the same draw, twice per path, separates
the 23 registers that vary run to run from those that differ because of the
path. What is left is small: `0x0254` 7 against 6, and `0x0338` and `0x034c`
both 9 against 6. Those three are the next thing to identify - there is no
register map for them yet, which is what the next round has to build.

### One real fix along the way

The damage rectangle was being taken off the wrong coordinates. On the
software path slot 0 holds window coordinates, so subtracting the damage
origin from it is right; on the hardware path slot 0 holds a pre-transform
attribute and the transform happens on the part afterwards, so the origin has
to come off the viewport translate the vertex program applies last. It now
does - `SGX_HWTCL_VP_AO`, one name for the slot both sides use. With X on the
hardware path this took the glamor copy of a `glxgears` window from
`blue=67938` to `blue=75369` against the software path's `75366`.
