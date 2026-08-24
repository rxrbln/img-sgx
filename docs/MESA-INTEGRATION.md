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

It does **not** show a working driver. Nothing has loaded that `.so` against a
device, because the kernel module it would talk to has never been loaded on
hardware. The build proves integration, not function, and no amount of green
build output changes that.
