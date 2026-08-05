# What a full OpenGL driver for GMA500 / SGX535 needs

Consolidated reference: everything established so far, and precisely what is still
missing. Written against a working freestanding renderer (`test/drmquad.c`), so the
"known" column means *demonstrated on hardware*, not inferred.

Copyright (C) 2026 René Rebe <rene@exactco.de>

Companion documents: `BINARY-STACK-INVENTORY.md` (what is proprietary),
`upstream/SOURCES.md` (open sources), `upstream/USSE-ISA.md` (shader ISA),
`test/DRM-TRACE.md` (kernel interface observed), `test/DRM-3D.md` (the renderer),
`tools/README.md` (shader toolchain).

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

Unknown: primitive type/count encoding, state blocks, region headers. A quad can be
degenerated into a triangle by collapsing two vertices, which is how the current
renderer draws triangles without knowing the primitive encoding.

---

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

## 5. PDS — **unknown**

The Programmable Data Sequencer is a separate processor that feeds the USSE. It has
its own ISA, no public documentation, and no disassembler. `PSB_RELOC_OP_PDS_OFFSET`
and `PSB_CR_PDS_EXEC_BASE` exist, and `DRM_PSB_MEM_PDS` is a memory class, but the
instruction format is unreversed. The current renderer replays PDS bytes.

This is the single hardest remaining item.

---

## 6. Gap list for a real GL driver

Ordered by how much is missing, not by GL spec order.

| Feature | State | What is needed |
| --- | --- | --- |
| Buffer/memory management | **done** | — |
| Submission, fencing, sync | **done** | — |
| Scene setup | **done** | — |
| Shader compilation | **feasible now** | wire GLSL→USSE via the toolchain; recover attribute binding |
| Vertex data | **done** | arbitrary counts need the primitive encoding |
| Textures | partial | only 64×64 RGBA level 0 proven; need formats, sizes, tiling/swizzle, filtering, wrap modes, mipmaps, multi-unit |
| Clear | **done** | via the LIMM clear shader |
| Viewport / render size | partial | `0x410` known; other size-dependent state is constant-carried |
| Depth / stencil | unknown | buffer exists (`0x484`-`0x490`); test/compare/write state unlocated |
| Blending | unknown | not exercised |
| Primitive types, index buffers | unknown | parameter-buffer encoding |
| Multiple draw calls per frame | unknown | display-list chaining |
| FBO / render-to-texture | unknown | render target is currently one fixed buffer |
| PDS programs | unknown | §5 |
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

Priority order for the next work:

1. **Primitive/state encoding in the parameter buffer** — unlocks arbitrary
   geometry, multiple draws, and is prerequisite for most GL state.
2. **Texture state** — formats and sizes are the most visible GL surface.
3. **Depth/stencil and blending** — needed before anything real renders correctly.
4. **PDS** — deferrable while replaying a working program, but blocks a truly
   independent driver.

---

## 8. Reference implementation

`test/drmquad.c` — freestanding, libc + libdl only, no GL/X11/libdrm at link time,
no capture files at runtime. Generates vertices, textures, all four command
streams, the relocation tables and all 16 USSE programs; obtains a scene from the
kernel; submits TA + rasteriser; reads back and optionally displays in an X window.
Renders textured quads and Gouraud triangles, static or rotating, verified on
screen against the physical framebuffer.

The 1185 bytes of undecoded parameter-buffer structure it still embeds are exactly
the work item in §6 row 1.
