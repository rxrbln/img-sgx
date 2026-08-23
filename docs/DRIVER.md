# The driver side

Copyright (C) 2026 René Rebe <rene@exactco.de>

`MESA-DRI-GAPS.md` splits what is left into reverse engineering, which is nearly
finished, and driver code, which is not started. This directory is where the
second half starts.

Nothing here is a working driver. What it is: the interface both halves have to
agree on before either can be written, put in a form that can be argued with.

## `uapi/sgx_drm.h`

A proposed render-node UAPI for SGX535 on Poulsbo, as the render side of the
existing `gma500` display driver. `make check` verifies the structures are the
same size on 32- and 64-bit, which is not cosmetic: Poulsbo userspace is 32-bit,
and a mismatch means every ioctl needs a compat handler.

```
$ make check
64-bit:
  drm_sgx_gem_new          16 bytes
  ...
ok: layout is stable
32-bit:
  ...
ok: layout is stable
```

It is written deliberately against what the 2008 `psb` driver did, in three
places, each for a reason this project measured rather than assumed:

**No `xhw` round trip.** `psb` pushed scene management into userspace and had
the kernel ask it questions over a mailbox. That is unupstreamable, and it is
also unnecessary now: the responder is open C, about 900 lines in
`tools/xpsb-open/xpsb_hw.c`, so it belongs in the kernel. Userspace never sees a
scene cookie.

**No relocations.** A frame currently applies 77 TA and 16 raster relocations.
Userspace assigns GPU addresses itself here, through `VM_BIND`, and the kernel
validates rather than patches. Relocation-based submit is an argument upstream
would lose.

**The kernel owns the out-of-memory path.** There is no `oom_cmds` member in the
submit structure. The recovery is subtle - it took the `0x4bc` bit-8 fix to stop
it silently dropping geometry - and its failure mode is a slightly wrong frame
rather than an error. That is not something to hand to userspace.

The register streams stay, because they are what the hardware consumes, but the
kernel validates every offset against a whitelist. That check does not exist in
the old driver and is one of the reasons its submit path could not be
upstreamed.

## What has to come next, in order

1. **The kernel module.** GEM on top of what `gma500` already has, the SGX MMU
   from `mmu.c` behind `VM_BIND`, `drm_sched` and `dma_fence` around the
   submit, and `xpsb_hw.c` moved in as the scene and recovery logic. Out of
   tree first: the UAPI has to be exercised by something real before it is
   frozen.
2. **The Gallium driver.** Mandatory - upstream does not merge a render UAPI
   without an open userspace consumer. The compiler exists
   (`tools/usse-cc`, 38/38 on its corpus) and the frame builder exists
   (`tools/xpsb-open`, heap 87% synthesised); nothing wires them to a
   `pipe_context`.
3. **Then upstream both together**, as a render node inside `gma500`.

Doing 1 before 2 and upstreaming it alone would fail the userspace requirement
and freeze an interface no real workload has touched.
