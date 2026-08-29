# Per-instance scratch memory on SGX535

Copyright (C) 2026 Rene Rebe <rene@exactco.de>

Can a USSE program on this part own a private slab of memory, addressed by the
instance that is running, so that a fragment shader can spill registers?

Copyright (C) 2026 René Rebe <rene@exactco.de>

The question is forced by the X server. Our fragment programs are capped at 31
temporaries and glamor's glyph composite needs 44. Spilling is only safe if
every concurrently running instance of the program reaches a different slot, so
the whole problem reduces to: **what does a running instance know about which
instance it is?**

Every claim below is labelled **established** (read from source, a hardware
measurement, or a decoded encoding), **inferred** (follows from established
facts but was not observed directly), or **unknown**.

**The short answer.** There is no scratch heap, no scratch field in any
descriptor, and no multi-phase USSE on this core — and none of that matters,
because Imagination did not build it that way. The hardware has a per-instance
addressing mode, `l`, in which the address is
`base ± (stride × INSTANCE_NUMBER + offset)` with the instance number supplied
by the hardware; the driver hands a base to the shader in a secondary attribute
and biases it per pipe with global register `g17`, the pipe number. The
allocation is `spill dwords × 4 × 128` on SGX535, 128 being 64 instances per pipe
across two pipes. All of that is established, and two sibling investigations
carry it in more detail than this document does:
[`../usse-memory-access/`](../usse-memory-access/README.md) for the instruction
encoding and local mode, and
[`../usse-register-pressure/`](../usse-register-pressure/README.md) for the
allocator.

**And the shortest answer of all is that we may not need any of it.** The vendor
compiler's temporary budget on this part is **96**, not 31, and it programs the
count across two PDS words rather than one five-bit field
(`../usse-register-pressure/README.md` §3). A 44-register fragment shader needs
no spilling. §8 has the verdict.

---

## 1. The memory map: there is no scratch heap

### 1.1 Imagination's own kernel driver

The DDK kernel creates a fixed list of device heaps. For a 32-bit address space
— which is what SGX535 has
(`upstream/openpvrsgx/.../hwdefs/sgxfeaturedefs.h:79`,
`SGX_FEATURE_ADDRESS_SPACE_SIZE (32)`) — the bases and sizes are
`upstream/openpvrsgx/drivers/gpu/drm/pvrsgx/1.5.15.3226/pvr/services4/srvkm/devices/sgx/sgxconfig.h:53-128`
and the heaps are instantiated one by one in
`.../srvkm/devices/sgx/sgxinit.c:1374-1610`, each with a name string.

The file carries two maps: the original Imagination one, disabled behind
`#if 0 /* ORIGIAL_SGX_MAP */` at `sgxconfig.h:54-71`, and the EMGD one that is
actually compiled (`:72-102`). The bases below are the compiled ones; the twelve
heaps above `0xD8000000` are common to both.

| Heap (`pszName`) | Base | Purpose | Per-instance? |
| --- | --- | --- | --- |
| `General` | `0x20000000` (`0x60000000` with the video heap) | client allocations: vertex data, textures, uniforms | no |
| `GeneralMapping` | `0x18000000` | host memory mapped into the device | no |
| `2D` | `0x10000000` | the 2D core's surfaces | no |
| `Video` (optional) | `0x48000000` | video surfaces, `SUPPORT_SGX_VIDEO_HEAP` | no |
| `3DParameters` | `0xD8000000` | the parameter (tiler) heap | no |
| `TA Data` | `0xE8000000` | TA-side control structures | no |
| `CacheCoherent` (`SYNCINFO`) | `0xF5000000` | sync objects | no |
| `PDSPixelCodeData` | `0xF6000000` | pixel PDS programs and their data segments | no |
| `Kernel Code` | `0xF8000000` | the microkernel's USE code | no |
| `PDSVertexCodeData` | `0xF8400000` | vertex PDS programs and data segments | no |
| `KernelData` | `0xFA000000` | microkernel data | no |
| `PixelShaderUSSE` | `0xFF000000` | fragment USE code | no |
| `VertexShaderUSSE` | `0xFF800000` | vertex USE code | no |

**Established: there is no heap named scratch, spill, temp, local, or
per-instance anything, in any DDK version in the tree.** A case-insensitive
search for `scratch` over the whole of `upstream/openpvrsgx` returns only the
Poulsbo display driver's MMU scratch *page* (`1.7.862890/drv/psb_drv.c:846`,
`alloc_page` used to back unmapped GTT entries) and BIOS scratch registers.
Neither is USE storage.

Note what *is* per-something: `PixelShaderUSSE` and `VertexShaderUSSE` are split
per data master, and `3DParameters` can be split shared/per-context in later
DDKs (`sgxconfig.h`, `SGX_PERCONTEXT_3DPARAMETERS_HEAP_BASE`). Per *context* is
as fine-grained as the memory model ever gets. There is nothing per task and
nothing per pipe.

### 1.2 The shipping Poulsbo kernel

The vendor kernel module does not use the DDK heap list at all. It has five
pools (`upstream/src/psb-kernel-source_4.42.0-.../psb-kernel-source-4.42.0/`):

| Pool | Base | File:line |
| --- | --- | --- |
| `PSB_MEM_KERNEL_START` | `0x10000000` | `psb_drv.h:97` |
| `PSB_MEM_PDS_START` | `0x20000000` | `psb_drv.h:98` |
| `PSB_MEM_RASTGEOM_START` | `0x30000000` | `psb_drm.h:55` |
| `PSB_MEM_MMU_START` | `0x40000000` | `psb_drv.h:99` |
| `DRM_PSB_MEM_APER` | GTT aperture | `psb_drm.h:51` |

**Established: no scratch pool.** The relocation opcodes the same header
declares — `PSB_RELOC_OP_OFFSET`, `_2D_OFFSET`, `_PDS_OFFSET`, `_USE_OFFSET`
(`psb_drm.h:125-138`) — cover code and data addresses only; there is no
relocation kind that would patch a per-instance base into a program.

### 1.3 Our own driver

