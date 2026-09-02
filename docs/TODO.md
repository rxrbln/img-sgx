# What the driver does not do yet

*Rewritten against `1615b6d`. Every entry was re-checked in the source or on
the part on this date, not carried forward. Hardware support is cited from the
DDK (`gfx_linux_ddk`) where established; a measurement is cited only where one
was taken, and a reading that has not been measured says so.*

Copyright (C) 2026 René Rebe <rene@exactco.de>

Feature suite: **142 cases, 131 pass**, no stalls and no faults
(`driver/test/sgx_egl_feat.c`, one process per case). The desktop-GL suite is
`driver/test/sgx_gl_feat.c`, 7 of 8. Host suites are all green:
`make -C driver all`, `make -C tools/xpsb-open test`, `make -C tools/usse-cc
check`.

## Closed today

Beyond the five vendor audits and their fixes, all of these were found and
fixed against the part rather than by reading:

| What | Where |
|------|-------|
| The cull word was written once per frame, so a frame mixing cull faces rendered every record with the last draw's cull - ioquake3's normal case | `270ec04` |
| The state block was only ever carried to the MTE at fifteen dwords, so the cull group never arrived and no larger block could work | `09a768f` |
| A program with no coordinate set inherited the previous program's attribute configuration, punch-through issue included, and stalled the core | `f6fb4f1` |
| The no-alpha upload fill overwrote the top byte of every four-byte float texel | `5328937` |
| One rule for where a sampler's state block goes; the two definitions had drifted and the unit read zeros or a control word as an address | `b76c23c` |
| The half of a packed 16-bit texel is a byte offset, so the halves are at 0 and 2 - the vendor's encoder refuses anything else, and now ours does | `ee9e6dc` |
| A computed sample coordinate was packed to f16, which the unit ignores while reading texel (0,0); it now goes as f32 registers, two instructions cheaper | `1615b6d` |
| A released render target could keep no address at all, so a frame rendered into unmapped memory | `44f50cd` |
| A 2D fill was queued, reported done and never performed; Mesa has no fallback behind that entry point | `dd12359` |
| The 2D request base aliased the address the context binds render targets at | `fd5e0e2` |
| Volume textures: the record truncated a sampled set to two components, so the slice coordinate was never written | `bee1198` |
| Stencil, two-sided stencil, the stencil-only clear, depth bias on both paths, the colour-mask pass key | `80d14c1`, `3cca202`, `09a768f` |
| Blend: constant colour, separate equations in every combination, separate alpha under a write mask | `bc7f2b4` |
| The vendor's two mip-chain layouts, and generate_mipmap | `f163c69`..`cdb5687` |
| Point sprites, polygon stipple, gl_FrontFacing, PSIZE/FOG/BCOLOR | `feat-points` series |
| Shadow sampling, texture bias, ETC1, single and half float texel formats, 1D textures | `feat-sampling` series |
| The 2D blitter: a validated job ioctl, the winsys builder, engine-backed copies and fills, 420 MB/s against 36 MB/s over the CPU's write-combining mapping | `f79b06a`..`33cb5a3` |

## Open, with the evidence that localises each

- **A packed colour from a vertex attribute renders black.** Five cases
  (`tricol`, `packcol4`, `packcol2`, `packcollist`, `packcolone`,
  `packcolcalc`) and the third draw of `linestrip`. Dated to two commits two
  days apart that are each correct alone: `c01da8b` made a pass-through
  forward the packed dword, `0cd2838` then unpacked every packed input for
  the general case, so the tail forwards a float where the pixel back end
  reads four bytes. A fix is in hand at the time of writing.
- **A one-byte texture two texels wide loses its second row.** Widths 1 and 2
  fail, width 3 and up are correct, and two- and four-byte formats are correct
  at every width, so it is neither a pitch nor a byte-count rule. The vendor's
  own `FIX_HW_BRN_23054` refuses a region under three texels wide on this
  silicon. `narrowtex`, `lumrows`, `lumwidth`, `lumrowmap`.
- **The X primitives whose source is an off-screen pixmap draw black** when
  submits are deferred and the 2D block is available - and the block is never
  entered in that run (`0 call(s), 0 refused, 0 job(s) run`), so it is not the
  engine. What the availability changes is that both 2D entry points flush the
  frame before their refusals. A render then faults with its target unbound.
- **`gl_FrontFacing` under `glFrontFace(GL_CW)`**: the counter-clockwise quad
  renders black rather than the other colour, while the clockwise one is right.
  Black is "nothing drawn", so the suspect is the cull word or the flip
  predicate rather than the face bit.
- **The two composite cases** (`compvary`, `compa8v`): the mask reads one
  texel everywhere, which is the computed-coordinate defect and may be closed
  by `1615b6d`; and `compvary`'s blue is arithmetically impossible for its
  program, so a tile's worth of load-back did not return. That second half is
  a real load-back defect with a proof.
