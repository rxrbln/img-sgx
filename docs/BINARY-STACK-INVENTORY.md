# Intel Poulsbo (GMA500 / PowerVR SGX535) — Binary Graphics Stack Inventory

Survey of the reference machine `192.168.1.196` (`sony-vaiop`, Sony VAIO P), taken as
baseline for writing a new open source driver.

Copyright (C) 2026 René Rebe <rene@exactco.de>

## 1. Reference system

| Item | Value |
| --- | --- |
| Host | `sony-vaiop` @ 192.168.1.196 |
| Distribution | Ubuntu 9.10 "karmic", i686 |
| Kernel | 2.6.31-21-generic |
| GPU | `00:02.0` VGA compatible controller, Intel SCH Poulsbo Graphics Controller, PCI ID `8086:8108` rev 06 |
| SGX core | id `0x01130000`, rev major 1, minor 2, maintenance 1 (SGX535) |
| Stolen VRAM | 7932 kiB, aperture at `0x7f800000` |
| Panel | LVDS 1600x768 (VAIO P), plus SDVO-B present but no display attached |
| DRM core | `drm 1.1.0 20060810` (pre-GEM, TTM/buffer-object era) |
| DRM device | `/dev/dri/card0` only — no render node, no `gem_names` (empty) |
| X server | X.Org video driver ABI 5.0, AIGLX enabled, DRI1 + DRI2 extensions loaded |

Reported version strings at runtime:

- kernel: `[drm] psb - 5.0.1.0046`
- DDX: `psb_drv - 2.2.0.32L.0027`
- GL: `Mesa DRI Intel(R) GMA500 20081116 - 5.0.1.0046`, `OpenGL version 2.0 Mesa 7.4`, vendor `Tungsten Graphics, Inc`
- VA-API: `Intel GMA500 - 5.0.1.0046`, VA API 0.31

## 2. Executive summary — what is open and what is not

The stack splits cleanly. The **kernel driver, the 2D DDX and libdrm are open source
(MIT/X11)**. The **entire 3D path, the video decode path and the MSVDX firmware are
binary-only** under an Intel/Imagination license that explicitly forbids modification
and reverse engineering.

| Layer | File | Licence | Source available |
| --- | --- | --- | --- |
| Kernel DRM core | `drm.ko` (updates) | GPL + additional rights | yes |
| Kernel GPU driver | `psb.ko` | GPL (MODULE_LICENSE) | yes |
| MSVDX firmware | `msvdx_fw.bin` | Intel/IMG binary-only | **no** |
| libdrm fork | `/usr/lib/psb/libdrm.so.2.3.0` | MIT/X11 | yes |
| X 2D DDX | `psb_drv.so`, `libmm.so` | MIT/X11 | yes |
| X 3D/SGX module | `Xpsb.so` | Intel/IMG binary-only | **no** |
| DRI/GL driver | `psb_dri.so` | Intel/IMG binary-only | **no** |
| VA-API driver | `psb_drv_video.so` | Intel/IMG binary-only | **no** |

Practical consequence for a new open driver: the kernel and modesetting side has a
readable reference implementation. **The SGX535 command stream, the USSE shader ISA,
the shader compiler and the MSVDX video decode programming are only present as
stripped x86 binaries.** Those four blobs are the entire body of knowledge that has to
be re-derived.

## 3. Installed packages

```
ii  libdrm-poulsbo1         2.3.4-1ubuntu0sarvatt4~1004um1+karmic
ii  poulsbo-config          0.2
ii  poulsbo-driver-2d       1.2-0ubuntu1~910um1        (metapackage)
ii  poulsbo-driver-3d       1.2-0ubuntu1~910um1        (metapackage)
ii  psb-firmware            0.31-0ubuntu1~910um1
ii  psb-modules             4.41.6-0ubuntu1ppa9.10+3
ii  xpsb-glx                0.19-0ubuntu1ppa10.04
ii  xserver-xorg-video-psb  0.36.0-0ubuntu3~1004um7+karmic
ii  libva1                  0.31.0-1+sds9.1+1
```

