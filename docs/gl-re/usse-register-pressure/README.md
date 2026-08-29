# USSE register pressure — what the vendor compiler does

Copyright (C) 2026 Rene Rebe <rene@exactco.de>

How Imagination's UniFlex Shader Compiler (USC), statically linked into
`psb_dri.so`, allocates temporary registers and what it does when a shader
needs more than it has.

Copyright (C) 2026 René Rebe <rene@exactco.de>

## Subject and address convention

`upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/dri/psb_dri.so`,
32-bit x86 PIC, stripped. Addresses are link-time virtual addresses; for
`.text` and `.rodata` vaddr == file offset, so `objdump -d --start-address=`
works directly. `.got`/`.data` are file offset = vaddr − 0x1000.

The code is PIC: every `.rodata` reference is `lea disp(%ebx)` with
`%ebx = _GLOBAL_OFFSET_TABLE_ = 0x2baff4`. Assertion strings are therefore
found by searching `.text` for the 32-bit little-endian value
`stringaddr − 0x2baff4`, **not** for the string address itself. That is why
`gl-re/shader-compiler.md` could name the USC source files but not place them;
§1 below places them.

Read `gl-re/shader-compiler.md` first — this note extends its §2.2 and §8 and
does not repeat them.

**Relationship to [`../usse-memory-access/`](../usse-memory-access/README.md).**
That document establishes the *mechanism*: the LD/ST encoding bit by bit, local
addressing, DRC/WDF, and the vendor GLES2 driver's spill idiom
(`sa5` for fragment, `sa6` for vertex as the scratch base). This document
establishes the *policy* of the compiler that actually ships in `psb_dri.so`:
which allocator runs, when it decides to spill, and how many temporaries it is
allowed in the first place. The two agree — the psb-era USC emits `ILDLD`/
`ISTLD` against a secondary-attribute base, exactly the idiom §8.1 of that
document recovered from the newer GLES2 compiler (§2.6 below).

**One correction to that document.** Its §10 step 5 reasons "with a 31-register
ceiling that leaves ~17 registers of real working set". The ceiling is not 31:
the psb driver hands USC a budget of **96** temporaries for every program
(§3.1), and the driver programs the count into two PDS words, not one (§3.2).

---

## 1. Where each USC source file lives in `.text`

**Established.** Derived by locating each `usc/*.c` filename string in
`.rodata` and finding every GOT-relative reference to it in `.text`; the
min/max reference address brackets the code compiled from that file.

| file | filename string | assert sites | `.text` span (bracketed) |
| --- | --- | --- | --- |
| `usc/usc.c` | 0x2a713c | 48 | 0x1bed61 … 0x1c6e8e |
| `usc/finalise.c` | 0x2a7a2a | 22 | 0x1c7323 … 0x1ca944 |
| `usc/pregalloc.c` | 0x2a7d1c | 30 | 0x1cb28f … 0x1cd32a |
| `usc/iregalloc.c` | 0x2a7f1f | 45 | 0x1ce083 … 0x1d46d5 |
| `usc/indexreg.c` | 0x2a861c | 3 | 0x1d4d87 … 0x1d50df |
| `usc/f16opt.c` | 0x2a8697 | 35 | 0x1d5324 … 0x1d8de5 |
| `usc/dce.c` | 0x2a8de0 | 44 | 0x1da1e8 … 0x1ded53 |
| `usc/dgraph.c` | 0x2a95eb | 10 | 0x1df49b … 0x1e0c5d |
| `usc/dualissue.c` | 0x2a985c | 51 | 0x1e1b14 … 0x1e616b |
| `usc/efo.c` | 0x2a9fb0 | 94 | 0x1e708f … 0x1f1239 |
| `usc/groupinst.c` | 0x2ab724 | 44 | 0x1f2e14 … 0x1f9354 |
| `usc/hw.c` | 0x2abd8f | 16 | 0x1f9da4 … 0x1fc04f |
| `usc/icvt_c10.c` | 0x2ac058 | 31 | 0x1fc4bb … 0x20584b (a single stray 0x467ec match sits in psb code and is a coincidence) |
| `usc/icvt_core.c` | 0x2ac460 | 28 | 0x206cde … 0x20a8a1 |
| `usc/icvt_f16.c` | 0x2ac890 | 13 | 0x20acb0 … 0x211819 |
| `usc/icvt_f32.c` | 0x2acad4 | 23 | 0x211a54 … 0x21bdd4 |
| `usc/intcvt.c` | 0x2acf6c | 55 | 0x21c21c … 0x2244dc |
| `usc/iselect.c` | 0x2ad484 | 50 | 0x224a55 … 0x22e02c |
| `usc/precovr.c` | 0x2ad833 | 7 | 0x22ea6c … 0x23043d |
| **`usc/regalloc.c`** | **0x2adac2** | **59** | **0x2306ce … 0x234e3c** |
| `usc/regpack.c` | 0x2ae1ae | 34 | 0x235454 … 0x239a85 |
| `usc/reorder.c` | 0x2ae713 | 12 | 0x23a201 … 0x23b4dc |
| `usc/ssa.c` | 0x2ae7af | 10 | 0x23bd25 … 0x23cc75 |
| `usc/asm.c` | 0x2ae918 | 72 | 0x23d441 … 0x23fecf |

