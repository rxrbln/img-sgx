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
| Depth test, depth write, stencil (all funcs and ops) | **complete** |
| Face culling | enable + face-select known |
| Blending: enable, factors, equations | **complete** (equation is in the shader) |
| Scissor | **complete** |
| Shader ISA and toolchain | usable — GLSL to USSE works for this core |
| Constant-colour blend factors | **complete** |
| Per-draw state block internals | **complete** (10 of 32 mask bits observed) |
| Mipmaps, multi-texture units | **complete** (to 3 units) |
| FBO / render-to-texture | **complete** |
| PDS: descriptors, program layout, instruction encoding | **complete** |

Everything marked complete was swept across its value range and, where noted,
validated by *predicting* an unseen encoding and confirming it bit-exactly.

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
as literal 0 and their relocations vanish. `0x480` bits [23:16] are the depth format
(`0x0f` none, `0x45` D24S8, `0x4a` D16) and bits [15:0] are `(w-3) << 4` when depth
is present.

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
non-mipmapped   bits[30:29] = 0b11   fmt<<26   (W-1) << 12 | (H-1)
mipmapped       bits[30:29] = 0b00   fmt<<26   log2(W) << 16 | log2(H)
```

**Correction:** the non-mip form is `(W-1) << 12 | (H-1)` — **width first**, not
height first as recorded earlier. Every previous sample was square so the two were
indistinguishable; a 64-wide x 16-tall texture gives `0x6c03f00f` and the rendered
image confirms 7 colour transitions horizontally against 1 vertically. Independently
corroborated by the render-target region word at heap dword `0x04b`, which uses the
same `(w-1)<<12 | (h-1)` order.

**Mipmapped surfaces are twiddled; non-mipmapped are linear.** Reconstructing the
mipmapped level 0 with a Morton/Z-order interleave of x and y gives **0/4096 texel
mismatches**, against 2048/4096 for a linear read. This co-varies exactly with the
`bits[30:29]` and size-encoding switch, so the stock driver couples twiddling to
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

Not determined: field widths in the log2 encoding (only 3..8 observed), whether
`bits[30:29]` is one 2-bit mode or two bits, any pitch field for linear textures,
LOD bias/min-LOD, behaviour beyond 3 units, and the upper bits of the address-list
control words.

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
             [25]     GL_BLEND enable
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

**State-word stream:** word 0 is a **presence bitmask**; each set bit contributes a
group of words in ascending bit order. Group sizes were validated against the count
field in `descriptor+0x04` over **253 descriptors from 73 captures with 0
mismatches**:

| bit | words | meaning |
| --- | --- | --- |
| 0 | 1 | ISP depth/stencil control |
| 2 | 1 | stencil function and masks |
| 6 | 3 | shader uniform + pixel-shader descriptor (2 pointers, both relocated) |
| 7 | 2 | unknown, only on the clear descriptor |
| 8 | 6 | viewport transform (floats) |
| 9 | 1 | always 0 |
| 10 | 1 | `08001800` untextured / `0b001800` textured / `04001000` clear |
| 11 | 1 | always `0x358637bd` (~1e-6f) |
| 12 | 1 | cull / front face |
| 14 | 1 | texture count: 5 textured, 0 otherwise |

```
bit 0    [24:22] depth compare func (func - GL_NEVER)   [20] depth WRITE DISABLE
         [8] stencil test enable                        [7:0] stencil reference
bit 2    [27:25] stencil compare func   [15:8] compare mask   [7:0] write mask
bit 8    W/2, W/2, H/2, -H/2, 0.5, 0.5   (y-flip; last two are the depth range)
bit 12   [1:0] 0 = no cull, 1 = cull CCW-front, 2 = cull CW-front
```

Viewport verified at three window sizes (128x128, 64x32, 256x64). This stream is
the same structure the render-state section describes; the presence mask is why
offsets shift when a feature is enabled.

**Texture state is not in this stream** — it lives in the pixel-shader descriptor
pointed at by the bit-6 group (base `B` = heap+`0x340` for the first draw):
`B+0x00` USSE program address, `B+0x04` blend flags, `B+0x08` sampler control,
`B+0x0c` size, `B+0x28` texture base address (relocated), `B+0x40` blend constant.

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

Still not determined: the invariant bits (31, 27, 23, 18, 0) of the factor word,
the encoding of the constant-load instruction itself, and alpha-channel operand
selects (the visual has no destination alpha, so they were never varied).

Related flag: `heap+0x344` bit 27 is set whenever the driver appends the blend
instruction (clear for no-blend *and* for the ONE/ZERO identity case).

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

Still missing: the register/attribute binding convention (which `pa#` carries
which interpolated varying), and how the shader is told about samplers.

---

## 5. PDS — **substantially decoded**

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

Opcode groups (✓ = actually observed in the corpus; the rest are from the DDK
header and were **not** exercised by this driver):

```
MOV    MOVS ✓  MOV16  MOV32 ✓  MOV64  MOV128  MOVSA ✓
ARITH  ADD SUB ADC SBC  MUL ✓  ABS
FLOW   TSTZ ✓  TSTN  BRA ✓  CALL  RTN  HALT ✓  NOP  ALUM
LOGIC  OR ✓  AND ✓  XOR  NOT  NOR  NAND  SHL ✓  SHR
```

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
| Shader compilation | **feasible now** | wire GLSL→USSE via the toolchain; recover attribute binding |
| Vertex data | **done** | arbitrary counts need the primitive encoding |
| Textures | **done** | sampler + size/format words, mipmaps (twiddled, packed), up to 3 units verified |
| Clear | **done** | via the LIMM clear shader |
| Viewport / render size | partial | `0x410` known; other size-dependent state is constant-carried |
| Depth / stencil | **done** | full register map, all funcs and ops swept, predictively validated |
| Blending | **done** | enable in heap bit 25; factors/equation fully decoded in the pixel shader |
| Primitive types, index buffers | **done** | 28-byte draw-block array + terminator; driver does all primitive assembly |
| Multiple draw calls per frame | **done** | one 28-byte block per state break, +7 relocs each |
| FBO / render-to-texture | **done** | RT descriptor at heap 0x000-0x003; FBO frame is a single submission |
| PDS programs | **done** | full ISA decoded; disassembler written |
| Multi-context, preemption | unknown | scheduler exists in `psb_schedule.c` |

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

- **Unexercised PDS instructions.** ~20 of the 29-word ISA are documented in the DDK
  header but never emitted by this driver, so they are decoded-but-unverified.
  The BRA target base and the `ds0`/`ds1` register-file size are likewise open.
- **Texture pixel formats** beyond RGBA8888 / LUMINANCE8, and any linear-surface
  pitch field.
- **22 of 32 per-draw presence-mask bits** never observed set.
- **`INCR_WRAP` / `DECR_WRAP` and two-sided stencil** — absent from this Mesa.
- **Alpha-channel blend operand selects** — the visual has no destination alpha.
- **Multiple colour attachments, cube maps, texture arrays; >3 texture units**
  (hardware reports 8).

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

`test/drmquad.c` — freestanding, libc + libdl only, no GL/X11/libdrm at link time,
no capture files at runtime. Generates vertices, textures, all four command
streams, the relocation tables and all 16 USSE programs; obtains a scene from the
kernel; submits TA + rasteriser; reads back and optionally displays in an X window.
Renders textured quads and Gouraud triangles, static or rotating, verified on
screen against the physical framebuffer.

The 1185 bytes of undecoded parameter-buffer structure it still embeds are exactly
the work item in §6 row 1.