Metapackage dependency graph:

```
poulsbo-driver-2d -> xserver-xorg-video-psb
poulsbo-driver-3d -> poulsbo-driver-2d
                  -> xpsb-glx
                  -> libva1
                  -> libgl1-mesa-glx
```

## 4. Complete file inventory

### 4.1 Kernel space

| File | Size | MD5 | Package |
| --- | --- | --- | --- |
| `/lib/modules/2.6.31-21-generic/updates/char/drm/psb.ko` | 198480 | `77557fcddcd602ffbf0acfcafc5fef77` | psb-modules |
| `/lib/modules/2.6.31-21-generic/updates/char/drm/drm.ko` | — | — | psb-modules |
| `/lib/firmware/msvdx_fw.bin` | 15564 | `19501cbad59f5479641dfee59f6acf6d` | psb-firmware |

`psb-modules` ships its **own** `drm.ko` into `updates/char/drm/`, shadowing the
in-tree `kernel/drivers/gpu/drm/drm.ko`. The out-of-tree `drm.ko` carries the TTM-era
buffer object and fence ioctls (`drmBO*`, `drmFence*`) that the stock 2.6.31 `drm.ko`
does not export. Any replacement driver must provide those services itself or drop the
interface entirely.

`psb.ko` details:

```
license:      GPL
description:  drm driver for the Intel GMA500
author:       Tungsten Graphics Inc.
depends:      drm, i2c-algo-bit
parameters:   ignore_acpi, debug, clock_gating, no_fb, trap_pagefaults,
              disable_vsync, detear, force_pipeb, ta_mem_size,
              mode, xres, yres
```

Section analysis (`objdump -h`) shows `.text` 0x17c74, `.data` 0x9b4, `.rodata` 0xffa —
**no large embedded data blob**. The module is genuinely open source; the only
proprietary content it touches is `msvdx_fw.bin`, loaded at probe time via
`request_firmware()`:

```
psb 0000:00:02.0: firmware: requesting msvdx_fw.bin
[drm] SGX core id = 0x01130000
```

Error strings recovered from the module confirm the firmware handshake and version
check (`msvdx_fw.bin firmware version mismatch, got version=%02x expected version=%02x`).

Internal symbol groups visible in `psb.ko` (useful as a map of the kernel-side
responsibilities): `psb_cmdbuf_ioctl`, `psb_cmdbuf_ta`, `psb_cmdbuf_raster`,
`psb_alloc_scene`, `psb_clear_scene`, `psb_scene_unref_ioctl`, `psb_alloc_ta_mem`,
`psb_apply_reloc`, `psb_2d_lock` / `psb_2d_submit` / `psb_2d_unlock`,
`psb_blit_2d_reg_write`, `psb_bo_driver`, plus the `drm_psb_tbe_*` group (tile buffer
/ MMU backend: `tbe_init`, `tbe_bind`, `tbe_unbind`, `tbe_populate`, `tbe_clear`,
`tbe_destroy`, `tbe_nca`).

The SGX "TA" (tile accelerator) / raster scene model is therefore already visible in
the open kernel driver — what is missing is the content of the command buffers the
kernel merely relocates and submits.

### 4.2 Configuration

| File | Content | Package |
| --- | --- | --- |
| `/etc/ld.so.conf.d/psb.conf` | `/usr/lib/psb` | libdrm-poulsbo1 |
| `/etc/modprobe.d/poulsbo.conf` | `options psb disable_vsync=1 no_fb=1` | poulsbo-config |
| `/usr/bin/xorgconfig.py` | config helper | poulsbo-config |
| `/etc/X11/xorg.conf` | `Driver "psb"`, `Option "MigrationHeuristic" "greedy"`, `Section "DRI" Mode 0666` | site local |

The `ld.so.conf.d` entry puts the forked libdrm ahead of the system one for the whole
machine — this is how the binary DRI and VA drivers reach the TTM-era `drmBO*` API.

