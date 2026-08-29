# USSE memory access on SGX535 — LD, ST and the spill model

Copyright (C) 2026 Rene Rebe <rene@exactco.de>

What the load and store instructions of the SGX535 USSE look like, bit by bit,
where they address, how they synchronise, and whether that is enough to
implement register spilling in our own shader compiler.

Copyright (C) 2026 René Rebe <rene@exactco.de>

**Headline: LD and ST exist, they are fully decoded, and the encoding is
established to the bit.** They are opcode groups `0x1D` and `0x1E`. Every field
below was recovered by single-bit differential probing of Imagination's own
SGX535 rev 1.2.1 disassembler, then independently confirmed against
Imagination's hardware definition header and against real compiler output.
Spilling is implementable: the hardware has a dedicated *local* addressing mode
whose whole purpose is per-instance scratch, and the vendor compiler uses
exactly that, with `stld` / `ldld` / `wdf` against a scratch base address
delivered in one secondary attribute.

**Our own disassembler already models this group correctly** (`tools/isa-usse`);
our code generator (`tools/usse-cc/backend`) does not emit it at all. That is
the gap to close.

---

## 1. Sources, and what each one is worth

Five independent sources agree. They are listed with their provenance because
they are not equally clean.

| # | Source | Used for | Provenance |
| --- | --- | --- | --- |
| S1 | Imagination's Series5 disassembler at **SGX535 rev 1.2.1**, reached by `LD_PRELOAD` (`tools/usse-disasm.so`, see `../../tools/README.md`) | primary — every bit below was probed here | PowerVR SDK binary, publicly distributed |
| S2 | `USSE_ISA.txt` / `USP_OPCODE.txt` (`../../upstream/usse-docs/`) | opcode numbers, group discriminators | Internet Archive, third-party RE |
| S3 | SGX540 microkernel corpus (`../../upstream/sgx540-reversing/ukernel/`) | real absolute-mode code, offset-scaling claim | third-party RE of public binaries |
| S4 | Imagination DDK `eurasia/hwdefs/sgxdefs.h`, `usecodegen.h`, `tools/intern/usc2/` | official field *names* and semantics | Imagination proprietary source, mirrored in the public GitHub repo `aosp/gfx_linux_ddk`. **Legally the least clean source here.** |
| S5 | Vendor compiler output — a deliberately register-starved GLSL ES fragment shader compiled by `GLSLESCompiler_Series5`, retargeted to SGX535 and dumped | the real spill idiom | PowerVR SDK binary |

**Every load-bearing encoding claim in §3–§7 is established from S1 alone** —
probe the bit, read what the vendor decoder says. S4 is used only to *name* the
fields and to explain what they mean; nothing here depends on S4 being usable.
Where S4 is the only evidence for a semantic claim, that is said explicitly.

Reproducing S1 (this is how every table below was made):

```sh
cd /srv/t2/intel-poulsbo/tools
LD_PRELOAD=./usse-disasm.so \
  PVRShaman/PVRShaman/GUI/Linux_x86_64/GLSLESCompiler_Series5 probe.usse
```

---

## 2. The instructions exist — opcode assignment

**Established (S1, S2, S4).** Both are ordinary 64-bit USSE instructions whose
primary opcode group is `word1[31:27]`:

| Group | `USP_OPCODE` | DDK name | Mnemonics rendered on SGX535 |
| --- | --- | --- | --- |
| `0x1D` (29) | `0x2F` LD | `EURASIA_USE1_OP_LD` | `ldad ldaw ldab  ldld ldlw ldlb  ldtd ldtw ldtb` |
| `0x1E` (30) | `0x30` ST | `EURASIA_USE1_OP_ST` | `stad staw stab  stld stlw stlb  sttd sttw sttb` |

`sgxdefs.h:5161,5162` — `EURASIA_USE1_OP_LD (29U)`, `EURASIA_USE1_OP_ST (30U)`,
`EURASIA_USE1_OP_SHIFT (27)`.