`driver/gma500/psb_sgx_render.c:192-231` defines four windows plus the scene
window: parameter heap `0x31000000`, "heap, USSE, PDS" `0x20010000`, render
targets `0x80000000`, raster geometry `0x30000000`, scene and DPM tables
`0x40000000`. **Established: no scratch window, by construction.**

### 1.4 Answer to question 1

**Established: no per-task, per-pipe or per-instance scratch region exists in
any memory map we can read — Imagination's, Intel's, or ours.**

That turns out to be the right answer rather than a dead end. §3 shows that
Imagination's design does not use a special heap at all: the driver allocates an
ordinary buffer, hands its address to the shader in a secondary attribute, and
the per-context division happens above that base. Nothing in a heap list would
ever have shown it.

---

## 2. What a running instance knows about itself

### 2.1 The register banks

`tools/isa-usse/README.md:388-398` gives the decoded bank table:

| value | source | destination |
| --- | --- | --- |
| 0 | `rN` temporary | `rN` |
| 1 | `oN` output | `oN` |
| 2 | `paN` primary attribute | `paN` |
| 3 | `saN` secondary attribute | indexed |
| 4 | indexed | `saN` |
| 5 | `cN` hardware constant (0-63) / `gN` global (64-127) | `cN` / `gN` |
| 6 | `#N` immediate | index-register write `i.l` / `i.h` / `i.lh` |
| 7 | `iN` internal | `iN` |

Of these:

- `rN` — **established** per instance (the hardware allocates the window; see
  §6.1) but only 31 of them are reachable.
- `paN` — **established** per task (§6.2).
- `saN` — **established** shared: a *secondary* PDS program, named by binding
  word 0, exists only to fill the `sa` bank before the shader runs
  (`work/uniform-abi/README.md:21-35`), the allocation is declared once for the
  whole binding in blocks of 128 registers
  (`tools/xpsb-open/xpsb_frame.h:200-212`), and the closed driver emits 13 PDS
  programs per frame independent of draw count, reusing one per state
  combination (`GL-IMPLEMENTATION.md:1672-1674`). Every task under a state reads
  the same values.
- `cN` — **established** constant: `c52` is 1.0f
  (`tools/isa-usse/README.md:403-404`), the bank is read-only hardware values.
- `gN` — **this is the one.** `g17` is `EURASIA_USE_SPECIAL_BANK_PIPENUMBER`,
  the pipe number (`eurasia/hwdefs/sgxusespecialbankdefs.h:42`, quoted in
  `../usse-memory-access/README.md` §10), and Imagination's compiler uses it to
  bias each pipe's scratch base (§3.3). **Established.** The bank carries other
  hardware state too — the SGX540 microkernel reads `g22` and `g1`
  (`upstream/sgx540-reversing/ukernel/3D-disasm:2313`), and what those hold is
  unknown. `g17`'s value has still never been read on *our* silicon, which is
  experiment E1, but it is a confirmation now rather than a discovery.
- `iN` — **established** as ALU forwarding registers, not identity: `word1[21:20]`
  of EFO selects which of `i0 i1 a0 a1` the destination takes and `[19:18]`
  what `i0`/`i1` take from the multiplier and adder outputs
  (`tools/isa-usse/README.md:443-460`). They are written by the
  instruction that precedes their use. They carry no task identity.
- index registers (`i.l`/`i.h`, bank 6 as destination) — **established** as
  software-written. An indexed operand packs bank, index register and a 4-bit
  offset into the register-number field (`tools/isa-usse/README.md:411-418`);
  the index register itself has to be loaded by the program. Nothing sets it
  at task start that we have seen.

**Established: no register bank on this core is documented, decoded or observed
to deliver a per-instance identity.** `gN` is the only bank where the question
is open rather than closed.

### 2.2 What Imagination's own microkernel does

The four SGX540 microkernel programs are the most sophisticated USE code that
exists for this family — they implement the DDK's scheduler and walk
driver-visible structures, and they must distinguish one task from another to do
it. How they do it is recorded in `work/ukernel-structure/README.md:88-105`:

> **Secondary attributes carry the context.** `sa0` is the most frequent base
> for global load/store in every program (39-47 sites), `sa1` is the target of
> the init handshake, and `sa31` is a control/flags word.
> **Primary attributes carry the event.** SPM and `ukernel` both dispatch on bit
> fields of `pa0`/`pa1`.

**Established: Imagination's own privileged USE code takes its entire identity
from values the PDS placed in the primary and secondary attributes.** It reads
no hardware identity register in 10,748 instructions — not because none exists
(`g17` does, §3.3) but because the microkernel walks driver structures rather
than per-instance scratch, and has no use for one.

A second measurement points the same way. Every memory access in all four
programs uses the *absolute* address space:

```
$ grep -ohE '\b(ld|st)(a|l|t)(b|w|d)\b' upstream/sgx540-reversing/ukernel/*-disasm | sort | uniq -c
    915 ldad
     27 ldaw
    581 stad
     18 staw
```

**Established: 1541 loads and stores, every one of them `a` (absolute).** The
`l` and `t` address spaces (§6.3) are never used, by the one body of vendor USE
code we have that does heavy memory work.

### 2.3 The PDS input registers

The PDS — which runs *before* each USE task and fills its attributes — does have
per-task hardware inputs, `ir0` and `ir1`
(`tools/isa-pds/README.md:291-292, 331-332`).

**Established that they are used for per-task addressing on the vertex side.**
The vertex PDS program computes `mul ds1[48], ir0.l, ds1[0].l` and hands the
result to `movsa doutd`, which is a DMA whose source address is offset by a
register (`tools/isa-pds/README.md:128-133`; the same instruction appears in our
own builder, `tools/xpsb-open/xpsb_heap.c:33`). That is `ir0 * stride` — `ir0`
indexes the vertex the task starts at.

**Established that the pixel-side event program reads them too.** The
end-of-tile program (`tools/xpsb-open/disasm/paramblock.md:760-786`) tests
`ir1 & 2`, then builds its `DOUTU` control word as
`0x10000000 | ((ir0 << 11) & 0x0007f800) | ((ir0 << 11) & 0x07f00000) |
((ir1 << 25) & 0x08000000)`.

