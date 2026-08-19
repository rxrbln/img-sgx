# `psb_dri.so` — binary map: what is open Mesa, what is the closed PowerVR backend

Copyright (C) 2026 Rene Rebe <rene@exactco.de>

Target: `upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/dri/psb_dri.so`
(ELF32 i386 DSO, 2 920 060 bytes on disk).

Everything below was read off the binary with `readelf`, `nm`, `objdump -d`,
`objdump -s`, `strings`, or off source shipped next to the binary in
`.../xpsb-glx-0.19/mesa/` (Mesa 7.4, `mesa/src/mesa/main/version.h:34`).
Where something is an inference it is marked **inference** and the check that
would confirm it is named. Nothing here is guessed.

All addresses are link-time virtual addresses. For the first `PT_LOAD`
(`.hash` … `.eh_frame`, vaddr 0 … 0x2b1370) vaddr == file offset; for the
second (`.ctors` … `.bss`, file 0x2b1b04 → vaddr 0x2b2b04) file offset =
vaddr − 0x1000.

---

## 0. Preliminaries

### 0.1 Section layout

```
[ 9] .init         0001e3a4  0x000030
[10] .plt          0001e3d4  0x000630     98 JUMP_SLOT entries
[11] .text         0001ea20  0x2365b8     2 319 800 bytes
[12] .fini         00254fd8  0x00001c
[13] .rodata       00255000  0x05c320       377 632 bytes
[19] .data.rel.ro  002b2b20  0x0077bc        30 652 bytes
[21] .got          002ba3d4  0x000c0c
[22] .got.plt      002baff4  0x000194
[23] .data         002bb1a0  0x00ec14        60 436 bytes
[24] .bss          002c9dc0  0x00bb98        47 992 bytes
```

`_GLOBAL_OFFSET_TABLE_` = **0x2baff4** (start of `.got.plt`). Established
empirically: at 0x220c0 the sequence

```
   220c0: lea    -0x64584(%ebx),%eax
   220d2: mov    %eax,0x4(%esp)
   220e5: call   1e5e4 <__assert_fail@plt>
```

resolves only with base 0x2baff4 → 0x256a70 = `"../common/xmlconfig.c"`.
Confirmed again at 0x14979d (`add $0x17185d,%ebx` after the thunk at 0x1ead7,
0x149797 + 0x17185d = 0x2baff4). Every PIC-relative decode in this document
uses that base.

The two PC thunks in use are **0x1ead7** (`__i686.get_pc_thunk.bx`) and
**0x20b33** (a second thunk returning into `%ecx`); a few functions load
`%edx`/`%eax` instead.

### 0.2 Symbols

```
defined dynamic symbols   1636   (1540 FUNC, 93 OBJECT, 3 NOTYPE)
FUNC symbols inside .text 1538
  with a Mesa prefix      1296   (_mesa_ _tnl_ _swrast_ _swsetup_ _ac_ _vbo_
                                  _math_ _ae_ x87_ fetch_ _glapi_)
  without                  242   (all still open Mesa: mm*, vbo_*, grammar_*,
                                  x86_*, sse*_, mmx_*, slang_*, clip_*, …)
undefined                  104   (libdrm, expat, glapi, libc)
```

`st_size` **is** populated for 1631 of the 1636 defined symbols, so exported
functions have real sizes; no next-symbol estimation was needed for them.

There are **no local symbols** (`.symtab` stripped). Function boundaries in the
unnamed regions below were recovered from direct `call` targets plus every
`lea disp(%pic),%reg` that lands in `.text` plus every `R_386_RELATIVE` GOT slot
pointing into `.text` — 5464 distinct entry points in total.

---

## 1. The Mesa / backend split

### 1.1 The lever: the binary ships with `assert()` enabled

`.rodata` contains **158** distinct `*.c` / `*.h` strings, pushed as `__FILE__`
by 844 `__assert_fail@plt` call sites plus 861 calls to USC's own abort helper.
Resolving every PIC displacement that matches one of them gives a
per-source-file address map of the whole `.text`; decoding the other three
`assert` arguments additionally gives line numbers and, for the driver,
**C function names**. Method and results: §1.4, map: §1.6, function inventory:
§1.7–§1.8. This is the backbone of everything else in this document.

The file names divide cleanly into three sets:

* Mesa 7.4 files that **are** shipped in `.../xpsb-glx-0.19/mesa/`
  (`main/*.c`, `swrast/*.c`, `tnl/*.c`, `vbo/*.c`, `shader/*.c`,
  `shader/slang/*.c`, `x86/rtasm/x86sse.c`, `../common/{vblank,xmlconfig,drirenderbuffer}.c`).
* `psb_*.c` and `intel_*.c` — the closed driver. `mesa/src/mesa/drivers/dri/`
  has **no** `psb` directory, and while it does ship `dri/intel/`, that copy has
  no `intel_clears.c`, `intel_frame_tracker.c`, `intel_lock.c`,
  `intel_metaops.c` or `intel_swrast.c`, and has `intel_clear.c` where the
  binary has `intel_clears.c`. The `intel_*.c` in this binary are therefore a
  private fork, not the shipped files.
* `usc/*.c` and `useasm/useasm.c` — **USC, the PowerVR "Universal Shader
  Compiler"** (the USSE compiler back end) and its assembler. Not present in
  any form in the shipped tree.

### 1.2 Layout of `.text`

Link order puts the DRI/driver objects first, `libmesa`/`libglsl` in the
middle, and the PowerVR shader compiler last:

| range | size | contents |
|---|---:|---|
| `0001ea20`–`000250f4` | 26 324 | **open** — `common/dri_util.c`, `common/utils.c`, `common/vblank.c`, `common/xmlconfig.c`, `common/drirenderbuffer.c` |
| `000250f4`–`00053ff0` | **192 252** | **CLOSED** — `psb_*.c` + `intel_*.c` driver |
| `00053ff0`–`001bdaca` | 1 481 434 | **open** — Mesa 7.4 core, swrast, tnl, vbo, shader, slang, x86 rtasm |
| `001bdaca`–`00254fd8` | **619 790** | **CLOSED** — `usc/*.c` + `useasm/useasm.c` |

```
closed .text = 192 252 + 619 790 = 812 042 bytes  (0xC640A)  =  793 KiB
                                                             =  35.0 % of .text
open   .text = 26 324 + 1 481 434 = 1 507 758 bytes           =  65.0 %
```

**812 042 bytes of x86 code is the closed backend.** Not one byte of it is
exported: both closed ranges contain zero dynamic symbols. Entry points found:
590 in the driver region, 637 in USC.

Boundary evidence, in order:

* `0x250f4` — first function of `psb_query.c`. `0x24d7f` (the last
  `drirenderbuffer.c` function, `driNewRenderbuffer`) is called from psb code
  at 0x47897 and 0x4814a; `0x250f4` is called only from `0x25154`, itself part
  of the query-object group installed by `0x250f9` (§3). The exact split point
  lies in `[0x24d7f, 0x250f4)`; the ~0x375 bytes of ambiguity are the only
  slack in the 812 042 figure.
* `0x53ff0` — `_mesa_buffer_map`, the first exported Mesa symbol; the last
  driver `__FILE__` reference (`intel_swrast.c`) is at 0x53fc9. Tight.
* `0x1bdaca` — end of `_slang_alloc_statevar` (0x1bcd38 + 0x0d92), the last
  exported Mesa symbol by address. The 4 KiB block `0x1bdaca`–`0x1bed39` carries
  no `__FILE__` reference, so it needed a separate argument: of the 217 call
  edges into it, **every single one** comes either from the USC region
  (0x1be…–0x23d…) or from `psb_use_compiler.c` (call sites 0x35624, 0x3564d).
  No Mesa or slang function calls into it. It is USC's list/arena allocator.
  Confirmation if wanted: build `libglsl` from the shipped source and check
  that nothing in it matches those bytes.

I did not build Mesa 7.4 for a byte-level diff; the task allows that. The
`__FILE__` map is stronger evidence anyway, because it names the translation
unit rather than merely matching code.

### 1.3 Where the rest of the image goes

Approximate ownership, from the position of the `__FILE__` strings (which are
emitted in link order, same as `.text`) cross-checked against which region's
code references each address:

| section | driver-owned | Mesa | USC/useasm |
|---|---|---|---|
| `.rodata` 377 632 B | `00255000`–`00260a4f` ≈ 47 700 B | `00260a4f`–≈`002a6a00` ≈ 286 100 B | ≈`002a6a00`–`002b1320` ≈ 43 800 B |
| `.data` + `.data.rel.ro` + `.bss` 139 080 B | not cleanly separable — driver and Mesa objects interleave | | |

The `.rodata` Mesa/USC boundary is fuzzy by roughly ±0x800: the last
Mesa-only reference below it is 0x2a75a8, the first USC-only reference is
0x2a6ea0, and the last Mesa `__FILE__` string (`shader/slang/slang_builtin.c`)
is at 0x2a68cd against the first USC one (`usc/bitops.h`) at 0x2a71bb.

### 1.4 De-stripping: the `assert()` inventory

The binary is a release build with `assert()` **left enabled**, and glibc's
`assert` expands to

```c
__assert_fail(expr_string, __FILE__, line, __PRETTY_FUNCTION__)
```

so every one of the **844** `__assert_fail@plt` call sites carries four
recoverable constants. Decoding the four stack slots at each call site
(1st `(%esp)` = expression, 2nd `0x4(%esp)` = file, 3rd `0x8(%esp)` = line,
4th `0xc(%esp)` = **function name**) resolves **all 844**.
That effectively de-strips the closed driver: it yields the source file, the
line number *and the C function name* for the containing function.

The USC compiler does not use glibc `assert`; it has its own abort helper at
**0x1becf9**, called as

```
  movl $line,  0x10(%esp)
  lea  file,   0xc(%esp)
  lea  expr,   0x8(%esp)      (or $0 when the assert has no text)
  movl $9,     0x4(%esp)      (severity/exit code)
  mov  psState,(%esp)
  call 1becf9
```

861 call sites, all 861 resolved. USC therefore gives file + line but **no
function names** — for USC the line numbers are the naming substitute, and they
are precise enough to order functions within a translation unit.

Combining both mechanisms gives **610 attributed functions**, of which
**330 lie in the closed regions** (125 in the driver, 205 in USC/useasm)
spread over **82 source files** (56 driver, 26 USC/useasm). **126 of them
carry their real C name** — all 125 driver functions, plus
`EncodeUnusedSource` in `useasm/useasm.c`, the one USC function that happens
to use glibc `assert`.

Two corrections this produced to the naive `__FILE__`-only map:

* `usc/bitops.h` is a header included from many `usc/*.c` files; treating its
  reference addresses as a translation-unit extent produced a bogus 28 KB
  "file" spanning `0x1c0566`–`0x1c7321`. With per-function attribution it
  collapses to a single 8 877-byte function at `0x237b63`. `psb_use.h` is the
  same kind of artefact (one function at `0x40355`).

> **Correction.** `0x40355` was listed above as `use_set_rcnt`. It is not:
> `0x40355` is the entry point of **`upload_vs_pds_primary`** (`psb_vs.c`), and
> `use_set_rcnt` is a `psb_use.h` static inline that the compiler *inlined into
> it*. The function body `0x40355`–`0x4079a` contains two `__assert_fail` sites
> with different function names — `use_set_rcnt` / `psb_use.h:169` /
> `"rcnt != 0"` at `0x40412`, and `upload_vs_pds_primary` / `psb_vs.c` at
> `0x40570` — which is the signature of inlining, since each assert carries the
> name of the function it was *written* in. The only reference anywhere to the
> `upload_vs_pds_primary` string lies inside this function, and `use_set_rcnt`'s
> own out-of-line assert reference is at `0x28ce2`, in a different function at
> `0x287ff`. This matters because per-function attribution by first-assert-seen
> mislabels any function with an inlined helper near its top. The paragraph
> above already says the code at `0x40355` belongs to `psb_vs.c`; the emitter
> list contradicted it.
* `psb_scene_bufs.c`, `psb_state_vertex.c` and `psb_scene_terminate.c` come out
  of a raw `strings` dump with a junk leading byte (`Gpsb_scene_bufs.c`,
  `@psb_state_vertex.c`, `?psb_scene_terminate.c`) because the preceding
  `.rodata` object is not NUL-terminated; the assert decode gives the exact
  pointer and so the exact name.

### 1.4a The one file the tiling lost, and the sweep that found it

`psb_state_fragprog.c` has exactly **one** assert site in the whole binary —
`0x2ca5f`, function `build_ckey`, line 148, expression string and `__FILE__`
pointer both resolvable:

