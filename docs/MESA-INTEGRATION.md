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

## What this does and does not show

It shows the driver is a Gallium driver in the sense the build system means:
its sources compile against real Mesa headers with Mesa's flags, its vtables
have the right shapes, and the two entry points are exported.

It does **not** show a working driver. `libsgx.a` is a static library that
nothing loads yet - there is no `pipe_loader` entry, no DRI target linking it,
and the kernel module the winsys talks to has never been loaded on hardware.
The build proves integration, not function.