**Established, as the only measurement that exists:** through the bit-serial
PDS data-store reader, in `sgxtri`'s single-triangle 128x128 frame,

```
ir0 = 0x00000e0e
ir1 = 0x00000000
```

(`work/pds-datastore-reader/README.md:580-596`), stable across two independent
sweeps.

**Unknown: whether `ir0` differs between concurrently outstanding pixel tasks,
and what its range is.** The note that records the value says so explicitly —
one frame, one geometry, no second data point. This is the single fact that
decides the whole question, and it is measurable (§7).

### 2.4 Answer to question 2

**Established: yes, in two layers, and a program never has to compute an
instance index itself.**

- The **instance** number is applied by the hardware, inside the `l` addressing
  mode: `address = base ± (stride × INSTANCE_NUMBER + offset)` (§6.3). The
  shader supplies a stride and an offset and gets a private slice.
- The **pipe** number is readable as global register `g17`
  (`EURASIA_USE_SPECIAL_BANK_PIPENUMBER`), and is used once, in the
  secondary-attribute update program, to bias the base per pipe (§3.3).
- Everything else about a task's identity — the event code, the context pointer,
  the vertex index — is delivered by the PDS in the primary and secondary
  attributes, which is how the microkernel works (§2.2) and how the vertex path
  indexes its DMA (§2.3). No general per-task identity register exists, and none
  is needed.
- **Unknown:** whether hardware instance numbers are unique across pipes or
  restart per pipe. The vendor biases by `g17` rather than relying on
  uniqueness, so the safe implementation does the same
  (`../usse-memory-access/README.md` §10 step 3).
- **Unknown, and now only a fallback:** whether the pixel PDS's `ir0` is unique
  per outstanding task (§2.3).

---

## 3. The vendor compiler spills, and its code shows the whole design

This section is the answer to the question. `psb_dri.so` statically links
Imagination's UniFlex compiler (USC), stripped but with assert strings that name
its source files — `usc/regalloc.c`, `hw.c`, `indexreg.c`, `dualissue.c` and
nineteen more — and the spill emitter is intact and readable.

Addresses are link-time virtual addresses; for the first `PT_LOAD` (`.text`,
`.rodata`) VA equals file offset. `usc/regalloc.c` code spans
`0x2306cc-0x234e3a`.

### 3.1 It spills, and it spills into the `l` address space

**Established.** The spill emitter is at `0x230da4` and builds one of two
instructions:

```
230e66: cmpl   $0x0,0x14(%ebp)      ; bLoad?
230e6c: movl   $0x20,0x8(%esp)      ; opcode ILDLD
230e92: movl   $0x21,0x8(%esp)      ; opcode ISTLD
230eb7: orl    $0x8000,0x4(%esi)    ; psInst->auFlag |= INST_SPILL
```

`0x20`/`0x21` are `ILDLD`/`ISTLD` in USC's own opcode name table (VA base
`0x2b6cc0`, stride `0x30`; `ILDAD`/`ISTAD` are `0x1e`/`0x1f` in the same table).
`0x8000` is confirmed as `INST_SPILL` by the two asserts that test bit 15 of the
same field and print `!GetBit(psInst->auFlag, INST_SPILL)` (`0x2349ef` →
`0x234a08`, regalloc.c:2389; `0x234b5f` → `0x234b7c`, regalloc.c:2420).

Both call sites are in the allocator's spill-insertion pass: `0x234ade` with
`bLoad = 1` (a reload), `0x234c17` with `bLoad = 0` (a spill). The allocator
`0x2338b0` zeroes the spill counter on entry (`0x2338d8`) and re-runs colouring
when spills were inserted (`0x234c54`, `0x234c87`) — the ordinary
iterate-until-coloured loop.

**This settles §6.3: `ldld`/`stld` — the `l` address space at `w1[11:10] = 1` —
is Imagination's spill space.** No vendor shader in our corpora uses it because
no vendor shader in our corpora ever needed to spill.

**Established, negative: there is no register-exhaustion failure path.** Every
call to USC's error/longjmp helper (`0x1becf9`, which does
`longjmp(psState+0x694, code)` at `0x1bed2f`) carries either code 9 (853 sites,
internal asserts) or code `0xb` (8 sites, all in `usc/hw.c`, all about failing to
allocate space for emitted code). Running out of registers is not an error in
this compiler; it is a spill.

### 3.2 The spill address: a secondary attribute plus a slot index

**Established.** Every spill instruction is
`LDLD/STLD …, sa[uScratchBase], #slot`:

```
230ec1: movl $0x3,(%eax)          ; asArg[0].uType   = USEASM_REGTYPE_SECATTR
230ecd: mov  0x80(%ecx),%eax      ; psState->psSAOffsets
230ed3: mov  0x8(%eax),%eax       ; SAOFFSETS+0x08 — the scratch base
230ed6: mov  %eax,0x4(%edx)       ; asArg[0].uNumber
230edc: movl $0x8,0x34(%eax)      ; asArg[1].uType   = USEASM_REGTYPE_IMMEDIATE
230ee9: mov  %eax,0x38(%edx)      ; asArg[1].uNumber = slot index
```

`psState->psSAOffsets` is `psState+0x80` (set from argument 5 of
`PVRUniFlexCompileToHw` at `0x1c6bbc`), and two of that structure's fields are
pinned by their own asserts: `+0x18` is `uInRegisterConstantOffset`
(`0x235493`), `+0x1c` is `uInRegisterConstantLimit` (`0x2309d2`). By position and
use, **`+0x08` is `uScratchBase` and `+0x74` is `uIndexableTempBase`
(`0x23516e`), and both are secondary-attribute *numbers*, not addresses.**

The slot index is the spill counter `psState+0x628`, captured before increment
(`0x234837`, `0x23484b`) — i.e. `uSpillAreaSize` in dwords.

**This is why §4 found no scratch field in any descriptor, and the finding
stands: the base does not live in a descriptor, it lives in the secondary
attribute bank.**

### 3.3 The per-instance base: `g17`

This is the mechanism the whole investigation was looking for.

