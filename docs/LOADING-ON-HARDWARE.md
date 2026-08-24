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

## Use the target's own config

**The target has its config: `/boot/kconfig-7.1.6-t2`.** T2 names it `kconfig-`,
not `config-`, which is why an earlier look for `/boot/config*` found nothing
and concluded there was none. A copy is in `target-kconfig-7.1.6-t2` beside
this file.

Use it directly:

```sh
cp /boot/kconfig-7.1.6-t2 linux-7.1/.config
sed -i 's/^CONFIG_LOCALVERSION=""/CONFIG_LOCALVERSION="-t2"/' linux-7.1/.config
make ARCH=i386 olddefconfig && make ARCH=i386 -j modules_prepare
```

`LOCALVERSION` is the one edit: T2 supplies `-t2` outside the config, and
`UTS_RELEASE` has to come out as `7.1.6-t2` for the vermagic to match. It
affects the version string and nothing else.

Everything below was how the config was reconstructed before that file was
found. It is kept because the *checks* are still worth running - `hw-bringup.sh`
runs them before loading anything - but reconstructing a config option at a
time is not the way to do this, and it cost several rounds and two oopses.

## Reconstructing it the hard way, if a target ever lacks one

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

## What it took, in the end

With the target's own config the module loads and binds first time:

```
# insmod sgx_drv.ko
[drm] Initialized sgx 0.1.0 for 0000:00:02.0 on minor 0
# ls /dev/dri/
card0  renderD128
```

Guessing the config got as far as loading but not binding. Two distinct oopses
came out of it, both the same shape - an indirect call landing in a string
table, because a struct the module and the kernel share had a different layout.
The first was `struct drm_device` through gma500's i2c path; the second was
reached through `drm_dev_register` itself. Neither was diagnosable from the
oops alone, and both disappeared when the real config was used.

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

## Every config option that can break the ABI, and how to check it

The `-22` above came from one config option moving one field. Rather than find
the next one the same way, here is the complete set. Eighteen structs are
reachable *by value* from `struct drm_device` - that is, their size affects its
layout, and its layout affects `struct sgx_device`, which embeds it. Scanning
all eighteen for `#ifdef`ed members gives exactly four options:

| option | must be | how to verify on the target | status |
| --- | --- | --- | --- |
| `CONFIG_TRANSPARENT_HUGEPAGE` | `y` | `ls -d /sys/kernel/mm/transparent_hugepage` | **verified** |
| `CONFIG_DRM_LEGACY` | `y` | it is what T2's `0000-dri1.patch` adds | inferred |
| `CONFIG_LOCKDEP` | `n` | `ls /proc/lockdep` - absent means off | **unverified** |
| `CONFIG_LOCK_STAT` | `n` | `ls /proc/lock_stat` - absent means off | **unverified** |

Pointer members do not matter; only embedded ones do, which is why the list is
this short. `drm_gem_object`, `drm_gem_shmem_object`, `auxiliary_device` and
`dma_fence` have no config-gated members at all.

So when the target is reachable again, the first two commands to run are

```sh
ls /proc/lockdep /proc/lock_stat     # both should be absent
ls -d /sys/kernel/mm/transparent_hugepage
```

and if those agree with the table, the modules already built should load and
bind. If `drm_dev_init` complains again, the fault is somewhere this audit did
not reach and the audit is what should be widened - not the guessing.

## Loading it, and sharing the device with bare metal

`sgx_drv` needs `drm_shmem_helper`, which nothing else on the target pulls in.
On a fresh boot `insmod` fails with `Unknown symbol drm_gem_shmem_create`
unless it is loaded first:

```sh
modprobe drm_shmem_helper
insmod sgx_drv.ko
```

Bare-metal `sgxtri` needs its scratch hole pointed at real memory on this
machine, and the default is not:

```sh
SGXTRI_HOLE=37000000:764d000 ./sgxtri tri --offscreen -o out.ppm --yes-i-can-power-cycle
```

The booklet has 1 GiB - BIOS-e820 ends System RAM at `0x3f6affff` - and
sgxtri's default hole at `0x78000000` is unbacked address space between the top
of RAM and the PCI window. Run without the override the DPM is handed a page
table backed by nothing, `xpsb_ta_mem_load` times out, and the TA then faults on
`0x41000000` for good: a wedge that survives a warm reboot and needs a power
cycle. `work/heap-probe/probe-tri.sh` has always passed that variable.

This is worth stating plainly because the failure does not look like its cause.
A note here used to claim the DPM only takes a heap once per power-on, and that
bare metal could not follow the module. Both were this same missing hole,
blamed on whatever ran next.

## The auxiliary header the kernel tree needs