### 4.3 User space — open source components

| File | Size | MD5 | Package |
| --- | --- | --- | --- |
| `/usr/lib/psb/libdrm.so.2.3.0` (+ `.so.2` symlink) | 38304 | — | libdrm-poulsbo1 |
| `/usr/lib/xorg/modules/drivers/psb_drv.so` | 156700 | `0c104f78f3f4004c086137c9d3e03d26` | xserver-xorg-video-psb |
| `/usr/lib/xorg/modules/drivers/psb_drv.a` / `.la` | 2049322 | — | xserver-xorg-video-psb |
| `/usr/lib/xorg/modules/drivers/libmm.so` / `.a` / `.la` | 9536 | — | xserver-xorg-video-psb |

`psb_drv.so` is the 2D DDX: modesetting, LVDS and SDVO output handling, EXA, XVideo,
hardware cursor. Its X.Org log trace shows it owns all display bring-up
(`psbPreInit`, `psbInitOutputs`, `psbLVDSInit`, `i830_psbSDVOInit`, VBT/int10 panel
mode parsing, I2C buses `LVDSBLC_B` / `LVDSDDC_C` / `SDVOCTRL_E`).

### 4.4 User space — binary-only components

| File | Size | MD5 | Package |
| --- | --- | --- | --- |
| `/usr/lib/xorg/modules/drivers/Xpsb.so` (+ `.la`) | 58888 | `5abb0cc9c57cb3dbf3777a9ff7b01408` | xpsb-glx |
| `/usr/lib/dri/psb_dri.so` | 2921100 | `678f5ccd98ff93d352c1e0b1aeda8bce` | xpsb-glx |
| `/usr/lib/va/drivers/psb_drv_video.so` (+ `.la`) | — | `4d9356104fba4b8e092d00e921a35e21` | xpsb-glx |
| `/lib/firmware/msvdx_fw.bin` | 15564 | `19501cbad59f5479641dfee59f6acf6d` | psb-firmware |

All are `ELF 32-bit LSB shared object, Intel 80386, dynamically linked, **stripped**`.
`Xpsb.so` and `psb_dri.so` still carry a `Tungsten Graphics` vendor string;
`psb_drv_video.so` carries none.

Note that `libGL.so.1.2`, `libGLU`, `libva*` and the `libglx.so`/`libdri.so`/`libdri2.so`
X extensions on this machine are all stock open source — they are *carriers*, not part
of the proprietary set. The proprietary code enters exclusively through the four files
above.

## 5. Licence of the binary-only components

From `/usr/share/doc/xpsb-glx/copyright` and `/usr/share/doc/psb-firmware/copyright`:

```
Copyright (c) 2008, Intel Corporation.
Portions (c), Imagination Technologies, Ltd.  All rights reserved.

Redistribution and use in binary form, without modification, of the
software code provided with this license ("Software"), are permitted
provided that the following conditions are met:
 * Redistributions must reproduce the above copyright notice and this
   license in the documentation and/or other materials provided ...
 * Neither the name of Intel Corporation nor the name of Imagination
   Technologies, Ltd may be used to endorse or promote products ...
 * The Software can only be used in connection with the Intel hardware
   designed to use the Software as outlined in the documentation. No
   other use is authorized.
 * No reverse engineering, decompilation, or disassembly of the
   Software is permitted.
 * The Software may not be distributed under terms different than this
   license.
```

There is also a *Limited Patent License* clause granting a royalty-free licence under
Intel patents to "make, have made, use, import, offer to sell and sell" the Software —
but only "to the extent that any such patent is necessary to Utilize the Software
alone", explicitly not applying to combinations, and licensing no hardware.

**Implication for the project:** these binaries cannot be used as a documentation
source. A new open driver must be developed from the open `psb.ko` sources, public
PowerVR SGX documentation, the later in-tree `gma500` driver, and observation of the
hardware — not from disassembly of `Xpsb.so`, `psb_dri.so`, `psb_drv_video.so` or
`msvdx_fw.bin`. `psb.ko` (GPL) and `psb_drv.so` (MIT) *are* legitimate sources.