**Established (the code exists and is readable).** At the end of register
allocation, USC emits into the *secondary-attribute update* program a fixup of
the scratch base (`0x235133`, and the same for indexable temps at
`0x23516e-0x235189`):

```
235136: testb $0x8,0x15(%ecx)      ; psState->uCompilerFlags & 0x800
23513a: je    23518e               ; ...otherwise skip the whole fixup
23513c: mov   0x80(%ecx),%eax
235142: mov   0x8(%eax),%edx       ; uScratchBase SA number
23514c: mov   0x628(%ecx),%eax
235152: shl   $0x2,%eax            ; uSpillAreaSize * 4 == bytes
23515a: call  230955
```

and the helper `0x230955` emits:

```
230a0f: mov  0x8(%ebp),%edx        ; size in bytes
230a12: shl  $0x6,%edx             ; * 64                  <- per-instance stride
230a46: opcode $0x27 = IIMAE
230a5d: movl $0x2,0xc(%esi)        ; dest = the scratch-base register
230abd: movl $0x5,0x34(%eax)       ; src1 = USEASM_REGTYPE_GLOBAL
230ac7: movl $0x11,0x38(%eax)      ;        g17
230ad1: movl $0x2,0x68(%eax)       ; src2 = the scratch-base register
```

which is

```
sa[uScratchBase] = (spillBytes * 64) * g17 + sa[uScratchBase]
```

**Established: Imagination's compiler treats global register `g17` as the index
that separates one concurrent execution context's scratch from another's, and
the stride between contexts is the shader's spill footprint times 64.**

**Established, from Imagination's own headers rather than inference:** `g17` is
`EURASIA_USE_SPECIAL_BANK_PIPENUMBER` — the pipe number
(`eurasia/hwdefs/sgxusespecialbankdefs.h:42`) — and the vendor performs exactly
this bias in `AdjustBaseAddress` (`usc2/regalloc.c:1116-1230`), both quoted in
[`../usse-memory-access/`](../usse-memory-access/README.md) §10. The factor 64 is
`EURASIA_MAX_USE_INSTANCES`, the instances one pipe runs, and the per-instance
offset below it is supplied by the hardware inside the `l` addressing mode
(§6.3). So the two layers are: hardware separates instances within a pipe,
software separates the pipes.

This also explains why the fixup targets a secondary attribute: a per-pipe value
can only be installed by a program that runs per pipe, so the `sa` file behind
it must be per pipe. That contradicts nothing established in §2.1 — the `sa`
bank is loaded once per *state change*, and the state is the same on both pipes;
what differs is only this bias.

Corroboration that the global bank is real and carries hardware state: the
SGX540 microkernel reads `g22` and `g1` (§2.1).

### 3.4 The sizing formula

**Established.** `usc/hw.c` computes the allocation and writes it into the
compiler's output structure:

```
1fc192: mov  0x24(%ecx),%edx       ; psState->psTargetFeatures
1fc195: mov  0x628(%ecx),%eax      ; uSpillAreaSize, in dwords
1fc19b: imul 0x10(%edx),%eax       ; * numPipes
1fc19f: shl  $0x8,%eax             ; * 256
1fc1a2: mov  %eax,0x444(%esi)      ; uf_hw + 0x444
```

and the indexable-temp total the same way at `0x1fc144`, from a byte size with
`shl $0x6` (×64). Putting both on a common basis:

> **total bytes = spill bytes × 64 × numPipes**

with the same 64 that appears in the per-context stride at `0x230a12` — two
independent paths agreeing, which is what makes the reading trustworthy.

`psTargetFeatures` is `psState+0x24`, from the core-descriptor lookup `0x1d9790`
keyed on `SAOFFSETS+0xac` (family) and `+0xb0` (revision). The driver passes
family 3, revision `0x6f` (`0x34d19`, `0x34d20`), which selects the 24-byte
descriptor at VA `0x2a8d98`:

```
0x2a8d98: 00000002 00000001 00000000 00000003 00000002 0000000c
                                        +0x0c=3   +0x10=2
```

**The two derivations agree exactly.** Imagination's second-generation compiler
computes `uSpillAreaSize_bytes = dwords × uMaxSimultaneousInstances × 4`
(`usc2/hw.c:1562`), with `uMaxSimultaneousInstances` = 64 instances per pipe × 2
pipes = 128 on SGX535 — i.e. `dwords × 512`
(`../usse-memory-access/README.md` §10 step 1). The 0.19 blob dissected here
computes `dwords × numPipes × 256` = `dwords × 512`. Same number, two compiler
generations, two independent readings.

`+0x0c = 3` is corroborated independently — it is copied to `uf_hw+0x44c` and
the Mesa caller asserts `uf_hw.uTextureStateSize == 3` (`0x259113`). **`+0x10 = 2`
is the multiplier**, and across the six core descriptors present it takes the
values 1/2/2/2/4/4, matching the USSE pipe counts of the SGX520/53x/54x
families. On SGX535 it is 2, which agrees with
`SGX_FEATURE_NUM_USE_PIPES (2)` in the kernel header
(`upstream/openpvrsgx/.../hwdefs/sgxfeaturedefs.h:83`). Its only two uses in the
whole binary are these two size multiplies, so the *role* is established and the
*name* inferred.

**Answer to question 3: yes, and the formula is per-context stride × 64 ×
`numPipes` = 128 contexts on SGX535.**

### 3.5 None of it is switched on in the shipping driver

**Established, and it matters.** Three separate things disable the path:

- `psbCompileProgusc` (`0x34ce4`, fragment) and `psbCompileVPProgusc`
  (`0x3503d`, vertex) — the two and only callers of `PVRUniFlexCompileToHw`
  (`0x1c6b56`) — build the 200-byte `SAOFFSETS` as a `rep stos`-zeroed stack
  local and set only a handful of fields: `+0x18`/`+0x1c` (the constant window),
  `+0x94`, `+0xac`/`+0xb0` (family/revision), `+0xbc`, plus a few vertex-only
  ones. **`uScratchBase` (`+0x08`) is left 0 in the fragment case and set to
  `0xffffffff` in the vertex case (`0x35072`); `uIndexableTempBase` (`+0x74`) is
  0 in both.** Neither is ever given a real SA number.