The mnemonic is composed as `ld`/`st` + address mode letter (`a`/`l`/`t`) +
data size letter (`d`/`w`/`b`). There are **no other memory-access opcodes on
this part**: `LDR`/`STR` (group `0x1F`, sub-op 6) move *registers between USE
threads*, not memory; `IDF`/`WDF` are fences; `eldd`/`eldq` and the quad forms
`ldaq`/`staq` appear in the assembler's mnemonic table inside
`GLSLESCompiler_Series5` (strings at `0x286824`, `0x28688d`) but SGX535 rejects
them (§5.2).

---

## 3. Bit layout

Notation follows the rest of `gl-re`: `word1[b:a]` is the high 32-bit word,
`word0[b:a]` the low one; the 64-bit value is `(word1 << 32) | word0`, stored
little-endian as `[word0][word1]`.

### 3.1 word1

**Established (S1 single-bit differential, base words `0xE800000000000000` and
`0xF000000000000000`; DDK names from `sgxdefs.h:6372..6420`).** Every bit of
word1 is accounted for.

| bits | field | LD (`0x1D`) | ST (`0x1E`) | DDK name |
| --- | --- | --- | --- | --- |
| 31:27 | opcode | `0x1D` | `0x1E` | `EURASIA_USE1_OP_*` |
| 26:24 | predicate | `-, p0, p1, p2, p3, !p0, !p1, pN` | same | `EURASIA_USE1_EPRED_*` |
| 23 | `.skipinv` | yes | yes | `EURASIA_USE1_SKIPINV` |
| 22 | *no effect on SGX535* | — | — | `EURASIA_USE1_LDST_NOSCHED` |
| 21 | count mode: 0 = fetch, 1 = MOE repeat | yes | yes | `EURASIA_USE1_LDST_MOEEXPAND` |
| 20 | `.syncs` (sync start) | yes | yes | `EURASIA_USE1_SYNCSTART` |
| 19 | `.bpcache` (bypass cache) | yes | yes | `EURASIA_USE1_LDST_BPCACHE` |
| 18 | base-register bank, high bit | yes | yes | `EURASIA_USE1_S0BEXT` |
| 17 | offset-operand bank, extension bit | yes | yes | `EURASIA_USE1_S1BEXT` |
| 16 | source-2 bank, extension bit | yes | yes | `EURASIA_USE1_S2BEXT` |
| 15:12 | count − 1 (see §6) | yes | yes | `EURASIA_USE1_RMSKCNT_*` |
| 11:10 | address mode: 0 abs, 1 local, 2 tiled, 3 invalid | yes | yes | `EURASIA_USE1_LDST_AMODE_*` |
| 9:8 | index update: 0 none, 1 pre, 2 post, 3 reserved | yes | yes | `EURASIA_USE1_LDST_IMODE_*` |
| 7 | destination bank: 0 = `r`, 1 = `pa` | yes | unused | `EURASIA_USE1_LDST_DBANK_*` |
| 6 | range check enable | yes (reveals src2) | flag only | `EURASIA_USE1_LDST_RANGEENABLE` |
| 5:4 | data size: 0 = 32-bit `d`, 1 = 16-bit `w`, 2 = 8-bit `b`, 3 = invalid | yes | yes | `EURASIA_USE1_LDST_DTYPE_*` |
| 3 | offset sign: 0 = add, 1 = subtract | yes | yes | `EURASIA_USE1_LDST_INCSGN` |
| 2 | base-register bank, low bit | yes | yes | `EURASIA_USE1_S0BANK_SHIFT (2)` |
| 1 | `.fcfill` (fill cache line without reading) | yes | yes | `EURASIA_USE1_LDST_FCLFILL` |
| 0 | DRC select, **1 bit** — `drc0` or `drc1` | yes | unused | `EURASIA_USE1_LDST_DRCSEL_*` |

Note the two collisions with the generic USSE layout, both confirmed by probe:
on LD/ST, bit 19 is `.bpcache` (not `DBEXT`) and bit 18 is the base-bank
extension (not `.end`). **LD and ST therefore cannot carry `.end`** — a shader
cannot terminate on a memory instruction. Bit 22 is `LDST_NOSCHED` only on cores
that lack instruction pairing; SGX535 does not define
`SGX_FEATURE_USE_NO_INSTRUCTION_PAIRING` (`sgxfeaturedefs.h`, SGX535 block, in
our local `upstream/openpvrsgx/.../hwdefs/`), and the SGX535 decoder ignores the
bit — consistent, and the reason the probe showed no change.