## 6. Interface boundaries — where a new driver must cut

### 6.1 DDX ↔ Xpsb.so (the 3D acceleration hook)

`psb_drv.so` (open) is loaded by X, then explicitly loads `Xpsb.so` as a submodule:

```
(II) PSB(0): Debug: psbPreinitXpsb
(II) Loading sub module "Xpsb"
(II) Loading /usr/lib/xorg/modules/drivers//Xpsb.so
(II) Module Xpsb: vendor="Tungsten Graphics Inc."
```

The open DDX consumes exactly **7** symbols from the binary module:

```
XpsbInit
XpsbTakeDown
psb3DPrepareComposite
psb3DCompositeQuad
psb3DCompositeFinish
psbBlitYUV
psbBlitYUVDetear
```

That is the entire dependency: EXA Composite acceleration and XVideo YUV blit. **A new
driver that implements Composite and Xv itself removes the `Xpsb.so` dependency
completely.** Everything else the DDX does — modesetting, LVDS/SDVO, EXA solid/copy,
cursor — is already open.

`Xpsb.so` exports a much larger surface (~90 symbols) used internally and by
`psb_dri.so`. Grouping them documents the SGX abstraction the blob implements:

- **Buffer objects / pools:** `XpsbBOCreateList`, `XpsbBOAddListItem`,
  `XpsbBOAddDRMListItem`, `XpsbBOData`, `XpsbBOSubData`, `XpsbBOGetSubData`,
  `XpsbBOMap`, `XpsbBOUnmap`, `XpsbBOOffset`, `XpsbBOSize`, `XpsbBOFlags`,
  `XpsbBOKernel`, `XpsbBOReference`, `XpsbBOUnReference`, `XpsbBOWaitIdle`,
  `XpsbBOValidateUserList`, `XpsbBOFenceUserList`, `XpsbBOUnrefUserList`,
  `XpsbBatchPoolInit`, `XpsbDRMPoolInit`, `XpsbPoolTakeDown`, `XpsbInitBufMgr`,
  `XpsbGenBuffers`, `XpsbDeleteBuffers`, `XpsbBOPoolOffset`
- **Fencing:** `XpsbFenceReference`, `XpsbFenceUnReference`, `XpsbFenceSignaled`,
  `XpsbFenceFinish`, `XpsbFenceType`
- **SGX bring-up / lockup:** `Xpsb_sgx_initialize`, `Xpsb_sgx_uninit`,
  `Xpsb_sgx_check_lockup`, `Xpsb_oom_abort`, `Xpsb_poll_reg_for_value`
- **TA (tile accelerator) scene management:** `Xpsb_ta_mem_info`, `Xpsb_ta_mem_load`,
  `Xpsb_ta_mem_save`, `Xpsb_scene_info`, `Xpsb_scene_switch_fire`,
  `Xpsb_closed_kick_ta`, `Xpsb_closed_kick_render`, `Xpsb_er_kick_wait_clear`,
  `XpsbResetParamContext`, `XpsbFlushParamContext`, `XpsbFlushParamblock`,
  `XpsbParamCSOffset`
- **USSE shader emission (the core undocumented part):** `XpsbShaderCode`,
  `XpsbCompositeShader`, `Xpsb_emit_pixel_shader`, `Xpsb_emit_pixel_event_program`,
  `Xpsb_emit_use_relocation`, `Xpsb_pds_get_num_constants`, `XpsbSetUSEOffsRelocation`,
  `XpsbSetUSERegRelocation`
- **Command emission / relocation:** `XpsbAddQuad`, `XpsbEmitCopyBlit2D`,
  `XpsbSetDstBuffer`, `XpsbSetBeBoundingBox`, `XpsbSetOffsetRelocation`,
  `XpsbSetOffsetDRMBORelocation`, `Xpsb_setup_blit_background_object`, `Xpsb_set_vopt`,
  `XpsbFlush2D`, `XpsbFlush3D`, `XpsbFlush3DVideoBlit`, `XpsbInit3DBuffer`
