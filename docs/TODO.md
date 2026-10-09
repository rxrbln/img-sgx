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

## Open, found 2026-10-08 (booklet, `test/q3view.sh` fixed view)

- **`ddb3675` stalls the core in ioquake3 opengl2**: 34 stalls at the fixed
  view against 0 for `0c3df99`, the floor near the spawn magenta. It is the
  4 -> 11 fps change (fragment builds keyed by view swizzle); the cause is
  being looked for in `work/q3-perf/`.
- **Constant specialisation (`6d427c5`) loses a pickup and draws lines from
  the screen corner**; `SGX_NO_CSPEC=1` is 103 pixels off llvmpipe.
  `work/discard-twin/README.md`.
- **Punch-through stalls when every surface is punch-through**
  (`SGX_NO_KILLSPEC=1`): frames alternating TRANSPT and FASTPT records stall
  one time in five. Not reached with the twin on. Same note.
- The GPU lock must be taken with `flock -o`: a server started inside the
  locked command inherits the lock and holds it after the command ends.

## 2026-10-09: host findings, verified on the part where marked

Subsets on the booklet against the 10-08 run: `dlev2` 43 fixed, 2
regressed; `ilv` (interpolation, flat, two-side, all of glsl-1.10
execution) **31 fixed, 0 regressed**. Full run with `m10` in progress.

- **Verified**: `e195351` (all 21 `interpolation-none-*` including the
  clipped ones, `glsl-fs-flat-color`, `gl-1.0-dlist-shademodel`),
  `e88e9e4` (`fs-vec4-const-array-indirect-access-032..256`), the min-quad
  secondary program (`vs-*-main-return`), `fs-atan-float-float` passes.
- **Depth clear 1.0 wrote stencil 1** (`b0ba4a7`, found unmerged in an old
  agent worktree): the fill computed `1.0 * 0xffffff + 0.5` in float, which
  is 2^24. That is `stencil-wrap` (the wrap squares count from 1) and
  `depthstencil-default_fb-clear samples=2`; bisected on the part to
  between `base` and `page`. Not yet rerun.
- **ARB programs** (`2e9d7b2`): a zero-stride element (glColor, a
  shader_test constant) made the hardware path drop the draw (`fp-abs-01`,
  `fogcoord-*`); `fp-kil`'s computed-with input went over the 8-bit packed
  colour and its negative coordinate arrived as zero. Not yet rerun.
- **Nested-loop indexing** (`cf5a446`): the rename of hazard results ran a
  loop four registers past the 96; such a program is compiled again
  without it. Replayed from the part's dump.
- **Vertex records no single fetch describes** (`fcfda19`): 17, 34 and
  similar widths had no DMA control word; padded. ioquake3 opengl2 no
  longer reports the seven-set program as not fitting (`pad-1`, `pad-2`).
- **`test/q3view.sh` shows the loading screen** in every run today, the
  `base` library included, so it is the run and not a build; a timing
  diagnostic (`com_speeds`) is queued. The camera also differs between
  runs that did draw.
- **ioquake3 opengl1, 27.2 fps**: setup 0.6 + tiler 4.5 + render 29-31 ms,
  serialised. `f1a4360` makes the kernel overlap path fire only the tiler
  over a running render; with `sgx_ctx_overlap=Y` it ran 27.7 fps with 4
  stalls and 2 recoveries and the counter says 0 overlapped, because the
  library already waits for the render before building the next frame
  (`ctx_build_frame`, see below). Off by default. The world program is 6
  USSE instructions in the 8-bit form (`sgx-tgsi-replay -c -l`), so the
  render time is not the shader's length; `SGX_TWIDDLE_1` 27.4 against
  27.2. Where it scales (pixels, `r_picmip`, `r_texturebits`) is queued.
- **Full run with `m10`: 223 not passing (303 on 10-08)**, 90 fixed, 10
  new failures, all a depth of zero after a clear to 1.0; `b0ba4a7` fixed
  them (rerun `m11`), and `1ebfc73` keeps the float fill the ISP's EQUAL
  agrees with (0.75 -> 12582912) while clamping 1.0 off the stencil.