`usc/regalloc.c` therefore occupies roughly **0x230500 … 0x235400**.

Two more anchors, both **established**:

* `g_psInstDesc` — the intermediate-opcode descriptor table — is at
  **0x2b6cc0**, 0x30 bytes per entry, `+0x00` name pointer, `+0x08`
  `uArgumentCount`. Read out of the binary the numbering is
  `1 IMOV, 2 IFMOV, … 21 IEFO, 22 ILDAB, 23 ISTAB, 24 ILDLB, 25 ISTLB,
  26 ILDAW, 27 ISTAW, 28 ILDLW, 29 ISTLW, 30 ILDAD, 31 ISTAD,
  32 ILDLD, 33 ISTLD, 34 IELDD, 35 IELDQ, …`.
  (The flat name run at `.rodata` 0x2a72de omits `IMOV`, so counting strings
  gives an off-by-one; the table itself is authoritative.)
* `SetOpcode(psState, psInst, uOpcode)` is at **0x1c136a** — it reads
  `psInst->eOpcode` at `(%psInst)` and indexes `g_psInstDesc` by it
  (`1c1381: 8b 10  mov (%eax),%edx`, `1c1389: lea (%edx,%edx,2),%eax;
  shl $0x4,%eax`). `AllocateInst` is at 0x1c1789.

---

## 2. Answer to question 1: **yes, the vendor spills, to memory**

**Established.** `usc/regalloc.c` is a textbook Chaitin–Briggs graph-colouring
allocator with an iterated *allocate → spill → restart* loop, and the spill
code emits real USSE local-memory loads and stores.

### 2.1 The allocator entry

`AssignRegisters(psState)` is at **0x2338b0**, `void`-returning, called exactly
once from the USC pipeline at **0x1c6aa5** (inside the optimiser driver that
`PVRUniFlexCompileToHw`, 0x1c6b56, runs). It returns nothing — there is no
failure path out of register allocation.

```
2338b0: 55                    push %ebp                 ; AssignRegisters
2338bc: e8 16 b2 de ff        call 1ead7                ; PIC thunk
2338d8: c7 80 28 06 00 00 00  movl $0x0,0x628(%eax)     ; psState->uSpillSlots = 0
2338e2: 83 78 5c 00           cmpl $0x0,0x5c(%eax)      ; no intermediate regs?
2338e8: c7 80 84 00 00 00 00  movl $0x0,0x84(%eax)      ;   -> temp count 0, return
```

`psState` field map used below, all **established** from asserts plus use:

| field | meaning | evidence |
| --- | --- | --- |
| `+0x14` | `uCompilerFlags` | set from arg 1 at 0x1c6b87; `regpack.c` asserts `psState->uCompilerFlags & UF_CONSTRANGES` (0x2ae3a4) |
| `+0x5c` | number of intermediate registers allocated so far (bump allocator) | incremented at 0x234a3a, 0x230e0b |
| `+0x80` | `psSAOffsets` | set at 0x1c6bbc from arg 5; asserts name `psState->psSAOffsets->…` |
| `+0x84` | **final temporary-register count** | written 0x2347e0/0x234681/0x2346e6; copied to `psHw` §4.1 |
| `+0x98` | `uPARegistersUsed` | assert `uNode >= psState->uPARegistersUsed` (0x2ae130) at site 0x2348a7, compare at 0x234889 |
| `+0x628` | spill-slot counter | zeroed 0x2338d8, post-incremented 0x234845/0x23487d |

### 2.2 The interference graph

`psRegState` (allocated at 0x233994, freed at 0x23519b) holds, all sized by
`uNrRegisters` (`+0x0c`):

