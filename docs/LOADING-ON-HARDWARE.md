# Loading the module on the target

Copyright (C) 2026 René Rebe <rene@exactco.de>

For a long time this project recorded "the module cannot be loaded without
replacing the target's kernel". That was wrong, and this is what it actually
takes.

## The module loads

```
# insmod /root/sgx_drv.ko
# lsmod | grep sgx
sgx_drv                16384  0
drm_shmem_helper       16384  1 sgx_drv
drm                   376832  4 sgx_drv,drm_shmem_helper,...
# ls /sys/bus/auxiliary/drivers/
sgx_drv.sgx
```

It resolves its DRM symbols against the running kernel, registers as an
auxiliary driver, and advertises `auxiliary:gma500.sgx` - the device the gma500
patch publishes. No kernel replacement was involved.

## Why no replacement is needed

`CONFIG_MODVERSIONS` is **off** on this kernel:

```
$ modprobe --dump-modversions /lib/modules/7.1.6-t2/block/kyber-iosched.ko
$ echo $?   # no output: no symbol CRCs
```

so a module needs only a matching **vermagic** string and a `struct module` of
the right size. Both are properties of the *config*, not of the kernel binary,
so a module built against matching sources with a matching config loads.

## Deriving the config from the target

Nothing on the target carries its `.config` - no `/proc/config.gz`, no
`/lib/modules/*/build`. It can be reconstructed from what the running kernel
shows:

| what to match | how it was read off the target |
| --- | --- |
| version and local version | `uname -r` -> `7.1.6-t2`, so `CONFIG_LOCALVERSION="-t2"` |
| `SMP preempt mod_unload 586` | `modinfo` vermagic of any module on the box |
| 32-bit x86, M586 | the `586` in that vermagic, and `uname -m` -> `i686` |
| `struct module` size | `objdump -h <any>.ko \| grep this_module` -> `0x280` |

The kernel source is `linux-7.1` from the T2 mirror plus `patch-7.1.6` from
kernel.org, and `CONFIG_LOCALVERSION="-t2"` makes `UTS_RELEASE` come out as
`7.1.6-t2` exactly.

### Matching `struct module`

A first build gave `0x2a0` against the target's `0x280` - 32 bytes too many.
`struct module`'s optional fields are all `#ifdef`ed in `include/linux/module.h`,
and on 32-bit the arithmetic is unambiguous: `CONFIG_TRACING` adds 8,
`CONFIG_EVENT_TRACING` 16, `CONFIG_DYNAMIC_FTRACE` 8. The target has no
`/sys/kernel/tracing`, so `CONFIG_FTRACE=n` removes exactly those three and
exactly 32 bytes. That is a measurement, not a guess: the size is checked with
`objdump` before the module ever goes near the machine.

## The part that is not the module: DRM's ABI

With the module loading, the next step is a device for it to bind to, which
means the patched gma500. That failed:

```
[drm:drm_dev_init] *ERROR* DRM driver can't be both a compute acceleration
                           and graphics driver
gma500 0000:00:02.0: probe with driver gma500 failed with error -22
```

The cause is not gma500. T2 applies `0000-dri1.patch`, which restores the DRI1
interfaces and touches `include/drm/drm_drv.h` and `include/drm/drm_device.h`
among 94 files. A module built against vanilla sources therefore has
`drm_device.driver_features` at a different offset from the `drm.ko` it is
loading against, and the feature bits the core reads are whatever happens to be
there.

Two config settings move that field and both must match:

- `CONFIG_DRM_LEGACY` - the DRI1 patch's own option
- `CONFIG_TRANSPARENT_HUGEPAGE` - it gates a field *before* `driver_features`
  in `struct drm_device`, and the target has it on
  (`/sys/kernel/mm/transparent_hugepage` exists)

So the recipe is: `linux-7.1` + `patch-7.1.6` + T2's `0000-dri1.patch`, with
`FTRACE=n`, `DRM_LEGACY=y`, `TRANSPARENT_HUGEPAGE=y`, `LOCALVERSION="-t2"`,
`M586`, `SMP`, `PREEMPT`, `MODULE_UNLOAD`, no `MODVERSIONS`, `ARCH=i386`.

## Status

The module loads and registers. Whether it *binds* is not yet known: the
rebuild against the corrected config has not been tested, because the target
stopped answering after a reboot and has not come back. It is on wireless and
may simply need the power button.

Modules built this way are `[permanent]` in `lsmod` and cannot be removed, so
iterating means rebooting between attempts. That is worth knowing before
starting.
