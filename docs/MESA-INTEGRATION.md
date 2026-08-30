# Building as a Gallium driver inside Mesa

Copyright (C) 2026 René Rebe <rene@exactco.de>

The driver builds as a real Gallium target - `-Dgallium-drivers=sgx` - inside an
unmodified Mesa 26.2.1 tree, under Mesa's own warning set. That set is not
lenient: `-Werror=implicit-function-declaration`, `-Werror=missing-prototypes`,
`-Werror=incompatible-pointer-types`, `-Werror=int-conversion` and
`-Werror=return-type` are all on, and the build is clean.

```
$ ninja src/gallium/drivers/sgx/libsgx.a
[11/11] Linking static target src/gallium/drivers/sgx/libsgx.a
$ nm -g build/src/gallium/drivers/sgx/libsgx.a | grep ' T sgx_'
0000000000000000 T sgx_context_create
0000000000000000 T sgx_screen_create
```

## What goes in

`sync.sh` puts it there, and `hook.py` makes the seven build-system and loader
edits. Both are idempotent, so a tree they have already seen is left alone:

```sh
driver/mesa/sync.sh /path/to/mesa-26.2.1
```

The sources come from three places in this tree, because the driver
deliberately does not duplicate them:

| from | what |
| --- | --- |
| `driver/gallium/`, `driver/winsys/` | the driver itself |
| `tools/usse-cc/`, `tools/isa-usse/` | the compiler: TGSI in, SGX535 out |
| `tools/xpsb-open/` | the frame generators, reverse engineered on hardware |

Run it before every Mesa build. `sgx_pipe.c` and `sgx_pipe_vbuf.c` use the draw
module and `nir_to_tgsi`, so they cannot be compiled outside Mesa's build at
all - which is why the vtable test is a target in `meson.build` here rather
than something the driver's own Makefile links.

## Building for the target

The machine this runs on is a 32-bit Atom, so the library it loads has to be
built for i686. T2's build root for the target is a complete sysroot and its
cross toolchain is beside it, so meson needs only a cross file naming them:

```
[binaries]
c = '<build root>/TOOLCHAIN/cross/bin/i686-t2-linux-gnu-gcc'
cpp = '<build root>/TOOLCHAIN/cross/bin/i686-t2-linux-gnu-g++'
ar  = '<build root>/TOOLCHAIN/cross/bin/i686-t2-linux-gnu-ar'
[properties]
sys_root = '<build root>'
pkg_config_libdir = '<build root>/usr/lib/pkgconfig:<build root>/usr/share/pkgconfig'
[host_machine]
system = 'linux'
cpu_family = 'x86'
cpu = 'i686'
endian = 'little'
```

with `<build root>` being `build/i786-desktop-*-linux` in the T2 tree. Then a
stack that does not disturb the one the machine already has:

```sh
meson setup build-i686 --cross-file i686-t2.cross --prefix=/root/sgxmesa \
  -Dgallium-drivers=sgx,softpipe -Dvulkan-drivers= -Dllvm=disabled \
  -Degl=enabled -Dgbm=enabled -Dgles2=enabled -Dglx=disabled -Dplatforms= \
  -Dvideo-codecs= -Dglvnd=disabled
ninja -C build-i686
```

softpipe is there on purpose: it renders the same program on the same machine,
which is what the driver's output is checked against.

## Into the DRI shared object

The static library is not the end of it. Four more edits put the driver in the
loader's table and link it into the `.so` that a DRI client actually opens:

- `src/gallium/drivers/sgx/sgx_public.h` declaring `sgx_screen_create(int fd)`
- `src/gallium/auxiliary/target-helpers/drm_helper.h`: a `GALLIUM_SGX` block
  with `pipe_sgx_create_screen()` and `DRM_DRIVER_DESCRIPTOR(sgx, NULL, 0)`
- `drm_helper_public.h`: `extern const struct drm_driver_descriptor
  sgx_driver_descriptor;`
- `pipe_loader_drm.c`: `&sgx_driver_descriptor,` in `driver_descriptors[]`
- `targets/dri/meson.build`: `driver_sgx` in the driver list

With EGL enabled so `with_dri` is set:

```sh
meson setup build -Dgallium-drivers=sgx -Dvulkan-drivers= -Dplatforms= \
  -Dglx=disabled -Degl=enabled -Dgbm=enabled -Dgles2=enabled -Dllvm=disabled \
  -Dvideo-codecs=
ninja src/gallium/targets/dri/libgallium-26.2.1.so
```

```
[938/938] Linking target src/gallium/targets/dri/libgallium-26.2.1.so
$ nm libgallium-26.2.1.so | grep -E 'sgx_driver_descriptor|sgx_screen_create'
0000000001348640 d sgx_driver_descriptor
00000000009123f0 t sgx_screen_create
```

`DRM_DRIVER_DESCRIPTOR` stringifies its argument, so the descriptor's driver
name is `"sgx"` - which is what `driver/kernel/sgx_drv.c` registers as
`DRIVER_NAME`. The loader matches a DRM device to a driver by that string, so
the two agreeing is not cosmetic.

Acquiring the device and building the screen are separate calls.
`sgx_winsys_create_drm()` reads the address windows back through `GET_PARAM`,
so an fd for some other device is refused when the screen is created rather
than at the first submit - the test opens `/dev/null` and checks exactly that.

## What this does and does not show

It is a Gallium driver in the sense the build system means - it compiles under
Mesa's flags, its vtables have the right shapes, it is in the loader's table,
and it links into the DRI shared object - and it is one in the sense that
matters: **`gears` runs on it**, as an ordinary OpenGL ES 2.0 application,
through Mesa's GLSL compiler and state tracker, on the render node inside
`gma500_gfx`.

```
$ ./sgx-egl-gears -s 640 480 -n 200
gears on /dev/dri/renderD128 through SGX535
  OpenGL ES 2.0 Mesa 26.2.1
  gears: 528, 268 and 268 vertices in 44, 24 and 24 strips
200 frames in 2983 ms = 67.0 fps
```

| size | 200 frames | rate |
| --- | --- | --- |
| 320x240 | 2475 ms | 80.8 fps |
| 640x480 | 2983 ms | 67.0 fps |
| 800x592 | 3460 ms | 57.8 fps |
| 640x480, read back and copied to the panel | 10840 ms | 18.4 fps |

Checked against softpipe rendering the same program on the same machine: 2.4%
of pixels differ at all and 0.04% differ by more than 32/255 in any channel -
edge pixels, where two rasterisers disagree about coverage.

The loader finds the driver because the descriptor is aliased to the name the
kernel registers, which is `gma500` rather than `sgx`: the render node lives
inside the display driver.

## Where the vertex stage runs

On the part, for shaders that fit the limits below; on the CPU otherwise.
`SGX_HWTCL=0` turns it off. A fragment program that reads anything interpolated
was refused as well until the MTE was given the viewport - which is every
textured or shaded draw there is, so in practice the CPU ran the vertex stage
for all of them: a profile of ioquake3 puts a sixth of its time in Mesa's TGSI
interpreter and another sixteenth in the draw module's clipper.

A caller's GLSL vertex shader is compiled to USSE machine code
and executed by the hardware, and the result is byte-identical to what the draw
module produces on the CPU - measured on a rotated textured quad at 0, 25 and
70 degrees, 0 pixels of 16384 different in each.

`sgx_hwtcl.c` installs the program and the uniform DMA; `sgx_hwtcl_draw()` in
`sgx_pipe.c` builds the record and bypasses the draw module. Without
`SGX_HWTCL=1`, and for any shader outside the limits, the draw module runs the
shader on the CPU as before and `sgx_pipe_vbuf.c` shapes its output - the
arrangement i915 uses.

### What it took