- The `g17` fixup is gated on `uCompilerFlags & 0x800`
  (`psState+0x14`, from `psCtx+0x54`), and the driver hard-codes that word to 6
  for the fragment context (`0x3434e`) and `0x4a`/`0xca` for the vertex context
  (`0x33b16`, `0x33b2d`). **Bit `0x800` is never set, so the per-context base
  fixup is never emitted.**
- The compiler returns the spill size in `uf_hw+0x444` and the indexable-temp
  total in `uf_hw+0x428`. Enumerating every access to that output structure in
  both callers shows the fields they read — `+0x0, +0x4, +0xc, +0x10, +0x14,
  +0x1c, +0x20, +0x24, +0x28, +0x2c, +0x30, +0x420, +0x424, +0x430, +0x434,
  +0x43c, +0x448, +0x44c, +0x460, +0x4a0` — and **`+0x444` and `+0x428` are not
  among them. Nothing is allocated.**

So in `psb_dri.so` a spilled shader would emit `LDLD`/`STLD` against secondary
attribute 0 (fragment) with no memory behind it. **Inferred: the vendor's GL
stack never spills in practice** — its shaders are fixed-function translations
and small ARB programs — and the provisioning was simply never wired up on this
platform. The compiler half of the design is complete; the driver half is
absent.

The X server side is emptier still: `upstream/blobs/Xpsb.so` exports
`XpsbCompositeShader`, `XpsbShaderCode`, `Xpsb_emit_pixel_shader`,
`Xpsb_emit_use_relocation` and `Xpsb_pds_get_num_constants`, and contains no
symbol or string matching scratch, spill, temp, instance or pipe. Its composite
shaders are two instructions long.

### 3.6 One false friend, recorded so it is not chased again

`SCRATCH_INST` in this binary is **not** memory. All three occurrences
(`0x2a9b38`, `0x2a9b5c`, `0x2a9d3c`) read `psInst->eIssueType == SCRATCH_INST`
and sit in the `usc/dualissue.c` region; `eIssueType` selects a dual-issue slot.

Likewise `usc/indexreg.c`'s `EURASIA_USE_INDEX_MAXIMUM_OFFSET` (`0x2a8654`)
bounds a *register* number against the four-bit offset an indexed operand
carries (`tools/isa-usse/README.md:411-418`). Index registers are register
indexing, not memory addressing.

### 3.7 Our own compiler, for contrast

`alloc_regs()` fails with "out of temporary registers: v%u needs %u of the %u
available" (`tools/usse-cc/backend/usse_cg.c:834, 884`). There is no spill path
to fix; there is one to write.
---

## 4. Every descriptor field, checked against the hypothesis