```
+0x04  auRegisterDegree[]        ; assert 0x2adbc0 "auRegisterDegree[uReg] > 0"
+0x08  adjacency structure       ; 0x30-byte chunk allocator
+0x0c  uNrRegisters              ; = psState->0x5c + psState->uPARegistersUsed
+0x14  work list
+0x1c  the simplify stack        ; 0x18 is its depth
+0x20  auNodeColour[]            ; assert 0x2ae0bc "auNodeColour[...] == -1"
+0x24  asRegGroup[]              ; 12 bytes: psPrev, psNext, groupflags
+0x28  auNodeRemoved bitvector   ; asserts 0x2adb90 / 0x2adc34
+0x2c  the spill list
+0x34  K, the number of colours  ; §3
+0x38  uPARegistersUsed          ; the PA / temp colour boundary
+0x40  auOptionalGroup bitvector ; assert 0x2ae100
+0x1424 bitvector of registers created by spill code
```

Node numbering is: colours `[0, uPARegistersUsed)` are **primary-attribute
registers**, colours `[uPARegistersUsed, uPARegistersUsed + K')` are
temporaries. That is why the temp number is recovered by subtraction:

```
234796: 3b 72 38     cmp  0x38(%edx),%esi      ; colour < uPARegistersUsed ?
234799: 72 4b        jb   2347e6               ;   yes: it went in a PA, no temp cost
2347c8: 2b 70 38     sub  0x38(%eax),%esi      ; temp = colour - uPARegistersUsed
2347d4: 8d 46 01     lea  0x1(%esi),%eax
2347d7..2347e0:      psState->0x84 = max(psState->0x84, temp + 1)
```

### 2.3 Simplify, with an optimistic second pass

`0x23144d(psRegState in %eax, bHighDegree in %edx)` scans the work list and
pushes one node:

```
231485: 3b 47 34     cmp  0x34(%edi),%eax      ; degree vs K
231488: 73 2f        jae  2314b9               ; bHighDegree==0: skip if degree >= K
231492: 3b 47 34     cmp  0x34(%edi),%eax
231498: 72 1f        jb   2314b9               ; bHighDegree==1: skip if degree < K
23149a..2314a6:      push node on psRegState->0x1c[psRegState->0x18++]
2314ad: e8 83 fd..   call 231235               ; remove it from the graph
```

The driver at 0x2345e7 runs it to exhaustion with `bHighDegree = 0`, then once
with `bHighDegree = 1`, and repeats until every node is on the stack:

```
2345e7: call 23144d (edx=0)   ; low-degree nodes
2345f8: call 23144d (edx=1)   ; optimistic: a node whose degree >= K
234609..234614: loop while psRegState->0x18 != uNrRegisters - <precoloured>
```

This is Briggs' optimistic colouring: a high-degree node is pushed anyway, in
the hope its neighbours end up sharing colours.

### 2.4 Select, and the spill list

Pop loop at **0x23471c**. For each popped node it calls the colour chooser
`0x233029(psRegState, uNode, bRestricted)` twice:

```
234747: 8b 3c 90     mov  (%eax,%edx,4),%edi   ; node off the stack top
23474a: movl $0x1,(%esp) ; bRestricted = 1
234755: call 233029
23475c: jne  23478d                            ; coloured -> account for it
234761: movl $0x0,(%esp) ; bRestricted = 0
23476a: call 233029
234771: jne  23478d
234776: 8b 40 2c     mov  0x2c(%eax),%eax      ; else: append to the SPILL LIST
23477f: 89 3c 90     mov  %edi,(%eax,%edx,4)
234782: 83 c2 01     add  $0x1,%edx            ; uNumSpilled++
```

`0x234808`: if `uNumSpilled == 0` the allocation is done (jump to 0x234d96).
Otherwise the spill rewrite runs, and the whole allocator restarts —
`0x23395a` sets the spill counter back to 0 and falls into 0x233964, the
re-initialisation of the graph. **That is the iterate-until-no-spill loop.**

### 2.5 The spill rewrite

For each node on the spill list (loop 0x23482c … 0x234d96):

* `uRegNum = uNode - psState->uPARegistersUsed`, asserted `>= 0`
  (`uNode >= psState->uPARegistersUsed`, regalloc.c line 3061, site 0x2348a7);
* a fresh spill slot index is taken: `slot = psState->0x628++` (0x234845);
* registers created by earlier spill code are skipped (bitvector test at
  0x2348f8 against `psRegState + 0x1424`);
* every instruction in the program is scanned (`psState->0x5ac` block list,
  argument stride 0x34, `uType` at `+0x00`, `uNumber` at `+0x04`);