Five things, each of which produced a frame that submitted cleanly and drew
nothing at all until it was right. None of them reports an error: dmesg stays
empty through every one.

1. **The vertex task's temporary-register count**, heap dword `0xed`, bits
   `[31:27]` - the vertex-side twin of the fragment task's
   `XPSB_HEAP_USE_TEMPS` at `0xd1`. It is zero in the captured frame because
   the pass-through program uses no temporaries. A compiled program writing
   `r0` upwards then writes out of range and the frame draws nothing.
   `work/tcl-capture/` sees the closed driver set the same field to
   `0xe0000000`, 28, on its own hardware-transform path. This one cost the most
   to find: with it wrong, the record, the program, the relocations and the
   uniforms were all already correct.
2. **A vertex program has no literal pool.** The pool lives in the secondary
   attribute bank and nothing fills it on this stage, so an immediate compiled
   into it reads whatever the bank held - `mov o3, sa3` for a `1.0`. The
   codegen now resolves `0.0` and `1.0` to the hardwired `c48`/`c52` and
   refuses any other constant in a vertex program rather than reading garbage.
3. **The perspective divide and the viewport, appended to the shader in TGSI.**
   The shader ends in clip space and the part wants window coordinates. The six
   viewport floats ride in the vertex record's spare dwords, which is what
   makes the two-attribute limit below.
4. **Two-dimensional constant sources.** `nir_to_tgsi` writes every uniform as
   `CONST[buffer][register]`, and the TGSI parser refused the dimension token
   outright - so *every* shader with a uniform failed to parse. Buffer 0 is
   now decoded and anything else refused.
5. **Unwritten varying components.** The record has fixed slots and every dword
   of them is read, so a shader writing `OUT[1].xy` leaves the third component
   - a coordinate's projective divisor - as whatever the output register held.
   The epilogue now fills what the shader does not write with `1.0`. Until it
   did, the geometry was already exact and the colours were not.

The perspective divide in the shader is what avoids the unresolved problem
recorded further down: state group 12 makes the part apply the viewport itself,
but the texture coordinate then reads as a constant `(1, 1)` and six separate
attempts did not find why. Doing the viewport in the program sidesteps that
group entirely.

### What it does not do yet

- **At most eighteen dwords of vertex uniforms** when they are read from the
  primary attribute bank. The bank is 32 registers, the record takes fourteen,
  and the uniform DMA lands at 14.

  `SGX_VTX_LIMM=1` removes that limit, and is the answer the attribute banks
  never gave. The USSE has `LIMM`, a full 32-bit load-immediate, so a uniform
  needs no register at all: the compiler materialises the ones an instruction
  reads into scratch temporaries right in front of it, and the driver patches
  the values into the instruction stream at upload - it rewrites the vertex
  program every flush anyway, so nothing is recompiled. `uir_codegen_result`
  reports which instruction carries which uniform dword.

  Per use rather than all at once, because the temporaries are the next limit:
  the vertex task's count is five bits, and a quad per uniform reached it at
  twenty dwords. Three scratch quads serve any program, since an instruction
  reads at most three. Measured on hardware: sixteen, twenty and thirty-two
  uniform dwords all render identically to the CPU transform, at sixteen
  temporaries throughout.

  The same mechanism gives a vertex program the arbitrary constants it never
  had. An immediate that is not the hardware's own 0.0 or 1.0 used to be
  refused; now it is materialised the same way, with its value known at compile
  time and no patching needed.

  Thirty-two is measured, not assumed. `sgx-egl-hwtcl` with one `mat4` -
  uniforms at `pa14..29` - renders correctly; with a `mat4` and a `vec4`, at
  `pa14..33`, it never does, at any declared depth. Heap dword `0xf1`, the
  field `work/tcl-capture/` shows going from `0` to `0x0c` on the closed
  driver's hardware path and the only plausible primary-attribute count in the
  vertex PDS data segment, was swept over `0x0c`, `0x2e`, `0x30` and `0x40`
  and changes nothing. The register field in the instruction encoding is seven
  bits, so the ISA is not what limits it - the task's allocation is, and
  nothing found so far raises it.
- **At most three vertex attributes** - a position, a coordinate and a colour.
  The compiler puts input *i* at `pa[4*i]` and the record is fourteen dwords,
  so three of them fill it. It was two while the viewport rode in dwords
  8..13; the MTE applies the viewport now (`SGX_MTE_VP`, on by default), which
  is what freed them. A fourth attribute needs a sixteen-dword record, which
  nothing has run yet - `SGX_HWTCL_MAX_IN` is the knob either way.
- **At most twenty-four temporaries and eighty instructions in the vertex
  program.** Not a field: a vertex task the part cannot run does not fail, it
  stops the core, and glxgears' fixed-function lighting program - 87 to 95
  instructions, 28 temporaries - is the measured case. Anything past the
  budget is refused when it is compiled, so it goes to the draw module rather
  than to the part. `SGX_HWTCL_MAX_TEMPS`, `SGX_HWTCL_MAX_INSNS`.
- **A frame is all hardware or all draw module.** Its vertex record width is
  built in, so a draw that falls back into a frame the part shaped writes
  eleven-float records where fourteen are read, and what comes out is neither
  path's picture. The first draw that cannot go to the part therefore takes the
  rest of that frame back to the draw module. That is what makes the fallbacks
  safe rather than merely present, and it is worth stating because getting it
  wrong is silent: `sgx-egl-blend` rendered a wrong picture with no error
  anywhere until the rule was put in.

  For the frame, not for the context. It used to be for the life of the
  context, which for a scene that mixes draws the part can take with draws it
  cannot - ioquake3's lightmapped surfaces have a fourth attribute - meant the
  first such draw put the whole process back on the CPU. The transform comes
  back at the next frame boundary, where the record's width can change without
  throwing geometry away, so the cost is one extra frame boundary per frame.
  `SGX_HWTCL_REARM=0` keeps the old behaviour.
