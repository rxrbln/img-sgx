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

Not on the part. The hardware's vertex program is still the captured frame's
pass-through, so a caller's vertex shader is executed by Mesa's draw module on
the CPU - the arrangement i915 uses, and the one this frame wants, because what
the draw module produces is already transformed, clipped and viewport-mapped:
the eleven-float record the tiler reads. `sgx_pipe_vbuf.c` describes that record
to the draw module, takes the vertices back, and expands strips and fans on the
way, since the frame draws one triangle list.

## Textures

A caller's texture is sampled by a caller's GLSL, and at 64x64 the result is
byte-identical to softpipe rendering the same program on the same machine.

The texel is **delivered, not sampled**: this frame's texture unit samples per
fragment and hands the result over as a primary attribute - `pa0` is the
iterated colour and `pa[1 + u]` is unit *u*'s texel. A `TEX` therefore compiles
to a read of that register, and the coordinate is the iterated one, out of the
vertex record's coordinate slot. A computed coordinate has no path and is
refused rather than sampled somewhere else.

### Nothing in the descriptor is read

Not the size, and not the rest of it either. Every bit of both texture-state
words was flipped on hardware, one at a time, and not one of them moved a
pixel: bits 16 to 31 of word 0 and bits 3 to 13 - the wrap modes and the
filters - and the format bits of word 1. The size fields are covered below
because they are the ones a driver notices first.

The only thing a driver can currently change about a texture is **which memory
is sampled**, and that works because the address is a relocation rather than a
descriptor field. Everything else - size, pitch, wrap, filter, format - is the
captured frame's, which is why 64x64 nearest-filtered RGBA is exactly right and
nothing else is.

That is the single gap that blocks a general driver: Quake 3, Qt and any
compositor need textures of arbitrary size, and none of them are 64x64.

### The size is not in the descriptor

`xpsb_tex_state_mode()` builds a word whose bits [23:12] and [11:0] are
transcribed as width - 1 and height - 1. **They are inert.** Rendering a 64x64
texture three times, with the descriptor claiming 16, 32 and 64, produces
byte-identical frames.

What the sampler actually uses is 64x64 - the size the captured frame's texture
had - whatever the driver asks for, so a texture of another size is sampled
over a sub-rectangle of itself. Measured, against a full quad of 13456 pixels:

| texture | pixels covered |
| --- | --- |
| 16x16 | 435 |
| 32x32 | 1682 |
| 64x64 | 13456 |

Halving the coordinates a 32x32 texture is sampled with doubles the covered
extent in each axis, as it should, but only reaches half the quad - so the row
pitch is coming from the same fixed 64 as the extent.

The size and the pitch are therefore carried somewhere other than the word the
generator places at heap `0x34c`. Where is the open question: writing arbitrary
values over heap dwords in and around the primary PDS region - `0x340` to
`0x3a0`, and `0x0`, `0x10`, `0x40`, `0x148` and `0x1000` as controls - changed
nothing either, so those offsets are not what the hardware reads for this frame
and the sweep has to start from the stream the kernel is given rather than from
the heap. Until then a texture is correct at 64x64 and wrong at any other
size.

## What is still fixed

- **The target's channel order.** The frame does not program the pixel-format
  field of the render target, so only the order the capture used comes out
  right, and the driver refuses the other rather than letting mesa/st choose
  something it cannot deliver.
- **The clear colour is 21 bits.** It is the immediate of a USSE program, so
  the red channel keeps five of its eight. Black is exact.
- **No blending.** A blend state is accepted and ignored.
- **Only 32-bit float vertex formats**, and the texture the frame carries is
  the generated checkerboard rather than a caller's.