```
   2ca3a: lea    -0x62a7c(%ebx),%eax      ; 0x258578 = "build_ckey"
   2ca40: mov    %eax,0xc(%esp)
   2ca44: movl   $0x94,0x8(%esp)          ; line 148
   2ca4c: lea    -0x62a91(%ebx),%eax      ; 0x258563 = "psb_state_fragprog.c"
   2ca52: mov    %eax,0x4(%esp)
   2ca56: lea    -0x153c1(%ebx),%eax      ; the assert expression
   2ca5c: mov    %eax,(%esp)
   2ca5f: call   1e5e4 <__assert_fail@plt>
```

The `.rodata` string order corroborates the placement — `psb_state_mteusse.c`
at `0x2584ac`, **`psb_state_fragprog.c` at `0x258563`**, `psb_state_texctrl.c`
at `0x2585a0` — and `.rodata` is emitted in link order, the same order as
`.text`.

Extent: **`0x2c610`–`0x2d2f9`, 3305 bytes**, bounded below by the end of
`psb_state_mteusse.c`'s last attributed function and above by
`psb_state_texctrl.c`'s first. Eight entry points lie inside it: `0x2c610`,
**`0x2c852` (`build_ckey`, 958 B)**, `0x2cc10`, `0x2cca3`, `0x2d015`,
`0x2d124`, `0x2d1a8`, `0x2d280`. The bounds are firm; which of those eight
functions belong to `psb_state_fragprog.c` rather than to an assert-free
neighbour is **inference** — confirmable by checking that each references the
`psb_state_fragprog.c`-adjacent `.rodata` (the switch table at `0x258628` is
already known to be `psb_state_texctrl.c`'s, from `0x2d280`).

This is the fragment-program and blend-key machinery — the shader cache key
builder and the atoms that emit fragment-program state. It is core to both the
state model and the shader compiler tracks, so its absence was not a
bookkeeping detail.

### 1.5 `clip/` and `vf/` are open

`mesa/src/mesa/clip/` (15 files, Tungsten Graphics' `draw` module renamed) and
`mesa/src/mesa/vf/` (4 files, the vertex-emit helper) **are shipped as source**
in the same tarball, and the binary links them with unmangled symbols
(`clip_create`, `clip_pipe_*`, `vf_*`). Their code lies at `0xd842a` (`vf/vf.c`)
and `0xdcc2c`–`0xe08a8` (`clip/*`), i.e. entirely inside the
`0x53ff0`–`0x1bdaca` Mesa range that §1.2 already counts as open.

**The closed-size number is therefore unchanged at 812 042 bytes.** They were
never in either closed range: the driver region ends at 0x53ff0 and the USC
region starts at 0x1bdaca, and `clip/`/`vf/` sit between them.

### 1.6 Per-source-file map of the closed code

Boundaries below are the first attributed function of each file to the first
attributed function of the next file, so consecutive rows tile the whole closed
region with no gaps. "max line seen" is the highest `__LINE__` observed for the
file, i.e. a lower bound on the original file's length — useful for judging how
much of each file has been located.

**Known failure mode of this table, and how it was closed.** The tiling is
driven by `assert()` sites, so a translation unit whose only assert sites fall
inside a *neighbour's* span can be swallowed by that neighbour and vanish from
the table entirely. Sparse-assert files are exactly the ones at risk. Two
checks were run to bound this:

1. *String-set difference.* `.rodata` holds 158 distinct `*.c`/`*.h` strings;
   after fixing a decoder bug (below) **all 158 have at least one decoded
   assert site**, so no file is invisible to the inventory. The seven
   apparent misses in a raw `strings` dump (`Gpsb_scene_bufs.c`,
   `Omain/ffvertex_prog.c`, `_main/mm.c`, `knNmain/texenvprogram.c`,
   `5vbo/vbo_exec_api.c`, `Bshader/prog_parameter.c`, `Eswrast/s_points.c`)
   are the same strings with a junk leading byte from an unterminated
   preceding object.
2. *Site-set vs row-set difference.* Comparing the files that have assert
   sites against the files that received a row found **exactly one absorbed
   file in the closed driver: `psb_state_fragprog.c`** (plus three in open
   Mesa — `shader/prog_execute.c`, `shader/prog_statevars.c`,
   `tnl/t_vertex_sse.c`). It is restored below. After that, every file's
   `[first function, last function end]` interval is disjoint from every
   other's, with the sole exception of the two inlined headers `psb_use.h`
   and `usc/bitops.h`, which by construction interleave with their includers.

The decoder bug that made this worse: the first pass reset its PIC-base
tracking at every "function entry", where the entry set included address-taken
labels that are not real function starts. That silently dropped 14 of the 844
`__assert_fail` sites — including `psb_state_fragprog.c`'s only one. Without
the reset the decode is **844/844 and 861/861**, which is what §1.4 now
reports.

| file | starts | ends (next file) | funcs w/ asserts | max line seen |
|---|---|---|---:|---:|
| `psb_query.c` | `00025451` | `00025680` | 1 | 208 |
| `psb_scene_result.c` | `00025680` | `00025970` | 2 | 145 |
| `psb_ps_primary.c` | `00025970` | `000267e2` | 1 | 229 |
| `psb_render.c` | `000267e2` | `00027060` | 7 | 459 |
| `psb_scene.c` | `00027060` | `0002794b` | 1 | 197 |
| `psb_scene_bufs.c` | `0002794b` | `00027f03` | 1 | 224 |
| `psb_scene_draw.c` | `00027f03` | `00028301` | 2 | 227 |
| `psb_scene_heap.c` | `00028301` | `000287ff` | 1 | 62 |
| `psb_scene_state.c` | `000287ff` | `0002a57b` | 3 | 976 |
| `psb_scene_terminate.c` | `0002a57b` | `0002a794` | 1 | 167 |
| `psb_scene_zclear.c` | `0002a794` | `0002b574` | 1 | 108 |
| `psb_state_clip.c` | `0002b574` | `0002bce9` | 2 | 54 |
| `psb_state_mteusse.c` | `0002bce9` | `0002c610` | 3 | 150 |
| `psb_state_fragprog.c` | `0002c610` | `0002d2f9` | 1 | 148 |
| `psb_state_texctrl.c` | `0002d2f9` | `0002daad` | 1 | 241 |
| `psb_state_vertex.c` | `0002daad` | `0002e864` | 1 | 365 |
| `psb_state_vertprog.c` | `0002e864` | `0002f317` | 1 | 143 |
| `psb_background_object.c` | `0002f317` | `0002fabd` | 1 | 222 |
| `psb_use.c` | `0002fabd` | `00031145` | 9 | 425 |
| `psb_use_mesa.c` | `00031145` | `00033257` | 3 | 961 |
| `psb_use_mesa_fp.c` | `00033257` | `00034269` | 3 | 642 |
| `psb_use_mesa_vp.c` | `00034269` | `000348a5` | 4 | 446 |
| `psb_use_compiler.c` | `000348a5` | `00036002` | 3 | 632 |
| `psb_use_blend.c` | `00036002` | `00037534` | 4 | 1002 |
| `psb_ioctl.c` | `00037534` | `000382ce` | 4 | 376 |
| `psb_outbuf.c` | `000382ce` | `00038a9b` | 6 | 373 |
| `psb_paramblock.c` | `00038a9b` | `000397e1` | 1 | 217 |
| `psb_cb_program.c` | `000397e1` | `00039ac4` | 2 | 173 |
| `psb_ps_clear.c` | `00039ac4` | `00039c5c` | 1 | 177 |
| `psb_ps_copy.c` | `00039c5c` | `00039ea0` | 1 | 241 |
| `psb_ps_secondary.c` | `00039ea0` | `0003aa2a` | 1 | 419 |
| `psb_swapbuffers.c` | `0003aa2a` | `0003b430` | 2 | 389 |
| `psb_ta.c` | `0003b430` | `0003bfae` | 4 | 345 |
| `psb_tex_layout.c` | `0003bfae` | `0003d96d` | 1 | 126 |
| `psb_twiddling.c` | `0003d96d` | `0003f382` | 1 | 1276 |
| `psb_vb.c` | `0003f382` | `00040355` | 5 | 342 |
| `psb_use.h` | `00040355` | `0004252d` | 1 | 879 |
| `psb_vs.c` | `0004252d` | `00043052` | 1 | 1613 |
| `psb_batchpool.c` | `00043052` | `0004379a` | 1 | 320 |
| `psb_drmpool.c` | `0004379a` | `00043d8c` | 1 | 147 |
| `psb_bufmgr.c` | `00043d8c` | `0004626c` | 5 | 585 |
| `intel_blit.c` | `0004626c` | `00046e88` | 2 | 154 |
| `intel_buffer_objects.c` | `00046e88` | `00047897` | 5 | 269 |
| `intel_buffers.c` | `00047897` | `00047a12` | 1 | 146 |
| `intel_clears.c` | `00047a12` | `000483ef` | 1 | 230 |
| `intel_context.c` | `000483ef` | `0004a354` | 2 | 938 |
| `intel_fbo.c` | `0004a354` | `0004a96d` | 1 | 404 |
| `intel_mipmap_tree.c` | `0004a96d` | `0004b104` | 4 | 312 |
| `intel_regions.c` | `0004b104` | `0004bb8b` | 3 | 249 |
| `intel_screen.c` | `0004bb8b` | `00050059` | 2 | 469 |
| `intel_tex_image.c` | `00050059` | `00051136` | 2 | 565 |
| `intel_tex_validate.c` | `00051136` | `00051860` | 1 | 273 |
| `intel_frame_tracker.c` | `00051860` | `00051ad0` | 1 | 195 |
| `intel_lock.c` | `00051ad0` | `00052670` | 1 | 86 |
| `intel_metaops.c` | `00052670` | `000537eb` | 1 | 479 |
| `intel_swrast.c` | `000537eb` | `001bed39` | 3 | 406 |
| `usc/usc.c` | `001bed39` | `001c72a1` | 23 | 11579 |
| `usc/finalise.c` | `001c72a1` | `001cb268` | 3 | 3901 |
| `usc/pregalloc.c` | `001cb268` | `001cdf92` | 6 | 1667 |
| `usc/iregalloc.c` | `001cdf92` | `001d4760` | 5 | 5590 |
| `usc/indexreg.c` | `001d4760` | `001d52e5` | 1 | 342 |
| `usc/f16opt.c` | `001d52e5` | `001da169` | 8 | 2691 |
| `usc/dce.c` | `001da169` | `001df3b0` | 14 | 4980 |
| `usc/dgraph.c` | `001df3b0` | `001e1abb` | 6 | 1396 |
| `usc/dualissue.c` | `001e1abb` | `001e7025` | 10 | 4315 |
| `usc/efo.c` | `001e7025` | `001f2dd5` | 24 | 6277 |
| `usc/groupinst.c` | `001f2dd5` | `001f9d45` | 7 | 6292 |
| `usc/hw.c` | `001f9d45` | `001fc3b9` | 4 | 2006 |
| `usc/icvt_c10.c` | `001fc3b9` | `00206c9d` | 6 | 4633 |
| `usc/icvt_core.c` | `00206c9d` | `0020abe1` | 8 | 3077 |
| `usc/icvt_f16.c` | `0020abe1` | `002119ac` | 7 | 3335 |
| `usc/icvt_f32.c` | `002119ac` | `0021c169` | 9 | 4372 |
| `usc/intcvt.c` | `0021c169` | `00224a19` | 14 | 4947 |
| `usc/iselect.c` | `00224a19` | `0022e980` | 14 | 6506 |
| `usc/precovr.c` | `0022e980` | `00230676` | 3 | 1768 |
| `usc/regalloc.c` | `00230676` | `002353ee` | 11 | 3061 |
| `usc/regpack.c` | `002353ee` | `00237b63` | 8 | 2647 |
| `usc/bitops.h` | `00237b63` | `0023a10e` | 1 | 1393 |
| `usc/reorder.c` | `0023a10e` | `0023bc3f` | 3 | 645 |
| `usc/ssa.c` | `0023bc3f` | `0023d3fc` | 5 | 1280 |
| `usc/asm.c` | `0023d3fc` | `0024d45d` | 4 | 1819 |
| `useasm/useasm.c` | `0024d45d` | `00254fd8` | 1 | 1502 |
Rows before `psb_query.c` (`0x1ea20`–`0x25451`) are the open
`common/dri_util.c`, `common/utils.c`, `common/vblank.c`,
`common/xmlconfig.c` and `common/drirenderbuffer.c` — those five have assert
sites too and were used to fix the open/closed boundary in §1.2.

`psb_use.h` (`0x40355`) and `usc/bitops.h` (`0x237b63`) are inlined headers,
not translation units; the code around them belongs to `psb_vs.c` and
`usc/regpack.c`/`usc/reorder.c` respectively.


### 1.7 Named function inventory of the closed driver

125 functions of the `psb_*`/`intel_*` backend recovered with their real C
names from `__PRETTY_FUNCTION__`. Sizes are entry-to-next-entry, where the
entry set is every direct `call` target plus every address-taken function
(5464 entries over the whole `.text`). Functions without an `assert()` of their
own do not appear — the table is a floor, not a census.

This is a lookup table: find the file your track owns in §1.6, then read its
named functions here.

`psb_query.c`

| addr | size | function |
|---|---:|---|
| `00025451` | 380 | `psb_query_get_result` |

`psb_scene_result.c`

| addr | size | function |
|---|---:|---|
| `00025680` | 179 | `psb_scene_result_value` |
| `00025733` | 105 | `psb_scene_result_ready` |

`psb_ps_primary.c`

| addr | size | function |
|---|---:|---|
| `00025970` | 2756 | `psb_emit_ps_primary_compiled` |

`psb_render.c`

| addr | size | function |
|---|---:|---|
| `000267e2` | 180 | `pbr_release_vertices` |
| `00026896` | 377 | `pbr_draw_indexed_prim` |
| `00026aa1` | 187 | `pbr_set_prim` |
| `00026b5c` | 323 | `pbr_allocate_vb` |
| `00026c9f` | 286 | `pbr_allocate_vertices` |
| `00026dbd` | 546 | `pbr_start_render` |
| `00026fdf` | 129 | `pbr_destroy_context` |

`psb_scene.c`

| addr | size | function |
|---|---:|---|
| `00027060` | 1600 | `psb_scene_create` |

`psb_scene_bufs.c`

| addr | size | function |
|---|---:|---|
| `0002794b` | 211 | `psb_scene_bufs_reset` |

`psb_scene_draw.c`

| addr | size | function |
|---|---:|---|
| `00027f03` | 157 | `psb_scene_flush_prim` |
| `00027fa0` | 784 | `psb_scene_draw_elements` |

`psb_scene_heap.c`

| addr | size | function |
|---|---:|---|
| `00028301` | 215 | `psb_scene_new_heap` |

`psb_scene_state.c`

| addr | size | function |
|---|---:|---|
| `000287ff` | 2048 | `emit_mte_state` |
| `00028fff` | 594 | `psb_diff_mte_states` |
| `00029385` | 2559 | `emit_input_const_state` |

`psb_scene_terminate.c`

| addr | size | function |
|---|---:|---|
| `0002a57b` | 537 | `psb_scene_preterminate` |

`psb_scene_zclear.c`

| addr | size | function |
|---|---:|---|
| `0002a794` | 988 | `psb_scene_zclear` |

`psb_state_clip.c`

| addr | size | function |
|---|---:|---|
| `0002b574` | 115 | `translate_fill` |
| `0002b5e7` | 107 | `get_offset_flag` |

`psb_state_mteusse.c`

| addr | size | function |
|---|---:|---|
| `0002bce9` | 150 | `psb_translate_stencil_func` |
| `0002bd7f` | 218 | `psb_translate_stencil_op` |
| `0002bfdf` | 1585 | `psb_translate_isp_prim` |

`psb_state_fragprog.c`

| addr | size | function |
|---|---:|---|
| `0002c852` | 958 | `build_ckey` |

`psb_state_texctrl.c`

| addr | size | function |
|---|---:|---|
| `0002d2f9` | 1607 | `psb_set_texctrl` |

`psb_state_vertex.c`

| addr | size | function |
|---|---:|---|
| `0002daad` | 3199 | `psb_calculate_vertex_format` |

`psb_state_vertprog.c`

| addr | size | function |
|---|---:|---|
| `0002e864` | 1215 | `position_invariant` |

`psb_background_object.c`

| addr | size | function |
|---|---:|---|
| `0002f317` | 462 | `psb_setup_render_background_object` |

`psb_use.c`

| addr | size | function |
|---|---:|---|
| `0002fabd` | 105 | `use_next_inst` |
| `00030466` | 115 | `src12_bank` |
| `000304d9` | 112 | `dst_bank` |
| `00030549` | 88 | `src0_bank` |
| `000305a1` | 131 | `spred` |
| `00030624` | 997 | `src0_bank_ext` |
| `00030a09` | 680 | `use_pcoeff` |
| `00030cb1` | 100 | `dst_bank_ext` |
| `00030e22` | 405 | `use_end_phase` |

`psb_use_mesa.c`

| addr | size | function |
|---|---:|---|
| `00031145` | 113 | `getSetUFLabel` |
| `000311b6` | 234 | `convert_mesa_uf_swizzle` |
| `00031381` | 7551 | `compopToUF` |

`psb_use_mesa_fp.c`

| addr | size | function |
|---|---:|---|
| `00033257` | 569 | `mesaFPSrcToUF` |
| `00033490` | 1862 | `mesaToUFTexDims` |
| `00033bd6` | 1002 | `mesaFPAddShadowDepthComp` |

`psb_use_mesa_vp.c`

| addr | size | function |
|---|---:|---|
| `00034269` | 244 | `psbSetupProgStateVP` |
| `0003435d` | 193 | `mesaVPDestToUF` |
| `0003441e` | 501 | `translateMesatoUniflexVP` |
| `00034613` | 307 | `mesaVPSrcToUF` |

`psb_use_compiler.c`

| addr | size | function |
|---|---:|---|
| `000348a5` | 1087 | `psb_translate_texform_uf` |
| `00034ce4` | 857 | `psbCompileVPProgusc` |
| `0003503d` | 1511 | `psbCompileProgusc` |

`psb_use_blend.c`

| addr | size | function |
|---|---:|---|
| `00036002` | 100 | `setDstReg` |
| `0003631b` | 116 | `translateblendeqsop2` |
| `00036487` | 102 | `translateblendeqsop3` |
| `000364ed` | 2591 | `psbGenerateBlendCode` |

`psb_ioctl.c`

| addr | size | function |
|---|---:|---|
| `00037534` | 237 | `psbResetBuffer` |
| `00037621` | 282 | `psbSetUSEOffsRelocation` |
| `0003773b` | 281 | `psbSetUSERegRelocation` |
| `00037854` | 551 | `psbSetOffsetRelocation` |

`psb_outbuf.c`

| addr | size | function |
|---|---:|---|
| `000382ce` | 189 | `psb_outbuf_release_reservation` |
| `0003838b` | 288 | `psb_outbuf_set_reservation` |
| `000384ab` | 260 | `psb_outbuf_release` |
| `000385ed` | 114 | `psb_outbuf_unmap` |
| `0003865f` | 259 | `psb_outbuf_reset` |
| `00038762` | 825 | `psb_outbuf_alloc_named` |

`psb_paramblock.c`

| addr | size | function |
|---|---:|---|
| `00038a9b` | 1861 | `psb_emit_vprects_paramblock` |

`psb_cb_program.c`

| addr | size | function |
|---|---:|---|
| `000397e1` | 167 | `psbInitFragProgFuncs` |
| `000399d7` | 237 | `psbNewProgram` |

`psb_ps_clear.c`

| addr | size | function |
|---|---:|---|
| `00039ac4` | 408 | `psb_emit_ps_clear` |

`psb_ps_copy.c`

| addr | size | function |
|---|---:|---|
| `00039c5c` | 580 | `psb_emit_ps_texreplace` |

`psb_ps_secondary.c`

| addr | size | function |
|---|---:|---|
| `00039ea0` | 2444 | `emit_saconsts` |

`psb_swapbuffers.c`

| addr | size | function |
|---|---:|---|
| `0003aa2a` | 1787 | `intelCopyBuffer` |
| `0003b125` | 779 | `psb_emit_cmd_buffer` |

`psb_ta.c`

| addr | size | function |
|---|---:|---|
| `0003b430` | 470 | `psb_validate_index_count` |
| `0003b606` | 309 | `psb_ta_input_state` |
| `0003b73b` | 341 | `psb_ta_state` |
| `0003b890` | 544 | `psb_ta_index_list` |

`psb_tex_layout.c`

| addr | size | function |
|---|---:|---|
| `0003bfae` | 1386 | `psb_miptree_layout` |

`psb_twiddling.c`

| addr | size | function |
|---|---:|---|
| `0003d96d` | 6647 | `psb_twiddle_texture` |

`psb_vb.c`

| addr | size | function |
|---|---:|---|
| `0003f382` | 210 | `psb_vbm_release_vb` |
| `0003f492` | 115 | `psb_vbm_unmap` |
| `0003f505` | 267 | `psb_vbm_reset` |
| `0003f610` | 618 | `psb_vbm_alloc_vb` |
| `0003f87a` | 210 | `psb_create_vb_manager` |

`psb_use.h`

| addr | size | function |
|---|---:|---|
| `00040355` | 1094 | `use_set_rcnt` |

`psb_vs.c`

| addr | size | function |
|---|---:|---|
| `0004252d` | 1043 | `upload_vs_pds_primary_hw` |

`psb_batchpool.c`

| addr | size | function |
|---|---:|---|
| `00043052` | 113 | `pool_offset` |

`psb_drmpool.c`

| addr | size | function |
|---|---:|---|
| `0004379a` | 97 | `pool_offset` |

`psb_bufmgr.c`

| addr | size | function |
|---|---:|---|
| `00043d8c` | 370 | `driBOFlags` |
| `00043efe` | 256 | `driBOPoolOffset` |
| `00043ffe` | 153 | `driBOMap` |
| `00044c90` | 1047 | `driBOData` |
| `0004521d` | 170 | `driBOKernel` |

`intel_blit.c`

| addr | size | function |
|---|---:|---|
| `000464a4` | 60 | `intelEmitFillBlit` — corrected, see note below |
| `000464e0` | 1092 | `intelEmitCopyBlit2D` |

> **Correction (hardware-TCL track).** This table previously gave
> `intelEmitFillBlit` as `0x0004626c`, size 628. That is wrong on both counts.
> `0x4626C` is the **hardware TCL entry point** — a private re-implementation of
> `clip_vb`, see [`hw-tcl-entry.md`](hw-tcl-entry.md). The real
> `intelEmitFillBlit` is the stub at `0x464A4`, which does nothing but assert:
> its arguments resolve to expression/file `intel_blit.c`, line `0x4a` = 74,
> function `"intelEmitFillBlit"` (strings at `0x25A514` and `0x25A594`, PIC base
> `%ebx = 0x2BAFF4`). Blits are not implemented in this driver.

`intel_buffer_objects.c`

| addr | size | function |
|---|---:|---|
| `00046e88` | 159 | `intel_bufferobj_unmap` |
| `00046f27` | 140 | `intel_bufferobj_map` |
| `00046fb3` | 111 | `intel_bufferobj_get_subdata` |
| `00047022` | 111 | `intel_bufferobj_subdata` |
| `0004712f` | 123 | `intel_bufferobj_free` |

`intel_buffers.c`

| addr | size | function |
|---|---:|---|
| `00047897` | 233 | `intelWindowMoved` |

`intel_clears.c`

| addr | size | function |
|---|---:|---|
| `00047a12` | 310 | `intel_clear_surface` |

`intel_context.c`

| addr | size | function |
|---|---:|---|
| `000483ef` | 366 | `intelDestroyContext` |
| `000490d0` | 145 | `intelInvalidateState` |

`intel_fbo.c`

| addr | size | function |
|---|---:|---|
| `0004a354` | 300 | `intel_new_renderbuffer_fb` |

`intel_mipmap_tree.c`

| addr | size | function |
|---|---:|---|
| `0004a96d` | 180 | `intel_miptree_set_image_offset` |
| `0004aa21` | 213 | `intel_miptree_set_level_info` |
| `0004aaf6` | 431 | `intel_miptree_from_surface` |
| `0004aca5` | 476 | `choose_hwtex_target` |

`intel_regions.c`

| addr | size | function |
|---|---:|---|
| `0004b104` | 87 | `intel_region_reference` |
| `0004b195` | 129 | `intel_region_release` |
| `0004b541` | 113 | `intel_region_unmap` |

`intel_screen.c`

| addr | size | function |
|---|---:|---|
| `0004bb8b` | 519 | `intelCreateBuffer` |
| `0004c1bc` | 324 | `intelScreenCheckFrontLocked` |

`intel_tex_image.c`

| addr | size | function |
|---|---:|---|
| `00050059` | 307 | `intel_get_tex_image` |
| `00050216` | 1812 | `intelTexImage` |

`intel_tex_validate.c`

| addr | size | function |
|---|---:|---|
| `00051136` | 1706 | `intel_finalize_mipmap_tree` |

`intel_frame_tracker.c`

| addr | size | function |
|---|---:|---|
| `00051860` | 447 | `intel_frame_set_mode` |

`intel_lock.c`

| addr | size | function |
|---|---:|---|
| `00051ad0` | 178 | `LOCK_HARDWARE` |

`intel_metaops.c`

| addr | size | function |
|---|---:|---|
| `00052670` | 859 | `intel_meta_texture_blend_replace` |

`intel_swrast.c`

| addr | size | function |
|---|---:|---|
| `000537eb` | 1006 | `swrender_draw_indexed_prim` |
| `00053bd9` | 905 | `swrender_draw_prim` |
| `00053f62` | 142 | `swrender_allocate_vertices` |

### 1.8 USC / useasm functions

USC's abort helper carries no function name, so these 205 functions are
identified by file and by the `__LINE__` range of their asserts. Within a file
the line ranges are monotonic in address, so they order the functions and let
you locate a function in the original source layout.

| addr | size | file | assert lines |
|---|---:|---|---|
| `001bed39` | 118 | `usc/usc.c` | 11575–11579 |
| `001bedaf` | 131 | `usc/usc.c` | 6892 |
| `001bee32` | 191 | `usc/usc.c` | 6668 |
| `001bef1a` | 766 | `usc/usc.c` | 6090 |
| `001bf6a2` | 128 | `usc/usc.c` | 5990 |
| `001bf722` | 178 | `usc/usc.c` | 2762 |
| `001bfba9` | 439 | `usc/usc.c` | 3393 |
| `001c006c` | 237 | `usc/usc.c` | 3646 |
| `001c0299` | 139 | `usc/usc.c` | 4173 |
| `001c0324` | 912 | `usc/usc.c` | 91–4957 |
| `001c06b4` | 654 | `usc/usc.c` | 44–4822 |
| `001c0942` | 378 | `usc/usc.c` | 4646 |
| `001c0abc` | 1225 | `usc/usc.c` | 4248–4465 |
| `001c1099` | 322 | `usc/usc.c` | 5289 |
| `001c11db` | 399 | `usc/usc.c` | 5473 |
| `001c136a` | 973 | `usc/usc.c` | 6356 |
| `001c18a6` | 462 | `usc/usc.c` | 4707–4713 |
| `001c1a74` | 314 | `usc/usc.c` | 5180 |
| `001c1bae` | 1794 | `usc/usc.c` | 7694 |
| `001c22b0` | 6389 | `usc/usc.c` | 7083–8687 |
| `001c3ba5` | 9415 | `usc/usc.c` | 9507–10161 |
| `001c606c` | 2794 | `usc/usc.c` | 10438–10511 |
| `001c6b56` | 874 | `usc/usc.c` | 11159–11285 |
| `001c72a1` | 4756 | `usc/finalise.c` | 322–886 |
| `001c85de` | 930 | `usc/finalise.c` | 3339 |
| `001c95f7` | 5593 | `usc/finalise.c` | 2453–3901 |
| `001cb268` | 409 | `usc/pregalloc.c` | 495–513 |
| `001cb482` | 343 | `usc/pregalloc.c` | 460–464 |
| `001cb5d9` | 360 | `usc/pregalloc.c` | 98–102 |
| `001cb7f2` | 1933 | `usc/pregalloc.c` | 777–948 |
| `001cc083` | 1641 | `usc/pregalloc.c` | 1352–1667 |
| `001cc814` | 3463 | `usc/pregalloc.c` | 240–1015 |
| `001cdf92` | 305 | `usc/iregalloc.c` | 335 |
| `001ce2f0` | 1341 | `usc/iregalloc.c` | 1457–1471 |
| `001ce96f` | 2980 | `usc/iregalloc.c` | 3349–3586 |
| `001cf513` | 12850 | `usc/iregalloc.c` | 1937–4443 |
| `001d2745` | 8219 | `usc/iregalloc.c` | 44–5590 |
| `001d4760` | 2912 | `usc/indexreg.c` | 244–342 |
| `001d52e5` | 113 | `usc/f16opt.c` | 1115 |
| `001d5356` | 93 | `usc/f16opt.c` | 2691 |
| `001d5453` | 1024 | `usc/f16opt.c` | 2029–2143 |
| `001d5853` | 1988 | `usc/f16opt.c` | 181–485 |
| `001d6017` | 1055 | `usc/f16opt.c` | 1878–1936 |
| `001d6436` | 3894 | `usc/f16opt.c` | 549–1034 |
| `001d736c` | 305 | `usc/f16opt.c` | 1053 |
| `001d749d` | 8448 | `usc/f16opt.c` | 1392–2425 |
| `001da169` | 174 | `usc/dce.c` | 306 |
| `001da217` | 2258 | `usc/dce.c` | 241–937 |
| `001dabb3` | 665 | `usc/dce.c` | 4474–4477 |
| `001dae4c` | 907 | `usc/dce.c` | 4777–4863 |
| `001db1d7` | 808 | `usc/dce.c` | 4619–4620 |
| `001db4ff` | 314 | `usc/dce.c` | 4973–4980 |
| `001db639` | 661 | `usc/dce.c` | 4350–4353 |
| `001dbf8e` | 635 | `usc/dce.c` | 1468–1469 |
| `001dc239` | 178 | `usc/dce.c` | 1956 |
| `001dc31b` | 819 | `usc/dce.c` | 44–1310 |
| `001dc64e` | 1242 | `usc/dce.c` | 3653–3718 |
| `001dce31` | 4630 | `usc/dce.c` | 1886–2642 |
| `001de047` | 2365 | `usc/dce.c` | 2956 |
| `001deb21` | 939 | `usc/dce.c` | 91–1391 |
| `001df3b0` | 290 | `usc/dgraph.c` | 727 |
| `001df4d2` | 224 | `usc/dgraph.c` | 208 |
| `001df5b2` | 356 | `usc/dgraph.c` | 1167 |
| `001dff5e` | 2041 | `usc/dgraph.c` | 1354–1396 |
| `001e0757` | 368 | `usc/dgraph.c` | 600–615 |
| `001e0abf` | 642 | `usc/dgraph.c` | 889–899 |
| `001e1abb` | 1336 | `usc/dualissue.c` | 2211–2258 |
| `001e1ff3` | 550 | `usc/dualissue.c` | 844–845 |
| `001e2219` | 195 | `usc/dualissue.c` | 1379–1395 |
| `001e264c` | 349 | `usc/dualissue.c` | 240 |
| `001e27a9` | 890 | `usc/dualissue.c` | 1974–1975 |
| `001e2b23` | 470 | `usc/dualissue.c` | 2130–2134 |
| `001e2cf9` | 1272 | `usc/dualissue.c` | 3869–3890 |
| `001e31f1` | 1717 | `usc/dualissue.c` | 440–1025 |
| `001e38a6` | 1735 | `usc/dualissue.c` | 2440 |
| `001e3f6d` | 10035 | `usc/dualissue.c` | 92–4315 |
| `001e7025` | 144 | `usc/efo.c` | 677 |
| `001e70b5` | 256 | `usc/efo.c` | 583–596 |
| `001e71b5` | 2241 | `usc/efo.c` | 819–902 |
| `001e7ae8` | 1491 | `usc/efo.c` | 1999–2024 |
| `001e80bb` | 1509 | `usc/efo.c` | 1858–1929 |
| `001e86a0` | 1126 | `usc/efo.c` | 1599 |
| `001e8b06` | 1444 | `usc/efo.c` | 1469 |
| `001e90aa` | 1595 | `usc/efo.c` | 2405–2510 |
| `001e9781` | 1794 | `usc/efo.c` | 1664–1720 |
| `001e9e83` | 430 | `usc/efo.c` | 2563 |
| `001ea031` | 1832 | `usc/efo.c` | 2760–3234 |
| `001ea759` | 416 | `usc/efo.c` | 2705 |
| `001ea8f9` | 504 | `usc/efo.c` | 2618 |
| `001eaaf1` | 406 | `usc/efo.c` | 2900 |
| `001eac87` | 258 | `usc/efo.c` | 3663 |
| `001ead89` | 230 | `usc/efo.c` | 726 |
| `001eaf3b` | 7361 | `usc/efo.c` | 2119–5437 |
| `001ecbfc` | 468 | `usc/efo.c` | 3932–3937 |
| `001ece3d` | 847 | `usc/efo.c` | 3461–3487 |
| `001ed18c` | 1960 | `usc/efo.c` | 3400–4093 |
| `001ed934` | 1696 | `usc/efo.c` | 4116–4278 |
| `001ee103` | 1528 | `usc/efo.c` | 4556–4563 |
| `001ee6fb` | 3059 | `usc/efo.c` | 5620–5875 |
| `001ef2ee` | 10882 | `usc/efo.c` | 2839–6277 |
| `001f2dd5` | 123 | `usc/groupinst.c` | 6020 |
| `001f2e50` | 134 | `usc/groupinst.c` | 3292 |
| `001f2ed6` | 235 | `usc/groupinst.c` | 1381–1410 |
| `001f2fc1` | 3486 | `usc/groupinst.c` | 6163–6292 |
| `001f40d3` | 6803 | `usc/groupinst.c` | 2990–4417 |
| `001f5be1` | 6346 | `usc/groupinst.c` | 1919–2764 |
| `001f74ab` | 8374 | `usc/groupinst.c` | 1197–5765 |
| `001f9d45` | 848 | `usc/hw.c` | 1460–1596 |
| `001fa095` | 63 | `usc/hw.c` | 44 |
| `001fa3ea` | 5061 | `usc/hw.c` | 462 |
| `001fb7af` | 2726 | `usc/hw.c` | 1751–2006 |
| `001fc3b9` | 594 | `usc/icvt_c10.c` | 193–218 |
| `001fd0f6` | 2915 | `usc/icvt_c10.c` | 2846–3143 |
| `001fe67a` | 1474 | `usc/icvt_c10.c` | 647 |
| `001fed6b` | 7415 | `usc/icvt_c10.c` | 472–1463 |
| `00200a62` | 4293 | `usc/icvt_c10.c` | 3579–3609 |
| `00203497` | 9279 | `usc/icvt_c10.c` | 1871–4633 |
| `00206c9d` | 294 | `usc/icvt_core.c` | 2298–2330 |
| `00206dc3` | 438 | `usc/icvt_core.c` | 2384–2393 |
| `00206fcf` | 804 | `usc/icvt_core.c` | 2035–2053 |
| `0020733b` | 494 | `usc/icvt_core.c` | 1842–1860 |
| `00207529` | 1355 | `usc/icvt_core.c` | 130–322 |
| `00207a74` | 3987 | `usc/icvt_core.c` | 2928–3077 |
| `00208cce` | 924 | `usc/icvt_core.c` | 819 |
| `0020906a` | 6918 | `usc/icvt_core.c` | 565–1693 |
| `0020abe1` | 404 | `usc/icvt_f16.c` | 258–266 |
| `0020b56e` | 1133 | `usc/icvt_f16.c` | 2273 |
| `0020b9db` | 1005 | `usc/icvt_f16.c` | 75 |
| `0020bdc8` | 1881 | `usc/icvt_f16.c` | 885–927 |
| `0020d811` | 2290 | `usc/icvt_f16.c` | 614 |
| `0020e103` | 2046 | `usc/icvt_f16.c` | 1495 |
| `0020f60f` | 9009 | `usc/icvt_f16.c` | 1674–3335 |
| `002119ac` | 269 | `usc/icvt_f32.c` | 1176 |
| `00211ab9` | 126 | `usc/icvt_f32.c` | 443 |
| `00211b37` | 278 | `usc/icvt_f32.c` | 54 |
| `00211c4d` | 784 | `usc/icvt_f32.c` | 232–236 |
| `00212b25` | 1564 | `usc/icvt_f32.c` | 840–988 |
| `002137bb` | 925 | `usc/icvt_f32.c` | 516–537 |
| `002149c5` | 1352 | `usc/icvt_f32.c` | 3905 |
| `00214f0d` | 3043 | `usc/icvt_f32.c` | 1246–1368 |
| `00219998` | 9448 | `usc/icvt_f32.c` | 1457–4372 |
| `0021c169` | 719 | `usc/intcvt.c` | 2767–2846 |
| `0021c438` | 398 | `usc/intcvt.c` | 2651 |
| `0021c5c6` | 508 | `usc/intcvt.c` | 3123 |
| `0021c7c2` | 951 | `usc/intcvt.c` | 1394 |
| `0021cb79` | 659 | `usc/intcvt.c` | 2875–3026 |
| `0021ce0c` | 2451 | `usc/intcvt.c` | 1452–1785 |
| `0021d79f` | 418 | `usc/intcvt.c` | 1866–1887 |
| `0021d941` | 351 | `usc/intcvt.c` | 1087 |
| `0021dbd4` | 441 | `usc/intcvt.c` | 507 |
| `0021e267` | 789 | `usc/intcvt.c` | 4438–4502 |
| `0021e57c` | 741 | `usc/intcvt.c` | 710 |
| `0021e861` | 9427 | `usc/intcvt.c` | 275–3867 |
| `00220d34` | 6942 | `usc/intcvt.c` | 4199–4238 |
| `00222852` | 7358 | `usc/intcvt.c` | 1151–4947 |
| `00224a19` | 586 | `usc/iselect.c` | 5897 |
| `00224c63` | 272 | `usc/iselect.c` | 283–291 |
| `00224d73` | 1933 | `usc/iselect.c` | 3354–3600 |
| `00225500` | 609 | `usc/iselect.c` | 5519–5561 |
| `00225761` | 1356 | `usc/iselect.c` | 5597–5724 |
| `00226b6f` | 522 | `usc/iselect.c` | 1165 |
| `00226d79` | 1768 | `usc/iselect.c` | 4583 |
| `00227461` | 702 | `usc/iselect.c` | 4459 |
| `0022771f` | 2442 | `usc/iselect.c` | 4177–4410 |
| `00228393` | 3534 | `usc/iselect.c` | 1664–3142 |
| `0022923e` | 4763 | `usc/iselect.c` | 2033–3968 |
| `0022a4d9` | 10025 | `usc/iselect.c` | 412–1051 |
| `0022cc74` | 1377 | `usc/iselect.c` | 6405–6506 |
| `0022d1d5` | 4955 | `usc/iselect.c` | 44–5412 |
| `0022e980` | 380 | `usc/precovr.c` | 150 |
| `0022eed3` | 4139 | `usc/precovr.c` | 1474–1670 |
| `0022fefe` | 1650 | `usc/precovr.c` | 1255–1768 |
| `00230676` | 143 | `usc/regalloc.c` | 337 |
| `00230776` | 479 | `usc/regalloc.c` | 2311–2325 |
| `00230955` | 437 | `usc/regalloc.c` | 2651 |
| `002310de` | 343 | `usc/regalloc.c` | 1668–1672 |
| `00231235` | 536 | `usc/regalloc.c` | 1703–1723 |
| `002314cd` | 435 | `usc/regalloc.c` | 451–460 |
| `00231680` | 353 | `usc/regalloc.c` | 406–415 |
| `002317e1` | 1044 | `usc/regalloc.c` | 512–700 |
| `00231bf5` | 5172 | `usc/regalloc.c` | 1076–1480 |
| `00233029` | 2183 | `usc/regalloc.c` | 1777–2039 |
| `002338b0` | 6640 | `usc/regalloc.c` | 753–3061 |
| `002353ee` | 139 | `usc/regpack.c` | 863 |
| `00235479` | 414 | `usc/regpack.c` | 345–349 |
| `00235617` | 140 | `usc/regpack.c` | 319–320 |
| `002356a3` | 569 | `usc/regpack.c` | 494 |
| `002359f9` | 460 | `usc/regpack.c` | 1830 |
| `00235bc5` | 141 | `usc/regpack.c` | 554 |
| `00235ca2` | 5981 | `usc/regpack.c` | 1532–2647 |
| `002373ff` | 1892 | `usc/regpack.c` | 56–287 |
| `00237b63` | 8877 | `usc/bitops.h` | 44–1393 |
| `0023a10e` | 1120 | `usc/reorder.c` | 61–168 |
| `0023a56e` | 2119 | `usc/reorder.c` | 605–645 |
| `0023adb5` | 2699 | `usc/reorder.c` | 230–559 |
| `0023bc3f` | 474 | `usc/ssa.c` | 471–491 |
| `0023be19` | 820 | `usc/ssa.c` | 1258–1280 |
| `0023c14d` | 118 | `usc/ssa.c` | 420 |
| `0023c1c3` | 342 | `usc/ssa.c` | 240–258 |
| `0023c319` | 2500 | `usc/ssa.c` | 709–1155 |
| `0023d3fc` | 251 | `usc/asm.c` | 875–907 |
| `0023d4f7` | 341 | `usc/asm.c` | 1819 |
| `0023d64c` | 485 | `usc/asm.c` | 1009–1014 |
| `0023d831` | 10426 | `usc/asm.c` | 57–1306 |
| `0024d45d` | 119 | `useasm/useasm.c` | 1502 |
---

## 2. Driver entry chain

`__driDriverExtensions` is `.data` **0x2bb1bc**, 16 bytes, a NULL-terminated
array of three `__DRIextension*` (layout from
`mesa/src/mesa/drivers/dri/common/dri_util.c`, which the binary matches
exactly):

```
0x2bb1bc [0] -> 0x2b9620   driCoreExtension    "DRI_Core"    v1
0x2bb1c0 [1] -> 0x2b3280   driLegacyExtension  "DRI_Legacy"  v1
0x2bb1c4 [2] -> 0x2b3294   driDRI2Extension    "DRI_DRI2"    v1
0x2bb1c8 [3] -> NULL
```

All three, and the whole `driCoreExtension` body, are open `dri_util.c` code:

```
driCoreExtension @0x2b9620          driLegacyExtension @0x2b3280
  +0x08 createNewScreen   NULL        +0x08 driCreateNewScreen    0x21e0e
  +0x0c driDestroyScreen  0x21f8d     +0x0c driCreateNewDrawable  0x215e2
  +0x10 driGetExtensions  0x213a0     +0x10 driCreateNewContext   0x214e9
  +0x14 driGetConfigAttrib 0x1ec1d
  +0x18 driIndexConfigAttrib 0x1ec67 driDRI2Extension @0x2b3294
  +0x1c createNewDrawable NULL         +0x08 dri2CreateNewScreen   0x21c89
  +0x20 driDestroyDrawable 0x21846     +0x0c dri2CreateNewDrawable 0x216e6
  +0x24 driSwapBuffers    0x21790      +0x10 dri2CreateNewContext  0x215aa
  +0x28 createNewContext  NULL
  +0x2c driCopyContext    0x21396
  +0x30 driDestroyContext 0x21757
  +0x34 driBindContext    0x219fa
  +0x38 driUnbindContext  0x211d1
```

The real hand-off is `driDriverAPI`, `.data.rel.ro` **0x2b9660**, 16 slots
(`struct __DriverAPIRec`, `dri_util.h`). This is the root of the closed code:

| slot | address | region |
|---|---|---|
| `InitScreen` | **0x4be92** | `intel_screen.c` |
| `DestroyScreen` | 0x4be07 | `intel_screen.c` |
| `CreateContext` | **0x4bd92** | `intel_screen.c` |
| `DestroyContext` | 0x483ef | `intel_context.c` |
| `CreateBuffer` | 0x4bb8b | `intel_screen.c` |
| `DestroyBuffer` | 0x4bb65 | `intel_screen.c` |
| `SwapBuffers` | 0x477b3 | `intel_buffers.c` |
| `MakeCurrent` | 0x4825a | `intel_context.c` |
| `UnbindContext` | 0x483d4 | `intel_context.c` |
| `GetSwapInfo` | 0x4baa0 | `intel_screen.c` |
| `WaitForMSC` | 0x20b90 | *open* `common/vblank.c` (`driWaitForMSC32`) |
| `WaitForSBC` | NULL | |
| `SwapBuffersMSC` | NULL | |
| `CopySubBuffer` | 0x47716 | `intel_buffers.c` |
| `GetDrawableMSC` | 0x20d8c | *open* `common/vblank.c` |
| `InitScreen2` | NULL | DRI2 screen init not implemented |

### Context creation

`CreateContext` **0x4bd92** (117 B) checks `psp->…->API version` in
`[0x8108, 0x8109]` and tail-calls the real constructor:

```
  4bd92: CreateContext(glVis, driContextPriv, sharedPrivate)
  4bdb3:   lea -0x8108(%edx),%eax ; cmp $0x1,%eax ; ja  <fprintf "…%d"> ; return 0
  4bdcf:   call 371f0                      <- psbCreateContext
```

**`psbCreateContext` = 0x371f0** (428 B). Its complete body, decoded:

```
 37207  _mesa_calloc(0x141c8)             sizeof(struct psb_context) = 0x141c8
                                          = 82 376 B (GLcontext itself is
                                           0x13a88 = 80 520, computed by
                                           compiling the shipped mtypes.h
                                           with -m32), so the driver's private
                                           tail is 0x13a88..0x141c8 = 1856 B
 3722e  intelInitDriverFunctions(&functions)      0x4902b
 37239  psb ChooseTextureFormat install          0x3bab0   (psb_ta.c)
 37241  psb program-object install               0x397e1   (psb_cb_program.c)
 37249  psb query-object install                 0x250f9   (psb_query.c)
 37251  psb per-context init (takes ctx)         0x2b3d4   (psb_scene_zclear.c)
 37256  zeroes ctx+0x14104 / +0x14108 / +0x1410c
 37290  intelInitContext(ctx, glVis, driCtx, shared, &functions)  0x48592
 3729c  on failure: _mesa_free(ctx); exit(0)
 37339  USC compiler teardown/entry              0x3564d   (psb_use_compiler.c)
 37349  _tnl_allow_vertex_fog                    0xe15dd
 37359  _tnl_allow_pixel_fog                     0xe1625
 37367  psb render-path install                  0x26678   (psb_render.c)
 37381  drirenderbuffer helper                   0x253f1
 373b4  USC compiler init                        0x35624   (psb_use_compiler.c)
```

Immediately after `intelInitContext` returns, the same function publishes the
driver's advertised limits into `ctx->Const`. Offsets confirmed by compiling
the shipped `mtypes.h` with `-m32`:

```
   372ad: movl $0x8,      0x3fc(%edi)   Const.MaxTextureUnits      = 8
   372b7: movl $0x8,      0x3f8(%edi)   Const.MaxTextureImageUnits = 8
   372c1: movl $0x8,      0x3f4(%edi)   Const.MaxTextureCoordUnits = 8
   372cb: movl $0x40800000,0x404(%edi)  Const.MaxTextureLodBias    = 4.0f
   372d5: movl $0xd,      0x3e0(%edi)   Const.MaxTextureLevels     = 13 (4096²)
```

Eight texture units on all three counters is a hard number for the texture and
state tracks: it bounds the sampler-state array in `psb_set_texctrl` and the
texture-coordinate fields in `psb_calculate_vertex_format`.

`&functions` is a 0x2ec-byte stack local (`lea -0x2f8(%ebp),%esi`,
`sub $0x30c,%esp`) — i.e. exactly one `struct dd_function_table`.

**`intelInitContext` = 0x48592** (2713 B) is the second root. It calls
`_mesa_initialize_context` at 0x485ff and then wires up the software stack:
`_swrast_CreateContext` 0x48bc9, `_vbo_CreateContext` 0x48bd4,
`_tnl_CreateContext` 0x48bf4, `_tnl_destroy_pipeline` 0x48bff,
`_tnl_install_pipeline(tnl, 0x2bb2a0)` 0x48c14, `clip_create` 0x48d41,
plus seven calls to `0x4297b` (`psb_vs.c`) and seven to `0x438e1`
(`psb_drmpool.c`).

### Drawable creation

`CreateBuffer` **0x4bb8b** / `DestroyBuffer` 0x4bb65, both `intel_screen.c`.
`0x4bb8b` calls into `drirenderbuffer.c`'s `driNewRenderbuffer` (0x24d7f, open)
at 0x47897 and 0x4814a via the psb wrappers.

---

## 3. `dd_function_table` map

`struct dd_function_table` (`mesa/src/mesa/main/dd.h`) has **187 members**, all
4 bytes on i386 (182 function pointers plus `NeedValidate`,
`CurrentExecPrimitive`, `CurrentSavePrimitive`, `NeedFlush`, `SaveNeedFlush`),
so `offsetof(member) == 4 × declaration index` and `sizeof == 748 == 0x2ec`.
Verified against the binary: `_mesa_init_driver_functions` at 0x14978a does
`_mesa_bzero(functions, 0x2ec)` at 0x1497a0.

`offsetof(GLcontext, Driver)` = **0xf0** (compiled from the shipped
`mtypes.h` with `-m32`). Two of the installers below take a `GLcontext*` and
write `ctx->Driver.X`, hence the `+0xf0` bias; the rest take
`struct dd_function_table*` directly. Which base applies was settled from the
call sites, not guessed: `psbCreateContext` passes `%esi = &functions` to
0x4902b/0x3bab0/0x397e1/0x250f9, while `intelInitContext` passes the context
pointer (the same register it uses for `0x13bf0(%eax)`) to 0x46e21 and 0x4986e.

### 3.1 The installers

| installer | called from | table base | slots |
|---|---|---|---:|
| **0x4902b** `intelInitDriverFunctions` | `psbCreateContext` 0x37231 | `dd*` | 10 |
| 0x4f49e texture funcs | 0x4902b | `dd*` | 23 |
| 0x4ae81 pixel funcs | 0x4902b | `dd*` | 5 |
| 0x4730f buffer funcs | 0x4902b | `dd*` | 3 |
| 0x3bab0 (`psb_ta.c`) | `psbCreateContext` 0x37239 | `dd*` | 1 |
| 0x397e1 (`psb_cb_program.c`) | `psbCreateContext` 0x37241 | `dd*` | 7 |
| 0x250f9 (`psb_query.c`) | `psbCreateContext` 0x37249 | `dd*` | 6 |
| 0x46e21 (`intel_buffer_objects.c`) | `intelInitContext` 0x48cdb | `ctx->Driver` | 7 |
| 0x4986e (`intel_fbo.c` init) | `intelInitContext` 0x48ce6 | `ctx->Driver` | 7 |

`_mesa_init_driver_functions` (0x14978a, open Mesa) fills every other slot with
the software default before 0x4902b overrides.

### 3.2 Slot → address

**68 distinct slots** are overridden by the backend (69 stores; `Clear` is
written twice with the same value).

| slot | `dd` offset | target | installer / notes |
|---|---:|---|---|
| `GetString` | +0x000 | **0x49161** | 0x4902b |
| `UpdateState` | +0x004 | **0x490d0** | 0x4902b — `intelInvalidateState`, 145 B |
| `ResizeBuffers` | +0x00c | 0x498d5 | 0x4986e |
| `Finish` | +0x014 | 0x493d1 | 0x4902b |
| `Flush` | +0x018 | 0x49379 | 0x4902b |
| `Clear` | +0x01c | **0x47f51** | 0x4902b and 0x4730f (505 B, `intel_clears.c`) |
| `Accum` | +0x020 | 0x114b32 | 0x4ae81 → `_swrast_Accum` (open) |
| `DrawPixels` | +0x028 | 0x4b028 | 0x4ae81 |
| `ReadPixels` | +0x02c | 0x4b084 | 0x4ae81 |
| `CopyPixels` | +0x030 | 0x4afd4 | 0x4ae81 |
| `Bitmap` | +0x034 | 0x114ce4 | 0x4ae81 → `_swrast_Bitmap` (open) |
| `ChooseTextureFormat` | +0x038 | **0x3bacc** | 0x3bab0, 1236 B, `psb_ta.c` |
| `TexImage1D` | +0x03c | 0x509ae | 0x4f49e |
| `TexImage2D` | +0x040 | **0x50a2f** | 0x4f49e |
| `TexImage3D` | +0x044 | 0x50aaf | 0x4f49e |
| `TexSubImage1D` | +0x048 | 0x50e4c | 0x4f49e |
| `TexSubImage2D` | +0x04c | 0x50ec6 | 0x4f49e |
| `TexSubImage3D` | +0x050 | 0x50f3e | 0x4f49e |
| `GetTexImage` | +0x054 | 0x501d2 | 0x4f49e |
| `CopyTexImage1D` | +0x058 | 0x4fdd9 | 0x4f49e |
| `CopyTexImage2D` | +0x05c | 0x4fc8b | 0x4f49e |
| `CopyTexSubImage1D` | +0x060 | 0x4fbac | 0x4f49e |
| `CopyTexSubImage2D` | +0x064 | 0x4facc | 0x4f49e |
| `GenerateMipmap` | +0x06c | 0x50be6 | 0x4f49e |
| `CompressedTexImage2D` | +0x078 | 0x5092a | 0x4f49e |
| `GetCompressedTexImage` | +0x08c | 0x5018c | 0x4f49e |
| `NewTextureObject` | +0x098 | 0x4f725 | 0x4f49e |
| `DeleteTexture` | +0x09c | 0x4f6ac | 0x4f49e |
| `NewTextureImage` | +0x0a0 | 0x4f701 | 0x4f49e |
| `FreeTexImageData` | +0x0a4 | 0x4f604 | 0x4f49e |
| `MapTexture` | +0x0a8 | 0x4f682 | 0x4f49e |
| `UnmapTexture` | +0x0ac | 0x4f658 | 0x4f49e |
| `TextureMemCpy` | +0x0b0 | 0x4f59c | 0x4f49e |
| `IsTextureResident` | +0x0b4 | 0x4f494 | 0x4f49e |
| `UpdateTexturePalette` | +0x0c0 | NULL | 0x4f49e (explicitly cleared) |
| `CopyColorTable` | +0x0c4 | 0x11dbdc | 0x4902b → `_swrast_CopyColorTable` |
| `CopyColorSubTable` | +0x0c8 | 0x11dad5 | 0x4902b → `_swrast_…` |
| `CopyConvolutionFilter1D` | +0x0cc | 0x11d9f5 | 0x4902b → `_swrast_…` |
| `CopyConvolutionFilter2D` | +0x0d0 | 0x11d7c4 | 0x4902b → `_swrast_…` |
| `BindProgram` | +0x0d4 | **0x39770** | 0x397e1 (54 B) |
| `NewProgram` | +0x0d8 | **0x399d7** | 0x397e1 (237 B) |
| `DeleteProgram` | +0x0dc | 0x39993 | 0x397e1 (68 B) |
| `ProgramStringNotify` | +0x0e0 | **0x398bc** | 0x397e1 (215 B) |
| `IsProgramNative` | +0x0e8 | 0x397a6 | 0x397e1 (10 B — returns constant) |
| `DrawBuffer` | +0x12c | 0x476f9 | 0x4730f |
| `Enable` | +0x134 | 0x397b0 | 0x397e1 (49 B) |
| `ReadBuffer` | +0x16c | 0x476d4 | 0x4730f |
| `Viewport` | +0x198 | 0x4819a | 0x4902b (192 B) |
| `NewBufferObject` | +0x1e0 | 0x471aa | 0x46e21 |
| `DeleteBuffer` | +0x1e4 | 0x4712f | 0x46e21 |
| `BufferData` | +0x1e8 | **0x47091** | 0x46e21 |
| `BufferSubData` | +0x1ec | 0x47022 | 0x46e21 |
| `GetBufferSubData` | +0x1f0 | 0x46fb3 | 0x46e21 |
| `MapBuffer` | +0x1f4 | 0x46f27 | 0x46e21 |
| `UnmapBuffer` | +0x1f8 | 0x46e88 | 0x46e21 |
| `NewFramebuffer` | +0x1fc | 0x4a32a | 0x4986e |
| `NewRenderbuffer` | +0x200 | 0x49b39 | 0x4986e |
| `BindFramebuffer` | +0x204 | 0x49af4 | 0x4986e |
| `FramebufferRenderbuffer` | +0x208 | 0x49f20 | 0x4986e |
| `RenderTexture` | +0x20c | 0x49bc3 | 0x4986e |
| `FinishRenderTexture` | +0x210 | 0x49988 | 0x4986e |
| `NewQueryObject` | +0x218 | 0x25294 | 0x250f9 |
| `BeginQuery` | +0x220 | 0x25269 | 0x250f9 |
| `EndQuery` | +0x224 | 0x2522f | 0x250f9 |
| `FlushQuery` | +0x228 | 0x251c1 | 0x250f9 |
| `CheckQuery` | +0x22c | 0x251a7 | 0x250f9 |
| `WaitQuery` | +0x230 | 0x25154 | 0x250f9 |
| `UseProgram` | +0x2ac | 0x39888 | 0x397e1 (52 B) |

### 3.3 What is *not* overridden — and why that matters

None of `AlphaFunc`, `BlendColor`, `BlendEquationSeparate`,
`BlendFuncSeparate`, `ClearColor`, `ClearDepth`, `ColorMask`, `CullFace`,
`DepthFunc`, `DepthMask`, `DepthRange`, `Fogfv`, `Hint`, `Lightfv`,
`LineWidth`, `LogicOpcode`, `PolygonMode`, `PolygonOffset`, `Scissor`,
`ShadeModel`, `StencilFuncSeparate`, `StencilMaskSeparate`,
`StencilOpSeparate`, `TexEnv`, `TexGen`, `TexParameter` is installed. I
scanned the entire closed driver region for stores at those offsets against
both possible bases and found none.

This is the classic Intel-DRI state model and it is a load-bearing fact for
the state-model track: **there are no per-state callbacks at all.** Everything
funnels through `UpdateState = 0x490d0` (`intelInvalidateState`), which reads
Mesa's `ctx->NewState` bitfield and sets driver dirty bits; the actual register
emission happens later, in the `psb_state_*.c` group (0x2b5c4–0x2f420) driven
from the draw path. Reproducing GL state in an open driver therefore means
reproducing `0x490d0` plus the six `psb_state_*.c` emitters, not 26 callbacks.

---

## 4. `.rodata` inventory

377 632 bytes. Blocks below are bounded by the next address referenced by any
code or by any `R_386_RELATIVE` GOT slot; "ascii" is the fraction of bytes that
are printable-or-NUL, which separates string pools from binary tables.

### 4.1 Driver-owned (`0x255000`–`0x260a4f`, ≈47 700 B)

| addr | size | what |
|---|---:|---|
| `0025de60` | **9277** | **`__driConfigOptions`** (exported OBJECT). The driver's XML option schema: `<driinfo><section><description lang="en" text="Performance"/>…`. Parsed by `common/xmlconfig.c` at driver init. Directly readable with `objdump -s`. |
| `0025acc0` | ≈11 800 | GL entry-point **name string table**, `"…glDrawBuffers\0glDrawBuffersARB\0glDrawBuffersATI\0…"`. This is the `extension_helper.h` name pool consumed by `driInitExtensions` (call to `_glapi_add_dispatch@plt` at 0x1f3eb). |
| `002551e4` | 332 | binary; 4-byte records `34 00 00 00 / 02 00 00 00 / 58 00 00 00 / 03 00 00 00 …` referenced from 0x1eb7a (open `common/utils.c`) — the `__DRIconfig` attribute-map table. |
| `00255360`,`002553c0`,`00255420`,`00255480` | 4×96 | four parallel 24-entry `GLuint` tables referenced from 0x1ef48 (`driCreateConfigs` in `common/utils.c`) — pixel-format masks. |
| `00256bac` | 1908 | `xmlconfig` cache/type assertion strings. |
| `00257334`–`0025a668` | ≈13 000 | driver `assert()` strings and `__FILE__` names — the map in §1.4 comes from here. |
| `00258628` | 152 | PIC switch jump table for `psb_state_texctrl.c` (0x2d280). Entries are `target − 0x2baff4`. |
| `00258cbc` | 304 | PIC switch jump table for `psb_use_mesa.c` (0x31381) — the GL-op → USSE-emitter dispatch. |
| `0025916c` | 152 | PIC switch jump table for `psb_use_compiler.c` (0x348a5). |
| `002593fc` | 292 | `psb_use_blend.c` strings. |
| `0025a278`,`0025a374`,`0025a400` | 132/100/276 | `psb_bufmgr.c` diagnostics ("Could not find drm buffer", "Overlapping or duplicate dri buffers", "Dri buffer count mismatch: actual: %d vs assumed…"). |
| `002602a4` | 967 | `intel_screen.c` / `intelCreateBuffer` strings. |

There is **no large binary shader or format table in the driver's `.rodata`.**
The USSE/PDS programs are built at run time (see `psb_use*.c`, `psb_ps_*.c`,
`psb_paramblock.c`), not stamped from a `.rodata` template. The only sizeable
driver-owned binary blobs are the four `driCreateConfigs` tables and the switch
jump tables listed above.

### 4.2 Mesa-owned (`0x260a4f`–≈`0x2a6a00`, ≈286 100 B)

| addr | size | what |
|---|---:|---|
| `0027b5e5` | 100 201 | GLSL compiler diagnostics + `slang` symbol strings (`"elems >= 1"`, `"glUniform(type mismatch)"`, …). |
| `00261cd4` | 61 408 | Mesa enum-name / extension-string pool (`_mesa_lookup_enum_by_nr`, `main/*`). |
| `00294064` | 31 900 | **`slang_shader_syn.h` grammar text** — `".syntax translation_unit;\n\nemtcode REVISION 5\n\nemtcode EXTERNAL_…"`, fed to `grammar_load_from_text` (0x102312). |
| `0029c4dc` | 15 724 | **`slang_pp_directives_syn.h` / preprocessor grammar** — `".syntax source;\n\nemtcode ESCAPE_TOKEN 0…"`. |
| `002720da` | 9 566 | `main/hash.c`, `main/context.c` assertion strings. |
| `0027463a` | 8 306 | texture fetch/format diagnostics (`"fetch_null_texel() called!"`, `"Bad palette format in fetch_texel_…"`). |
| `002a0918` | 9 044 | `slang_codegen.c` assertions. |
| `002a2c80` | 4 875 | `prog_print.c` / `nvfragparse.c` strings. |
| `002a601f` | 980 | ARB program state-name strings (`"fragment.position"`, `"fragment.color.primary"`, …). |
| `002a6564` | 1 255 | binary jump/dispatch table for `prog_print.c`. |

### 4.3 USC-owned (≈`0x2a6a00`–`0x2b1320`, ≈43 800 B)

Overwhelmingly assertion strings plus PIC switch tables — the compiler's own
tables are in `.data.rel.ro`, not here.

| addr | size | what |
|---|---:|---|
| `002ab763` | 10 891 | `usc/*` assertion strings (`"psInst->psRepeatGroup != NULL"`, `"uRegNumMax < uMax…"`). |
| `002ae75b` | 6 757 | more `usc/` + `useasm/` assertions and jump tables. |
| `002afb60` | 1 568 | `useasm/useasm.c` PIC switch table (392 entries) — **the USSE opcode → encoder dispatch**, referenced from 0x25309a. |
| `002af5cc` | 1 016 | `usc/asm.c` PIC switch table (254 entries), from 0x243abc. |
| `002af028` | 480 | `usc/asm.c` PIC switch table, from 0x23d831. |
| `002a9dd4`,`002ab4a4`,`002a8e50`,`002ad29c`,`002ab33c` | 300–480 each | per-pass switch tables for `dualissue.c`, `groupinst.c`, `dce.c`, `intcvt.c`, `efo.c`. |
| `002a6f68` | 184 | `usc/usc.c` top-level pass dispatch table (from 0x1c3ba5). |

Every one of these tables stores `target − 0x2baff4`; add 0x2baff4 to decode.

### 4.4 Writable data worth knowing about

| addr | section | what |
|---|---|---|
| `002bb1bc` | `.data` | `__driDriverExtensions` (§2) |
| `002b9620` | `.data.rel.ro` | `driCoreExtension` |
| `002b9660` | `.data.rel.ro` | **`driDriverAPI`** (§2) — the 16-slot driver hook table |
| `002b3280` / `002b3294` | `.data.rel.ro` | `driLegacyExtension` / `driDRI2Extension` |
| `002bb2a0` | `.data` | **psb TNL pipeline stage array**, 11 stages + NULL (§6.3) |
| `002b45a4` | `.data.rel.ro` | psb stage `"Hardware Transforming, Clipping and Lighting"`, `run` = **0x52da0** |
| `002b458c` | `.data.rel.ro` | psb stage `"check state and draw"`, `run` = **0x52fcc** |
| `002b6cc8` | `.data.rel.ro` | 6 088 B USC table, referenced from `usc/usc.c` 0x1c136a |
| `002b93e0` | `.data.rel.ro` | 512 B USC table, referenced from `usc/efo.c` 0x1ef2ee |
| `002ceea0` | `.bss` | large driver-private array (≤18 144 B — that is the gap to the next referenced address, so an upper bound), addressed from 0x2c852 in `psb_state_mteusse.c` |
| `002d3cc0` | `.bss` | ≤1 448 B, addressed from 0x1f351 / 0x1f4b5 (open `common/utils.c`) |

---

## 5. Relationship to `Xpsb.so`

`Xpsb.so` (57 kB, `.text` 0x2540 + 0xa808) is the *X server* side of the same
hardware and has been fully reversed by this project
(`tools/xpsb-open/README.md`, `tools/xpsb-open/disasm/*.md`).

### 5.1 There is no shared code

I ran a windowed byte comparison of `Xpsb.so .text` against `psb_dri.so .text`:

```
window  matches
  24 B    256
  40 B     57
  64 B     37
  96 B      0
```

Every 64-byte match was inspected and all of them are compiler idioms —
runs of `movl $0x0,0x??(%esp)` argument setup (e.g. `Xpsb` 0x55ac inside
`XpsbEmitCopyBlit2D` vs `psb_dri` 0x25cad, byte-identical for 64 bytes and then
divergent). `Xpsb.so .rodata` against `psb_dri.so .text` gives **zero** 16-byte
matches. `Xpsb.so`'s composite/video shader word arrays do not appear anywhere
in `psb_dri.so`.

**Conclusion: no code and no shader blob is shared between the two binaries.**
That is a negative result but a useful one — nobody should go looking for the
`Xpsb` USSE composite shaders inside `psb_dri.so`.

### 5.2 They sit on opposite ends of the XHW protocol

`psb_dri.so` issues exactly two DRM commands, both in `psb_ioctl.c`:

```
0x374f5 (63 B)   drmCommandWriteRead(fd, 0x03, arg, 0x14)
                 = DRM_PSB_SCENE_UNREF, called from psb_scene.c 0x27735

0x37b51 (1615 B) drmCommandWrite(fd, 0x00, arg, 0x90)
                 = DRM_PSB_CMDBUF, sizeof(struct drm_psb_cmdbuf_arg) = 0x90.
                 Retries the ioctl while it returns -EAGAIN (cmp $0xfffffff5).
                 Called from 0x2a39a (psb_scene_zclear.c),
                 0x464e0 and 0x46924 (intel_blit.c).
```

Command numbers per `tools/xpsb-open/xhw-abi.txt`. There is **no**
`DRM_PSB_XHW` (0x02), no `DRM_PSB_XHW_INIT` (0x01), no `DRM_PSB_HW_INFO`
(0x06) anywhere in the binary — the only two `drmCommandWrite*` call sites in
the whole 2.8 MB image are the two above.

So the architecture is: `psb_dri.so` builds command buffers and submits them
with `DRM_PSB_CMDBUF`; the kernel then calls *out* over XHW to `Xpsb.so`,
which does scene sizing (`PSB_XHW_SCENE_INFO`), TA memory sizing
(`PSB_XHW_TA_MEM_INFO`), raster firing (`PSB_XHW_SCENE_BIND_FIRE`,
`PSB_XHW_FIRE_RASTER`) and OOM handling (`PSB_XHW_OOM`). The routines already
reversed in `tools/xpsb-open/disasm/Xpsb_scene_info.s`,
`Xpsb_ta_mem_info.s`, `Xpsb_scene_switch_fire.s`, `Xpsb_oom_abort.s`,
`Xpsb_closed_kick.s` therefore have **no counterpart in `psb_dri.so`** and
never will — that work stays valid and stays where it is.

What *is* duplicated is the concept layer, in different code:
`psb_scene.c` / `psb_scene_bufs.c` / `psb_scene_heap.c` / `psb_scene_state.c` /
`psb_scene_terminate.c` (0x27143–0x2a804) mirror `Xpsb`'s scene bookkeeping,
`psb_paramblock.c` (0x38bd3) mirrors `XpsbFlushParamblock`
(`tools/xpsb-open/disasm/paramblock.md`), and `psb_ps_clear.c`/`psb_ps_copy.c`/
`psb_ps_primary.c`/`psb_ps_secondary.c` mirror `Xpsb_emit_pixel_shader`
(`tools/xpsb-open/disasm/emit-pixel-shader.md`). Those documents remain the
best available Rosetta stone for reading the psb equivalents, because the data
structures they build go to the same hardware — but do not expect
instruction-level correspondence.

---

## 6. What this means for the other tracks

### 6.1 State model

Start at **`UpdateState` = 0x490d0** (`intelInvalidateState`, 145 B). That is
the *only* state entry point — see §3.3; there are no per-state `dd` callbacks
at all. From there:

* dirty-bit consumers, `0x2b574`–`0x2f317`, 15 KB total — small enough to read
  completely, and now mostly named:
  * `psb_state_clip.c` `0x2b574`–`0x2bce9`: `translate_fill` 0x2b574,
    `get_offset_flag` 0x2b5e7.
  * `psb_state_mteusse.c` `0x2bce9`–`0x2c610`: `psb_translate_stencil_func`
    0x2bce9, `psb_translate_stencil_op` 0x2bd7f,
    **`psb_translate_isp_prim` 0x2bfdf** (1585 B).
  * **`psb_state_fragprog.c` `0x2c610`–`0x2d2f9`** (3305 B) — the fragment
    program and blend-key machinery, and the shader-cache key builder
    **`build_ckey` 0x2c852** (958 B). Eight entry points: 0x2c610, 0x2c852,
    0x2cc10, 0x2cca3, 0x2d015, 0x2d124, 0x2d1a8, 0x2d280. See §1.4a — this
    file has a single assert site and was recovered by the string-set sweep,
    so read §1.4a before trusting the internal function split.
  * `psb_state_texctrl.c` `0x2d2f9`–`0x2daad`: **`psb_set_texctrl` 0x2d2f9**
    (1607 B), switch table `.rodata` 0x258628 (used from 0x2d280).
  * `psb_state_vertex.c` `0x2daad`–`0x2e864`:
    **`psb_calculate_vertex_format` 0x2daad** (3199 B — the single biggest
    state routine).
  * `psb_state_vertprog.c` `0x2e864`–`0x2f317`: `position_invariant` 0x2e864
    (1215 B).
* the state block that gets emitted: `psb_scene_state.c` 0x287ff —
  **`emit_mte_state` 0x287ff (2048 B)**, `psb_diff_mte_states` 0x28fff (594 B),
  `emit_input_const_state` 0x29385 (2559 B). This trio is the state model's
  hardware-facing half and is where the register encoding actually lives.
* the ring writer: `psb_outbuf.c` 0x382ce (`psb_outbuf_set_reservation`
  0x3838b, `psb_outbuf_release_reservation` 0x382ce, `psb_outbuf_alloc_named`
  0x38762, `psb_outbuf_reset` 0x3865f, `psb_outbuf_release` 0x384ab,
  `psb_outbuf_unmap` 0x385ed) and `psb_paramblock.c`
  (**`psb_emit_vprects_paramblock` 0x38a9b**, 1861 B).
* `.bss` 0x2ceea0 (≤18 144 B) is addressed from `psb_state_mteusse.c` 0x2c852
  and is the largest driver-private state array in the image.
* `GLcontext` is 0x13a88; `struct psb_context` is 0x141c8 (from the
  `_mesa_calloc` at 0x37207), so the driver's private area is
  0x13a88–0x141c8 = 1856 bytes. Fields seen in the disassembly:
  0x13acc, 0x13af0 (dirty mask, `orl $0x4` at 0x48fc2), 0x13bd4, 0x13be0–0x13bf0,
  0x13704, 0x14104–0x1410c.

### 6.2 Shader compiler

Two doors, and they are very different sizes:

* the **Mesa-facing** door, 12 KB: `ProgramStringNotify` = **0x398bc** (215 B)
  and its siblings in `psb_cb_program.c` (`psbInitFragProgFuncs` 0x397e1 is the
  installer itself, `psbNewProgram` 0x399d7, `BindProgram` 0x39770,
  `UseProgram` 0x39888, `Enable` 0x397b0, `IsProgramNative` 0x397a6,
  `DeleteProgram` 0x39993).
* the **translation layer**, Mesa `struct gl_program` → USC "UniFlex" input IR,
  all named: `psb_use_mesa.c` 0x31145 (`getSetUFLabel` 0x31145,
  `convert_mesa_uf_swizzle` 0x311b6, **`compopToUF` 0x31381**, 7551 B — the
  opcode translator, with its switch table at `.rodata` 0x258cbc);
  `psb_use_mesa_fp.c` 0x33257 (`mesaFPSrcToUF` 0x33257, `mesaToUFTexDims`
  0x33490, `mesaFPAddShadowDepthComp` 0x33bd6);
  `psb_use_mesa_vp.c` 0x34269 (`psbSetupProgStateVP` 0x34269,
  `mesaVPDestToUF` 0x3435d, **`translateMesatoUniflexVP` 0x3441e**,
  `mesaVPSrcToUF` 0x34613).
* the **USSE emitter primitives**: `psb_use.c` 0x2fabd — `use_next_inst`
  0x2fabd, `src12_bank` 0x30466, `dst_bank` 0x304d9, `src0_bank` 0x30549,
  `spred` 0x305a1, `src0_bank_ext` 0x30624, `use_pcoeff` 0x30a09,
  `dst_bank_ext` 0x30cb1, `use_end_phase` 0x30e22, plus `use_set_rcnt`
  (`psb_use.h:169`), which has **no out-of-line copy** — see the correction
  below. These functions *are* the USSE instruction
  word encoder as the driver sees it — far smaller than USC's own encoder and
  the right place to start on the ISA.
* the fixed-function fragment path: `psb_use_blend.c` — `setDstReg` 0x36002,
  `translateblendeqsop2` 0x3631b, `translateblendeqsop3` 0x36487,
  **`psbGenerateBlendCode` 0x364ed** (2591 B). Its cache key comes from
  **`build_ckey` 0x2c852** in `psb_state_fragprog.c` (§1.4a) — that function
  is the join between the state model and the shader cache, so both tracks
  need it.
* the **USC** door: `psb_use_compiler.c` 0x348a5 —
  `psb_translate_texform_uf` 0x348a5, **`psbCompileVPProgusc` 0x34ce4**,
  **`psbCompileProgusc` 0x3503d**; the two entry points called directly from
  `psbCreateContext` are 0x35624 and 0x3564d (compiler init / teardown).
  Behind it sits the whole 619 790-byte `0x1bdaca`–`0x254fd8` compiler,
  mapped file-by-file in §1.6 and function-by-function in §1.8.

Practical advice from the map: the useful surface is small. `usc/usc.c`
(0x1bed39, 23 functions) is the pass driver, `usc/asm.c` (0x23d3fc, 65 KB —
of which `0x23d831` alone is 10 426 B) plus
`useasm/useasm.c` (0x24d45d, 31 KB) are the encoder, and the encoder's
opcode dispatch table is `.rodata` **0x2afb60** (392 entries,
`target − 0x2baff4`). Reading the encoder and its table gives the USSE
instruction encoding without touching the 500 KB of optimiser in between.

### 6.3 Vertex pipeline

Start at the **TNL stage array, `.data` 0x2bb2a0**, installed by
`_tnl_install_pipeline` at 0x48c14. Eleven stages:

```
 [0] 0x2b45a4  "Hardware Transforming, Clipping and Lighting"  run = 0x52da0  (psb)
 [1] 0x2b5128  "modelview/project/cliptest/divide"                            (Mesa)
 [2] 0x2b5154  "EXT_cull_vertex"                                              (Mesa)
 [3] 0x2b519c  "normal transform"                    run = 0xf1904            (Mesa)
 [4] 0x2b5184  "lighting"                            run = 0xebbb0            (Mesa)
 [5] 0x2b516c  "build fog coordinates"                                        (Mesa)
 [6] 0x2b50d0  "texgen"                              run = 0xea081            (Mesa)
 [7] 0x2b5110  "texture transform"                                            (Mesa)
 [8] 0x2b51b4  "point size attenuation"                                       (Mesa)
 [9] 0x2b50a0  "vertex-program"                      run = 0xe30f7            (Mesa)
[10] 0x2b458c  "check state and draw"                run = 0x52fcc  (psb)
[11] NULL
```

(stage layout: `name`+0, `privatePtr`+4, `create`+8, `destroy`+12,
`validate`+16, `run`+20 — from `mesa/src/mesa/tnl/t_context.h`.)

So the two psb stages are **0x52da0** (556 B, hardware T&L bypass) and
**0x52fcc** (372 B, the draw kick), both installed by 0x47b48 and both living
in the `intel_metaops.c`/`intel_swrast.c` neighbourhood. From there:

* vertex-buffer building, named: `psb_vb.c` 0x3f382 — `psb_vbm_release_vb`
  0x3f382, `psb_vbm_unmap` 0x3f492, `psb_vbm_reset` 0x3f505,
  **`psb_vbm_alloc_vb` 0x3f610**.
* the render front end, `psb_render.c` 0x267e2, fully named and the single
  most useful group for this track: **`pbr_start_render` 0x26dbd** (546 B),
  **`pbr_draw_indexed_prim` 0x26896** (377 B), `pbr_set_prim` 0x26aa1,
  `pbr_allocate_vb` 0x26b5c, `pbr_allocate_vertices` 0x26c9f,
  `pbr_release_vertices` 0x267e2, `pbr_destroy_context` 0x26fdf. The installer
  that wires these into the driver is 0x26678, called from `psbCreateContext`
  at 0x37367.
* the software fallback with the same shape — useful as a cross-check —
  is `intel_swrast.c`: `swrender_draw_indexed_prim` 0x537eb (1006 B),
  `swrender_draw_prim` 0x53bd9 (905 B), `swrender_allocate_vertices` 0x53f62.
* the primitive submission chain: `psb_scene_draw.c` —
  **`psb_scene_draw_elements` 0x27fa0** (784 B) and `psb_scene_flush_prim`
  0x27f03; and `psb_ta.c` — `psb_validate_index_count` 0x3b430,
  `psb_ta_input_state` 0x3b606, `psb_ta_state` 0x3b73b,
  **`psb_ta_index_list` 0x3b890**.
* `psb_vs.c` 0x4252d: **`upload_vs_pds_primary_hw` 0x4252d** (1043 B) — the
  vertex-shader PDS program upload. `psb_vs.c` code at 0x4297b is called seven
  times from `intelInitContext`, so the file also carries per-context
  vertex-format setup.
* `_tnl_draw_prims` is called from 0x4901e, inside the function ending at
  0x4902a (immediately before `intelInitDriverFunctions`) — that is the
  psb `RunPipeline`/`DrawPrims` hook.
* vertex state: **`psb_calculate_vertex_format` 0x2daad** (3199 B) and
  `position_invariant` 0x2e864 (1215 B, `psb_state_vertprog.c`).
* `clip_create` at 0x48d41 → `clip/clip_context.c` (open, 0xdcc2c) — the
  driver reuses Mesa's clipper.

### 6.4 Textures

Start at **installer 0x4f49e** (23 slots, §3.2). Everything it installs is in
`0x4f320`–`0x50fbf`. Then:

* format choice: `ChooseTextureFormat` = **0x3bacc** (1236 B, `psb_ta.c`) —
  called from **`intelTexImage` 0x50216** (1812 B, `intel_tex_image.c`).
* layout / tiling: **`psb_miptree_layout` 0x3bfae** (1386 B,
  `psb_tex_layout.c`) and **`psb_twiddle_texture` 0x3d96d** (6647 B,
  `psb_twiddling.c` — one function, the whole swizzle/twiddle implementation).
* mipmap trees and regions, named: `intel_miptree_set_image_offset` 0x4a96d,
  `intel_miptree_set_level_info` 0x4aa21, `intel_miptree_from_surface`
  0x4aaf6, `choose_hwtex_target` 0x4aca5; `intel_region_reference` 0x4b104,
  `intel_region_release` 0x4b195, `intel_region_unmap` 0x4b541.
* upload/validate: `intel_get_tex_image` 0x50059,
  **`intel_finalize_mipmap_tree` 0x51136** (1706 B, called from
  `intelInitContext` 0x48d07 via 0x51830).
* texture *sampler* state, which is separate: **`psb_set_texctrl` 0x2d2f9**
  (1607 B), with its switch table at `.rodata` 0x258628.
* the texture-fetch shader side: `psb_ps_texreplace` is
  **`psb_emit_ps_texreplace` 0x39c5c** (580 B, `psb_ps_copy.c`), and the
  general path is **`psb_emit_ps_primary_compiled` 0x25970** (2756 B,
  `psb_ps_primary.c`) plus **`emit_saconsts` 0x39ea0** (2444 B,
  `psb_ps_secondary.c` — the secondary-attribute constant DMA).
* the span/readback path is `common/spantmp2.h` instantiated at
  0x4d4a6–0x500e3 (11 325 B) — that template *is* shipped in
  `mesa/src/mesa/drivers/dri/common/spantmp2.h`, so those 11 KB can be
  recovered by reading the header rather than the disassembly.

### 6.5 Scene management

Start at **`Clear` = 0x47f51** (505 B) and the two DRM entry points:
**0x37b51** (`DRM_PSB_CMDBUF`, 1615 B) and 0x374f5 (`DRM_PSB_SCENE_UNREF`).
Everything else hangs off those:

* scene lifetime, named: **`psb_scene_create` 0x27060** (1600 B — its 0x27a1e
  neighbour is called from `intelInitContext` 0x48a5a, and 0x27735 issues
  `SCENE_UNREF`), `psb_scene_bufs_reset` 0x2794b,
  **`psb_scene_draw_elements` 0x27fa0**, `psb_scene_flush_prim` 0x27f03,
  `psb_scene_new_heap` 0x28301, **`psb_scene_preterminate` 0x2a57b** (537 B),
  **`psb_scene_zclear` 0x2a794** (988 B, submits a command buffer at 0x2a39a),
  `psb_scene_result_value` 0x25680, `psb_scene_result_ready` 0x25733.
* scene *state* emission: **`emit_mte_state` 0x287ff** (2048 B),
  `psb_diff_mte_states` 0x28fff, **`emit_input_const_state` 0x29385** (2559 B).
* TA (tile accelerator) setup: `psb_validate_index_count` 0x3b430,
  `psb_ta_input_state` 0x3b606, `psb_ta_state` 0x3b73b,
  **`psb_ta_index_list` 0x3b890**.
* command-buffer emission and relocations: `psb_outbuf.c` 0x382ce (6 named
  functions, listed in §6.1), `psb_paramblock.c`
  **`psb_emit_vprects_paramblock` 0x38a9b**, and the relocation emitters in
  `psb_ioctl.c`: `psbSetUSEOffsRelocation` 0x37621,
  `psbSetUSERegRelocation` 0x3773b, `psbSetOffsetRelocation` 0x37854.
* buffer management: `psb_bufmgr.c` 0x43d8c — `driBOFlags` 0x43d8c,
  `driBOPoolOffset` 0x43efe, `driBOMap` 0x43ffe, **`driBOData` 0x44c90**
  (1047 B), `driBOKernel` 0x4521d; all the `drmBO*` calls are here
  (create 0x42a83/0x43773, map 0x42ace/0x4387e, unmap 0x42b0e/0x43826,
  setStatus 0x434cd, waitIdle 0x436b4, reference 0x43654,
  unreference 0x42ae4/0x42dfc/0x4357c/0x435f0). Pools: `pool_offset` 0x43052
  (`psb_batchpool.c`) and `pool_offset` 0x4379a (`psb_drmpool.c`, whose
  0x438e1 is called seven times from `intelInitContext`).
* fences: 0x440e6 (`drmFenceWait`), 0x44154 (`drmFenceUnreference`),
  0x45312 (`drmFenceSignaled`) — all in `psb_bufmgr.c`.
* present: **`intelCopyBuffer` 0x3aa2a** (1787 B) and
  **`psb_emit_cmd_buffer` 0x3b125** (779 B) in `psb_swapbuffers.c`;
  DRI `SwapBuffers` 0x477b3, `CopySubBuffer` 0x47716, `intelWindowMoved`
  0x47897; vblank via open `common/vblank.c` (`drmWaitVBlank` at 0x20c42,
  0x20d38, 0x20dda, 0x20e0c, 0x20e4f).
* blits and clears: `intelEmitFillBlit` 0x464a4 (an `assert(0)` stub; 0x4626c as
  given here previously is the hardware TCL entry), `intelEmitCopyBlit2D`
  0x464e0, `intel_clear_surface` 0x47a12,
  `psb_setup_render_background_object` 0x2f317,
  **`psb_emit_ps_clear` 0x39ac4**.
* locking: `intel_lock.c` 0x51b05 (`drmGetLock` 0x489ff/0x51b65,
  `drmUnlock` 0x48a49/0x51ab0).

### 6.6 The three addresses to start from

If you only take three numbers out of this document:

1. **0x371f0** — `psbCreateContext`. 428 bytes, and its 13 calls are the
   complete table of contents of the driver's initialisation.
2. **0x2b9660** — `driDriverAPI`. 16 slots; the outside world can only enter
   the closed code through these plus `__driDriverExtensions`.
3. **0x490d0** — `intelInvalidateState`, the single `UpdateState` hook, and
   with it the whole state model, because §3.3 shows nothing else is hooked.

And one method, which matters more than any address: **the binary is
de-stripped.** §1.7 and §1.8 attribute 330 of the closed backend's functions
and name 126 of them. Before
disassembling anything, look the address up there — and if the function you
land on has no name, the file and line range in §1.6/§1.8 still tell you which
translation unit and roughly where in it you are.

---

## 7. Summary numbers

```
.text total                  2 319 800 B
  open  (Mesa 7.4 + DRI common)  1 507 758 B   65.0 %
  closed                           812 042 B   35.0 %   <- the remaining work
        psb_*/intel_* driver       192 252 B    8.3 %   ~60 source files
        usc/* + useasm            619 790 B   26.7 %   27 source files

.rodata total                  377 632 B
  driver-owned                ≈  47 700 B  (9 277 of which is __driConfigOptions)
  Mesa                        ≈ 286 100 B
  USC/useasm                  ≈  43 800 B

dd_function_table slots overridden by the backend:   68
exported symbols inside either closed region:         0
code shared with Xpsb.so:                             none

de-stripping (assert() left enabled in this release build):
  __assert_fail sites decoded            844 / 844
  USC abort-helper sites decoded         861 / 861
  .rodata *.c/*.h strings, all with >=1 decoded site   158 / 158
  closed-region functions attributed     330   (125 driver + 205 USC)
  closed-region functions NAMED          126   (all 125 driver functions plus
                                                useasm's EncodeUnusedSource;
                                                USC's own helper carries no
                                                function name)
  closed source files located             82   (56 driver + 26 USC/useasm)
  closed bytes inside an attributed fn  ~506 000  (62 % of the closed code)
```