- **Misc:** `XpsbThread`, `XpsbHotPlugThread`, `XpsbReportDamage`, `XpsbErrorBuffer`,
  `XpsbReadLockKernelBO`/`XpsbWriteLockKernelBO` (+ unlock), `XpsbGetdrmBOList`,
  `XpsbPutdrmBOList`, `Xpsb3DContextInit`, `Xpsb3DContextTakeDown`, `ps_align_offset`,
  `bmError`

"PDS" (`Xpsb_pds_get_num_constants`) and "USE"/USSE naming confirm the standard
PowerVR SGX programming model: Programmable Data Sequencer feeding the Universal
Scalable Shader Engine.

### 6.2 Binary drivers ↔ libdrm (the kernel ABI)

All three binaries link against the forked `/usr/lib/psb/libdrm.so.2`, which exports
the TTM-era API removed from modern libdrm:

```
drmBOCreate drmBOInfo drmBOMap drmBOUnmap drmBOReference drmBOUnreference
drmBOSetStatus drmBOBusy drmBOWaitIdle drmBOVersion
drmFenceCreate drmFenceEmit drmFenceFlush drmFenceReference drmFenceUnreference
drmFenceSignaled drmFenceUpdate drmFenceWait drmFenceBuffers
drmMMInit drmMMTakedown drmMMLock drmMMUnlock
drmCommandNone drmCommandRead drmCommandWrite drmCommandWriteRead
drmModeGetResources drmModeGetCrtc drmModeSetCrtc drmModeGetOutput
drmModeAddFB drmModeRmFB drmModeGetFB drmModeAddMode drmModeRmMode
drmModeAttachMode drmModeDetachMode drmModeGetProperty  (+ Free* variants)
```

Note `drmModeGetOutput` — this predates the `connector`/`encoder` split of the final
upstream KMS API, so the modesetting ABI here is a *pre-release* KMS, not today's.

Consumed subsets:

- `psb_dri.so` → `drmBOCreate`, `drmBOMap`, `drmBOSetStatus`, `drmBOReference`,
  `drmBOUnreference`, `drmBOUnmap`, `drmBOWaitIdle`, `drmCommandWrite`,
  `drmCommandWriteRead`, `drmFenceSignaled`, `drmFenceUnreference`, `drmFenceWait`,
  `drmGetLock`, `drmUnlock`, `drmWaitVBlank`, `drmGetVersion`, `drmFreeVersion`,
  `drmCloseOnce`, `drmUnmap`
- `psb_drv_video.so` → the same BO set plus `drmCommandRead`, `drmCommandWriteRead`,
  `drmGetMagic`, `drmOpen`/`drmClose`, `drmMap`/`drmUnmap`, `drmGetLock`/`drmUnlock`,
  and the `drmHash*` family

Both go through `drmCommandWrite`/`drmCommandWriteRead` — i.e. the private `DRM_PSB_*`
ioctls implemented in `psb.ko` (`psb_cmdbuf_ioctl`, the scene and TA-memory ioctls,
`drm_psb_tbe_*`). Since `psb.ko` is GPL and its sources are published, **the ioctl
numbers and structure layouts are legitimately obtainable from the kernel source, not
from the blobs.** The command buffer *contents* passed through them are not.

### 6.3 GL path

Standard Mesa DRI1 loader path — nothing proprietary until `psb_dri.so`:

```
app -> libGL.so.1.2 (Mesa 7.4, open)
     -> libglx.so / libdri.so in X (open)
     -> /usr/lib/dri/psb_dri.so (BINARY, Mesa 7.4 DRI driver + IMG SGX backend)
        -> /usr/lib/psb/libdrm.so.2 (open) -> DRM_PSB_* ioctls -> psb.ko (open)
```

