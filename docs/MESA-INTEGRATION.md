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

`meson.build` here is the file that belongs at
`src/gallium/drivers/sgx/meson.build`. The sources it names come from three
places in this tree, because the driver deliberately does not duplicate them:

| from | what |
| --- | --- |
| `driver/gallium/`, `driver/winsys/` | the driver itself |
| `tools/usse-cc/`, `tools/isa-usse/` | the compiler: TGSI in, SGX535 out |
| `tools/xpsb-open/` | the frame generators, reverse engineered on hardware |

## Doing it

```sh
mesa=/path/to/mesa-26.2.1
mkdir -p $mesa/src/gallium/drivers/sgx
cp driver/gallium/*.[ch] driver/winsys/sgx_winsys.[ch] \
   driver/kernel/sgx_cookie.h driver/kernel/sgx_check.h driver/kernel/sgx_drm.h \
   driver/mesa/meson.build                                $mesa/src/gallium/drivers/sgx/
cp tools/usse-cc/tgsi/*.[ch] tools/usse-cc/usse_ir.c \
   tools/usse-cc/include/usse_ir.h tools/usse-cc/backend/usse_cg.c \
   tools/usse-cc/backend/usse_isa.[ch] tools/usse-cc/backend/usse_backend.h \
   tools/isa-usse/usse-core.c tools/isa-usse/usse.h        $mesa/src/gallium/drivers/sgx/
cp tools/xpsb-open/*.[ch]                                  $mesa/src/gallium/drivers/sgx/
```

Two lines hook it into Mesa's build, both alongside the existing `i915` entries:

- `meson.build`: `with_gallium_sgx = gallium_drivers.contains('sgx')`
- `meson.options`: add `'sgx'` to the `gallium-drivers` choice list
- `src/gallium/meson.build`:

```meson
if with_gallium_sgx
  subdir('drivers/sgx')
else
  driver_sgx = declare_dependency()
endif
```

Then:

```sh
meson setup build -Dgallium-drivers=sgx -Dvulkan-drivers= -Dplatforms= \
  -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dgles1=disabled \
  -Dgles2=disabled -Dopengl=false -Dllvm=disabled -Dshared-glapi=disabled \
  -Dvideo-codecs=
ninja src/gallium/drivers/sgx/libsgx.a
```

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

It shows the driver is a Gallium driver in the sense the build system means: it
compiles under Mesa's flags, its vtables have the right shapes, it is in the
loader's table, and it links into the DRI shared object with the right driver
name.

It also, now, renders. `make hw-gallium MESA=<mesa source root>` builds
`test/sgx_hw_gallium.c` - the same vtable sequence `pipe-test` drives into a
mock kernel - as a static 32-bit binary against the real module:

```
$ ./sgx-hw-gallium /dev/dri/renderD128 out.ppm
Gallium driver on /dev/dri/renderD128
  screen: SGX535, Imagination Technologies
  shaders compiled and bound
  framebuffer 128x128, objects allocated and bound
  draw: 1
  flush: 0 draw(s) left pending
frame submitted and completed through the Gallium driver
wrote out.ppm (128x128)
```

On a Nokia Booklet 3G the frame comes back bit-identical to `work/bm-tri.ppm`,
the bare-metal reference, repeatably and with no MMU fault. Everything from
`pipe_context::draw_vbo` down - shader compilation, object allocation and
binding, the DPM heap load, the relocation pass, the tiler and the render - is
this project's code running on the hardware.

## What the hardware run covers

The test binds its own vertex buffer through `set_vertex_buffers`, with a
triangle deliberately unlike the frame's built-in one, and compiles its
fragment shader from TGSI tokens. On hardware:

- the rendered triangle's outline matches the vertices the caller supplied,
  row by row - the geometry is the application's, not the capture's;
- the fragment colour is the caller's per-vertex red, green and blue,
  smoothly interpolated across 4225 distinct colours;
- the frame is byte-for-byte what the hand-written reference program
  `mov o0, pa0` produces, so the compiled program is not merely running, it is
  producing the right pixels.

Two defects had to be fixed to get there, both real and both invisible to the
host tests:

- the backend ended every fragment program by packing four floats into `o0`
  with `pcku8f32`. The frame delivers the interpolated colour already packed as
  an 8888 dword in a primary attribute, and the pixel back end reads `o0` as
  that same dword, so packing it again produced a flat colour. Ending the
  program is a move; `uir_codegen_opts::frag_out_packed` selects it.
- nothing set the task's temporary-register count, heap dword `0xd1` bits
  [31:27]. The captured program used no temporaries, so a compiled one writing
  `r16` wrote out of range and the move that read it back returned something
  else. The driver now writes `uir_codegen_result::ntemps`, which for this
  shader is exactly the 20 that makes it correct.

## glxgears

`make hw-gears MESA=<mesa source root>` builds `test/sgx_hw_gears.c`, which
takes the three-gear scene from `tools/baremetal/gears.c` - the same geometry
`glxgears` draws, transformed and lit on the CPU because the frame's vertex
program is still the captured pass-through - and puts it through
`pipe_context`: 1680 vertices, 800 triangles, the caller's colours, depth
tested.

```
$ ./sgx-hw-gears -o gears.ppm
glxgears through SGX535 on /dev/dri/renderD128
  320x240: 96 macro-tiles, parameter heap 10624 KiB, scene 8992 B
  frame 0: 1680 vertices, 800 triangles, angle 0
```

It renders the three gears correctly at 320x240 - teeth, Gouraud shading and
the depth-tested interlock - and `-a <degrees>` rotates them.

### On the panel

`--fb` blits each finished frame into the VESA framebuffer the BIOS left, so the
gears are visible on the machine's own screen rather than only in a PPM. The SGX
renders; this is only how the result becomes visible, centred and unscaled, so
what reaches the panel is exactly what the GPU produced.

```
$ ./sgx-hw-gears -s 800 592 --fb -n 30
  panel: 800x600, 32 bpp, stride 3200
  frame 0: 1680 vertices, 800 triangles, angle 0
  frame 29: 1680 vertices, 800 triangles, angle 58
```

Thirty frames in one context, animated, measured on the machine:

| size | 30 frames | rate |
| --- | --- | --- |
| 320x240 | 681 ms | 44 fps |
| 640x480 | 1792 ms | 16 fps |
| 800x592 | 2619 ms | 11 fps |

Multi-frame in a single context used to fail on the second frame, and the larger
sizes never completed at all. Both were the direct-map aliasing bug - see
`driver/docs/LOADING-ON-HARDWARE.md`, "The bug that looked like every other bug".

### Where it stops, and why

Every render size tried now works - 320x240, 480x352, 640x480 and 800x592 -
and the frames are byte-stable. What is still missing is an
out-of-parameter-memory path: `sgxtri` recovers from one with a partial render
and this driver does not, so a scene large enough to exhaust the heap will fail
rather than degrade.

A long investigation into the DPM's limit derivation is recorded in the git
history and was a dead end: the heap sizing was never wrong. Measured with
`SGXTRI_PARAM_ACCOUNT=1`, a gears frame touches 25 pages at 320x240 and 41 at
640x480 against 779 to 1003 available.

## What is still fixed

The vertex program is not the caller's. `create_vs_state` compiles and binds a
vertex shader, but the frame still runs the captured pass-through, so positions
arrive in screen space rather than being transformed - the caller supplies
screen coordinates. Only 32-bit float vertex formats are accepted, and a draw
is always non-indexed: `ctx_upload_vertices()` emits sequential indices and
ignores an index buffer. The texture the frame carries is the generated
checkerboard, not a caller-supplied one.