- **One set of uniform values per frame**, for the same reason: a frame carries
  one vertex program, so it carries one set of values. A caller that changes
  its uniforms between draws turns the hardware path off for the rest of the
  context. `sgx-egl-gears` does exactly that, once per gear.

  What would lift it is a copy of the vertex program per record, each with its
  own values, bound through that record's own copy of the vertex PDS program -
  draw-record word 5 is per record, so the binding is there. Both halves were
  built and measured, and the result is narrower than it first looked:

  **The copy works.** A frame whose single record is bound to a copy of the
  vertex PDS program at a free heap address, its DOUTU retargeted to a copy of
  the vertex program, renders identically to one bound to the frame's own. So
  copying a PDS program, moving its execution address, and binding a record to
  it are all sound.

  **What does not work is a hardware-transform frame with more than one draw
  record.** With the records split so each uniform set gets its own,
  `sgx-egl-gears` leaves the tiler unfinished - and it does so with the copies
  disabled, with a single program, and with every record bound to the frame's
  own PDS program. One record and it runs; several and it does not. That is the
  one thing between this and a matrix per object, and it is a smaller question
  than the one it replaced: the copy machinery is already proven.

  **And it is not the transform path's fault.** `SGX_SPLIT_EVERY=N` starts a
  new draw record every N draws with nothing else changing between them, which
  makes the record count the only variable. Measured on `sgx-egl-gears`:

  | records | draw module | on the part |
  | --- | --- | --- |
  | 1 | renders | renders |
  | 2 or more | tiler does not finish | tiler does not finish |

  So a frame of gears' geometry with more than one draw record fails **on
  either path**, and the hardware transform only ever inherited it. That is
  code older than any of this: `sgx-egl-blend`'s two records render correctly
  through the draw module, so the record emission, the state-block copies and
  the per-record fragment PDS copies are all sound for small geometry and give
  out on real geometry. It is not the parameter heap either - `SGX_MAX_PRIMS`
  at 4096, 8192 and 16384 changes nothing.

  It is also not `sgx-egl-gears` in particular, which is what it looked like
  for a while. `sgx-egl-blend` renders correctly with its records forced apart
  one draw at a time, textured, blended and unblended alike, and it does so
  twelve runs in a row - but every one of those runs is a fresh process, and
  the DPM's state is per *file*: `sgx_ta_mem_load()` runs once, behind
  `sf->dpm_loaded`. Blend never renders a second frame through one file, so it
  cannot show a leak that is per frame. Gears renders a hundred and fifty.

  So the statement is simpler than it first looked: **any frame with more than
  one draw record leaks DPM pages, and the third such frame in a file fails.**
  Nothing about the geometry, the textures or the transform path enters into
  it.

  And it is not parameter memory, which is the obvious suspect because each
  record is a primitive block the DPM allocates for. The driver's own
  `SGX_MAX_PRIMS` and the kernel's `sgx_dpm_prims` were both swept from 4096 to
  32768 - the second is the one that actually reaches the DPM, the first only
  enlarges the binding - and neither changes anything.

  **It is not the frame, it is the frames.** A multi-record frame renders
  correctly twice and then stops: with `SGX_SPLIT_EVERY=64`, gears at one and
  two frames is clean, at three it fails, and at ten it fails more. So nothing
  about a single multi-record frame is wrong - something it allocates is not
  given back, and the third frame runs out.

  The obvious suspect was the scene clear, and it is **not** it. The clear the
  kernel does on every submit takes its range from `sgx_scene_info()`, which is
  a function of the framebuffer size and not of how many primitive blocks the
  frame used - it runs to `cookie[7]`, the end of the tile array, and stops
  before the region array that starts there. `psb_clear_scene()` zeroes both,
  so that looked like the leak. Extending the range to the whole scene, and
  rebuilding the module with it, changes nothing: two records still fail from
  the third frame, and the failure rate goes up rather than down, so clearing
  past the tile array is if anything harmful. Reverted.

  Nor is it the DPM's free list not being re-initialised. `sgx_ta_mem_load()`
  runs once per file behind `sf->dpm_loaded` and carries
  `SGX_H_MEM_FLAG_INIT`, so repeating it on every submit is the most direct way
  to ask. Built as a module parameter and measured: at three, ten and thirty
  frames the failure count is the same with it on as with it off. Reverted.

  So three reclamation mechanisms are ruled out - the scene clear's range, the
  parameter heap's size, and the DPM heap load. The render pass was the next
  suspect, on the reasoning that the ISP consumes the parameter buffer and that
  is what gives the pages back, so a raster stream built for the captured
  frame's draws would not cover extra ones. Read, and it does not fit:
  `xpsb_gen_rastgeom_from()` fills a fixed three-entry table of full-screen
  triangles - the clear and present passes - and has nothing per primitive
  block in it. The raster side does not count TA draw records at all.

  And the measurement says **there is no leak at all.** `sgx_dpm_watch` logs
  `SGX_H_DPM_TA_TAIL_2`, `SGX_H_DPM_TA_GLOBAL` and the three local counters on
  every submit. Across four frames of one record and four frames of two, every
  submit reads the same values - `tail 0x0b5e0000 global 0 A/B/C 0x460 tailreg
  0x420` - including the frames that fail. The DPM's page accounting does not
  move between frames in either case, so nothing is being consumed and not
  returned.

  That kills the model these notes were building towards, which is worth
  saying plainly: "a multi-record frame leaks parameter pages" was inference
  from the shape of the failure - clean twice, then not - and the registers do
  not support it.

  Two further things the measurements settle. The failure rate looked like
  every other frame; it is not a second pattern, it is the recovery -
  "recovering the core after a tiler that did not finish" sits between the
  failures, and a recovered frame renders. And it does not depend on where the
  record boundary falls: `SGX_SPLIT_EVERY` now restarts its count with each
  frame, so the split lands on the same draw every time, and splitting after
  draw 2, 4, 8, 16, 31, 46, 64 or 88 of every frame all fail the same way.

  So the shape is exactly this, and nothing more: **a frame with two draw
  records renders correctly twice, and the third fails, wherever the boundary
  is put and with no DPM counter moving.** One record runs for a hundred and
  fifty frames.

  Two further channels were opened and both say the same thing. `sgx_dpm_watch`
  also logs how many dwords of the scene the frame before left live, read just
  before the clear zeroes them: one record and two records both leave 84 of
  1024, at the same highest offset, every frame. The scene is not filling up,
  and a second primitive block does not add to it - which is itself worth
  noticing. And the wait is not marginal: `SGX_FIRE_TIMEOUT_US` is two seconds
  against a twelve-millisecond frame, so the tiler is not running slow, it is
  stopped.

  What is left is a core that stops with no event, no fault, no counter moved
  and no scene growth, only when a frame carries a second draw record, and only
  from the third such frame.

  ### One scene, where the closed driver has four

  `gl-re/scene-management.md` sections 3 and 10 turn out to carry the most
  promising lead in the tree, and it had not been read against this question.
  Two things it settles from the GPL kernel's own source rather than from a
  capture:

  * `psb_scene.c:281` advances `pool->cur_scene` on every last pass, and
    `ta_flags = 3` is hard-coded so **every** GL submission is a last pass. The
    closed stack therefore runs a pool of four scenes and takes them in turn,
    one per frame. This driver allocates one scene per file and reuses it, with
    the per-frame clear standing in for rotation.
  * "the depth of the pipeline is `num_buffers`, bounded above by **two**
    hardware contexts" - and two is exactly the number of multi-record frames
    that come out right before the third does not.

  So a single reused scene is a real divergence from the hardware's model and
  the arithmetic matches. It was implemented twice.

  The first attempt stepped the extra scenes from `SGX_SCENE_VA` by four
  megabytes, which put the third one on top of the DPM's page table at
  `0x41000000` - the window's occupants are listed in `sgx_drv.c` right beside
  the constant, and this is what came of not reading them. It took the
  single-record case down with it, 19 frames of 20, and the machine wanted a
  cold boot afterwards.

  The second put them at `0x41800000` upwards, clear of the vertex buffer, the
  out-of-memory table, the scene and the page table alike. **One record then
  runs clean with four rotating scenes, and two records fail exactly as
  before** - three frames, ten, thirty, the same counts as with a single scene.

  So rotation is not the fix, and the lead is retired rather than left hanging:
  a reused scene is a divergence from the closed stack, but it is not this
  failure. It also costs about a quarter of the frame rate, 57.8 against 79.7,
  so there is no reason to carry it. Reverted. The knobs are in the tree behind
  `sgx_dpm_watch` and `SGX_SPLIT_EVERY`.

  ### What the reference kernel does for several records: nothing

  `upstream/src/psb-kernel-source_*/psb_scene.c` and `psb_schedule.c` are in
  the tree and were read against this. The scene path knows nothing about draw
  records at all - it clears a scene, validates it and the TA memory, reloads
  the TA memory only if an offset moved, and advances `cur_scene`. Section 10
  of `gl-re/scene-management.md` says the same from the other side: records
  accumulate in the TA stream and the count is bounded only by that stream
  growing. So the kernel has no per-record handling to be missing, and the
  divergence is in the frame this driver builds rather than in how it is
  submitted.

  ### The sharpest form of the failure

  Putting the measurements together, and this is the statement to start from:

  | frame | result |
  | --- | --- |
  | one record, ~1200 indices (`sgx-egl-gears`) | 150 frames, clean |
  | two records, 6 indices each (`sgx-egl-blend`) | clean, repeatedly |
  | two records, ~1200 indices between them | third frame stalls |

  Splitting gears anywhere fails - after draw 2, 4, 8, 16, 31, 46, 64 or 88 -
  so it is neither the first record's size nor the second's. One block binning
  1200 indices is fine and two blocks binning 1200 between them are not, which
  is the shape of a per-block cost rather than a per-index one. What it is not, as far as anything here can see: the parameter heap's
  size, swept on both the driver's and the kernel's side; the scene's region
  array, cleared in full to no effect; and the scene being reused rather than
  rotated, implemented correctly and disproved.

  **And a correction to how the DPM was ruled out.** These notes said its page
  accounting does not move. That reading was taken before each submit, which
  would look identical whether or not the frame before had consumed pages and
  given them back - so it was re-taken immediately after the tiler finishes,
  where a frame's own cost has to be visible. Same answer: `tail 0x0b5e0000
  global 0 A/B/C 0x460 tailreg 0x420`, unchanged across four one-record frames
  and across the two-record frames that succeed.

  The obvious inference from that is too strong. It does not establish that no
  pages are allocated; it establishes that **these six registers are static and
  therefore say nothing either way**. They do not move even for a frame that
  bins twelve hundred indices successfully, so whatever tracks the allocation
  is somewhere this driver is not reading. The DPM is not eliminated - it is
  unmeasured, which is a different thing, and the next attempt should treat it
  that way.

  So the page table was read too, since it is a buffer object this driver owns
  rather than a register it cannot see: **2656 of 23552 dwords set, highest at
  2911, identical for one record and for two, every frame.** It is the mapping
  the driver installed, not a record of what the tiler took.

  That closes the measurement. Between a one-record frame that renders and a
  two-record frame that stalls, **nothing this driver can read differs at all**
  - not the six DPM registers, not the DPM page table, not the scene's live
  dwords, before the submit or after the tiler. The difference has to be in the
  parameter stream itself, which is to say in the draw records.

  ### And the draw records are right

  `SGX_DUMP_RECORDS=1` prints the array. One record against two, on the same
  frame of `sgx-egl-gears`:

```
one   rec 2: 42001456 0c02a204 81400885 40300000 00000000 0200103a 06000303
      rec 3: 62001018 0c02a201 c0000000 ...                   (terminator)