`psb_dri.so` is a Mesa-derived driver — it still exports `_mesa_init_glsl_driver_functions`
and links against expat for the DRI config XML. The Mesa scaffolding is open code;
the SGX535 backend and shader compiler linked into it are not. Runtime result:
OpenGL 2.0, direct rendering yes.

There is **no** `libEGL`, `libGLESv2`, `libpvr2d`, `libsrv_um` or `libglslcompiler` on
this machine — this is the older X/DRI1-integrated variant of the IMG stack, not the
later standalone PVR services stack found on Atom/Cedarview.

### 6.4 Video decode path (MSVDX)

```
app -> libva.so.1 (open) -> /usr/lib/va/drivers/psb_drv_video.so (BINARY)
    -> libdrm psb (open) -> DRM_PSB_* ioctls -> psb.ko (open)
       -> uploads /lib/firmware/msvdx_fw.bin (BINARY) to MSVDX
```

`psb_drv_video.so` also imports `VA_DRI*` symbols (`VA_DRICreateContext`,
`VA_DRIGetDrawableInfo`, …), i.e. it composites decoded surfaces through DRI1.

Advertised capability (from `vainfo`, driver version `Intel GMA500 - 5.0.1.0046`):

```
VAProfileMPEG2Main           : VAEntrypointVLD, VAEntrypointMoComp
VAProfileMPEG4Simple         : VAEntrypointVLD
VAProfileMPEG4AdvancedSimple : VAEntrypointVLD
VAProfileH264Baseline        : VAEntrypointVLD
VAProfileH264Main            : VAEntrypointVLD
VAProfileH264High            : VAEntrypointVLD
VAProfileVC1Simple           : VAEntrypointVLD
```

The MSVDX firmware upload sequence *is* in the open `psb.ko` (strings:
`MSVDX: Uploading firmware`, `MSVDX: Retrieved pointers for firmware`,
`psb: Firmware validation fails at index=%08x`), so the firmware can be loaded by an
open driver as an opaque blob — as the upstream kernel does for many devices. Only the
per-frame MSVDX command programming lives in `psb_drv_video.so`.

## 7. Consolidated dependency diagram

```
                    OPEN                              BINARY-ONLY
  ┌───────────────────────────────────┐   ┌──────────────────────────────────┐
  │ application                       │   │                                  │
  │   │                               │   │                                  │
  │   ├─ libGL.so.1.2 (Mesa 7.4)      │   │                                  │
  │   │    └─ libdri.so / libglx.so ──┼──▶│ /usr/lib/dri/psb_dri.so          │
  │   │                               │   │   (Mesa DRI + SGX535 backend,    │
  │   │                               │   │    shader compiler)              │
  │   │                               │   │            │                     │
  │   └─ libva.so.1 ──────────────────┼──▶│ /usr/lib/va/drivers/             │
  │                                   │   │   psb_drv_video.so (MSVDX/VLD)   │
  │                                   │   │            │                     │
  │ Xorg                              │   │            │                     │
  │   └─ psb_drv.so  (2D DDX,         │   │            │                     │
  │        modeset, LVDS, SDVO, EXA,  │   │            │                     │
  │        Xv, cursor)                │   │            │                     │
  │        │  7 symbols ──────────────┼──▶│ Xpsb.so (SGX 3D: composite,      │
  │        │                          │   │   YUV blit, USSE/PDS emission)   │
  │        │                          │   │            │                     │
  │        ▼                          │   │            ▼                     │
  │ /usr/lib/psb/libdrm.so.2 ◀────────┼───┼────────────┘                     │
  │   (TTM-era drmBO*/drmFence*/      │   │                                  │
  │    pre-release drmMode*)          │   │                                  │
  │        │ DRM_PSB_* ioctls         │   │                                  │
  │        ▼                          │   │                                  │
  │ psb.ko  (GPL, Tungsten Graphics)  │   │                                  │
  │   MMU, TTM BO, fences, TA/scene,  │──▶│ msvdx_fw.bin (uploaded blob)     │
  │   2D blit, KMS, MSVDX fw upload   │   │                                  │
  │        │                          │   │                                  │
  │ drm.ko (out-of-tree, GPL)         │   │                                  │
  └───────────────────────────────────┘   └──────────────────────────────────┘
```

