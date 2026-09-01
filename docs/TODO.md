# What the driver does not do yet

*Rewritten against `f48075b`. Every entry below was re-checked in the source on
this date, not carried forward: the previous revision was written before 69
commits landed and nine of its entries had already been closed. Hardware
support is cited from the DDK (`gfx_linux_ddk`) where established, and a
measurement is cited only where one was taken.*

Copyright (C) 2026 René Rebe <rene@exactco.de>

## Closed since the last revision

Listed because the file claimed otherwise, and because two of them were closed
by finding out the answer rather than by writing code.

| What | Where |
|------|-------|
| Cube maps - the "biggest single API gap" | `6ad66d7` |
| Texture LOD bias and the maximum-level clamp | `adb93f4`, with `driver/test/sgx_egl_lod.c` |
| Anisotropic filtering | `251a9fb`, opt-in behind `SGX_ANISO` |
| Legacy `GL_CLAMP` and mirror-clamp wrap modes | `04a0a9e` |
| Fast alpha test - the punch-through pixel task | `bf35fed`, ioquake3 9.6 to 16.0 fps; scope corrected by `5ab9b01` |
| Derivatives, sin/cos, dp2, ssg | suite cases `deriv`, `trig`, `dp2`, `ssg` |
| Uniform arrays (indirect constant addressing) | suite case `uniarr` |
| Secondary attributes past `sa128` | `7bf8492` - spilled into the instruction stream as LIMM, so `LDLD`/`STLD` were not needed after all |
| DOUTI issue merging | `e5a2dc8` - **closed as not worth doing**: the vendor's combine rule copies only `EURASIA_DOUTI_TAG_MASK` and buys nothing on this part |

## A. GL features missing, where the hardware can do them

### Texturing

- **Mipmapping in practice** - the chain is built but the twiddled layout is
  not chosen for it. Measured: a ten-level twiddled 512x512 stalls the render
  outright, "did not finish" with `BIF_INT_STAT` 0 - an address wrong but still
  inside the buffer, so the MMU has nothing to report and the core never
  retires. The same scene linear validates. `SGX_TWIDDLE_MIPS` is the switch
  for whoever fixes the layout. This is the conformance blocker, not cube maps.
- **PVRTC 2/4bpp** - **blocked upstream, not in this driver.** Gallium has no
  PVRTC pixel format at all: `u_format_gen.h` carries ASTC, ETC, DXT and BPTC
  and zero PVRTC, so there is nothing for a driver to map to. The hardware has
  it (DDK `EURASIA_PDS_DOUTT1_TEXFORMAT_PVRT2BPP` = 23, `PVRT4BPP` = 24, in the
  non-543 branch, which is ours - cross-checked against our own enum, where
  YUY2 = 28 and UYVY = 29 match the same table). Doing it means adding the
  formats to Mesa core and `GL_IMG_texture_compression_pvrtc` plumbing first.
  Not the cheap win the previous revision called it.
- **`GL_CLAMP_TO_BORDER` and the border colour** - the one wrap mode `04a0a9e`
  did not add, because it needs a border map in memory rather than a wrap code.
- **Depth/shadow texture sampling** - depth formats still refused for sampler
  views.
- **3D, 1D and array textures** - no references in the driver at all; hardware
  support on the 535 uncertain, and the GLES DDK does not use it either.

### Rasterization / per-fragment

- **Native points and lines** - no longer a task to start: the patch exists
  (`work/hw-features/0005-*.patch`), was run on hardware, and **fails**.
  `c1f4af3` and `work/hw-features/NATIVE-PRIMS.md` record it - neither half
  works and each fails differently. A point reaches the ISP with the correct
  object type (`ISPA_OBJTYPE_SPRITEUV`, word A `0x71d18000`) and renders
  nothing. Until that is understood the suite's `points` failure stands, and
  every point and line is still widened into triangles on the CPU.
- **MSAA** - `EUR_CR_ISP_MULTISAMPLECTL` (0x4c8) carries programmable sample
  positions and the vendor uses it. Nothing in the driver refers to it.
- **Occlusion queries** - the part has the counter (`VISTEST_RESULT`, eight
  dwords; `EUR_CR_ISP_VISTEST_CTRL` at 0x494; per-object `ISPA_VISTEST`,
  `VISBOOL`, `VISREGHI`). The driver implements no query entry points at all,
  which `sgx_pipe.c:595` already says in as many words.
- **Two-sided stencil, INCR/DECR_WRAP** - partial. `sgx_isp_stencil_word()`
  sets bit 11 when `stencil[1]` is enabled, so the frame is told a second ISP
  set follows; the back-face set itself is not written. The op encoding for
  wrap is present (6 = INCR_WRAP, 7 = DECR_WRAP).
- **Blend gaps** - `set_blend_color` is still a literal stub, so
  constant-colour factors cannot work; separate alpha in the SOPWM path and
  `REVERSE_SUBTRACT` likewise. All are expressible with SOP2/SOP3 once the
  compiler selects them.

### Shaders / compiler

- **`gl_FragCoord`** partially wrong (the pixel-coordinate fan still fails);
  **`gl_FrontFacing`** has no lowering at all, and PSIZE, FOG and BCOLOR
  vertex semantics are absent.
- **EFO selection** - zero references in the backend. The fused MAC is about
  30% of vendor output; ours is roughly twice the size for the same shaders.

## B. Hardware blocks entirely unused

- **The 2D core** - blits, fills, ROPs. PowerVR, not Intel: it lives inside the
  SGX, reset by bit 1 of `EUR_CR_SOFT_RESET`, completion on bit 27 of
  `EUR_CR_EVENT_STATUS`, addresses translated by the SGX BIF/MMU under
  `EUR_CR_BIF_TWOD_REQ_BASE` - all of which this driver already touches. Its
  command stream is the `PSB_2D_*_BH` block-header format in `psb_reg.h`,
  documented twice over by the vendor DDX's blit emitters and `work/twod-*`.
  Known quirks: the 8-pixel blit defect splits on width *and* height, and 16bpp
  disagrees between 565 and 555.
- **MSVDX/VXD video decode** - the firmware upload path is open source, the
  per-frame programming is not started.
- **Two hardware scene contexts** - the part multiplexes scenes; we serialise
  the whole device per submit. The multi-client and throughput ceiling, and the
  reason a whole-core wait is the only tool available for buffer hazards
  (see the per-buffer busy flag wanted by `6563165`).
- **SPM mask-plane accumulation** - we do out-of-memory recovery, not the
  mask-accumulated partial renders the ukernel performs. `spm.asm` in the DDK
  is the specification; the ukernel itself is buildable but not shippable
  (`work/ukernel535/`).
- **F16 attribute and varying formats** (`TATEXFLOAT` per coordinate) - halves
  iteration bandwidth.
- **The damage rectangle** - built and off by default. Worth twenty times on
  small fills, but a rectangle whose origin is not 0,0 draws its content at
  pos minus that origin, so an xterm at +200+300 lands near the top-left.
  `SGX_DAMAGE=1` turns it on; the surface address is what is not being moved.

## Priorities, one take

**Mipmapping in practice** is now the conformance path on its own - cube maps
are done, and native points are blocked on a hardware question rather than on
effort. **Occlusion queries and MSAA** remain the capabilities nobody expects a
Poulsbo to have, and the occlusion counter is sitting there unused. **The 2D
core and the second scene context** are still the performance and architecture
frontier; the second context is also what would let the driver stop reaching
for a whole-core wait every time two buffers alias.