- **Volume textures** are withdrawn behind `SGX_TEX3D` and **half floats**
  render correctly; the volume gate can go once the cases are re-run.

## Done: the MTE state block layout

The block at heap `0x1147` is now laid out from its `EURASIA_TACTLPRES_*`
presence mask (`xpsb_heap_state_off()`, `xpsb_heap_state_set()`,
`xpsb_heap_set_isp()` in `tools/xpsb-open/xpsb_frame.c`); nothing indexes it
by a literal dword any more, and a block that outgrows the seventeen dwords
before its descriptor moves past it. On top of it, per draw record
(`work/feat-stateblock/`):

- **the stencil test** (ISP word C under CPRES), **two-sided stencil** (the
  back-face A/B/C set under 2SIDED, oriented by the vendor's winding rule),
  and **a stencil clear that keeps the depth** (a clearing object through the
  blitter: TAGWRITEDIS + DWRITEDIS + SREF + word C ALWAYS/REPLACE);
- **the depth bias** on the hardware path (word B `DBIASFACTOR` [24:20],
  `DBIASUNITS` [19:15], clamped -16..15 as `validate.c:3588-3601`);
  `sgx_hwtcl_can()` no longer refuses `offset_tri`;
- **the colour write mask's pass key** (word B `UPASSCTL` [7:4]). It is a
  pass-spawn key, not a mask: the vendor still masks in the program
  (`use.c:784`), so the SOPWM path stays as the mask. A mask of zero is
  TAGWRITEDIS.

Still owed in the same block: **the visibility test** (`ISPB` bit 3 + register
[2:0]) for occlusion queries, and the MTE cull planes (`CULLPLANE0-7`,
`CLIPMODE` [14:13]) for user clip planes under hardware transform, one group
over. None of it has run on hardware yet: `work/feat-stateblock/TESTPLAN.md`
names the first case to run.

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
- **Depth/shadow texture sampling** - `ARB_shadow` is advertised through
  Mesa's `texture_shadow_map` default and cannot be declined (it gates GL 1.4
  and glamor's 2.1), yet no depth view is samplable and the frontend has no
  shadow target. The part samples depth as raw F32 (code 18, the vendor's
  `DF32`); the compare is `nir_lower_tex_shadow` with the sampler's function
  as a shader key, plus an F32 texel path in the backend (every SMP result is
  unpacked as U8888 today). Two to three days with hardware.
- **`texture2D(s, uv, bias)` (TXB)** is refused and the draw skipped; the SMP
  has a LOD-bias mode. GLSL 1.20 core.
- **3D and array textures** - the 535 has `SGX_FEATURE_VOLUME_TEXTURES`
  (`TEXTYPE_3D`, `SSIZE` [15:12]); nothing in the driver refers to it. 1D is
  done (`b9afca7`).
- **Float, half, 16-bit and snorm texture formats** - the vendor shipped
  `OES_texture_float/half_float`; none of the rows exist here. **ETC1** (code
  27) is exposed by the vendor and, unlike PVRTC, has a Mesa pipe format
  (`PIPE_FORMAT_ETC1_RGB8`), so it is not blocked upstream.
- **`AL88` without `CHANREPLICATE`** - the vendor sets DOUTT0 bit 30 for
  A8L8 as well as the one-byte formats; we set it for one-byte only. A
  difference to test (`work/audit-state/TESTPLAN.md`), not yet a bug.
- **sRGB decode after filtering** (`sgx_srgb_decode()` converts the filtered
  texel); the part has `GAMMACORRECT_TEXTURES` and the DOUTT bit for it is not
  identified.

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
- **Stencil, two-sided stencil, depth bias, colour mask** - implemented on
  the state-block layout above; awaiting the hardware run in
  `work/feat-stateblock/TESTPLAN.md`.
- **Blend gaps** - `set_blend_color` is a stub, so constant-colour factors
  are refused (logged, drawn unblended); `blend_equation_separate` is claimed
  but MIN/MAX on one equation with ADD/SUB on the other, and SUB with
  REVERSE_SUBTRACT (`lo[14]`, the alpha-only reverse), draw unblended; the
  SOPWM (write-masked) path has one select pair, so `glBlendFuncSeparate`
  under a partial `glColorMask` approximates the alpha. All USSE-side.
- **`glPolygonStipple`** is a no-op (the draw module's pstipple stage is never
  installed); **point sprites** produce no `gl_PointCoord` on either path -
  `sgx_vbuf_widen_points()` copies one vertex to six corners and should write
  (s,t) per corner; **`set_sample_mask`** is a stub.
- **`GL_CLAMP_TO_BORDER`** and `MIRROR_CLAMP_TO_BORDER` clamp to the edge,
  now reported once; the part's border modes 4-6 need a border map
  (`EURASIA_TAG_BORDERMAP_*`) nothing in the vendor stack builds. `CLAMPBDR`
  (5, no `MEM` suffix) is a cheap experiment.
- **Render size cap** 4096 (`sgx_screen.c`) against `EURASIA_RENDERSIZE_MAX`
  2048 for this core - a plausible over-claim.

### Shaders / compiler

- **`gl_FragCoord`** partially wrong (the pixel-coordinate fan still fails);
  **`gl_FrontFacing`** has no lowering at all, and PSIZE, FOG and BCOLOR
  vertex semantics are absent.
- **EFO selection** - zero references in the backend. The fused MAC is about
  30% of vendor output; ours is roughly twice the size for the same shaders.
  Not a peephole: an EFO writes i0/i1, which are lost at every thread switch
  between instruction pairs, so it needs the vendor's `.nosched` discipline
  (`usc2/finalise.c:256`) and i-register liveness.
- **Unexplained** - a `mov r3, c52` in a fragment program lost every frame
  (`56e0c07`) while fragment MADs read c48/c52 fine; the "non-deterministic
  24-temp shader" was 10/10 on both drivers on 2026-09-02; BRN 27235 (vendor
  clamps vertex colour outputs to 2^-31 under a flag nothing sets) is
  speculative; live-range splitting stays off behind `SGX_SPLIT`.