A fragment task is described by two structures: the **`DOUTU` payload** (three
words in the primary PDS program's data segment) and the **PDS binding triplet**
(three words in the frame heap at `0x1149..0x114b`). Both are decoded, and the
question for each field is: could this be a scratch base or a per-instance
stride?

### 4.1 What the fields are

| Where | Bits | Field | Status |
| --- | --- | --- | --- |
| `DOUTU` w0 | `[3:0]` | `USE_CODE_BASE` register index | established (`tools/xpsb-open/disasm/emit-pixel-shader.md:424-430`) |
| `DOUTU` w0 | `[18:4]` | USE program offset, `>>4` and `>>15` halves | established (same) |
| `DOUTU` w0 | `[19]/[20]/[21]` | iterator / texture / DMA dependency | established (`tools/xpsb-open/xpsb_pds.h:87-90`) |
| `DOUTU` w1 | `[31:27]` | temporary-register count | position established, width **not** (`disasm/video-integration.md:288-292`) |
| `DOUTU` w1 | `[26]` | execution mode: `perinstance` vs `parallel` | established from the DDK header (`tools/isa-pds/pds_isa.c:919-921`) |
| `DOUTU` w1 | `[12]`, `[0]` | `exe2`, `exe1` | established (same) |
| `DOUTU` w2 | `[3:0]` | `trc` | header-decoded, meaning disputed (`pds_isa.c:922`) |
| `DOUTU` w2 | `[5]`, `[27]` | `sdsoft`, `endofrender` | established (same) |
| binding w0 / w2 | `[23:0]`, `[31:24]` | secondary / primary PDS program address and data size | established (`tools/xpsb-open/xpsb_frame.h:200-205`) |
| binding w1 | `[3:0]` | primary attributes the task consumes: iterated varyings besides position, plus one per sampled unit | established (`xpsb_frame.h:202-204`; `work/attrib-binding/README.md:390-396`) |
| binding w1 | `[15]` | secondary attributes present | established (`gl-re/state-model.md:1192`) |
| binding w1 | `[17:16]` | `tmp_count - 1`, clamped to 4 | established from the disassembly (`state-model.md:1190,1198-1200`) |
| binding w1 | `[24:18]` | secondary-attribute allocation, blocks of 128 | established (`xpsb_frame.h:201-212`) |
| binding w1 | `[29:25]` | `part_count`, "the USE partition split", clamped to `0x20`, captured value 24 | field established, **meaning inferred only** (`state-model.md:1190-1191,1198-1200`) |

### 4.2 The answer to question 4

**Established, negative: no field in either descriptor is address-shaped, and no
undecoded remainder is wide enough to hold one.** §3.2 explains why that is the
right answer rather than a gap — the vendor's scratch base is a secondary
attribute number, so it never appears in a descriptor. Every candidate was
checked anyway:

- `DOUTU` w1 `[25:13]` and `[11:1]` are the largest undecoded runs. All 458
  captured word-1 operands are `0x00000000`
  (`video-integration.md:290-291`), and the two non-zero values anyone has
  seen — the vendor's `0xe0000000` and our `0x44000000` — touch only `[31:26]`.
  A device virtual address cannot survive in bits that are always zero.
- `DOUTU` w2 `[18:11]` and `[26:20]` are filled by the end-of-tile program from
  `ir0 << 11`, which looked promising until the masks were traced: heap dwords
  `0x00014`/`0x00015` are the X and Y rasterisation extents, measured
  (`work/heap-probe/README.md:104-105,151-181`).
- Binding word 1 `[14:4]` and `[31:30]` are zero in every captured value. Eleven
  bits could hold a small index; they could not hold a 32-bit address.
- The heap-probe bit maps measured which bits of every still-transcribed live
  dword the hardware actually reads (`work/heap-probe/README.md:102-131`). The
  live sets are tiny — no 24- or 32-bit contiguous live field appears anywhere
  in the undecoded remainder. That is the strongest evidence there is against a
  hidden scratch pointer in the frame heap.
- Every address-shaped value in these structures is already accounted for:
  secondary PDS program, primary PDS program, USE code base and offset, texture
  bases, `DOUTD` source addresses, surface descriptors
  (`tools/xpsb-open/README.md:764-776`). None is spare.

### 4.3 Two fields that *are* per-instance, and both are register file

- **`part_count`, binding word 1 `[29:25]`** — the one field in the whole set
  whose name and behaviour suggest a shared on-chip store being divided among
  concurrent tasks. It is clamped to `0x20`, the vendor computes it at
  `psb_dri.so:0x28927-0x28A1C` from the same three inputs as `tmp_count`, and
  the captured value on draws with varyings is 24. **Its semantics are not
  established and nothing measures it.** No address accompanies it, so it
  partitions registers, not memory.
- **`DOUTU` w1 `[26]`, `perinstance` vs `parallel`** — an execution mode
  the DDK header names. What it changes is **unknown**; every captured fragment
  frame has word 1 entirely zero, i.e. `parallel`.

### 4.4 The 31-temporary cap is ours, not the hardware's

**Established, and it removes the premise of this whole document.** The vendor's
budget on this part is **96 temporaries**, and the count is not a five-bit field:

- `psSAOffsets[+0x94]` is `0x60` = 96, written by both compile entry points
  (`psb_dri.so:0x351f9` fragment, `0x34df6` vertex), read once at allocator
  start-up as the number of colours (`0x233b38-0x233b53`). The highest
  temporary the vendor's allocator can produce is `r95`.
- `usc/hw.c` copies the count out verbatim, with no clamp
  (`0x1fbf6b-0x1fbf77`), and nothing on the path to the PDS emitter compares it
  against 31, 32 or `0x1f`.
- The PDS emitter splits it across **two** words: `temp_count << 27` into data
  dword 1 (`0x26223-0x2622e`) and `(temp_count >> 5) | 0x20` into data dword 8
  (`0x26298-0x262aa`). Our own captured frame corroborates the second store —
  heap dword `0xd8` is `0x00000020`, exactly `(0 >> 5) | 0x20` for the captured
  zero-temporary blit program (`tools/xpsb-open/xpsb_heap.c:101`).

All of the above is established in
[`../usse-register-pressure/`](../usse-register-pressure/README.md) §3, which
dissects the allocator in full. The consequence here is direct: **a 44-register
fragment shader does not need spilling at all**, once our driver programs the
count the way the vendor does. What our tree still says — that the count is five
bits and 31 is "the real ceiling" (`driver/gallium/sgx_context.c:623-647`,
`sgx_context.h:71-73`) — is a reading of one word that turns out to be half the
field.

Consistent with that, a canary-controlled hardware run found `r0..r31` writable
and readable with the count field set to **0**, three trials of three
(`work/usse-hwexec/README.md:124-151`); the earlier contrary result is retracted
there as a dirty-GPU artefact.

**Unknown: the encoding granularity.** `tools/xpsb-open/xpsb_frame.h:168-174`
records a hardware measurement that at `1 << 27` a three-register program sees
`r2` alias `r0` while `4 << 27` samples correctly — finer than a quad, but a raw
count would have made `1 << 27` alias `r1` too. Something rounds. That has to be
measured before the count is trusted at the top of its range.

---

## 5. Multi-phase USSE programs: not on this core

The hope was that SGX might split a program into phases and save the live state
itself. It does — but not on SGX535.

**Established from Imagination's own feature switches.** `SGX_FEATURE_USE_UNLIMITED_PHASES`
is defined for SGX543 (`sgxfeaturedefs.h:102`), SGX544 (`:129`), SGX545 (`:160`)
and SGX554 (`:186`). The SGX535 block (`sgxfeaturedefs.h:76-87`) does not define
it, and defines instead `SGX_FEATURE_NUM_USE_PIPES (2)` (`:83`).

**Established from the silicon.** A randomised harvest of every mnemonic the
SGX535 decoder produces (`work/isa-corroboration/harvest-sgx535.txt`) contains
no `phas`. The cross-core decode matrix built from Imagination's own per-core
disassemblers puts the instruction in a slot SGX535 does not implement
(`work/isa-corroboration/coremap.txt:10`: group `0x1F_0`, `[8:6]=6..7`, empty
for SGX520/530/531/535/540, `idxscr`/`idxscw` on SGX543/544/554,
`cf`/`cfi`/`ci`/`phas` on SGX545), and the direct scan of SGX535 rejects both
encodings:

```
work/isa-corroboration/groupscan-sgx535.txt:165-166
g1F.[21:20]=0.[8:6]=6   F800018000000000  invalid_flow_control_op2
g1F.[21:20]=0.[8:6]=7   F80001C000000000  invalid_flow_control_op2
```

`upstream/USSE-ISA.md:377-392` records the same conclusion in prose.

**Do not confuse this with the PDS secondary program.** The pixel PDS binding
does carry a *secondary* program (`tools/xpsb-open/xpsb_frame.h:200-207`,
`xpsb_heap_set_sec_pds`), which loads the secondary attribute bank. It runs
**once per state change, not once per task**: the secondary attribute
allocation is a property of the binding, in blocks of 128 registers
(`xpsb_frame.c:1361-1371`). It is a uniform-upload mechanism, not a phase
mechanism, and it gives every task under that state the same values.

**Answer to question 5: established, negative.** SGX535 has no hardware phase
mechanism and therefore no hardware save/restore of live state between phases.
Nothing can be borrowed here.

---

## 6. The per-instance storage that does exist

### 6.1 Temporaries — 96, not 31

**Established.** The task's temporary-register count is written across two words
of the PDS primary program's data segment, `temp_count << 27` in dword 1 and
`(temp_count >> 5) | 0x20` in dword 8, and the vendor's allocator is given a
budget of 96 (§4.4, and
[`../usse-register-pressure/`](../usse-register-pressure/README.md) §3). The
number 31 in our driver comes from reading only the first of those two words.

The unit is one register per count, not a quad: the closed driver's packed-YUV
blit uses `r0..r5` and writes 6, its composite programs use none and write 0,
and its hardware-transform vertex program writes 28
(`driver/gallium/sgx_context.c:623-629`); the same field on the vertex side is
bits `[31:27]` of the vertex PDS `DOUTU` payload at heap dword `0xed`
(`driver/gallium/sgx_hwtcl.h:62-71`). **Unknown:** what rounds at the bottom of
the range (§4.4).

### 6.2 Primary attributes — writable, per task, and already used this way

This is the most promising resource on the part, and the vendor already exploits
it.

- **Established: `paN` is a legal destination bank.** Bank 2 is `paN` for both
  source and destination (`tools/isa-usse/README.md:388-398`), and `LD` has a
  dedicated destination-type bit — `1:7 DestRegType, 0: TEMP, 1: PA`
  (`upstream/usse-docs/USSE_ISA.txt:545-547`, same for `LDR` at `:760-762`).
  Vendor code does it: the SGX540 microkernel contains a `mov pa2, ...`.
- **Established: the vendor compiler already spills into this bank on this very
  core.** SGX535's USC puts `normalize()` into the primary-attribute bank where
  SGX540 uses temporaries (`gl-re/shader-compiler.md:1128-1131`). Imagination's
  own answer to "the temp budget is tight" on SGX535 was the `pa` bank, not
  memory.
- **Established: the window is per task.** Each task's primary attributes are
  written for that task by its PDS program — the vertex path DMAs the vertex
  record into `pa0..13` and its uniforms above that
  (`driver/gallium/sgx_hwtcl.h:29-36`), the pixel path has the iterators write
  `pa0` = the iterated colour and `pa[1+u]` = unit *u*'s texel
  (`work/attrib-binding/README.md:390-396`). Two concurrent tasks see different
  values in the same register numbers, which is exactly the per-instance
  property spilling needs.
- **Established: the bank is 32 registers deep on the vertex path, measured.** A
  vertex program whose uniforms end at `pa29` renders correctly; one whose
  uniforms end at `pa33` does not (`driver/gallium/sgx_hwtcl.h:34-42`;
  `work/vertex-pds/README.md:349-353`). The register field in the encoding is
  seven bits, so 32 is what the task is given, not what an instruction can name.
- **Established: a fragment task's consumption is declared** in binding word 1
  `[3:0]` — four bits, so at most 15 (`tools/xpsb-open/xpsb_frame.h:202-204`).
- **Unknown, and decisive for this route: whether that four-bit count *sizes the
  allocation* or merely tells the iterators how many values to write.** If a
  pixel task is given the full bank regardless, a program that iterates a colour
  and two coordinate sets has on the order of twenty untouched, private,
  writable registers above them. If instead the count sizes the window, the
  ceiling is 15 primary attributes and the spare is much smaller. This route
  mattered when the temporary ceiling looked like 31; with the real budget at 96
  (§4.4) it is a curiosity rather than a plan.

### 6.3 The `l` address space is the per-instance one

**Established encoding.** `LD` and `ST` carry a two-bit address-space field at
`w1[11:10]` and a two-bit data-size field at `w1[5:4]`; the spaces render as
`a`, `l`, `t` and the sizes as `d`, `w`, `b`
(`tools/isa-usse/usse-core.c:1356-1362`). All nine load forms and all nine store
forms are accepted by the SGX535 decoder
(`work/isa-corroboration/harvest-sgx535.txt:30-31`).

**Established semantics, from Imagination's headers.** Mode 1 is
`EURASIA_USE1_LDST_AMODE_LOCAL`, and in it the hardware computes

```
address = base ± ( stride × INSTANCE_NUMBER + offset )
```

with the instance number supplied by the hardware. For a register offset
operand, `offset = SRC1[15:0]` and `stride = SRC1[31:16]`, both in bytes; for an
immediate, `offset = imm[3:0]` and `stride = imm[6:4] × 2` in elements, so at
most 15 and 14. The vendor's own comment in `usc2/regalloc.c:1288-1295` states
the register form verbatim. Full field table, citations to `sgxdefs.h:6411-6432`
and the vendor's spill sequences disassembled from real programs:
[`../usse-memory-access/`](../usse-memory-access/README.md) §4.4.

**This is the whole answer to the original question.** A fragment instance does
not have to know which instance it is; it names a stride and the hardware
applies the index.

**Unknown: `t`.** Mode 2 is `AMODE_TILED`, `ILDTD` exists with no store
counterpart, and nothing establishes what it computes
(`../usse-memory-access/README.md` §10).

**Why no vendor shader in our corpora uses either.** Not evidence against them —
evidence that none of that code ever spilled. The four microkernel programs use
absolute addressing for all 1541 of their memory accesses (§2.2) because they
address driver structures, not scratch.

### 6.4 What has never been executed

**Established gap.** No load or store has ever been executed from a *fragment*
program on this hardware, in either address space. `work/usse-hwexec/README.md` records `mov`, `sop2`,
`adifsum`, `bilin` and a failed `SMP`, and no memory operation.
`work/attrib-binding/README.md:481-486` reaches the same conclusion from the PDS
side: `DOUTI` iterates, `DOUTT` samples and `DOUTD` DMAs memory into registers —
none of the three carries a register value out — so "a USE program using `stad`
is the only remaining candidate". Spilling would be the first fragment-side
memory access this project has ever run.

**And the one attempt cost the machine.** `work/queued-experiments/README.md:35-38`
records that the target "has been off the network since a `stad` fault", and that
a USSE fault of that kind needs the physical power button. Treat every experiment
in §7 that emits a store as capable of ending the session.

---

## 7. What is left to measure

Very little, and none of it is the mechanism — that is established. Each
experiment has an existing hook: `sgxtri` is the known-good reference frame and
takes `SGXTRI_PDS_POKE`/`SGXTRI_PDS_AT`/`SGXTRI_PDS_INJECT`, `SGXTRI_USSE_POKE`,
`SGXTRI_HEAP_POKE` and `SGXTRI_HEAP_DUMP`. A bad submit locks the GPU and the
target then needs a manual power cycle.

**E0 — confirm 96 temporaries, and find what rounds.** (§4.4; this is the one
that matters, because it may retire the spilling work entirely.) Program the
count the way the vendor does — `n << 27` into PDS data dword 1 and
`(n >> 5) | 0x20` into data dword 8, heap dwords `0xd1` and `0xd8` — and run a
fragment program that writes and reads `r40`, `r63`, `r95`, with a known-good
canary frame before every measurement; that discipline is what overturned the
previous reading of this same field (`work/usse-hwexec/README.md:124-151`). Then
sweep small counts to find the rounding that made `1 << 27` alias `r1` and `r2`
onto `r0` in the earlier measurement. Run with concurrent tasks in flight, not
one triangle: a single task cannot show two instances sharing a window.

**E1 — read `g17`.** (§3.3, a confirmation.) A fragment program of `mov o0, g17`
over a full-screen quad, and the same for `g16`, `g18`, `g22`, `g1`. On a
two-pipe part `g17` should take two values across the surface. Read-only, so it
cannot fault memory — cheap to run before anything that stores.

**E2 — confirm local-mode addressing.** (§6.3, needed only if we spill.)
Allocate and zero a large region well away from anything live, put its base in a
secondary attribute, and have a fragment program store a marker with
`stld [sa_base,+#0x13], r1` — immediate offset 3, stride 2 elements — over a
full-screen quad; dump the region. A control `stad` at the same syntactic
address marks exactly one dword. If `stld` marks a regular ladder of addresses,
the stride and the number of rungs are the per-instance offset and the instance
count, measured directly. **This is the experiment that writes memory from a
fragment program; run it last.**

**E3 — how deep is a fragment task's primary attribute window?** (§6.2; only
interesting if E0 disappoints.) A fragment program that writes a value derived
from its own iterated varying into `pa8..pa19`, executes enough unrelated work
to guarantee other tasks interleave, then reads them back and emits them.
Correct output over a large area means the space is private per task. Then
repeat with binding word 1 `[3:0]` raised (`tools/xpsb-open/xpsb_frame.h:202`,
heap dword `0x114a`) to see whether the count sizes the allocation or only
drives the iterators. Offset geometry, not `+0+0`, and `gen5` rather than a flat
fill.

