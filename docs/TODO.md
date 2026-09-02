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

## A. GL features still missing, where the hardware can do them

Everything this section used to list under texturing, blending, stipple,
sprites and the vertex semantics is done and measured; what follows is what
genuinely remains.

### Texturing

- **`GL_CLAMP_TO_BORDER` and the border colour.** The only wrap mode left.
  The part's border forms (`ADDRMODE_REPEATBDRMEM` 4, `CLAMPBDR` 5,
  `CLAMPBDRMEM` 6) read a border map laid out in front of the texture, which
  nothing in the vendor stack builds. The map is now built - square,
  power-of-two, twiddled, sampled textures only, filled from the sampler's
  `border_color` - behind `SGX_BORDER`, and its size is the DDK's table
  read as one prefix sum: `EURASIA_TAG_BORDERMAP_OFFSET_<n>x<n>` is where
  the face for size *n* starts and that face is 8*n* texels, so the map is
  48 + 16*n*, not the 48 + 8*n* that stopped one face short of level 0's own
  border (`work/feat-texgaps`). What is still not established is which end
  of the map the unit is handed - `SGX_BORDER=1` and `=2` are the two
  readings - and what `CLAMPBDR`, the one form with no `MEM` suffix, clamps
  to without a map (`SGX_BORDER=fixed`). Nothing here has run on hardware,
  so the default is still clamp-to-edge and reported.
  `GL_MIRROR_CLAMP_TO_BORDER` has no address mode at all and keeps the
  mirror while losing the border.
- **PVRTC 2/4bpp - blocked upstream, not here.** Gallium carries no PVRTC
  pixel format at all, so there is nothing to map to; the hardware has it
  (codes 23 and 24). Doing it means Mesa core first.
- **Array textures are not missing, they are impossible**, and the entry
  that used to stand here was wrong to file them as a gap. `TEXTYPE`, DOUTT1
  [31:29], holds 2D, 3D, CEM, STRIDE and TILED on this core and nothing else
  (`sgxdefs.h:4558-4567`); no SGX core in the DDK defines an array texture
  type at all. There is no layer operand either - `SMP`'s coordinate count
  stops at `CDIM_UVS` and the fourth encoding is reserved (`:6332-6337`) -
  and this core has three texture control words, not the four that carry a
  linear `DEPTH` on later ones (`EURASIA_TAG_TEXTURE_STATE_SIZE` 3,
  `:5047-5053`). A volume is no substitute: its depth is log2 only
  (`SSIZE`, `:4730-4744`) and one filter serves all three axes
  (`:4391-4405`), so stopping the slice blend also gives up bilinear inside
  the layer. The vendor's own answer, in its D3D compiler and never in GL,
  is to emulate - the shader computes `TEX_BASE = ARRAY_BASE + ARRAY_INDEX *
  ELEMENT_SIZE` into the descriptor's address word before the sample
  (`usc2/icvt_core.c:3826-3844`), which forces dependent sampling
  (`regpack.c:5666-5675`) and per-instance mode (`icvt_core.c:5771-5777`).
  Refused explicitly now, at `is_format_supported`, at `resource_create` and
  in `max_texture_array_layers`. 1D, 3D and cube are done.
- **sRGB decodes, but still after the filter, on both paths.** The unit's
  decode is in and correct - DOUTT0 GAMMA, bit 27 (`sgxdefs.h:4344`), whose
  feature the DDK describes as "gamma correction is supported on texture
  reads" (`sgxfeaturedefs.h:44-46`, SGX535 has it at `:192`), and
  `sgx_gl_feat -t srgb` reads 128 where no decode reads 188. But the order
  the DDK's wording implies is **not what the part does**: measured twice on
  2026-09-02, `srgbdec` reads 28 with the bit and 29 with the program's
  decode, where decode-before-filter is 64. So the bit is a cheaper way to
  get the same answer, not a more correct one, and GL's order is still not
  reached. What would reach it is not established.
  The shader fallback (`SGX_SRGB_SHADER=1`) had two defects of its own,
  both now fixed: it refused a sample written straight to the output, which
  dropped the draw and rendered black, and its decode ran under a fragment
  output still marked a pass-through of the packed texel, which sent floats
  out as a dword and rendered white. The bit is claimed only for the two
  sRGB rows the unit unpacks as four unsigned bytes; any other sRGB format
  keeps the program's decode. Whether the bit spares alpha, as GL requires,
  is not stated by the DDK and is an experiment.