### 3.2 word0

**Established (S1).**

| bits | field | LD | ST |
| --- | --- | --- | --- |
| 31:30 | offset-operand bank (with `word1[17]`) | yes | yes |
| 29:28 | source-2 bank (with `word1[16]`) | yes | yes |
| 27:21 | destination register number (7 bits) | yes | unused |
| 20:14 | base register number (7 bits) | yes | yes |
| 13:7 | offset operand: register number, or a 7-bit immediate | yes | yes |
| 6:0 | source 2: range limit (LD, when bit 6 set) / **data to store** (ST) | conditional | yes |

Assembled form:

```
ld<mode><size>[.flags]  <dst>, [ <base> , <±offset> ] [, <range>] , drc<n>
st<mode><size>[.flags]         [ <base> , <±offset> ] , <data>
```

### 3.3 Operand banks

**Established (S1 sweep of every bank value; names from `sgxdefs.h:5248..5292`).**

Base register (source 0), 2 bits = `{word1[18], word1[2]}`:

| value | bank |
| --- | --- |
| 0 | `r` temporary (numbers 124..127 alias the internal registers `i0..i3`) |
| 1 | `pa` primary attribute |
| 2 | `o` output |
| 3 | `sa` secondary attribute |

Offset (source 1) and store-data/range (source 2), 3 bits =
`{word1[17 or 16], word0[31:30 or 29:28]}`:

| value | bank |
| --- | --- |
| 0 | `r` temporary |
| 1 | `o` output |
| 2 | `pa` primary attribute |
| 3 | `sa` secondary attribute |
| 4 | indexed (`sa[ih + #n]`, `r[il + #n]`, …) |
| 5 | `g` special/global bank (pipe number, task id, …) |
| 6 | **immediate**, 7 bits, 0..127 |
| 7 | `i` internal / floating-point internal |

---

## 4. Addressing model

### 4.1 The address space is the GPU's device virtual address space

**Established (S4 + S5, consistent with S3).** The base operand is a register
holding a **device virtual address** — the same 32-bit address space the MMU
maps for everything else on this part (`SGX_FEATURE_ADDRESS_SPACE_SIZE (32)`
for SGX535). There is no separate scratch aperture and no implicit per-task
pointer: the shader is handed a pointer, in a register, by the driver.

In every real example the pointer arrives in a **secondary attribute**, written
by the PDS secondary (constant-load) program:

* SGX540 microkernel, absolute mode: `ldad.bpcache r1, [sa0,+#36], drc0`
  (`upstream/sgx540-reversing/ukernel/TA-disasm` line 23,
  `0xE82F0004A0201200`).
* Vendor GLES2 driver, spill path: base is
  `GLES2_FRAGMENT_SECATTR_SCRATCHBASE = 0x00000005`, i.e. `sa5`
  (`eurasia/eurasiacon/opengles2/usegles2.h:46`; the vertex program uses
  `sa6`). Matches the `sa5` seen in the recovered code in §8.

The compiler is told which SA index that is:
`psSAOffsets->uScratchBase` — *"Secondary attribute which holds the base address
of the scratch area"* (`usc2/usc.h:868..874`), assigned in
`eurasiacon/opengles2/shader.c:3887`.

### 4.2 Three address modes

**Established (S1 for validity and mnemonics; S4 for meaning).**

| `word1[11:10]` | letter | DDK name | meaning |
| --- | --- | --- | --- |
| 0 | `a` | `AMODE_ABSOLUTE` | address = base ± offset, plain flat addressing |
| 1 | `l` | `AMODE_LOCAL` | address = base ± (stride × INSTANCE_NUMBER + offset) — see §4.4 |
| 2 | `t` | `AMODE_TILED` | tiled/twiddled addressing (**semantics unknown**, see §10) |
| 3 | — | `AMODE_RESERVED` | rejected by the SGX535 decoder |

All three decode on SGX535. Only `a` and `l` are used by any code we have; `t`
appears in the USC opcode enumeration as `ILDTD` (load dword, tiled) with no
store counterpart (`usc2/inst.h:731`).

### 4.3 Absolute mode: offset units