**E4 — is `ir0` unique per pixel task?** (§2.3; a fallback that the established
mechanism has made unnecessary. Kept because the measurement is the only one
that would characterise `ir0`, which is still unexplained.)

Order: **E0 first** — it can end the problem. Then E1, then E3 if needed, then
E2, which is the only one that can take the machine down.

---

## 8. Feasibility of per-instance spill storage

**Verdict: per-instance spill storage is feasible, fully specified, and probably
unnecessary.**

**Feasible and specified.** The hardware does the hard part. In the `l`
addressing mode a load or store computes
`base ± (stride × INSTANCE_NUMBER + offset)` with the instance number supplied by
the hardware, so a fragment program never has to discover which instance it is
(§6.3). Above that, one bias per pipe is added to the base in the
secondary-attribute update program, reading the pipe number from `g17`
(§3.3). The allocation is `spill dwords × 4 × 128` on SGX535 — 64 instances per
pipe across two pipes — and that number is reached identically by two compiler
generations read independently (§3.4). The design is not a proposal; it is what
Imagination's compiler emits, and
[`../usse-memory-access/`](../usse-memory-access/README.md) §10 carries the
step-by-step recipe with the vendor's own instruction encodings.

**Probably unnecessary, and this is the recommendation.** The premise that
started this — a 31-register ceiling against a 44-register shader — does not
survive. The vendor's budget on this part is **96**, and the count is programmed
across two PDS words, of which our driver writes one (§4.4, §6.1). Raise the
count correctly and glamor's glyph composite fits with room to spare, with no
scratch buffer, no secondary attribute reserved, no `wdf` latency and no risk of
two instances colliding. **Do E0 before writing a line of spill code.**