### Hardware transform

- **A fixed-function colour still stops the tiler** - `623f15b` made the
  record's colour four floats as the MTE reads it, and the peer's `sgx_ff_quads`
  still loses 22 of 25 frames with `SGX_FF_COLOUR_HWTCL=1`; the guard in
  `sgx_pipe_settle_hwtcl()` stays. DDK lead: `FIX_HW_BRN_25211` is on the rev
  121 list and every workaround site is the vertex colour - the vendor routes
  it through a texcoord slot (`TEXDIM_UVST`, `TATEXFLOAT` 16-bit) and clamps
  it to [0,1] (`fftnlgles.c:901`, `lighting.c:2122`) under an app hint.
- **A sampled set could be two floats with `TEXPROJ_RHW`** as the vendor does
  (`usegles.c:2218`), instead of three with `TEXPROJ_T`; one float a vertex
  less per set. Speculative, worth one measured try now that the RHW plane is
  in the record.
- **The pixel DMS word for a program without constants** is still the
  captured one; computing it (`xpsb_pds_dms_word()`, now matching `dmscalc.c`)
  once failed the discard case and wants a measurement.

## B. Hardware blocks entirely unused

- **The 2D core** - blits, fills, ROPs; being prepared in `work/2d-blitter/`
  (kernel submit path, winsys stream builder, `resource_copy_region`). PowerVR,
  not Intel: it lives inside the SGX, reset by bit 1 of `EUR_CR_SOFT_RESET`, completion on bit 27 of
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

## Kernel, from the audit (no patch yet)

- **BRN 27251**: the vendor says this core should use `INVALDC`, not `FLUSH`
  (`sgxerrata.h:800`; the ukernel macro is INVALDC-only); the driver's own
  measurement said INVALDC alone let one client translate through another's
  tables. `sgx_bif_flush=0` is the experiment (`work/audit-kernel/TESTPLAN.md`).
- **`SGX_SCANOUT` is `DRM_RENDER_ALLOW`**: any local process can read and
  write the console framebuffer through the GPU. A policy decision.
- **One parameter heap for every client** (one DPM load per boot): a client's
  binned geometry is addressable by the next client's render.
- Reset order differs from `SGXReset` (BIF held in reset while the bases are
  zeroed); no `BIF_MEM_REQ_STAT` poll after INVALDC; `gem_new` truncates a
  u64 size on 32-bit; `gem_wait` does not validate its flags; `SGX_BO_SCANOUT`
  objects reserve GTT for life. `driver/kernel/sgx_drv.c` is stale (refuses
  `DEFER_WAIT`/`FENCE_OUT`, no SCANOUT/WAIT/OOM stream).

## Priorities, one take

**The state-block layout** is done and carries stencil, depth bias and the
colour mask's pass key; what it still owes is the visibility test for
occlusion queries, and the whole of it wants its first hardware run.
**Mipmapping in
practice** stays the texturing conformance path; native points are blocked on
a hardware question rather than on effort. **Occlusion queries and MSAA** remain the capabilities nobody expects a
Poulsbo to have, and the occlusion counter is sitting there unused. **The 2D
core and the second scene context** are still the performance and architecture
frontier; the second context is also what would let the driver stop reaching
for a whole-core wait every time two buffers alias.