`sgx_drv.c` includes `<drm/gma_sgx_aux.h>`, the handover gma500 publishes for
the 3D core. It is this project's header, not an upstream one, so it has to be
copied into the tree before the module will build:

```sh
cp driver/kernel/gma_sgx_aux.h linux-7.1/include/drm/
```

It lived only inside a kernel tree once and was lost when that tree was
replaced; the copy under `driver/kernel/` is the master.

## The bug that looked like every other bug

Frames failed intermittently - roughly 40 to 75 per cent, swinging between
batches of the same binary - and the rate got worse the longer a session ran.
It survived module reload, the D3hot reset, the block soft reset, a DPM reload
and fault clearing. Only a cold boot restored it, which reads exactly like a
wedged GPU.

It was the CPU cache. A GEM shmem object is mapped write-combining for
userspace but its pages are **still cached in the kernel's direct map** from
whatever they held before, and a dirty line surviving there is written back on
top of what the GPU is reading. `sgx_mmu_bind()` now calls
`drm_clflush_pages()` on the pages it binds.

The effect is not subtle: 50 consecutive frames where 20 had been failing, and
480x352 and 640x480 - which had never once completed - worked immediately.

Bare-metal `sgxtri` never showed any of it, which in hindsight was the clue: its
pool is one region mapped once, so it has no aliasing problem. The right
question was not what the GPU was doing differently, but what the CPU was.
Nothing that follows about resets was wrong, and none of it was the cause.

## Recovering a stalled core, and clearing a wedged one

The module resets the core when a frame does not finish (`sgx_stall_recover()`),
which is gma500's `psb_spank()` - every block reset, then `CLEAR_FAULT` *held*
for a millisecond rather than pulsed - followed by the bring-up and sgxtri's
`frame_dpm_reset()`. That last one matters and is easy to get wrong in both
directions: it puts back the allocation mode, `DPM_PARTIAL`, `DPM_CONTEXT`,
two bits of `DPM_STATE` and `ISP_CTRL` bit 8, all of which a partial render
leaves changed. sgxtri calls it **only** after an out-of-memory recovery, and
so does this. Calling it before every load instead measured 0 renders in 10
where leaving it out gave 9 - the DPM acts on the write, so a redundant one is
a spurious command, not a no-op.

When the core is wedged rather than stalled, nothing in software recovers it -
see the table below - but the machine does not need its power pulled:

```sh
echo pci  > /sys/kernel/reboot/type
echo cold > /sys/kernel/reboot/mode
reboot
```

The default reboot type here is `acpi`, which leaves the fault latched;
`pci` (the CF9 register) with `mode=cold` clears it. That is the difference
between needing someone at the machine and not.

## A wedged core needs a real power cycle, and here is what does not fix it

Once the SGX stops finishing frames it stays that way, and the reset the driver
can reach does not recover it. Measured, not assumed:

| mechanism | result |
| --- | --- |
| the block soft reset in `sgx_cold_init()` | does not clear it |
| PCI D3hot to D0 (`sgx_hw_reset()`, module parameter `reset=1`) | the transition is real - PMCSR reads `0x0003` in D3hot and the device returns to D0 - and it does not clear it, although the device's No_Soft_Reset bit is clear |
| the punit graphics power island, as `cdv_device.c` gates it | unreachable: the message bus on this host bridge answers `0x80000000` for every port and offset tried, with opcodes 0x10, 0x11, 0xd0 and 0xe0, so the APM base cannot be read |
| ACPI power resources | the companion is a plain `LNXVIDEO` node with none |
| `CLEAR_FAULT` held for a millisecond, gma500's timing | measured: `BIF_INT_STAT 0x00004004 -> 0x00004004`, with and without a page directory armed. The fault is re-raised, not un-cleared |
| secondary bus reset | the device is on the root bus; there is no parent bridge to reset |

So on this part a full power cycle is the only thing that clears it. That makes
*not wedging it* the thing worth engineering: the trigger is a render that does
not finish, and the driver has no recovery for one.

The driver restarts the core when the last client closes (`sgx_core_restart()`),
which is worth having - it is the difference between a clean core and one left
mid-frame for the next client - but it is not a substitute for the above.

## Status

The module loads and registers. Whether it *binds* is not yet known: the
rebuild against the corrected config has not been tested, because the target
stopped answering after a reboot and has not come back. It is on wireless and
may simply need the power button.

The first attempt saw both modules load `[permanent]`, which would mean a
reboot between attempts. That is **unexplained**. The modules carry
`.exit.text` and `cleanup_module`, `CONFIG_MODULE_UNLOAD` is set in the module
build, and the target's vermagic carries `mod_unload`, so all three of the
usual causes are absent. `hw-bringup.sh` prints the `/proc/modules` line and
attempts a removal, so the next run answers it rather than the guess being
carried forward.