two   rec 2: 42001456 0c02a204 814000cc 40300000 00000000 0200103a 06000303
      rec 3: 42011016 0c02a204 814007b9 40300198 00000000 0200103a 06000303
      rec 4: 62001018 0c02a201 c0000000 ...                   (terminator)
```

  Every field checks out. `0xcc` plus `0x7b9` is `0x885`, the single record's
  index count exactly. The second record's index pointer is `0x40300198`, the
  first's plus `204 * 2` bytes. Its state block is `0x20110160` - the copy at
  heap `+0x100100` plus the in-window offset, which is where
  `ctx_emit_draw_records()` puts it - against `0x20014560` for the first, the
  frame's own. Both name the same vertex PDS program at `0x0200103a`, both
  carry the same kind word, and the terminator moved down one slot intact.

  So the records are as they should be. `SGX_DUMP_STATE=1` then checks what
  they point at, dword for dword, the copy against the frame's own:

  | | dwords differing | which |
  | --- | --- | --- |
  | `sgx-egl-blend`, two records, renders | 3 | ISP word, PDS_PRI, block pointer |
  | `sgx-egl-gears`, two records, stalls | 2 | PDS_PRI, block pointer |

  The failing case differs in *fewer* dwords than the working one, and
  correctly so: blend's records carry different depth state and gears' share
  it. Both repoints decode: PDS_PRI `0x0c001034` to `0x0c015008` is heap
  `+0x340` to `+0x140080`, that record's own copy of the primary PDS program,
  with the same twelve-dword data size in `[31:24]`.

  So the third frame failing where the first two do not is not explained by
  anything visible from here. Registers, DPM page table, scene contents, draw
  records and the state blocks they point at have all been read, and every one
  of them is either correct or identical between the frame that renders and the
  frame that stalls. There is nothing left to find by reading from this side.

### Going around it: uniforms in the vertex record - and this one works

  A frame needs several draw records only because a record's uniforms are fixed
  for the whole record. Put them in the *vertex record* instead, one copy per
  vertex, and consecutive draws with different values share a single record -
  a matrix per object without the multi-record path at all.

  The change is small because the layout is the one that already works: the
  record keeps its fourteen dwords and the uniforms go at dword 14 upwards,
  where the uniform DMA was putting them, so the compiled program, the
  attribute base and the epilogue are unchanged. `SGX_VTX_INREC=1` skips the
  DMA and `sgx_hwtcl_set_record()` widens the vertex fetch instead.

  The record comes out right - dumped, it is position, texture coordinate, the
  six viewport floats, then `0.725046 0.338095` for a rotation of 25 degrees
  scaled by 0.8, exactly as the caller set it - and the picture is still wrong.

  The width looked like the answer and it was not; neither was the bank. The
  fault was in this driver's own data path, and the record dump is what gave
  it away by being *right*: the staging record held the matrix correctly and
  the picture did not, so what went wrong was between the two.

  `ctx_upload_vertices()` copies the vertex elements it is given, and
  `sgx_hwtcl_draw()` was describing four of them - the two attributes and the
  viewport, dwords 0 to 13. The uniforms it had just written at dword 14
  upwards had no element covering them, so they never reached the vertex
  buffer and the shader read whatever the defaults left. Describing the whole
  width fixes it.

  **With that, a frame carries a matrix per object.** Measured on
  `sgx-egl-hwtcl` with `SGX_N_OBJECTS=n`, each quad textured and given its own
  transform, against the same program through the draw module:

  | objects in the frame | drawn on the part | picture |
  | --- | --- | --- |
  | 2 | 2 | byte-identical |
  | 4 | 4 | byte-identical |
  | 8 | 8 | byte-identical |
  | 16 | 16 | byte-identical |

  Every draw goes to the part and the frame holds **one** draw record, because
  what distinguishes the objects now travels in the vertices rather than in
  per-record state. The multi-record path that stalls is not involved, which is
  the point: the bug is routed around rather than fixed.

  That is the shape a compositor draws - a textured quad per surface with a
  matrix of its own - and it is what `kwin`, `hyprland` and Qt's scene graph
  ask for.

  The limit is what the primary attribute bank leaves: eighteen uniform dwords
  per object, once the fourteen-dword record is in front of them. A 4x4 matrix
  fits with two dwords over. `sgx-egl-gears` does not fit - its forty dwords of
  per-gear state would need a record of fifty-four - and it still goes through
  the draw module. Reclaiming the six dwords the viewport occupies in the
  record, by having the MTE apply it or by materialising it with `LIMM` the way
  the uniforms are in the other mode, would take the ceiling to twenty-four.

  That is where to start, and it is a bug in the kernel's per-frame
  reclamation rather than anything the vertex stage needs. Fixing it puts
  per-object uniforms on the hardware path straight away, because the
  program-copy machinery they ride on is already proven. `SGX_SPLIT_EVERY=64`
  on `sgx-egl-gears` at three frames is the reproducer, and it needs no
  hardware transform at all.

  Compiled and measured all the same: with its uniforms in the code
  `sgx-egl-gears` compiles to 113 USSE instructions and runs its vertex shader
  on the part at **163.6 frames per second against 78.4 through the draw
  module**, 2.1 times - with the wrong matrix on two of the three gears, which
  is why it is not the shipped path.
- **Triangles only** - lists, strips, fans, quads and quad strips are expanded
  here; points and lines go back to the draw module.

Both of the first two lift the same way: put the constants in the *secondary*
attribute bank, as the closed driver does, and leave the primary bank to the
record. That was taken as far as a hardware measurement and stopped short; what
follows is what it established, so the next attempt starts from it rather than
from the beginning.

**The binding is found, and it is not in the draw record.** `psb_ta_input_state`
(`psb_dri.so` `0x3b606`) emits a two-dword record into the parameter stream, and
its only call site in the whole binary is the tail of `emit_input_const_state`
at `0x29d59` - the function that builds the vertex constants program. Decoded
from the instructions at `0x3b6bf`-`0x3b6e5`:

```
w0 = reloc(program, rshift 4, mask 0x0fffffff, background 0x40000000)
w1 = ((data_dwords << 24) & 0xfc000000) | 0x0001e100
   | (((code_dwords * 4 + 15) >> 4) & 0xff)