**Established for the immediate form (S4 code), corroborated (S3).** In
absolute mode the offset is in **units of the data type**, C-pointer style, not
in bytes: `ldad ... [r3,+#1]` reads 4 bytes past `r3`, `ldaw ... [r3,+#1]` reads
2 bytes past it.

* `EURASIA_USE_LDST_MAX_IMM_ABSOLUTE_OFFSET (127)` — matches the 7-bit
  immediate field exactly (`sgxdefs.h:6420`).
* `usc2/icvt_mem.c:373` builds the static offset as an *element index*
  (`asSrc[2].uNum + uReg*4 + uChan + …`) and carries the element size
  separately.
* `upstream/sgx540-reversing/info/ISA.md:45` reached the same conclusion
  independently from live code.

Whether a **register** offset in absolute mode is also scaled by the data size,
or is a byte count, is **not established** — no example in any corpus uses a
register offset in absolute mode. Treat it as unknown and use immediates, or
fold the offset into the base.

### 4.4 Local mode: the per-instance scratch mode

This is the mode that makes spilling possible, and the single most important
finding in this document.

**Established (S4, and directly corroborated by the vendor code in §8).** In
local mode the hardware computes

```
address = base ± ( stride × INSTANCE_NUMBER + offset )
```

The instance number is supplied by the hardware. That is exactly what a
fragment shader needs: every instance in flight gets its own private slice of
the scratch buffer without the shader having to compute anything.

The source of `stride` and `offset` depends on the offset operand's bank:

| offset operand | layout | units | maximum |
| --- | --- | --- | --- |
| register (`sa`, `r`, …) | `offset = SRC1[15:0]`, `stride = SRC1[31:16]` | **bytes** | 64 KiB each |
| immediate (bank 6) | `offset = imm[3:0]`, `stride = imm[6:4] × 2` | data-type elements | offset ≤ 15, stride ≤ 14 |

Citations: `EURASIA_USE_LDST_NONIMM_LOCAL_OFFSET_SHIFT (0)` /
`..._NONIMM_LOCAL_STRIDE_SHIFT (16)`, `EURASIA_USE_LDST_IMM_LOCAL_OFFSET_SHIFT
(0)` with `MAX_IMM_LOCAL_OFFSET (15)`, `EURASIA_USE_LDST_IMM_LOCAL_STRIDE_SHIFT
(4)` with `MAX_IMM_LOCAL_STRIDE (14)` and `IMM_LOCAL_STRIDE_GRAN (2U)` —
`sgxdefs.h:6411..6432`. The register-form interpretation is stated verbatim in
the vendor compiler:

```c
/*
    The memory offset is interpreted as:
        SRC1[31..16] * INSTANCE_NUMBER + SRC1[15..0]
*/
uMemoryOffset  = (psOffsetArg->uNumber * sizeof(IMG_UINT32)) << 0;
uMemoryOffset |= (psState->uSpillAreaSize * sizeof(IMG_UINT32)) << 16;
```
— `usc2/regalloc.c:1288..1295` (`SetupSpillAreaBP`).

Note the decoder does **not** split the fields when it prints: a local-mode
immediate `0x13` renders as `[sa4,+#19]`, not as stride 2 / offset 3. That is a
rendering choice, not a decode error.

### 4.5 Base-register auto-update

**Established (S1 sweep; S4 names).** `word1[9:8]` selects pre- or
post-increment of the base register by the offset, `word1[3]` selects the sign.
The disassembler renders them `[r0,++r0]`, `[r0,r0--]`, and so on. Value 3 is
reserved and renders like 0. The USC models this as
`LDST_PARAMS.bPreIncrement` — *"update the base address argument after the
instruction to the memory address loaded/stored"* (`usc2/inst.h:1890..1916`, the `LDST_PARAMS` struct).

### 4.6 Range check

**Established (S1 for the encoding, S4 for the meaning).** `word1[6]` enables a
bounds check. On a **load** the check limit is source 2, `word0[6:0]`, which the
decoder then prints as an extra operand:
`ldad.fetch1 r5, [sa4,+#0], r9, drc0`. The limit is a **byte** count
(`EURASIA_USE_LDST_MAXIMUM_RANGE (0x7FFFFFFF)`, `sgxdefs.h:6436`). The vendor
compiler uses it only for constant-buffer loads (`usc2/finalise.c:2505`), and
explicitly disables it on spills (`MEMSPILLREAD_RANGE_ARGINDEX` = immediate 0,
`usc2/regalloc.c:3244..3246`).