- **A one-byte texture two texels wide loses its second row** - see the open
  defects above; the vendor's own errata refuses regions under three texels.

### Rasterization / per-fragment

- **Native points and lines.** Behind `SGX_NATIVE_PRIM`, and still needing
  `SGX_NO_FRAME_STRIDE=1`. A width-one line goes to the ISP as a line and a
  point as a sprite; the sprite drew one pixel at every `gl_PointSize`, which
  was the vertex element list naming no element for the size dword, so the
  record kept the 1.0f the upload initialises it with - fixed in
  `work/feat-nativeprims/`, not yet run on hardware. What is left: a *wide*
  line never reaches the ISP at all, because `draw_wide_line_threshold()` is
  0.0f and Mesa widens anything but width one before the vbuf sees it, so
  `EURASIA_ISPA_PLWIDTH` is still unexercised; and the frame-stride knob has
  to go before either can be on by default. The default path still widens
  every point and line on the CPU, which is why core-font text is a triangle
  pair per glyph.
- **Occlusion queries.** The counter is there and unused - `VISTEST_RESULT`,
  `EUR_CR_ISP_VISTEST_CTRL`, and the per-object bits in ISP word B, which the
  state block now carries. No query entry point is implemented. This is the
  one remaining feature the block already has room for.
- **MSAA.** `EUR_CR_ISP_MULTISAMPLECTL` carries programmable sample positions
  and the vendor uses it; nothing here refers to it. `set_sample_mask` is a
  stub, so a mask of zero draws everything.
- **Render size cap** claims 4096 against the core's `RENDERSIZE_MAX` of
  2048 - a plausible over-claim, untested.

### Shaders / compiler

- **`gl_FragCoord` works.** The entry that used to stand here was a
  misattribution: the case it named, `pixfan`, is a triangle fan with
  pixel-unit vertex positions and a uniform colour, which exercises the
  vertex path and never mentions FragCoord, and its intermittent failures
  were the documented run-to-run alternation of the hardware transform path.
  Measured twice each on 2026-09-02: `pixfan`, `ndcfan`, `winfan`, `fan` and
  `alphafc` - the last of which samples with a coordinate derived from
  gl_FragCoord - all pass.
- **EFO selection is implemented and buys nothing yet**, which is the useful
  result. The encoder, the internal-register operands, the thread-switch rule
  and the `.nosched` discipline are all in and verified three ways: every form
  assembles bit-for-bit under the vendor's own `useasm`, Imagination's
  disassembler decodes 8220 of our instructions with 100% matched intent, and
  the vendor-output corpus goes from 156 of 313 words modelled to **249, with
  none mismatched**. The formation pass is behind `SGX_EFO` and off by default.
  It saves two instructions in 1814 across the GLSL corpus and none at all in
  the driver's own fixed-function shaders. Of 22176 candidate pairs, the
  scheduling and encoding checks rejected **zero**; 98.5% were rejected for not
  being two single-iteration multiply-adds, because an EFO's second result
  lands in one internal register that no repeat steps and this backend emits
  vector instructions under MOE repeats.
- **The size gap is the MOE, not the missing EFOs.** Measured over the same 38
  shaders, our output is 743 instructions against Imagination's 313 - but 238
  of ours (32%) are `smlsi` against 14 of theirs (4.5%), so discounting MOE
  setup the arithmetic ratio is **1.69x, not the 2.4x this entry used to
  claim**, and on the shaders the vendor fills with EFOs we are at or below
  parity: 30 against 32 on phong, 17 against 27 on skinning. The ranked work is
  MOE churn first, then copy propagation of the 391 `mov`s, then FDDP - not
  more fusion.
- **Unexplained, carried forward:** a `mov` from the constant bank in a
  fragment program lost every frame once while fragment multiply-adds read the
  same bank fine; live-range splitting miscompiles branchy shaders and stays
  behind `SGX_SPLIT`.