* **each use** of the spilled register is renamed to a brand-new intermediate
  register (`psState->0x5c++`, 0x234a2e) and a **reload is inserted before**
  the instruction (call 0x230da4 at 0x234ade);
* **each definition** is renamed likewise (0x234ba4) and a **store is inserted
  after** it (the second call to the same emitter at 0x234bfb).

This is classic "spill everywhere": no live-range splitting, no rematerialisation.

### 2.6 The spill instruction itself — `LDLD` / `STLD`

Emitter at **0x230da4**. The opcode is chosen by the caller's 4th argument:

```
230e6c: c7 44 24 08 20 00 00 00  movl $0x20,0x8(%esp)   ; opcode 32 = ILDLD
230e78..230e7e:                  call 1c136a            ; SetOpcode
230e83: c7 46 0c 00 00 00 00     movl $0x0,0xc(%esi)
230e8d: 89 4e 10                 mov  %ecx,0x10(%esi)   ; dest = caller's register
  --- or ---
230e92: c7 44 24 08 21 00 00 00  movl $0x21,0x8(%esp)   ; opcode 33 = ISTLD
230ea4:                          call 1c136a
230ea9: c7 46 0c 13 00 00 00     movl $0x13,0xc(%esi)
```

and the address is built as **secondary-attribute base + immediate offset**:

```
230ebe: 8b 46 44        mov  0x44(%esi),%eax            ; psInst->asArg
230ec1: c7 00 03 00..   movl $0x3,(%eax)                ; asArg[0].uType = SECATTR
230ecd: 8b 81 80 00..   mov  0x80(%ecx),%eax            ; psState->psSAOffsets
230ed3: 8b 40 08        mov  0x8(%eax),%eax             ; psSAOffsets[+0x08]
230ed6: 89 42 04        mov  %eax,0x4(%edx)             ; asArg[0].uNumber = that SA
230edc: c7 40 34 08..   movl $0x8,0x34(%eax)            ; asArg[1].uType = IMMEDIATE
230ee6: 8b 45 1c        mov  0x1c(%ebp),%eax            ; the spill-slot index
230ee9: 89 42 38        mov  %eax,0x38(%edx)            ; asArg[1].uNumber = offset
230eec..230ef8:         a fresh register is taken for the DRC / data slot
```

Around the load the emitter also builds up to three moves (loops at 0x230dc9
and 0x230f97, bounded by `cmp $0x3`), i.e. it spills at most a 3-register
group in one go and glues the channels back with `IMOV`.

**So: the vendor spills to per-task local memory (`LDLD`/`STLD` — the USSE's
local-store dword access), with the base address of the scratch area held in a
secondary attribute whose number the driver supplies in `psSAOffsets[+0x08]`,
and the slot index as a literal offset.**

### 2.7 …but the psb driver never provisions it

**Established, with an inferred conclusion.** `psbCompileProgusc` (0x3503d) and
`psbCompileVPProgusc` (0x34ce4) `bzero` the 200-byte `UNIFLEX_SAOFFSETS` and
then write:

| offset | fragment (0x35068…0x35218) | vertex (0x34d0f…0x34df6) |
| --- | --- | --- |
| +0x04,+0x08,+0x0C,+0x10,+0x14 | `0xFFFFFFFF` ×5 | only +0x14 = `0xFFFFFFFF`; the rest stay 0 |
| +0x18 | `psb->0xEC` (SAs the driver reserves) | same |
| +0x1C | `0x80 − psb->0xEC` (−5 if flag bit 1, −1 if flag bit 2) | `0x80 − psb->0xEC` |
| +0x84 | `psb->0xF8` | 0 |
| +0x88 | 1 | 0 |
| +0x8C,+0x90 | 3, 3 when flag bit 1 | 0 |
| **+0x94** | **0x60** | **0x60** |
| +0xAC,+0xB0 | 3, 0x6F | 3, 0x6F |
| +0xB4,+0xB8 | 0 | `0xFFFFFFFF`, `0xFFFFFFFF` |
| +0xBC | `psb->0xF0` | `psb->0xF0` |

`+0x08` — the spill base SA — is **0xFFFFFFFF for fragment programs**, and the
driver allocates no scratch buffer and emits no DMA for one. **Inferred:** the
psb driver does not expect USC to spill; the 96-register budget (§3) is meant
to make spilling unreachable. A fragment program that did spill would emit
`ldld … , sa[0xFFFFFFFF], #slot`.

---

## 3. Answer to question 3: the budget is **96 temporaries**, not 31

### 3.1 What the compiler is told