assert((data_dwords * 4) % 16 == 0)
```

There is no attribute-count field in it. The parameter stream is a sequence of
self-describing records and word 1's constant is the kind: `0x0002a200` opens a
draw block (`gl-re/vertex-pipeline.md` section 6.1), `0x0001e100` is this one.

**The record is accepted by the hardware.** Prepending it to the parameter
stream - which means shifting every draw record by two dwords and every
relocation's `where` with them - and pointing it at a bare `HALT` leaves the
frame rendering byte-identically. So the form, the placement and the shift are
right.

**What is not yet right is the program it names.** Pointing the record at a
`DOUTD`+`HALT` that DMAs the uniforms leaves the tiler unfinished - `events2
0x00000048`, no MMU fault - and so does pointing it at the frame's own vertex
PDS program at heap `+0x3a0`. The reason is visible in the emitter at
`0x29d06`-`0x29d26`: the program it builds is not a constants DMA, it is the
*whole* vertex PDS program -

```
07030223   movs doutd, ds0[0], ds0[1], ..     constants
[07601763  movs doutd, ds1[0], ds1[1], ..]    the split second half, if any
07042345   movs doutu, ds0[2], ds0[3], ds1[2] launches the USE program
af000000   halt
```

- so this binding *replaces* what draw-record word 5 binds rather than adding to
it. The next attempt has to build that whole program, data segment included, and
drop the word-5 binding; the two cannot both be present.

Two things were also ruled out along the way. Draw-record word 4, zero in every
captured record and sitting right in front of word 5, is not a spare binding:
`gl-re/vertex-pipeline.md` section 6.2 has it as the base-index field, and
writing a program address there shifts every index by that address. And the
secondary attribute bank's block count in the bit-6 group's middle word
(`gl-re/state-model.md` section 7.0.2, bits [24:18]) is not what is missing -
setting it changes nothing on its own.

**What the two programs actually are**, decoded with `tools/isa-pds/pds-dis`.
This frame's vertex PDS program, at heap `+0x3a0` (data) and `+0x3d0` (code):

```
67800070  mul ds1[48], ir0.l, ds1[0].l               index times stride
2f030343  movsa doutd, ds0[0], ds0[1], ds1[48]       fetch the record
030803e5  (if0) movs doutu, ds0[4], ds0[5], ds1[1]   launch the USE program
af000000  halt
```

and the capture's constants program, which `emit_input_const_state` builds:

```
07030223  movs doutd, ds0[0], ds0[1]                 the constants
07601763  movs doutd, ds1[0], ds1[1]                 its split half, if any
07042345  movs doutu, ds0[2], ds0[3], ds1[2]         launch the USE program
af000000  halt
```

Both carry a `DOUTU`. The one in this frame's program is predicated on `if0`,
which `tools/isa-pds/README.md` records as *the vertex task launch predicate* -
so the two are not simply alternatives, and which of them launches the shader
depends on a condition the hardware supplies.

The capture's data segment resolves too: at `+0x459c` the block is
`{const_addr, 01e0000f, 00202229, 04000000}` and at `+0x4600`
`{200145dc, 80001000}`, so `ds0[k]` is data dword `k` and `ds1[k]` is data
dword `8 + k`. `00202229` decodes through `xpsb_heap.c`'s `DOUTU_W` as
execution address `0x220` with the wait-on-DMA dependency.

**Three more things measured and ruled out.**

* *The bank is not selectable in the DMA control word.* Bits 19, 20 and 30 are
  the only ones the decoded field list leaves unaccounted for, and a capture's
  constants DMA reaches the secondary bank with the same attribute offset 0
  that the record's DMA uses to reach the primary one. All eight combinations
  of those three bits, with the shader compiled to read `sa`, fail.
* *The input-state record does not rebind this frame's vertex PDS program.*
  Pointing it at heap `+0x3a0` with the right data and code sizes fails, and
  still fails with draw-record word 5 cleared so that only one binding is live.
  So it names a different program slot, not an alternative route to the same
  one.
* *The MTE will apply the viewport, but the texture coordinate does not
  survive it.* Adding state group 12 - mask `0x4f41` to `0x5f41`, group 14
  sliding down, the block's DMA control `0x81c0000e` to `0x81e0000f`, the new
  word zero - makes the part transform and divide: coverage comes out within
  nineteen pixels of correct with the program emitting clip space and no
  epilogue at all. The colours do not: 9063 pixels of 16384 differ. This
  repeats the earlier result in this section, now with a *compiled* vertex
  program rather than the pass-through, and two further explanations were
  tested and are wrong - moving the coordinate to output slot 1, 2 or 3 changes
  nothing, and neither does writing the real coordinate into the record's
  coordinate slot in case the texture unit iterates from the record.

  This route is worth finishing even so: it frees the six record dwords the
  viewport occupies, which would take the uniform ceiling from eighteen dwords
  to twenty-four. That still does not reach a shader like `sgx-egl-gears`,
  which needs forty.

**Where the blocker actually is, isolated.** A vertex program that merely
*names* an `sa` register - no DMA anywhere, the uniforms simply compiled to the
secondary bank and that bank left unfilled - leaves the tiler unfinished,
`events2 0x00000048`, no MMU fault. It does not render a wrong picture from
whatever the bank held; the task stops. So the vertex task has **no secondary
attribute bank allocated at all** in this frame, and that allocation, not the
DMA that would fill it, is the one thing missing.

That first showed up with a confound and was re-measured without it. Compiling
the uniforms into `sa` also lets the codegen put an immediate in the literal
pool, and `ctx_upload_pools()` writes a pool into the heap at its `sa` index -
which for a vertex program lands on live frame state. The rule that a vertex
program has no reachable pool now applies to every vertex program through
`uir_codegen_opts::vtx_no_literal_pool`, whatever bank its uniforms are in,
rather than only when they are primary attributes. With no pool to upload, the
task still stops.

**The closed driver has no vertex secondary program either.** `strings` on
`psb_dri.so` has `psb_ps_primary.c`, `psb_ps_secondary.c` and `psb_vs.c` with
`upload_vs_pds_primary` and `upload_vs_pds_primary_hw` - and no vertex
secondary. So the `sa1..sa16` its compiled vertex program reads are not filled
by a secondary program at all; they are filled by `emit_input_const_state`,
whose program is bound by the input-state record and, as the emitter at
`0x29d06` shows, ends in the `DOUTU` that launches the shader.

**That program is built here now, and it stalls.** `sgx_hwtcl_input_const_state()`
lays out exactly what the capture shows - twelve data dwords with the constants
address and DMA control at `ds0[0..1]`, the three `DOUTU` words at `ds0[2]`,
`ds0[3]` and `ds1[2]` copied from this frame's own vertex program, `0x04000000`
or-ed into the second because the capture has bit 26 set there, and the code
`doutd`/`doutu`/`halt` after them. The tiler does not finish. It does not
finish with the draw record's own `(if0) doutu` replaced by a `halt` so that
only one program launches the shader either.

**And the failure is not about the bank.** Aiming the same program's `DOUTD` at
`pa14` - where this frame's own uniform DMA puts the matrix, and where the
shader is still compiled to read it - stalls just the same. So an input-state
program that does *anything* stops the tiler, while one that is a bare `HALT`
leaves the frame rendering byte-identically. The record, the two-dword stream
prefix and the relocation shift that goes with it are all sound; what is wrong
is something about the program's context - its data segment base, the `ds0`
against `ds1` split, or a field of the record that is still read as constant.
The scaffolding is in the tree behind `SGX_VTX_SA`, with `SGX_TA_HALT` as the
control that proves the machinery, so the next attempt starts from a working
harness.

Four candidates for the allocation field were tested and none is it:

* the bit-6 group's middle word, bits [24:18], which is the field
  `emit_mte_state` computes as `((4 * nconst + 127) << 11) & 0x01fc0000` and
  which does allocate the *fragment* task's bank - one, two and four blocks all
  leave the task stopped;
* heap dword `0xf1`, the vertex `DOUTU`'s third word, `0x0000000c` on the
  capture's hardware path against zero here - swept over 12, 16, 24, 34, 36,
  40, 48, 64 and 128 with the uniforms placed past `pa31`, and it never lets
  them be read.
* heap dword `0xed`, the `DOUTU`'s second word, whose `[31:27]` is the
  temporary count. The capture's hardware path has `0x04000000` there against
  zero here, so bit 26 is set exactly on the path that uses `sa`; or-ing it, and
  the neighbouring bits, changes nothing.
* heap dword `0xec`'s low nibble, 4 here and 9 on the capture, which
  `xpsb_heap.c` carries per block precisely because what it selects is not
  established. It is **not a mode field**: the relocation table has three
  records against `0xec`, and the first masks `0x0000000f` - the kernel writes
  that nibble as part of the USE address. Overwriting it after relocation only
  breaks the launch, so the 9-against-4 difference is a different program base
  register, not a setting.

**A note on how the bank depth was measured.** The first attempt at it was
wrong in a way worth recording: with the uniforms moved past `pa31` the
compiled program is rejected by `sgx_pipe_compile_vs()` for naming too many
primary attributes, the draw silently goes back through the draw module, and
the output is then identical to the software path *because it is the software
path*. Every measurement here now counts the debug line the hardware path
prints per draw and reports it as `on-part=`, so a fallback cannot be read as a
pass. With that counter in place the boundary is exactly `pa31`: sixteen
uniform dwords at attribute offset 14 and at 16 render correctly on the part,
and at 18, 20, 24 and 32 they do not.

### The measurements this replaced

Two, on this driver's own frame, from before any of it ran:

- **The vertex program slot is live and writable.** Replacing the frame's
  pass-through at USSE `+0x140` with the same instructions changes nothing, and
  replacing it with an `emitvtx` that moves no registers makes the geometry
  degenerate and cover the whole surface. So a compiled vertex program can be
  put there.
- **The viewport group is inert on this path.** The state block carries it, with
  the right numbers - `64, 64, 64, -64, 0.5, 0.5` for a 128x128 target, which is
  `x + W/2, W/2, H/2 - y, -H/2, (n+f)/2, (f-n)/2` exactly - but handing the
  hardware NDC instead of screen space draws one pixel of sixteen thousand. The
  hardware is not transforming; it is reading the coordinates as pixels.

So the pieces are: a program that transforms, its matrix in the secondary
attribute bank, and a viewport group that is live. The third is the blocker.

`work/tcl-capture/README.md` enumerates the whole delta between the two paths
for one captured quad - 55 bytes of parameter heap, four dwords of vertex
format, a 4x4 matrix block at `+0x0459c` and three PDS words - which reads like
a recipe to copy. It is not one, because those offsets are the binary driver's
heap layout and this frame is a reconstruction. Checked, word for word: the four
vertex-format dwords do line up, and this frame holds the software value at each
of them. The three PDS words do not. At `+0x04490`, `+0x044e8` and `+0x04568`
this frame holds `movs doutt, ds1[0], ds1[1], ds0[16], ds0[16]` and two like it -
already at the data-segment indices the capture calls the hardware form, with
different operands in different positions. They are not the same instructions,
so the capture's before-and-after cannot be applied to them.

### What makes the viewport group live

Found, and it is not the vertex PDS program. The per-draw state block is a
bitmask followed by each present group's words in order; this frame's mask is
`0x4f41` - groups 0, 6, 8, 9, 10, 11 and 14 - and **group 12 is not among
them**. Bit 16 of group 12 is recorded in `GL-IMPLEMENTATION.md` as "set when
vertices were transformed on the CPU, not a shading bit", and a frame that never
emits the group cannot say otherwise.

Adding it, with bit 16 clear, makes the part apply the viewport. Measured on
one draw record with its own state block, the same quad handed to the hardware
in NDC rather than screen space:

| group 12 | result |
| --- | --- |
| absent | 1 pixel of 16384 - the coordinates are read as pixels |
| present, bit 16 clear | correct, and the sampled colour matches softpipe |
| present, bit 16 set | nothing drawn |

So the transform hardware is reachable from this frame, and the group also
carries the cull mode and the shade model that `sgx_raster_word()` has been
computing with nowhere to put it.

What is not yet right is what the texture unit iterates. With the part
transforming, the position comes out correct - coverage matches the software
path exactly - and the texture coordinate does not: the quad samples the
opposite corner of its texture. Three things were tried and none of them is it:

- **Writing the caller's viewport into group 8.** The group is live and
  writable - halving its x scale halves the coverage - but flipping the sign of
  the y scale changes nothing at all, so the orientation is not only there.
- **The capture's four vertex-format dwords**, at `+0x003a4`, `+0x003b4`,
  `+0x003c0` and `+0x003c4`, with the record grown from eleven floats to twelve.
  Coverage fell to 521 pixels of 16384: those offsets line up but their meaning
  does not transfer.
- **A wider pass-through.** The frame's vertex program is
  `mov.skipinv.repeat8 o0, pa0`, which moves only the first eight floats of the
  record, so an eleven-float record should need eleven. Assembling `repeat11`
  (`28a1a001`) and `repeat12` and putting each in the slot changes nothing.

- **The record's colour slot.** With the part transforming, the coordinate
  reads as a constant `(1, 1)` - the sampled texel is the texture's last one
  wherever you look - and the record's colour defaults to `(1, 1, 1, 1)` when
  the shader has no colour varying, which would explain it. Setting that
  default to 0, 0.25 and 0.75 changes nothing.

- **The entire captured delta.** `work/tcl-capture/heap-sw-4400.bin` against
  `heap-hw-4400.bin` is the complete before-and-after of this region of heap
  between the two paths - 22 dwords - and this frame holds the software value at
  every one of them. Applied whole: the state group mask `0x4f41` to `0x5f41`
  with group 14 sliding down, the block's word 1 `81c0000e` to `81e0000f`, the
  4x4 identity matrix and its descriptors at `+0x459c`, the four PDS words at
  `+0x4610`, the vertex format, and the three `movs` whose operand selection
  changes. With the vertex format included, 521 pixels of 16384. Without it,
  the coverage is right and the coordinate is the same constant as before.

  The three `movs` are why. In the capture they are `00201629`, `00201829` and
  `00201a29`; in this frame they are `00201604`, `00201804` and `00201a04` -
  same instruction, different destination, which is to say a different program.
  Patching the field that moves in the capture patches a different instruction
  here.

So the coordinate the texture unit iterates, on the transforming path, is a
constant that depends on nothing in the vertex record and nothing in the vertex
program. It is not the program's outputs, not the coordinate slot, and not the
### The way round it

All of the above is about making the *part* transform - putting the frame on the
hardware TCL path, where the viewport group is live and the vertices arrive in
NDC. There is a second way, and it needs none of it.

**A vertex program that computes runs in this frame unchanged.** Putting
`mov o0, pa1 / mov o1, pa0 / mov.repeat6 o2, pa2 / emitvtx.end.freep` in the
slot - a program that swaps x and y rather than copying - changes what is
rendered, with the frame otherwise exactly as it ships: screen space out, no
group 12, the iterator untouched. So the vertex stage does not have to move to
the hardware TCL path at all. It can stay on the path that works, with the
program doing the transform and writing screen space, which is what the frame
already expects of it.

That turns the remaining work from a decode into a build: compile the caller's
vertex shader for `UIR_STAGE_VERTEX`, which the compiler already does, append
`emitvtx.end.freep`, put it in the slot at USSE `+0x140`, feed the record the
caller's raw attributes rather than the draw module's transformed ones, and
append the viewport to the program. `sgx_context` had the vertex fetch for
exactly that before the draw module was wired in front of it.

### The recipe exists, in this repository

`sgxtri --hwtcl` already runs the per-vertex transform as a USSE program, and
`--hwlight` the directional light with it. Both are diffed against the CPU path
on hardware and both are **pixel-identical** - the worst disagreement is six
pixels in 256000, edge ties, with identical coverage. So hardware vertex
processing on this part is not an open question; it is a port. From
`tools/baremetal/README.md`, three things change against the software-TNL frame:

- **The vertex program does not fit at `XPSB_USSE_VTX_OFF`.** That is a 32-byte
  slot - four instructions - and a transform is nineteen. It goes to
  `USSE+0x280`, and the three `USE_REG`/`USE_OFFSET` relocations that build the
  vertex `DOUTU` are retargeted there. This is why every four-instruction
  program tried in this driver misbehaved: the slot was full.
- **One more `DOUTD` in the vertex PDS.** `0x07040223`, `movs doutd, ds0[2],
  ds0[3], ..`, inserted between the indexed vertex fetch and the `DOUTU`, with
  `ds0[2]`/`ds0[3]` - heap dwords `0xea` and `0xeb`, the second-descriptor
  slots, unused at eleven dwords - holding the uniform block's address and its
  DMA control word. The extra instruction pushes the program's `HALT` onto the
  identical `HALT` of the vertex secondary program at `heap+0x3e0`, so nothing
  moves. That is the constants path this driver does not have.
- **A fourteen-dword record**, which is what `ntex = 2` gives, so that `pa14`
  onwards is free for the uniform block. Reached through
  `xpsb_heap_set_ntex()` rather than by patching the stride dwords by hand -
  which is why patching them by hand here produced 521 and 1970 pixels.

The uniform DMA control word is `hwtcl_dma_ctl()` in `sgxtri.c`: burst in
[24:21], line count in [7:4], attribute offset in [18:8], and a divisor search
for transfers above sixteen dwords, settled on hardware.

Speed, three gears at 1200 triangles: 169.5 fps on the CPU path against 161.6
with `--hwtcl` and 164.5 with `--hwlight`. Host geometry halves and the
fourteen-dword record costs more upload, so the transform alone is a small net
loss at this size and the lighting is the better half of the trade. Worth
knowing before treating this as a performance change rather than a
correctness-of-architecture one.

### How far the port got

Four of the five pieces are written and none of them is the hard part:

1. the record widened to fourteen dwords through
   `xpsb_heap_set_ntex(heap, 2)`, rather than by patching the stride;
2. the vertex program moved to `USSE+0x280`, with the three
   `USE_REG`/`USE_OFFSET` records whose `pre_add` is `XPSB_USSE_VTX_OFF`
   retargeted in the flush, the way `frame_relocate()` does it;
3. the secondary null program's `HALT` moved to `heap+0x400` and
   `XPSB_HEAP_PDS_SEC` repointed at it after the relocations - at two units the
   primary PDS code reaches `heap+0x380` and would land on it;
4. the second unit given the first's descriptor, so the PDS generator does not
   bake in a half-built one.

With all four, on a **cold-booted** machine, the frame faults:

```
tiler did not finish (events 0x00000000)
tiler: MMU fault at 0x40ccc000, requestors: PBE
```

`0x40ccc000` is inside the scene window and past the scene's end, so what is
short is the scene rather than the parameter heap. That matters, because the
first time this was run - on a machine left locked up by an earlier attempt -
it reported "the DPM did not take the heap" instead, which is the lock-up's
symptom and not this. Any measurement of this path has to start from a cold
boot.

`sgx_scene_info()` sizes the scene from the render size alone. Two sampled units
mean fourteen dwords a vertex rather than eleven and the tiler writes
proportionally more, so the scene has to grow with the record - and the cookie
is not one number but a set of offsets, `cookie[7]` through `cookie[11]`, so
scaling it is not a multiply. That is the next piece, and `sgxtri` computes its
own, so its cookie for `SGXTRI_NTEX=2` at the same render size is what to hold
this against.

The fifth piece, the one none of this reaches yet, is the uniform `DOUTD`:
`0x07040223` spliced into the vertex PDS code with heap dwords `0xea` and `0xeb`
holding the block's address and `hwtcl_dma_ctl()`'s control word.

### The viewport, computed on the part

Done, and byte-identical to softpipe. The vertex program

```
mov.repeat11 o0, pa0        everything through
fmad o0, pa0, pa4, pa6      x * sx + tx
fmad o1, pa1, pa5, pa7      y * sy + ty
emitvtx.end.freep
```

with the viewport's scale and translate carried in the record's four colour
floats and the draw module given an identity viewport, renders a textured quad
that matches softpipe exactly. The part does the transform; nothing on the CPU
touches the coordinates.

Two things had to be right, and both cost a while:

- **The frame's vertex program is `mov.repeat11 o0, pa0`, not `repeat8`.** The
  slot table in `xpsb_frame.c` says so - `0x28a1a001a0000000` at `0x0140` - and
  eleven is the record's float count. Every earlier experiment here used
  `repeat8`, taken from `work/tcl-capture`'s software-path listing, which is a
  *different frame's* program. That is why the texture coordinate kept
  disappearing: eight registers copied out of eleven, and the coordinate is the
  last three.
- **The record's dword count less one is bits [47:44] of the *first*
  instruction**, which `xpsb_frame.h` states outright. So the counting move has
  to come first and the arithmetic after it, overwriting what it copied. A
  program that opens with the `fmad` declares two dwords and loses everything
  past them.

What is not solved is where to put the viewport for a shader that uses its
colour. Growing the record to fifteen floats - the stride and DMA-count dwords
at `0x3a4` and `0x3c0`, plus state group 10's output count in bits [28:24] -
draws 1970 pixels of 16384, so something else is sized by that record and has
not been found. For a compiled vertex shader the constants belong in the
secondary attribute bank anyway, which is the vertex PDS's constants DMA, so
that is the thing to build rather than a bigger record.

### The vertex task, mapped

The vertex program's data segment is based at the vertex-fetch descriptor,
`0x3a0`, not at the pixel PDS's `0x340`. `ds1[0]` there is the vertex stride -
`0x2c`, forty-four - which is what the fetch program multiplies the index by,
and that is what fixes the mapping. So the vertex PDS reads:

```
mul   ds1[48], ir0.l, ds1[0].l                  index x stride
movsa doutd,  ds0[0], ds0[1], ds1[48], ds1[48]  fetch the record
movs  doutu,  ds0[4], ds0[5], ds1[1], ds1[1]    issue the vertex program
halt
```

which puts the USE task's payload at heap `0x3b0`, `0x3b4` and `0x3c4`, exactly
mirroring the fragment task's `0x340`, `0x344` and `0x360` - and `0x344` is the
temporary count this driver already had to find. `0x3b0` **is** relocated: the
table has three records at heap dword `0xec` with `pre_add 0x140`, the vertex
slot, `arg0 = 0x10` and data master 0, which is the program's address with a
size of sixteen. `0x3b4` is not relocated, so a driver may write it; the
capture sets it from 0 to `0xe0000000`, twenty-eight in bits [31:27].

Setting it makes no difference here, so whatever bounds a longer vertex program
on this frame is not that field. That is the open question, and it is a narrow
one: **a two-instruction vertex program keeps the texture coordinate and a
four-instruction one loses it**, with the geometry correct either way and
nothing else changed.

Two further questions behind it: whether the secondary attribute bank the
literal pool uploads into is readable from a vertex program as it is from a
fragment one, and what does the clipping the draw module does today.

The rest of this section is the other route, kept because it says what does not
work.

colour slot. What is left is the DOUTI that the vertex PDS program configures -
the undecoded piece, arrived at from the other side and with three of its
alternatives ruled out by measurement rather than by argument.

The older note about orientation: the captured viewport floats are
`64, 64, 64, -64, 0.5, 0.5` for a 128x128 target - `x + W/2, W/2, H/2 - y,
-H/2` - and that `-H/2` is a y-flip the CPU path does not apply, so switching
the whole driver over renders every texture upside down. Writing the caller's
own viewport into the group in place of the captured floats did not change it,
which says the flip is not only in group 8. That is where this stands, and it
is why the driver still hands the hardware screen space: a correct slow path in
preference to a fast wrong one.

The rest - a vertex program that transforms, and its matrix in the secondary
attributes - is still where `work/tcl-capture/README.md` leaves it, under
"Not yet done": the hardware path's vertex PDS program,
`upload_vs_pds_primary_hw` at `0x4252D`, and decoding the vertex PDS at all,
which needs program boundaries out of the command stream because the heap
interleaves PDS code with float data.

## Textures

A caller's texture is sampled by a caller's GLSL, and at 64x64 the result is
byte-identical to softpipe rendering the same program on the same machine.

The texel is **delivered, not sampled**: this frame's texture unit samples per
fragment and hands the result over as a primary attribute - `pa0` is the
iterated colour and `pa[1 + u]` is unit *u*'s texel. A `TEX` therefore compiles
to a read of that register, and the coordinate is the iterated one, out of the
vertex record's coordinate slot. A computed coordinate has no path and is
refused rather than sampled somewhere else.

### What it took, and one wrong turn

The descriptor **is** read, and textures work from 8x8 to 256x256, power of two
or not. An earlier version of this document said the opposite - that not one
bit of either texture-state word reached the hardware - on the strength of a
bit sweep that found nothing. The sweep was right and the conclusion was wrong:
`sgx_set_sampler_view()` had been written as an argument to the driver's debug
macro, so with `SGX_DEBUG` unset it was never called and no descriptor was ever
written. Every measurement in that sweep ran with it unset.

The same mistake had already cost a framebuffer bind. A call that has to happen
is not a debug argument, and the macro now says so where it is defined.

Checked against softpipe rendering the same program on the same machine, a
128x128 readback:

| texture | difference |
| --- | --- |
| 8x8 through 256x256, power of two | none, byte-identical |
| 48x48 and 100x100, not powers of two | none, byte-identical |
| 64x64 with GL_LINEAR | 3296 pixels, worst channel 5/255 - filter rounding |
| 64x64 with GL_REPEAT, coordinates x3 | none, byte-identical |

### Every size, and the two "defects" that were not

The sweep above stopped at 256 and found two sizes wrong. Both readings were
mine and both were wrong. The full sweep - every power of two from 1 to 2048
and twenty non-powers between - splits cleanly:

| sizes | result |
| --- | --- |
| 1 … 256, powers of two | byte-identical |
| 3, 5, 6, 7, 12, 20, 24, 33, 36, 40, 48, 100, 127, 129 | byte-identical |
| 512, 1024, 2048 | differ |
| 17, 37, 63, 255, 300, 333 | differ |

Every non-power-of-two failure differs by **exactly 230 pixels**, the same
count for 17, 37, 63 and 255 alike - which is already the wrong shape for a
layout bug, since a wrong pitch does not corrupt the same number of pixels at
four unrelated sizes. Mapping where those pixels are settles it: they are a
handful of **one-pixel-wide full-height columns and full-width rows**, not
blocks. That is off-by-one texel selection at a boundary, not corruption.

Two controls confirm it. A **flat texture**, which makes texel choice
invisible while exercising byte-for-byte identical addressing, is
**byte-identical at every size through 2048** - so the pitch, the padding and
the descriptor's size field are all correct at every size the cap allows.
Shifting the coordinates so texel edges miss pixel centres makes 17 and 63
identical too.

So there is no padded-pitch defect at 37x37 and no size-field limit at 512x512.
Both entries were wrong and both are withdrawn. What is left is that this part
and a reference rasteriser round the texel coordinate differently at an exact
boundary, which GL does not require them to agree on. It shows as a seam or two
under magnification; under minification, where 512 and above sit when drawn
into a 128-pixel readback, the same fractional difference crosses a texel edge
more often and there are more seams. Minification is what mipmapping is for,
and mipmapped sampling is exact - see below.

### Mipmapping

Implemented and exact. A power-of-two texture with a mip chain is laid out
**twiddled**, which is what the hardware requires: levels packed contiguously
at `offset(n) = cpp * sum of w*h below n`, texels in Morton order. The
descriptor carries the level count in word 0 bits 20:17, and the 0xF the
capture holds is that field saturated - which is how "not mipmapped" is
spelled. Bit 9 picks trilinear.

Measured against a reference rasteriser on the part, with a chain whose every
level is a flat colour of its own so the colour that comes back names the level
the hardware chose:

| what | result |
| --- | --- |
| every power of two, 2 through 2048 | every level selected correctly |
| the same with `LINEAR_MIPMAP_LINEAR` | every level selected correctly |
| patterned level 0, 2 through 512 | byte-identical - this is what tests the swizzle |
| `glGenerateMipmap` | correct; two channels of one level differ by 1/255 |

`glGenerateMipmap` is the driver's own 2x2 box reduction. Mesa only asks the
driver for it if `pipe_caps.generate_mipmap` is set, and otherwise falls back
to rendering into each level - which a twiddled surface cannot be a target for,
so without that cap the generated levels came back empty.

Three transfer paths - `texture_subdata`, `resource_copy_region` and the scaled
blit - took a level argument and ignored it, writing every level over level 0.
Mesa uploads a chain one level at a time through a staging resource of its own,
so that alone left every level but the base unwritten, and the first hardware
run showed level 0 correct and everything below it black.

**Non-power-of-two textures do not mipmap.** They cannot be twiddled, and the
hardware walks a linear chain correctly for only the first three or four levels
before diverging by a rule that has not been found - see gl-re/textures.md
section 3.2, where the settling test that section asked for is now recorded.
The levels are still allocated and uploaded; the sampler is told there is one
of them, so such a texture samples its base level rather than reading garbage.

## What is still fixed

- **The target's channel order.** The frame does not program the pixel-format
  field of the render target, so only the order the capture used comes out
  right, and the driver refuses the other rather than letting mesa/st choose
  something it cannot deliver.
- **The clear colour is 21 bits.** It is the immediate of a USSE program, so
  the red channel keeps five of its eight. Black is exact.
- **Only 32-bit float vertex formats.**
- **Non-power-of-two textures do not mipmap** - they sample their base level.
  Power-of-two ones mipmap exactly at every size from 2 to 2048.
- **Nearest-filter texel choice differs from a reference rasteriser at exact
  texel boundaries**, which GL does not require them to agree on. It is a seam
  of single pixels, it is invisible on a flat texture at any size, and
  mipmapped sampling is exact.
- **`GL_LINEAR` is not bit-exact against softpipe** - about a fifth of the
  pixels differ by at most 5/255, which is filter rounding rather than a
  defect, and worth stating because a byte comparison is the wrong test for it.