**The four negatives that started this document all stand, and all were the
wrong question.**

1. **No scratch heap in any memory map** — twelve named heaps in the DDK kernel,
   five pools in the shipping Poulsbo kernel, five windows in ours (§1). The
   design uses an ordinary buffer named by a secondary attribute; no heap list
   would ever have shown it.
2. **No scratch field in any task or state descriptor** — every undecoded run in
   the `DOUTU` payload and the PDS binding triplet is either always zero or
   measured to be something else (§4). Correct, and for the same reason: the
   base lives in the `sa` bank.
3. **No multi-phase USSE** — `SGX_FEATURE_USE_UNLIMITED_PHASES` is absent for
   SGX535 and the `phas` encoding is rejected by the silicon as
   `invalid_flow_control_op2` (§5). The hardware will not save and restore live
   state for us; spills are written by the compiler, into a mode built for them.
4. **No general per-task identity register** — Imagination's microkernel takes
   its whole context from PDS-supplied attributes (§2.2). True, and beside the
   point: identity for scratch is not a register the program reads, it is an
   index the addressing mode applies.

**If spilling is implemented anyway** — for a shader past 96 registers, or
because indexable temporaries need it — three things still need confirming on
our silicon, in this order: `g17`'s value (E1), the local-mode ladder (E2), and
whether hardware instance numbers are unique across pipes. The vendor biases by
`g17` rather than relying on the last of those, and so should we. Size from the
measurement in E2, not from this document: the 64 is established as a constant
in the vendor's code and the instance count behind it is inferred. A too-small
allocation aliases two live instances onto one slot, which is the exact failure
this document exists to prevent.

**One standing caution.** No fragment program in this project has ever executed
a load or store on hardware (§6.4), and the one `stad` that was attempted took
the target off the network and needed the physical power button
(`work/queued-experiments/README.md:35-38`). E2 is that same class of
experiment, and E0 may mean it never has to happen.