**Established.** The number of colours is read once, at allocator start-up:

```
233b38: 8b 55 08        mov  0x8(%ebp),%edx              ; psState
233b3b: 8b 82 80 00..   mov  0x80(%edx),%eax             ; psSAOffsets
233b41: 8b 80 94 00..   mov  0x94(%eax),%eax             ; psSAOffsets[+0x94]
233b47: 03 82 98 00..   add  0x98(%edx),%eax             ; + uPARegistersUsed
233b53: 89 41 34        mov  %eax,0x34(%ecx)             ; psRegState->K
233b56: 8b 82 98 00..   mov  0x98(%edx),%eax
233b5c: 89 41 38        mov  %eax,0x38(%ecx)             ; the PA/temp boundary
```

and `psSAOffsets[+0x94]` is `0x60` = **96**, written by both compile entries:

```
351f9: c7 85 74 ff ff ff 60 00 00 00   movl $0x60,-0x8c(%ebp)   ; fragment
34df6: c7 85 74 ff ff ff 60 00 00 00   movl $0x60,-0x8c(%ebp)   ; vertex
```

(`-0x8c(%ebp)` with the structure based at `-0x120(%ebp)` is offset 0x94.)

Because the colour search runs `0 … K − groupsize` (0x2331b0) and the temp
number is `colour − uPARegistersUsed` (0x2347c8), **the highest temporary the
vendor's allocator can ever produce is r95, and `psState->uTemporaryRegisterCount`
is bounded by 96 — identically for fragment and vertex programs.**

`psSAOffsets[+0x94]` is referenced from exactly this one place in the whole
binary.

### 3.2 What comes back and what is programmed

**Established.** `usc/hw.c` copies the count out verbatim — no rounding, no
division, no clamp:

```
1fbf6b: 8b 55 08        mov  0x8(%ebp),%edx        ; psState
1fbf6e: 8b 82 84 00..   mov  0x84(%edx),%eax       ; psState->uTemporaryRegisterCount
1fbf74: 8b 4d 0c        mov  0xc(%ebp),%ecx        ; psHw
1fbf77: 89 41 24        mov  %eax,0x24(%ecx)       ; psHw[+0x24]
```

`psbCompileProgusc` copies `uf_hw[+0x24]` to `result->temp_count`
(`result+0xB4`, at 0x3536b), and `psb_ps_primary.c` copies that into the
"cpost" record it emits from (`0x2e777`/`0x37120`:
`mov 0xb4(%edx),%eax ; mov %eax,0x74(%esi)`), asserting only
`result->temp_count <= cpost->temp_count` (assert string 0x257ea4; compare at 0x26185,
`__assert_fail` at 0x261b2). **There is no comparison against 31, 32 or 0x1f anywhere on this
path.**

The PDS primary program is then built with the count **split across two
words**:

```
26223: 8b 95 a4 fe ff ff   mov  -0x15c(%ebp),%edx   ; temp_count
26229: c1 e2 1b            shl  $0x1b,%edx          ; << 27
2622c: 09 d0               or   %edx,%eax
2622e: 89 01               mov  %eax,(%ecx)         ; PDS data dword 1
...
26298: 8b 85 a4 fe ff ff   mov  -0x15c(%ebp),%eax   ; temp_count again
2629e: c1 e8 05            shr  $0x5,%eax           ; >> 5
262a1: 83 c8 20            or   $0x20,%eax
262a4: 8b 8d b0 fe ff ff   mov  -0x150(%ebp),%ecx   ; PDS data segment base
262aa: 89 41 20            mov  %eax,0x20(%ecx)     ; PDS data dword 8
```

That second store is corroborated by our own captured frame: the vendor's PDS
data segment starts at heap dword 0xd0, `XPSB_HEAP_USE_TEMPS` is 0xd1
(`tools/xpsb-open/xpsb_frame.h:175`), and
`tools/xpsb-open/xpsb_heap.c:101` records **heap dword 0xd8 = 0x00000020** —
exactly `(0 >> 5) | 0x20` for the captured 0-temporary blit program. The PDS
code word `0x07000345` the emitter writes at 0x262f0 is the same one recorded
at heap dword 0xdc (`xpsb_heap.c:147`).

**Conclusion (established for the field, inferred for the semantics):** the
temporary-register count is *not* a 5-bit quantity capped at 31. The vendor
treats it as at least a 6-bit value: bits [4:0] in `ds0[1][31:27]`, bit 5 in
`ds0[8]` (heap dword 0xd8) bit 0, alongside a constant bit 5 (`0x20`) in that
word. The vendor's own budget of 96 temporaries is proof that it does not
believe 31 is a ceiling.