### Hardware transform

All three of these are implemented in `work/feat-hwtcl-gaps/` and **have not
run on the part**; its `TESTPLAN.md` is the run that decides them, and every
case there is run twice because this path alternates.

- **A fixed-function colour still stops the tiler.** Two causes are now on the
  table and the test plan's step 1 separates them, a 2x2 of
  `SGX_FF_COLOUR_PACKED` against `SGX_DMS_KEEP`.
  `FIX_HW_BRN_25211` is on this revision's list (`sgxerrata.h:785`) and its
  whole workaround is to stop using the MTE's base colour: the vertex colour
  goes through a texture coordinate slot, clamped to [0,1]
  (`fftnlgles.c:900-975`, `usegles.c:2077-2118`, `codegen.c:1369-1446`). That
  is now what a colour pass-through compiles to, and the guard in
  `sgx_pipe_settle_hwtcl()` is gone. But the same programs - no uniforms, no
  samplers, no literal pool - are also the only ones that kept the captured
  pixel task sizes, and 24 blocks claims 384 attribute registers where the
  quarter this part allows is 232: the pixel task can never be allocated, the
  render makes no progress, and the core times out with no MMU fault, which
  is the symptom exactly. The routing raises the per-pixel cost from two
  registers to five, so it needs the computed word to fit at all.
  Still not done, and the next thing if both fail: clearing
  `EURASIA_MTE_BASE` outright, which moves the record's fixed part from eight
  floats to four and follows through `sgx_pipe_vbuf.c`'s three `off = 8`
  sites. The VDM's `EURASIA_VDM_FLATSHADE` is not written either; the DOUTI
  `FLATSHADE` field is, which is what a routed colour needs for flat shading.
- **A sampled set is two floats now**, declared `TEXDIM_UV` with the
  projection taken from the RHW plane as the vendor does
  (`usegles.c:2209-2219`). Beyond the float a vertex, it removes a divisor the
  hardware-transform path never filled - there no CPU stage writes the record,
  so the third float held whatever the varying's `.z` was and the TAG divided
  by it. It does **not** raise the three-set ceiling: that is
  `xpsb_pds_issues_fit()` - the primary PDS program lives in the heap's
  `0x340`..`0x3a0` hole and the fourth issue does not fit its data segment, so
  raising `XPSB_NSET_MAX` alone changes nothing and the frame silently keeps
  the previous program's iterators. The TAG addresses TC0..TC9; the ceiling
  moves by relocating that program.
- **The pixel data-master word is computed for every program**, not only one
  with constants. The `SGX_DMS_CALC` gate cited the fragment-discard case,
  whose cause - `attribs.ntemps` read before codegen had run - was fixed in
  the same commit that added the gate. `SGX_DMS_KEEP=1` inherits the
  capture's. `SECATTRSIZE` is still `ctx_sec_pds()`'s field and a program with
  no secondary program does not set it.

## B. Hardware blocks entirely unused

The 2D core is no longer on this list: it has a validated kernel submit path,
a winsys builder and engine-backed copies and fills, measured at 420 MB/s
against 36 MB/s over the CPU's write-combining mapping. What it still lacks is
use for small work - copies under 256 bytes stay on the CPU deliberately, and
core-font glyphs are below that.

- **MSVDX/VXD video decode.** The firmware upload path is open source; the
  per-frame programming is not started.
- **Two hardware scene contexts.** The part multiplexes scenes; we serialise
  the whole device per submit. This is the multi-client and throughput
  ceiling, and the reason a whole-core wait is the only tool available for
  buffer hazards.
- **SPM mask-plane accumulation.** We do out-of-memory recovery, not the
  mask-accumulated partial renders the ukernel performs; `spm.asm` is the
  specification and the ukernel builds but is not shippable.
- **F16 attribute and varying formats**, which halve iteration bandwidth.
- **The damage rectangle.** Built, off by default, worth twenty times on small
  fills; a rectangle whose origin is not 0,0 draws its content offset by that
  origin, and the surface address is what is not being moved.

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