- **Fixed on the host, queued on the part (`m12`, `m13`)**: integer
  division rounds its reciprocal up (`0079fee`, `fs-op-div-ivec3/4`); a
  lowered opcode keeps `_SAT` (`d3341c4`, `fs-saturate-pow`); SIN/COS by
  their series and no NIR parabola (`defa8d9`, `glsl-fs-tan-2`); the
  vertex transform clamps vertex colours (`291dee0`,
  `glsl-clamp-vertex-color`, which passed with `SGX_HWTCL=0`).
- **Fixed later on 10-09**: `max-samplers` (the dead-move scan dropped moves
  an IF tested, `4037b9a`); `glsl-fs-shadow2d*` (the comparison read the
  texel for the coordinate it had sampled, `4c42e4f`); the rectangle shadow
  size query (`b240ea6`); helper lanes for derivatives (`aa16428`, the feature
  suite's case). `vs-output-array-float-index-wr` passes on `m19`.
- **Open**: `glsl-derivs-abs`/`-abs-sign` differ only at the kink of abs(),
  consistent with fdsx being a central difference (`work/smp-perf/`).
- **Open, narrowed**: `arb_fragment_program_shadow` (tex-/txp-shadow1d,
  -2d, -2drect, masked) fail only through the hardware transform: with
  `SGX_HWTCL=0` tex-shadow2d passes (`m25`). Same fragment code as the
  passing GLSL program, same attribs and issue word (itr 0fd00900, stride
  12), texture coordinates correct when output directly, w = 1 does not
  help. The record is 14 dwords where the program writes o0..o15 and the
  log says 12 - the next suspect. (A `SGX_HWTCL=0` run through nested
  `ssh sh -c` quoting did not reach the driver: use a script.)
- **ioquake3 opengl1 is GPU-bound at 27.2-27.7 fps**: setup 0.6, tiler 4.6
  and render 29-31 ms a frame, serial, nearly the whole 36.8 ms. Overlapping
  the tiler with the render (`sgx_ctx_overlap=1`) grows the render by the
  tiler's time (27.6/27.7 against 27.4 interleaved): they share a unit.
  Switched off one at a time (`m23`): vertex lighting 32.9 fps (the
  lightmap is the second texture), `r_fastsky 1` 30.4, no dynamic lights
  27.7, multitexture off 22.1, no world 56.2; the texture filter and the
  lightmap-only mode change nothing. The end fold (`26132ac`) took an
  instruction off every common program for no change: not ALU-bound.
- **A second texture sample a pixel costs ~35 ns** at any texture size
  (16x16 too), with either filter, iterated or shader-issued, whenever the
  two read different addresses (`work/smp-perf/`); the PDS program is the
  vendor's byte for byte, so this is the part. 5.6 ms of opengl1's frame.
- **ioquake3 opengl2 renders correctly** (2026-10-09, `m14`): with
  `r_hdr 0` the screenshot matches llvmpipe to 2.5 % (statue, gate, pickup,
  no stray lines), and with the defaults the window back buffers dumped per
  submit (`SGX_DUMP_SUBMIT`) hold the right picture. The black or
  loading-screen `screenshot` is ioquake3 reading the back buffer at the
  start of the next frame, after a DRI3 flip has rotated it - undefined in
  GL, kept by llvmpipe's copy swap. `sgx_egl_f16target` now also reads the
  half-float target back as RGBA and RGB bytes: correct.
- **opengl2's time is the HDR scene, twice**: the scene renders into an
  RGBA16F target, one plane a pass, about 1.1 s each, with 40 programs
  still sampling for themselves (from 64; `24987bd` folds coordinates over
  IF blocks). The rest have one genuinely computed coordinate (a shadow map
  at gl_FragCoord), which puts every sample of the program on the
  shader-issued path: iterating per sampler instead of per program is the
  next step (`work/smp-perf/`: sample batching, temporaries, store size).
- **ioquake3 opengl2 is 0.6 fps**, which is why `q3view.sh` shots are the
  loading screen: 9.6 submits a swap (render target 144, front face 128,
  flush_resource 128 per 64 swaps), 1.6 s a swap in flush and 0.8 s in
  draw calls; 43 % of the CPU is LLVM compiling draw-module vertex
  variants, 37 % the kernel (page attribute changes, zstd page cache,
  busy delays). `DRAW_USE_LLVM=0` and memory are being measured.
- **Tools**: `SGX_DUMP_ALL=<dir>` (`c69355a`), `make -C driver tgsi-text`
  compiles a driver log's TGSI text on the host (`4173d73`).
- **Genuine bank overflows**: `glsl-1.10-built-in-matrix-state`,
  `-built-in-uniform-state`, `gl_lightsource_indirect` need more than the 32
  vec4 of the secondary bank; not supportable without memory-backed
  constants. **piglit `rlimit` tests** (`*-explosion`) limit the address
  space to 256 MiB, of which libLLVM maps 181 MiB.
- **On the booklet `sh` is dash**: `exec 9>lock; flock 9` takes no lock (the
  descriptor is close-on-exec); `flock -o <file> <cmd>` does.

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

- ~~**A packed colour from a vertex attribute renders black.**~~ Closed. All
  six cases and the line strip pass on the part. The last of them was the
  errata-25211 colour routing, which took a textureless colour pass-through
  off the packed path and lost every one of them; the routing is behind
  `SGX_FF_COLOUR_SET` now and the hardware-transform guard it had removed is
  back.
- ~~**A one-byte texture two texels wide loses its second row.**~~ Closed, and
  it was never the driver. Six cases - `narrowtex`, `lumrows`, `lumwidth`,
  `lumrowmap`, `lumswz` and `lumswzclamp` - built textures with packed rows and
  uploaded them without setting `GL_UNPACK_ALIGNMENT`, whose default is four,
  so GL read the second row four bytes in and the driver returned exactly what
  was asked for. That also explains the width rule the entry made so much of:
  widths whose byte count is a multiple of four were the ones that worked, and
  a one-byte row of three texels landed on the next row's first texel by luck.
  `FIX_HW_BRN_23054` is on revision 112 and this part is 121, so the vendor's
  boundary was never evidence either. All six pass; the narrow-texture twiddle
  that was added for it is removed.
- **The X primitives whose source is an off-screen pixmap draw black** - and
  the recorded cause does not survive reading the code. The flush before a
  refusal is redundant rather than harmful: every fallback path calls the same
  submit on the next line and nothing with a side effect sits between them, so
  the 2D-availability axis cannot produce the black cells. Nor was "target
  unbound" a dropped binding - the only unbind path takes both locks and waits
  for the render first. What the pass did find is three real 2D defects: jobs
  matched by pointer where one object is held through several structs, an
  orphan surface block left by a blit that failed midway, and a queue length
  carried into the next job. **Untested**, and its plan starts by
  re-establishing the baseline against `AccelMethod "none"`, because only two
  of nineteen primitives still differ. `work/fix-x2d/`.
- ~~**`gl_FrontFacing` under `glFrontFace(GL_CW)`**~~ passes, as does
  `cull keeps front`. Closed by the front-face rebuild fix; the entry outlived
  it.
- **A depth texture samples as nothing, and the cause is one line.** The
  driver's format table has no depth entry at all, so a `GL_DEPTH_COMPONENT`
  view resolves to hardware format -1 and the sample returns zero - which is
  `shadow`, `shadow compare rebuild` and `depth texture contents`, three cases
  that have stood as a depth-buffer defect and are really a texture one. The
  texture unit has no depth row at any width (`sgxdefs.h:4577-4604`), so a
  depth texture has to be read as the plain integer the surface holds: Z16 as
  a 16-bit unsigned normal is exactly a depth in [0,1], while the 24-bit forms
  come back as four separate bytes and need the shader to reassemble them.
  Mesa picks Z24X8 for the attachment here, so mapping Z16 alone changes
  nothing.
  **A tried and rejected experiment, so nobody repeats it:** refusing the
  24-bit forms for `PIPE_BIND_SAMPLER_VIEW`, to push mesa/st onto Z16, does
  not fix the case and costs 221 core recoveries in one suite run with two
  further cases lost. Reverted, measured, and back to a clean sweep.

- ~~**The colour load-back loses a region.**~~ Closed, and it was never the
  load-back. `ctx_build_frame()` built a placeholder triangle inset eight
  pixels, whose own comment said it is the geometry every draw gets "until
  set_vertex_buffers is wired" - it is wired, and the triangle was being
  rasterised into every frame. On 64x64 that is (8,8)-(56,8)-(8,56), exactly
  the 1128 pixels a clear left black. Predicted at four insets before the run
  and measured 2016 / 1128 / 496 / 120, each the triangle's own area, and 0
  collapsed. **A clear had never covered the whole surface**; every case that
  draws over its full surface was hiding it. 150 of 166 before, 154 after.
  `loadstage` is the headline case - no blend, no load-back - and
  `SGX_TMPL_INSET` restores the old geometry.
- **The two composite cases** (`compvary`, `compa8v`) both declare two
  varyings and sample two units, which is the two-coordinate-set gate the
  other session has reduced separately - at most one set may precede the last
  and it must be a two-float pair. They are that bug rather than two of their
  own, and `compvary`'s masked-in reading is the load-back defect above.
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

- **`GL_CLAMP_TO_BORDER` is not reachable on this part**, and this is a
  refusal now rather than a gap - measured, 2026-09-03, `work/fix-border`.
  The three border address modes (`REPEATBDRMEM` 4, `CLAMPBDR` 5,
  `CLAMPBDRMEM` 6) are implemented, but what they implement is an address
  and not a border. Two things were established on the part and both are
  worth keeping:
  - **They displace the address the unit reads by exactly the DDK's face
    offset**, `EURASIA_TAG_BORDERMAP_OFFSET_<n>x<n>` = 48 + 8*n* texels,
    confirmed at 2x2, 4x4 and 8x8 - the last to the byte - with an MMU fault
    address and a ruler in memory agreeing. So the address in DOUTT2 is the
    border map's base and the texels begin at the table's offset for the
    texture's size, which is what `sgx_resource.c` lays out under
    `SGX_BORDER`. Getting that wrong is what cost twenty core recoveries
    before it was measured; getting it right costs none.
  - **They do not produce a border.** With the layout right, the sample
    clamps to the edge: a texture filled with a per-texel ruler reads back
    column 0 of the sample's own row outside the texture, at 4x4 and at 8x8,
    with nothing fetched from the map or from either guard around it. And
    there is no field beside the address mode that could have enabled one -
    DOUTT0 is allocated bit for bit, DOUTT1's remaining bits are WIDTH and
    HEIGHT for the linear texture type (`sgxdefs.h:4792-4796`), DOUTT2 is
    the address and a LOD minimum, and this core has three texture words
    where later ones have four.
  So the shipping behaviour is the approximation the driver already had:
  clamp to edge, reported once through `sgx_unsupported()`. **No border mode
  is selected by default and no map is laid out by default** - a map that is
  never read is pure cost. The modes, the map, the guard and the two rulers
  stay behind `SGX_BORDER`, `SGX_BORDER_GUARD` and `SGX_BORDER_RULER`,
  because they are this project's only instrument for asking where the
  texture unit actually read.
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

### Rasterization / per-fragment

- **Native points and lines: cause fixed, follow-up series set aside.**
  Nothing ever copied `gl_PointSize` into the record - no vertex element named
  it - so the MTE read the 1.0f the upload initialises the dword with, which
  is why every size drew one pixel, and why three sweeps that "ruled out" the
  ISP width, the object type and the record offset ruled out nothing: they ran
  while a native point drew nothing at any setting. Fixed; `ptsize8` passes.
  A follow-up takes it off the gate, does lines and raises
  `draw_wide_line_threshold` so the ISP width field is exercised at last -
  **not landed**: on the part `ptsize8` passed one run and failed the next
  three pixels off, and with the feature off it drew nothing at all, so the
  series also breaks the CPU widening fallback. `work/fix-nativeprims/`.
- **Occlusion queries work, measured.** ISP word B bit 3 arms an object and
  the three bits beside it pick one of eight counters. This core has no
  visibility test in memory, so the kernel harvests the registers at render
  end and returns per-file running totals through `DRM_SGX_VISTEST` - which is
  what lets a query span a frame split, and is the microkernel's own sequence.
  On the part: `occlusion` exact, `occlhalf` **2048 of 4096**, `occlnone` 0,
  and `occlsplit` **4096 across a frame split**. A ninth query and a second
  concurrently counting one are refused by name. Two errata, 23815 and 23971,
  are named for this revision and their content is in no source this project
  holds - searched, recorded as unavailable rather than unexamined.
- **MSAA: three of four on the part.** 2x2 only - the two-sample forms are
  behind features SGX535's block does not define, so they are refused rather
  than rounded. The sample mask no longer draws everything on a mask of zero:
  zero drops the draws, a partial mask is refused, because the part has no
  per-sample write mask at all. Measured: `msaamask0` and `msaamaskfull` pass,
  `rendersize` passes. **`msaaedge` fails** - 4x renders but produces no
  intermediate pixels, so it does not actually antialias. That is what is
  left.
- **Render size is 2048, and multisampling costs none of it.** Measured on the
  part: renderbuffer, texture and viewport all cap at 2048 and 4096 is refused.
  The 4096 this tree claimed was the scene cookie's twelve-bit extent field.
  The render box register holds the last tile inclusive, so its eight bits
  reach 256 sample tiles - the whole 2048 at 2x2 as well.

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

- **A fixed-function colour still stops the tiler, and both named causes are
  refuted.** The guard stays and the errata-25211 routing is behind
  `SGX_FF_COLOUR_SET`: measured, the routing loses the vertex-colour triangle,
  all five packed-colour cases and the line strip, so it costs more than the
  stall it avoids. The data-master candidate is refuted too, and the
  arithmetic is worth keeping - the 232 that looked like a ceiling is a share
  between data masters, where the hard bound is the pixel primary-attribute
  space, 928 registers on this budget; a colour pass-through costs two
  registers a pixel, so the captured 24 blocks ask for 384 of 928 and are
  schedulable. A third cause is named - the vertex program's unwritten output
  slots, a class already fixed twice with this symptom - with a fix for a
  still-live instance. **Untested.** `work/fix-ffcolour/`.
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

- **MSVDX/VXD video decode, brought up but not decoding.** The block's map,
  the message ring in VEC local RAM, the firmware format and the render
  message are established from the GPL kernel driver that shipped against
  this machine's own firmware blob, and the kernel side is in: bring-up,
  firmware upload with read-back, its own page directory, the ring, and a
  `PING` that exercises firmware, both rings, the kick and the interrupt
  latch without touching a decode field. What is in no source this project
  holds is the per-slice command stream - the descriptor chain layout, the
  command register block, the picture parameters, the operating mode and the
  surface tiling - so `DECODE` allocates and binds every buffer it can
  justify and then refuses, naming which of five unknowns stopped it.
- **Two hardware scene contexts: implemented, live, and there is nothing for
  them to win.** Both are taken on the part, the ownership rule works (155
  reuses against 2 switches on a single scene, never a refusal), and the ES
  suite is 155 of 166 with them. One context against two is 18 + 7 fps with
  two clients and 19 with one, twice each way, identical - and the reason is
  now measured to the end rather than guessed.
  The chain, each step disproving the last suspect:
  1. The submit path drained the previous render at its head. Made conditional
     under `sgx_ctx_overlap` - skipped when the incoming frame can take the
     context the render is not in and belongs to the same file. Safe on the
     part, and the counter says **0 overlapped**: it never fires.
  2. Because `sgx_use_target()` rebinds the colour target into one fixed
     address every frame and waits for idle to do it. Given a second slot
     under `SGX_TARGET_SLOTS` so a double buffered client never rebinds. Still
     0 overlapped.
  3. Because the wait that actually fires is `ctx_build_frame`'s, **70 of 71
     waits in a frame** (`SGX_WAIT_STATS` counts them per caller). It rewrites
     the state template, the PDS programs, the clearing program and the raster
     geometry, all of which live at `XPSB_HEAP_ADDR`, a compile-time constant
     shared with the running render.
  4. And removing even that buys nothing. `SGX_UNSAFE_NOWAIT` skips it - which
     writes the template under a live render and is not a mode to run in - and
     glmark2 build is 19 fps either way, shading 33 either way. Texture goes
     32 to 4, so the wait is certainly load-bearing; it is just not costing
     throughput.
  The timings say why. build: tiler 15.8 ms, render 8.7 ms in a 52 ms frame -
  25 ms of GPU in a frame with 27 ms of slack, so the client is the limit.
  shading and texture: tiler 1.1 ms, render 17.8 ms - the render dominates and
  cannot overlap itself. **On every workload measured, pipelining the frame is
  worth nothing, so the two contexts have nothing to multiplex.** The place to
  spend effort is the driver's CPU cost, not GPU multiplexing; the parameter
  heap is not the wall either. All four switches are off by default.
- **A parameter heap per client is the blocker, and the DPM page table is
  software.** The earlier attempt failed because a second client's page table
  was never filled - and the vendor's host builds that table as a free list
  rather than the hardware writing it, so it can be seeded from a copy of the
  one the single load produced. Behind `sgx_heap_per_client`, default off.
- **SPM mask-plane accumulation: the mask plane is two register bits, not a
  buffer.** `EUR_CR_ISP_ZLSCTL` bits 21 and 22 load and store it, and the
  rule - store it with every partial render's depth store, load it on a target
  a partial render has already touched, and the render that finishes the scene
  loads without storing - is read off `spm.asm` preprocessed for this exact
  core. The driver already wrote that register, so the change was three
  statements. It also named a bit this tree had measured and could not
  explain: bit 8 of the background object word is that object's participation
  in the mask plane. Off by default; where a mask store lands on this core is
  not established, which is what the store-only test asks.
- **F16 attribute and varying formats.** Both sides are in. The two paths are
  different mechanisms: the varying side is the iterator's delivery format,
  where the component count keeps counting and the *registers* halve; the
  vertex record cannot be narrowed at all, because the MTE dimension field
  names a component count and carries no format. So the saving is per pixel,
  not per vertex, which the entry used to have backwards. The attribute side
  is fetch-and-expand, unpacked per component. The varying half is behind
  `SGX_F16_VARY` until it runs on the part.
- **The driver refused every vertex-buffer format**, so Mesa rewrote every
  vertex array before every draw, float arrays included - one `false` sets
  `fallback_always`. Found while adding half-float elements. `SGX_NO_VTX_FORMATS=1`
  restores the old behaviour for an A/B.
- **The damage rectangle: both halves of this entry were wrong.** It is not
  off - the gate is an opt-*out* - and the surface address *is* moved, and has
  been since the feature was written; moving it is also what the part expects,
  because the parameter heap and scene cookie carry no origin and the extent
  registers are maxima only. What was actually wrong is that nothing bounded
  the render at the rectangle's far edge: the pixel-emit clip named the whole
  surface, which bounds nothing once the base has moved, and the render box
  register was written as a tile count where the vendor writes the last tile
  inclusive. On a full-surface render the extra tile column and row fall
  outside the surface and are discarded for free, which is why this has been
  in every frame ever built and only shows when the address moves.

## Display and modesetting

The display files were byte-identical to upstream before this round, so every
defect here is an upstream defect too. Poulsbo has exactly two outputs - LVDS
on pipe B and SDVO port B on pipe A - and no HDMI port block: HDMI is an
SDVO-attached TMDS device, which is the path the driver already takes. The
port carries 100-200 MHz, so 1920x1200 reduced-blanking at 154.0 MHz and
1920x1080 at 148.5 MHz both fit, and 1920x1200 at standard blanking fits the
port but needs the pipe driven double wide.

Four things stood between a plugged monitor and a picture, all patched and now
**run on hardware for the first time** (booklet, a Nokia Booklet 3G, 2026-09-25).
The digital port enumerates as `HDMI-A-1` on encoder 45, type TMDS, with
`possible crtcs 0x1` - pipe A, which is what `sdvo_mask` intends and confirms
the `crtc_mask = (1 << 0) | (1 << 1)` left in psb_intel_sdvo.c is dead code:
DRM reads `possible_crtcs`, which `psb_setup_outputs()` overwrites afterwards.

With no sink attached the connector was forced on. Mode filtering behaved:
of the fallback list only 800x600, 848x480 and 640x480 survived, which are
exactly the modes whose pixel clock times an available multiplier lands inside
the port's 100-200 MHz window. A modeset to 800x600-60.32Hz then succeeded, and
page flips on that pipe completed at **60.31-60.32 Hz** - so the PLL locked at
the requested frequency, the pipe scans out, and vblanks arrive. No driver
error was logged; the only noise is the EDID read failing over GMBUS, which is
expected with nothing plugged in.

What that does and does not establish: the port is programmed and running, but
no physical display has been attached, so a picture is still unconfirmed. Two
of the four fixes were not exercised by this run - double wide needs a pixel
clock above nine tenths of the core clock, which the forced fallback modes are
far below, and the watermarks were programmed but not measured against
underrun. Attaching a sink, or injecting an EDID that offers 1920x1200, is what
closes those.

The four:

- **No hot-plug detection at all** - the connector's poll flags have been
  commented out since the driver was merged and there is no hot-plug hook, so
  the interrupt stays masked. The vendor's X driver polls rather than taking
  the interrupt, which is what the patch does.
- **The FIFO watermarks were never programmed.** Poulsbo's are not the
  register block the save and restore path carries, so every mode has run on
  whatever firmware left for the boot panel.
- **Double wide was defined and written nowhere**, so anything above 180 MHz
  on a 200 MHz part scanned out corrupt.
- **A mode the PLL could not serve returned success**, and the helper
  committed the previous mode's registers.

The 3D side does not bound 1920x1200: it is inside the 2048 per axis ceiling,
the twelve-bit cookie extents, the eight-bit inclusive render box at 119 by 74
tiles, and the parameter heap. Two heads side by side at 2944 wide is past it.
Gallium still advertises 4096, which fails closed at submit.

Open: Intel's own X driver deletes 1920x1200 from every HDMI sink's mode list
while treating 1920x1080 as first class, and does not record why. If 1920x1200
is black on the part where 1920x1080 is clean, that quirk is real and this
driver should carry it - with the measurement as the citation the vendor's
source lacks.

## Kernel, from the audit (patched, not yet run on the part)

- **BRN 27251 was never in conflict with our measurement - our comment
  misnamed the cache.** Both bits are translation-cache operations: `INVALDC`
  invalidates the page directory, `FLUSH` the page-table entries. Calling
  `FLUSH` "the BIF's data cache" is what made the erratum look like it
  contradicted the measurement, and the erratum is a widening rather than a
  narrowing. What was actually missing is what the vendor does around the
  pulse: read the directory base back, pause the bus interface and poll its
  request status to zero. Both are compiled out of the vendor's own 535 build,
  because that part has sixteen directory-base registers with per-requestor
  bank indices and never re-points a live directory - and this driver has one
  and re-points it every submit, which is exactly the case the guarded code
  exists for. Behind `sgx_bif_pause`, with a drain-timeout counter that
  invalidates the conclusion if it is ever non-zero.
- **`SGX_SCANOUT` is no longer render-allow to anyone.** It now takes an
  authenticated client of the DRM master, which is the bar X already sets for
  reading the screen, so a session gains nothing new and an outside process
  gets nothing. `sgx_scanout_policy` picks another answer; an unrecognised
  value refuses rather than defaulting open.
- The five smaller defects are patched: the reset order (the bus interface is
  held in reset while its registers are written), the request-status poll,
  `gem_new`'s truncated 64-bit size on a 32-bit build, `gem_wait`'s
  unvalidated flags and its 49-day timeout wrap, and scanout objects holding
  translation-table space for life.
- **`driver/kernel/sgx_drv.c` could never have loaded**, which is worth more
  than the staleness the entry recorded: it called four unexported symbols,
  and its auxiliary probe path can no longer bind because gma500 stopped
  publishing that device. Its headers had also *drifted* from the ones the
  in-tree path uses, so identical-looking code produced different hardware
  behaviour - three registers misnamed as flushes and an uncached clock read
  per poll pass. The headers are shared now and the module builds with no
  gma500 symbols left. The two paths should converge, and the honest choice
  after that is to revive the auxiliary path or retire the module; the submit
  ioctl must not be shared either way.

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