**Unknown / open:** the encoding granularity. `tools/xpsb-open/xpsb_frame.h`
records a hardware measurement — "at 1 << 27 a three-register program sees r2
alias r0, and 4 << 27 samples correctly … finer than a quad". A raw count
would have made `1 << 27` alias r1 as well. Either the hardware rounds the
allocation up, or the unit is 2 registers. The concrete experiment that
settles it, and simultaneously tests the 6th bit: **program 40 temporaries as
`ds0[1] |= 8 << 27` (40 & 0x1f) together with heap dword 0xd8 = 0x21
(0x20 | (40 >> 5)) and check that r39 does not alias r7.**

### 3.3 A second limit whose purpose is not established

```
233b5f: f6 42 14 04     testb $0x4,0x14(%edx)     ; uCompilerFlags & 4
233b63: 74 17           je    233b7c
233b65: 3d 80 00 00 00  cmp   $0x80,%eax          ; eax = uPARegistersUsed
233b6a/6c:              if (eax < 0x80) eax = 0x80
233b77: 89 47 3c        mov   %eax,0x3c(%edi)     ; psRegState[+0x3c] = max(nPA,128)
233b82: c7 40 3c 28..   movl  $0x28,0x3c(%eax)    ; else 40
```

`psb` sets the flags word to a constant 6 (`3434e: c7 41 54 06 00 00 00
movl $0x6,0x54(%ecx)`, on the same object whose `+0xF0`/`+0xEC`/`+0xF8` the
compile entries read), so bit 2 is always set and this value is always
`max(uPARegistersUsed, 128)`. `psRegState[+0x3c]` is only ever copied onward
(0x230ab4); nothing in `regalloc.c` reads it back. **Unknown** what consumes
it; it is *not* the temporary budget.

---

## 4. Answer to question 2: no phase splitting for pressure

**Established.** USC has exactly one notion of a multi-phase USSE program in
this build, and it is the *punch-through* (alpha-test) split, not a register
relief mechanism:

* the only phase string is
  `(IMG_UINT32)((puInst - psState->puInstructions) / 2) == psHw->uPtPhase1Start`
  at `.rodata` 0x2abddc, referenced from `usc/hw.c` at 0x1fa582;
* it guards `psHw[+0x434]`, a program counter in instruction *pairs*, emitted
  where `hw.c` plants the constant `0x5a` (`1fa53f: movl $0x5a,(%edx)`);
* the psb driver **never reads** `uf_hw[+0x434]` — `psbCompileProgusc` reads
  only `uf_hw` +0x00, +0x04, +0x0c, +0x10, +0x20, +0x24, +0x2c, the 0x20-byte
  descriptors from +0x30, and (vertex) +0x420/+0x424, plus +0x44c
  (0x3533e…0x354b0, 0x34f12…0x35015).

Nothing in `regalloc.c` starts a new phase, moves live values into a phase
boundary, or reduces the colour count and retries. When colouring fails the
only response is §2.5 — insert loads and stores and try again.

---

## 5. Answer to question 4: individual 32-bit registers, plus groups and packing

**Established.**

* **The allocation unit is one 32-bit register.** A node is a single
  intermediate register number; `psRegState->uNrRegisters` is
  `psState->0x5c + uPARegistersUsed`, i.e. one node per intermediate register.
  An instruction has one destination (`psInst->uDestCount == 1`, asserts at
  0x232c4c/0x232d19) plus a channel mask. A scalar value costs **one**
  register, never four. There is no vec4/quad granularity anywhere in
  `regalloc.c`.
* **Consecutive-register requirements are modelled as register groups**, not
  by rounding up. `psRegState->asRegGroup[]` is an array of 12-byte nodes with
  `psPrev`/`psNext` (asserts 0x2adc64, 0x2adc94, 0x2adcc4, 0x2adcf8), and the
  colour chooser walks the group to compute its length and then searches for a
  free *run* of that many consecutive colours:

  ```
  2331b0: 8b 42 34   mov 0x34(%edx),%eax   ; K
  2331b3: 2b 45 a8   sub -0x58(%ebp),%eax  ; - group length
  2331b6: 39 45 d8   cmp %eax,-0x28(%ebp)  ; candidate colour in range?
  2331c8..2331f0:    reject a run that straddles the PA / temp boundary
  ```

  This is what enforces, e.g., the `SMP` state triple whose asserts demand
  `asArg[SMP_STATE_ARG_START+1].uNumber == asArg[SMP_STATE_ARG_START].uNumber + 1`
  (0x2ade58, 0x2adebc).