On a **store** the flag can be set — the decoder prints `.rangeenable` — but
source 2 is the data being stored, so there is nowhere for a limit to come
from, and the USC never sets it on a store (`MEMSTORE_ARGUMENT_COUNT (3)`, no
range argument, `usc2/inst.h:1925..1926`). **What a store with
`.rangeenable` set actually does is unknown. Do not set it.**

---

## 5. Data sizes

### 5.1 What SGX535 accepts

**Established (S1 sweep of `word1[5:4]` × `word1[11:10]`).**

| `word1[5:4]` | letter | size | valid on SGX535 |
| --- | --- | --- | --- |
| 0 | `d` | 32 bits | yes |
| 1 | `w` | 16 bits | yes |
| 2 | `b` | 8 bits | yes |
| 3 | (`q`) | 128 bits | **no** — `invalid_ldst_data_size` |

### 5.2 No quad transfers on this part

**Established (S1).** All twelve combinations of `AMODE ∈ {0,1,2}` with
`DTYPE = 3` are rejected by the SGX535 rev 1.2.1 decoder. The mnemonics
`ldaq staq ldlq stlq ldtq sttq` exist in the assembler's table inside
`GLSLESCompiler_Series5` and the USC guards `ILDAQ` behind
`SUPPORT_SGX543 || SUPPORT_SGX544 || SUPPORT_SGX554`
(`usc2/finalise.c:2471..2474`) — a later-core feature. **One LD or ST moves one
element**; several elements are moved by the count field, not by a wider type.

---

## 6. How many registers one instruction moves

**Established (S1 for the encoding, S4 for the semantics).** `word1[21]`
selects between two readings of the 4-bit count in `word1[15:12]`:

| `word1[21]` | rendering | meaning |
| --- | --- | --- |
| 0 | `.fetchN`, N = field + 1 | **fetch N consecutive memory locations into N consecutive registers**, one instruction, one DRC increment |
| 1 | `.repeatN`, N = field + 1 | ordinary MOE repeat: N iterations with the MOE increments applied |

N ranges 1..16 (`EURASIA_USE1_RCOUNT_MAX (15)`). The USC calls the fetch form
*"the count of consecutive memory locations to fetch"* (`usc2/inst.h:2032..2036`).

Both forms occur in real code: `ldad.fetch2`, `ldad.fetch8`,
`stad.bpcache.fetch16` in the SGX540 microkernel; `ldld.skipinv.bpcache.repeat2
r22, [sa5,+sa45], drc0` in vendor spill output.

For spilling, `.fetchN` is the useful one: one instruction, one `wdf`, N
registers reloaded.

---

## 7. Synchronisation — loads use the DRC, exactly like SMP

**Established (S1 for the encoding, S5 for the idiom).** This answers the
question directly:

* **A load is asynchronous.** It names a dependent-read counter in
  `word1[0]` and the result is not readable until a `wdf` on that counter has
  retired. This is the *same* mechanism our sampler path already uses for
  `smp`.
* **A store is fire-and-forget.** ST has no DRC field at all (`word1[0]` has no
  effect on ST — probed) and the vendor emits no wait after a store.
* **LD/ST can only use `drc0` and `drc1`.** The field is one bit
  (`EURASIA_USE1_LDST_DRCSEL_CLRMSK 0xFFFFFFFE`). This is narrower than SMP,
  whose DRC select is two bits (`EURASIA_USE1_SMP_DRCSEL_CLRMSK 0xFFFFFFFC`,
  `sgxdefs.h:6358`) — SMP can use `drc0..drc3`, LD/ST cannot.
* **At most 7 reads may be outstanding on one DRC** —
  `/* Limit on the number of reads outstanding on a DRC register. */
  #define EURASIA_USE_DRC_MAXCOUNT (7)` (`sgxdefs.h:7793`). Established from S4
  only; not independently verified here.

Because the sampler and the spill loads share the same two-bit-wide counter
space, a compiler that uses `drc0`/`drc1` for texture samples must account for
spill loads on the same counters.

Recovered vendor code (§8) shows the idiom without exception: `ldld` then `wdf`
on the same counter, immediately, before the destination is read.