## 8. What a new open driver has to replace

Ordered by how much has to be created from nothing:

1. **SGX535 3D engine — `psb_dri.so` + `Xpsb.so` (≈3 MB of stripped binary).**
   Nothing open exists here. Needs: USSE shader ISA, PDS program format, TA/parameter
   buffer layout, texture formats and tiling, the render-state command stream. The
   kernel already provides scene/TA-memory management, so the missing piece is
   precisely the *content* of the buffers, not their lifecycle.
2. **MSVDX video decode — `psb_drv_video.so`.** Firmware can stay a blob; the
   host-side per-slice command programming must be re-derived. Lower priority than 3D.
3. **`Xpsb.so` removal from the DDX — only 7 symbols.** The cheapest possible early
   win: implement Composite and Xv YUV blit with the open 2D engine already in
   `psb.ko` (`psb_2d_submit`, `psb_blit_2d_reg_write`) and the binary X module can be
   dropped entirely, leaving a fully open 2D-accelerated desktop.
4. **libdrm modernisation.** The TTM `drmBO*`/`drmFence*` API and the pre-release
   `drmModeGetOutput` KMS API are both dead ends. A new driver targets GEM + modern
   KMS (connector/encoder), so the `/usr/lib/psb` libdrm fork and its
   `ld.so.conf.d/psb.conf` override disappear.
5. **Kernel driver.** `psb.ko` here is the Tungsten Graphics 5.0.1.0046 out-of-tree
   version against DRM 1.1.0/TTM. Upstream Linux later gained `gma500` (staging →
   `drivers/gpu/drm/gma500`) covering the same display hardware with GEM and modern
   KMS but **no 3D**. That is the natural base to build on; this machine's `psb.ko`
   remains valuable as the reference for the SGX-side ioctls and TA/scene handling
   that `gma500` never implemented.

Suggested staging: (a) modern KMS display on gma500, (b) open 2D EXA/Xv replacing
`Xpsb.so`, (c) SGX535 command stream and USSE — the long project, (d) MSVDX.

All open source needed for this has since been downloaded and verified — see
`upstream/SOURCES.md`. It adds one resource not anticipated above: Imagination's own
**SGX535 register definitions and per-revision errata under dual MIT/GPLv2**
(`sgx535defs.h`, `sgxerrata.h`, `sgxfeaturedefs.h`, `sgxmmu.h` from the openpvrsgx
DDK), which document the hardware more completely than `psb_reg.h` and match this
machine's silicon revision exactly.

The USSE shader ISA turned out to be **better documented than assumed** — see
`upstream/USSE-ISA.md`. A bit-field-level encoding table for all 75 USSE opcodes
survives in the Internet Archive, and was verified here to decode real SGX
microkernel code 16/16. The remaining gaps are operand encoding, the MOE repeat
engine, and PDS — which is a separate processor with its own, entirely unreversed,
instruction set.

## 9. Verification notes

- Licences were read from the installed `/usr/share/doc/*/copyright` files on the
  target, not inferred.
- "No embedded blob in `psb.ko`" is based on section sizes and string analysis; the
  module contains no data section large enough to hold microcode.
- `psb_drv.so` is recorded as open on the strength of its MIT/X11 package copyright
  (Intel/Tungsten Graphics). **Confirmed since**: the full source was downloaded and
  unpacked — see `upstream/SOURCES.md`. The same fetch also proved that the
  `xpsb-glx` "source" package contains no psb source at all, only stock Mesa 7.4 plus
  the three prebuilt blobs (md5-identical to those installed here), with its entire
  build commented out in `debian/rules`.
- Symbol lists come from `nm -D` on the stripped binaries — dynamic symbols only. This
  is ABI observation of publicly exported interfaces, not disassembly.
- All binaries are 32-bit x86 only. No 64-bit build of this stack exists.