* **Sub-word packing is separate work.** The packed-register state
  (`psPState->apsPackedRegisters[uReg]`, `uNumPackedRegisters`; strings
  0x2ad998 / 0x2ad9e0, sites in `usc/precovr.c` around 0x22f1ff) and
  `usc/regpack.c` (0x235454 … 0x239a85) pack F16/C10-format values into the
  halves and quarters of one 32-bit register. Liveness is per channel
  throughout — `uLiveChansInArg`, `psInst->uDestMask`,
  `GetRegisterLiveMask(...) == USC_DESTMASK_FULL` (string 0x2ae678, site
  0x239a85).

**Comparison with ours.** `tools/usse-cc/backend/usse_cg.c:alloc_regs()` gives
each virtual value `vwidth[i]` = the highest component any use reaches, so a
value read only as `.w` costs four registers. The vendor pays one register per
scalar and expresses "these four must be consecutive" as a group constraint
only where the hardware actually requires it (sampler coordinates, LD/ST data).
**That difference alone is a plausible explanation for the glamor glyph shader
measuring 44.**

---

## 6. Answer to question 5: the other banks

**Established** unless noted.

| bank | role in USC | evidence |
| --- | --- | --- |
| **primary attributes (`pa`)** | **participate in the same interference graph** — nodes `[0, uPARegistersUsed)` are PA registers, and a temporary that is coloured below that boundary costs *no* temporary at all (0x234796/0x2347c8). This is real overflow space: a PA whose iterated value is dead can hold a computed value. | 0x233b47, 0x234796, asserts 0x2ae088 `asArg[i].uType == USEASM_REGTYPE_PRIMATTR`, 0x2adf20 `TEMP || PRIMATTR` |
| **internal registers (i0..i2)** | allocated by a **separate, earlier pass**, `usc/iregalloc.c` (0x1ce083 … 0x1d46d5), with a live mask `uIRegsLive` and a documented failure mode `bIRegAllocFailed` — so the compiler degrades gracefully rather than refusing. `regalloc.c` only asserts about them (0x2adad1/0x2adae7). | `.rodata` 0x2a7f1f; 0x2a803c `!(uLiveChansInArg & 8) \|\| bIRegAllocFailed` at site 0x1ce08d; 0x2a9d90 `uIReg < NUM_INTERNAL_REGISTERS` at sites 0x1e5d4b/0x1e613b in `dualissue.c` |
| **predicate registers** | `usc/pregalloc.c` (0x1cb28f … 0x1cd32a), again separate. | `.rodata` 0x2a7d1c |
| **secondary attributes (`sa`)** | constants and base addresses only. Budget is 128 minus the driver's reservation (`psSAOffsets[+0x18]`/`[+0x1C]`, §2.7); asserted as `uConstSecAttrCount <= uInRegisterConstantLimit` in `regalloc.c` (string 0x2adb40, site 0x2309eb) and `uSecAttr >= uInRegisterConstantOffset` in `regpack.c` (string 0x2ae234, site 0x2354b4). The compiler *reports back* which constants it placed there so the driver can DMA them (§8.3 of `shader-compiler.md`). SAs are **not** used as spare temporaries — but they are what holds the spill base (§2.6). | 0x2309e1, 0x230ec1 |
| **indexed / indexable temp arrays** | memory-backed, opcodes `ILDARRF32`/`ILSTARRF32`, sized by `psSAOffsets->uIndexableTempArrayCount`, base in another SA (`psSAOffsets[+0x0C]`, used identically to the spill base at 0x1c1ca8-0x1c1cb1). `usc/indexreg.c` handles the index register. | asserts 0x2ac530, 0x2ac724; 0x2a861c |

---

## 7. Summary of the vendor pipeline for pressure

```
   iselect / icvt / dce / f16opt / efo / dualissue        (all before RA)
                    |
   iregalloc.c   -> i0..i2, may fail softly
   pregalloc.c   -> predicates
                    |
   AssignRegisters (0x2338b0)  <------------------------+
     build interference graph over                      |
       [0, nPA)      = primary attributes               |
       [nPA, nPA+96) = temporaries                      |
     simplify: low-degree first, then optimistic        |
     select:   two attempts per node                    |
     any node uncoloured?  -- yes --> spill everywhere -+
       (LDLD/STLD, base = sa[psSAOffsets+0x08],
        offset = psState->uSpillSlots++)
                  -- no --> psState->uTemporaryRegisterCount
                    |
   regpack.c  -> pack F16/C10 values into shared registers
   reorder.c / groupinst.c / finalise.c / asm.c / hw.c
                    |
   psHw->uTemporaryRegisterCount = psState->0x84   (hw.c 0x1fbf77)
                    |
   psb: cpost->temp_count = result->temp_count
        ds0[1] |= count << 27 ; ds0[8] = (count >> 5) | 0x20
```