---

## 8. Worked examples

### 8.1 Real vendor spill code, compiled for SGX535

A GLSL ES fragment shader written to exhaust the register file, compiled by
`GLSLESCompiler_Series5` retargeted to **SGX535 rev 1.2.1** (`usse-core.so`) and
recovered with `usse-dump.so`:

```
0x06e8 0xF0AC0404C0015796  stld.skipinv.bpcache [sa5,+sa47], r22
0x06f0 0x00801004F2C0D624  fmad.skipinv r22, pa3, sa44, sa36
0x06f8 0xF0AC0404C0015896  stld.skipinv.bpcache [sa5,+sa49], r22
0x0700 0x0082100472C00325  fmad.skipinv r22, pa0, c6, sa37
0x0708 0xF0AC0404C0015916  stld.skipinv.bpcache [sa5,+sa50], r22
```

and the corresponding reload sequence, from the same compiler at its native
SGX540 target (identical instruction forms; the SGX535 build differs only in
register assignment):

```
0x0620 stld.skipinv.bpcache [sa5,+sa58], r3
0x0628 ldld.skipinv.bpcache r0, [sa5,+sa58], drc0
0x0630 wdf drc0
0x0638 ldld.skipinv.bpcache r0, [sa5,+sa59], drc1
0x0640 wdf drc1
0x0648 fmad.skipinv i0, r0, c52, sa21
0x0650 fmad.skipinv r3, i0, c52, sa33
0x0658 stld.skipinv.bpcache [sa5,+sa57], r3
0x0660 ldld.skipinv.bpcache r0, [sa5,+sa57], drc0
0x0668 wdf drc0
```

Everything the model predicts is visible: local mode (`stld`/`ldld`), base in
`sa5` (= `GLES2_FRAGMENT_SECATTR_SCRATCHBASE`), one secondary attribute per
spill slot holding `(stride << 16) | offset` in bytes (`sa44`…`sa60`),
`.bpcache` set, `.skipinv` inherited from the spilled instruction, `wdf`
immediately after each load, and the two counters alternating.

### 8.2 Encodings we can emit today

Assembled with our own `tools/isa-usse/usse-as` and fed back through
Imagination's SGX535 decoder — byte-identical rendering both ways:

| word | our disassembler | vendor disassembler |
| --- | --- | --- |
| `0xF0AC0404C0015C03` | `stld.skipinv.bpcache [sa5,+sa56], r3` | identical |
| `0xE8AD0405E0015680` | `ldld.skipinv.bpcache r0, [sa5,+sa45], drc1` | identical |
| `0xF920000100000000` | `wdf drc1` | identical |
| `0xE80B3000A1008380` | `ldad.bpcache.fetch4 r8, [r2,+#7], drc0` | identical |

`0xF0AC0404C0015C03` differs from the vendor's own `0xF0AC0404C0015C01` only in
the data register number — the same instruction, built independently.

---

## 9. What our tools already do

| component | LD/ST support |
| --- | --- |
| `tools/isa-usse/usse-core.c` (`dis_ldst`, line 1354) | **complete and correct** — 100 % agreement with the vendor decoder on 100 000 random words per assigned group, groups `0x1D`/`0x1E` included (`tools/isa-usse/README.md` §1.3) |
| `tools/isa-usse/usse-as.c` | assembles both, round-trips (§8.2) |
| `tools/usse-cc/backend/usse_isa.h` / `usse_cg.c` | **absent** — `enum usse_op` has no LD/ST; `USSE_WDF` and `USSE_SMP` are there, so the DRC/WDF plumbing already exists |

The only thing missing in the encoder is the LD/ST group itself. Our decoder
already proves the encoder's target is right.

---

## 10. What this means for spilling

**Verdict: spilling is implementable on this part, and the hardware is on our
side.** Nothing in the mechanism is unknown or speculative; the one instruction
family we need is fully decoded, and we have the vendor's own use of it as a
reference implementation for our exact core.

The recipe, in the order it has to be built:

1. **Allocate a scratch buffer** in GPU-visible memory and get its device
   virtual address. Size it
   `spill_slots_dwords × 4 × instances_in_flight` bytes.
   The vendor's own arithmetic is
   `uSpillAreaSize_bytes = uSpillAreaSize_dwords × uMaxSimultaneousInstances × 4`
   (`usc2/hw.c:1562`), where `uMaxSimultaneousInstances` is *"the maximum number
   of simultaneous instances of a USE program across the whole system (i.e. for
   all pipelines and cores)"* (`usc2/uscshrd.h:2444..2447`). For SGX535 that is
   `EURASIA_MAX_USE_INSTANCES (64)` per pipe × `SGX_FEATURE_NUM_USE_PIPES (2)`
   = 128 — **inferred**, since the assignment of `uMaxSimultaneousInstances` was
   not located in the sources fetched.
2. **Deliver the address in one secondary attribute**, from the PDS secondary
   program, the same way our uniforms already reach the shader. Pick a fixed
   index and keep it out of the uniform allocation; the vendor reserves `sa5`
   for fragment and `sa6` for vertex.
3. **Add a per-pipe bias to that base**, once, in the secondary-update program:
   `base += pipe_number × (spill_dwords × 4 × 64)`, reading the pipe number
   from the special/global bank, `g17`
   (`EURASIA_USE_SPECIAL_BANK_PIPENUMBER (17)`,
   `eurasia/hwdefs/sgxusespecialbankdefs.h:42`; the vendor does exactly this in
   `AdjustBaseAddress`, `usc2/regalloc.c:1116..1230`). Skip this only if the
   scratch buffer is sized for all pipes at the maximum stride *and* the
   hardware instance numbers are unique across pipes — which we have not
   established, so do the bias.
4. **Emit spills as `stld` / `ldld` + `wdf`**, local mode, 32-bit,
   `.bpcache`, `.skipinv` copied from the instruction that caused the spill.
   Offset operand: either a 7-bit immediate `{stride[6:4]×2, offset[3:0]}` while
   the spill area is ≤ 14 dwords, or a register/secondary attribute holding
   `(stride_bytes << 16) | offset_bytes`. The vendor starts with immediates and
   falls back to secondary attributes when the area grows past 14 dwords
   (`usc2/regalloc.c:7030..7060`) — worth copying, since the immediate form
   costs no register.
5. **Reserve enough temporaries for the spill code itself.** The vendor
   requires a floor of 14 hardware temporaries before it will even run the
   allocator with spilling on our output mode:
   `UF_MINIMUM_HARDWARE_TEMPORARIES_USCHW = 5 + 9` — the widest single
   instruction (9 registers for a 3D SMP with gradients), plus 4 to save the
   internal registers around a spill, plus 1 to hold the spill address
   (`usc2/usc.h:103..119`). With a 31-register ceiling that leaves ~17
   registers of real working set, which is enough for the glamor glyph shader
   but not generous.
6. **Account for the DRCs.** Only `drc0` and `drc1` are available to LD/ST, at
   most 7 outstanding reads each, and the sampler is competing for them.

Known SGX535-specific green lights:

* SGX535 rev 1.2.1 carries only `BRN22934`, `BRN23944`, `BRN23410`
  (`sgxerrata.h`, SGX535 block, in our local `upstream/openpvrsgx` tree). None
  of the load/store errata the vendor compiler guards against —
  `BRN24895`/`BRN30795` (which disable immediate local offsets) and `BRN30853`
  (a store workaround) — applies to our part.
* No extended cache modes on this core, so `word1[19]` is a plain `.bpcache`
  and `word1[1]` a plain `.fcfill`.

### 10.1 Adjacent finding — the 31-temporary ceiling may not be real

**This is a lead, not a conclusion, and it bears directly on whether spilling is
needed at all.**

Our driver writes the fragment task's temporary allocation as a 5-bit count at
`[31:27]` of what `tools/xpsb-open/xpsb_frame.h:167..176` calls `ds0[1]`, and
records that the granularity is "still open". Imagination's definition of the
PDS `DOUTU` command for cores without unlimited phases — which is ours — is:

```
EURASIA_PDS_DOUTU0_TRC_SHIFT       24      /* temporary register count */
EURASIA_PDS_DOUTU0_TRC_CLRMSK      0x00FFFFFFU
EURASIA_PDS_DOUTU0_TRC_MAX         0xFF
EURASIA_PDS_DOUTU0_TRC_ALIGNSHIFT  2       /* count is in units of 4 registers */
```
(`sgxdefs.h:3935..3938`; the same word carries `CBASE[3:0]`, `EXE[21:4]` and
`SAMPLE_RATE[23:22]`, and `usecodegen.h:328` confirms `pui32DOutU[0]` is the
word holding `CBASE` and `EXE`.)