---

## 8. What is *not* established

* The granularity of the `[31:27]` field, and whether `ds0[8]` bit 0 really is
  the count's 6th bit (§3.2). **Testable in one experiment.**
* What `psRegState[+0x3c]` (40 / max(nPA,128)) is for (§3.3).
* Whether USC has an internal guard that refuses to spill when
  `psSAOffsets[+0x08] == 0xFFFFFFFF`. None was found in `regalloc.c`; earlier
  passes were not audited for one.
* The exact `UNIFLEX_SAOFFSETS` field names. Everything above is derived from
  use, not from a header; the DDK's `uniflex.h` is not in this tree.
* Whether SGX535 rev 1.2.1 physically has 96 temporaries per task available at
  the pipeline configuration psb uses. 96 is what the *driver tells the
  compiler*; it is not read from hardware.

---

## 9. Recommendation for our compiler

The evidence does **not** support phase splitting, and it does not support
refusing the shader. Three things, in this order:

1. **Stop treating 31 as the ceiling — it is not one.** The vendor budgets 96
   temporaries for every program it compiles, fragment and vertex alike
   (§3.1), and programs the count into two PDS words, `ds0[1][31:27]` and
   `ds0[8]` (§3.2). Our frame layer already writes `ds0[8]` — as the constant
   `0x20` (`tools/xpsb-open/xpsb_heap.c:101`, heap dword 0xd8), which is
   exactly what the vendor emits for a 0-temporary program. **Build:** teach
   `xpsb_heap`/`xpsb_frame` to write `heap[0xd1] = (n & 0x1f) << 27` and
   `heap[0xd8] = 0x20 | (n >> 5)`, raise `DEFAULT_TEMPS` in
   `tools/usse-cc/backend/usse_cg.c`, and run the 40-temporary probe from §3.2
   before trusting it. If the field turns out to be in units of two, the same
   two lines carry the scale factor. This alone very likely unblocks the
   44-temporary glyph shader.

2. **Make the allocation unit a register, not a quad.** This is the vendor's
   real advantage and it is cheap for us. Today `alloc_regs()` gives a value
   `vwidth[i]` registers where `vwidth` is the highest component any use
   reaches, so a scalar read as `.w` costs four. The vendor allocates one node
   per 32-bit register and expresses the few genuine "must be consecutive"
   cases (sampler coordinate pairs/triples, LD/ST data) as *register groups*
   the colourer honours by searching for a free run (§5). **Build:** split each
   virtual value into per-component sub-values with their own live ranges;
   keep a `group` field naming a run length for the operands that need one;
   in the linear scan, allocate a group by searching for a free run of that
   length. Everything else in `alloc_regs()` stays. Expect the glyph shader's
   44 to fall well under 31 even without step 1.

3. **Only if pressure still exceeds the budget, spill exactly the way the
   vendor does** (§2.5, §2.6): pick the uncoloured values, rename every use to
   a fresh value with an `LDLD` reload before it and every definition with an
   `STLD` store after it, then re-run the allocator; repeat until nothing
   spills. Address = a secondary attribute holding a scratch base, plus a
   literal slot index. **Build, and note this is new ground:** psb sets the
   fragment spill base SA to `0xFFFFFFFF` and allocates no scratch buffer
   (§2.7), so we would be the first to use the path — it needs a per-context
   scratch BO, one reserved SA loaded by the secondary PDS program, and the
   `ldld`/`stld` encodings in the code generator (`tools/isa-usse` already
   *decodes* the group; `tools/usse-cc/backend` never emits it). The full
   build recipe — scratch sizing, the per-pipe base bias, immediate versus
   register offsets, DRC budget — is already written up in
   [`../usse-memory-access/`](../usse-memory-access/README.md) §10; this
   document supplies the other half, *when* to invoke it and how many
   registers you are actually fighting for. Do not build this before measuring
   whether steps 1 and 2 have already removed the need.

Do **not** implement multi-phase splitting for register relief. The only phase
mechanism in the vendor stack is the punch-through split, the psb driver never
even reads its phase-1 offset (§4), and nothing in the allocator moves live
values across a phase boundary.