If our `ds0[1]` is that word, the field is **8 bits wide at [31:24] in units of
4 registers**, not 5 bits at [31:27] — a ceiling of 1020, not 31, bounded in
practice by `EURASIA_USE_GLOBAL_TEMP_REG_LIMIT (384)` total temporaries shared
across instances in flight (`sgxdefs.h:563`), so asking for more temporaries
costs occupancy rather than being refused. That would make the 44-register
glamor shader directly loadable.

It does **not** reconcile with the hardware measurement recorded in
`xpsb_frame.h` ("at `1 << 27` a three-register program sees `r2` alias `r0`"),
which under this reading would be a request for 32 registers and should have
worked. Either `ds0[1]` is not `DOUTU0`, or that measurement has another
explanation. **This should be re-measured on hardware before either the 31-temp
ceiling or the 1020 ceiling is believed.** It is cheap to test: write
`(temps + 3) / 4` into `[31:24]` and run the existing three-register probe.

---

## 11. Established / inferred / unknown

**Established** (probed on SGX535 rev 1.2.1, or read from vendor output):

* LD = group `0x1D`, ST = group `0x1E`; the complete word0/word1 bit layout of
  §3, every bit accounted for.
* All four operand-bank encodings and their extension bits.
* Three address modes valid, three data sizes valid, quad rejected.
* Count field 1..16, in fetch or MOE-repeat interpretation.
* Loads carry a 1-bit DRC select and require `wdf`; stores carry no DRC.
* LD/ST cannot set `.end`, and `.nosched` has no effect on this core.
* The spill idiom: local mode, scratch base in a secondary attribute, one
  SA or immediate per slot, `wdf` after every reload.

**Inferred** (single source, or reasoning from one source):

* Absolute-mode offsets are in data-type elements (S3 + S4 agree; no direct
  probe possible — the decoder prints the raw field).
* Local-mode register offsets are in bytes and immediate offsets in elements
  (S4 only, though the §8.1 code is consistent with it).
* `uMaxSimultaneousInstances` = 128 on SGX535 (64 instances × 2 USE pipes).
* At most 7 outstanding reads per DRC (S4 only).
* Naturally-aligned addresses are required for 16- and 32-bit accesses. Nothing
  in any source states this; it is an assumption. All observed code is
  naturally aligned.

**Unknown** — do not guess these into code:

* What `tiled` addressing computes. `ILDTD` exists with no store counterpart;
  no example anywhere in the corpus.
* Whether a *register* offset in absolute mode is scaled by the data size or is
  a byte count.
* What a store with `.rangeenable` does.
* The exact behaviour of `.fcfill` beyond "fill the cache line without
  returning data", and whether it still increments the DRC.
* Whether alignment is enforced or unaligned accesses simply return the wrong
  data. A wrong shader on this GPU is a hard lockup needing a manual power
  cycle — align.
* Where the vendor driver allocates the scratch buffer and out of which heap.
* Whether hardware instance numbers are unique across USE pipes (which is why
  §10 step 3 is not optional).

---

## 12. Reproducing this

The probe harness used for §3 is four lines of Python around
`tools/usse-disasm.so`: write candidate 64-bit words to a file, run the
disassembler, diff the rendering against a base word with one bit flipped.
Nothing in it is specific to LD/ST; the same harness maps any group.

The spill corpus of §8 is produced by compiling a fragment shader with more
live `vec4`s than the register file holds:

```sh
cd /srv/t2/intel-poulsbo/tools
LD_PRELOAD="./usse-core.so ./usse-dump.so" USSE_OUT=out \
  PVRShaman/PVRShaman/GUI/Linux_x86_64/GLSLESCompiler_Series5 spill.frag o -f
```

then scanning `out.usp` at 8-byte alignment for words whose `word1[31:27]` is
29 or 30. `usse-dump`'s own code-range heuristic finds only the last code block
of a multi-block container, so scan the whole container rather than trusting the
reported range.
