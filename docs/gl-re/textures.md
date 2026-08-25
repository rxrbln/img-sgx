# Texturing on SGX535 / Poulsbo — full reversing notes

Copyright (C) 2026 Rene Rebe <rene@exactco.de>

Target: `upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/dri/psb_dri.so`
(i386, local symbols stripped, `.text` VMA == file offset). Every address below is
a VMA in that file unless it is prefixed `Xpsb:`, in which case it refers to
`Xpsb.so` and the addresses used in `tools/xpsb-open/disasm/emit-pixel-shader.md`.

The blob is Mesa 7.4 plus a closed backend derived from the **i915 DRI driver**.
That is not a guess: the assert strings carry the original identifiers —
`intelObj->mt`, `intelObj->pitchOverride`, `intel_finalize_mipmap_tree`,
`copy_image_data_to_tree`, `intel_mipmap_tree.c`, `intel_tex_validate.c`. The
PowerVR-specific parts live in three files whose names are also in `.rodata`:

| file | `.rodata` | what is in it |
| --- | --- | --- |
| `psb_state_texctrl.c` | 0x2585a0 | `psb_set_texctrl` 0x2d2f9, `translate_tex_format` (inlined) |
| `psb_tex_layout.c` | 0x259c43 | `psb_miptree_layout` 0x3bfae, `psbChooseTextureFormat` 0x3bacc |
| `psb_twiddling.c` | 0x259cac | `psb_twiddle_texture` 0x3d96d, the two de-swizzle helpers |
| `psb_use_compiler.c` | 0x2590e2 | `psb_translate_texform_uf` 0x348a5, the shader-side format description (§2.3) |

The assert-string sweep of 0x2450000..0x2470000 that produced that list found no
other texture module. Everything else texture-shaped in the binary is **open Mesa
code compiled in**, not closed backend, and must not be re-reversed:
`_mesa_texstore_*`, `_mesa_texformat_*`, `fetch_ext_rgba_dxt*`,
`_mesa_generate_mipmap`, `_mesa_choose_tex_format`, `_mesa_alloc_texmemory`, and
the DRI common `drirenderbuffer.c` / `driAllocateTexture` texture-heap code
(assert strings at 0x2571e0 / 0x256a91). Mesa 7.4 source for all of it is
shipped at `upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/mesa/`.

Everything below comes from disassembly of those functions, from
`objdump -s -j .rodata`, from the shipped Mesa 7.4 headers in
`upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/mesa/`, and from
cross-checks against `Xpsb.so`. Inference is marked as such and says what would
settle it.

---

## 0. Executive summary

- **Textures are linear *or* twiddled, and the hardware supports both.** Which
  one is used is a *driver policy decision*, not a hardware requirement — see §5.
  Twiddled is Morton order with **y in the even bit positions and x in the odd
  ones**, and the odd bits of the longer axis appended above the interleave.
- The size/target word carries a 3-bit field the binary itself names
  **`hwtextype`** (assert string `mt->hwtextype != (3 << 29)`, 0x2606b4). It
  selects both the target class *and* the surface layout.
- **Mip levels are packed contiguously with no per-level padding**, at
  `offset(n) = cpp * sum(w_i * h_i)` over the power-of-two level dimensions. The
  hardware derives level offsets itself; there is exactly one address.
- Word 0 bits 26:21, previously recorded as "always set", are the **LOD bias**
  field: 6 bits, step 1/8, range −3.875 … +4.0, code 31 = bias 0.
- Word 0 bits 16:14 are **anisotropy**, 0/2x/4x/8x/16x. `MaxTextureMaxAnisotropy`
  is set to 16.0 at 0x48b61.
- The full format table is 13 hardware codes, including **DXT1/3/5 sampled
  natively by hardware** (codes 0x14/0x15/0x16) — DXT is *not* decompressed in
  software; the S3TC extension is simply not advertised by default.
- Upload is **pure CPU**: Mesa's `_mesa_texstore_*` writes straight into the
  mapped GPU linear surface where possible, `memcpy` otherwise. The 2D blit
  engine is never involved for `glTexImage2D` / `glTexSubImage2D`.
- The hardware texture state a sample instruction consumes is **3 dwords**
  (`assert(uf_hw.uTextureStateSize == 3)`). Numeric unpacking is done by the TAG;
  only the **channel swizzle** is baked into the fragment program, via a second
  per-format table, `psb_translate_texform_uf` (§2.2) — which is the direct code
  proof of what the capture track could only infer behaviourally.

---

## 1. `psb_set_texctrl` — the descriptor builder

`psb_set_texctrl` at **0x2d2f9**, ends 0x2d93b. Its own assert strings name it
(`.rodata` 0x2586c0, used at 0x2d602). Signature `psb_set_texctrl(struct
psb_context *ctx)`. It loops **units 0..7** (`cmpl $0x8,-0x44(%ebp)` at 0x2d92a)
and builds a **four-dword, 16-byte descriptor per unit**:

```
ctx + 0x13d80 + unit*0x10   dword0 = sampler word   (w0)
                     +0x04  dword1 = format/size word (w1)
                     +0x08  dword2 = extra offset (0 for ordinary textures)
                     +0x0c  dword3 = the intel_region's DRM BO pointer
```

and mirrors the same 16 bytes at `ctx + 0x13fe4 + unit*0x10` (0x2d8e3..0x2d91c).
Both copies are compared with `repz cmpsb` first and only rewritten on change;
a change sets `ctx->dirty |= 0x00400000` (0x2d8cd).

`GL-IMPLEMENTATION.md` reports the *heap* layout as stride 8 (two dwords) per
unit with the addresses in a separate list at heap+0x360. That is the emitted
form; the driver-internal form is 16 bytes. **No contradiction** — the emitter at
0x2d015 walks 16 slots of 0x10 bytes and splits them, and the address becomes a
relocation.

**Three of the four dwords are real hardware state.** The USSE compiler reports
how much texture state a sample instruction consumes, and the driver asserts on
it twice:

```
assert(uf_hw.uTextureStateSize == 3);   /* psb_use_compiler.c:393, at 0x3529f
                                           psb_use_compiler.c:594, at 0x34e88 */
```

(assertion string `.rodata` 0x259112, file 0x2590e2). So the hardware texture
state is `{ w0, w1, address }` — exactly the 2 + 1 split the heap layout shows —
and `dword2` is a fourth slot the driver keeps for the texture-from-pixmap case
only (it holds `intelObj->0x1f8` there and 0 everywhere else, 0x2d687/0x2d7a0).

Note the emitter loop bound is **16**, not 8 (`cmp $0x10,%ecx` at 0x2d0e7),
guarded per slot by `fp->SamplersUsed`-style test `cmpl $0x0,0x124(%eax,%ecx,4)`.
`ctx->Const.MaxTextureImageUnits` is nevertheless forced to 8 (§8). *Inference:*
the hardware TAG has at least 16 sampler slots and the driver only exposes 8.
What would settle it: a fragment program using sampler 8..15 through
`glProgramString` — but `psb_set_texctrl` would never fill those descriptors, so
this cannot be reached from this driver.

### 1.1 Object and image field offsets used

`gl_texture_object` (Mesa 7.4, `sizeof == 0x1e0`):

```
0x20 Target      0x3c WrapS   0x40 WrapT   0x44 WrapR
0x48 MinFilter   0x4c MagFilter   0x54 MaxLod   0x58 LodBias   0x64 MaxAnisotropy
0xa0 Image[face][level]   — stride 4 per level, 48 per face  => MAX_TEXTURE_LEVELS = 12
0x60 _MaxLevel
```

`intel_texture_object` extends it:

```
0x1e0 firstLevel   0x1e4 lastLevel   0x1e8 mt   0x1ec imageOverride (bool)
0x1f4/0x1f8 override BO/offset   0x1fc depthOverride   0x200 pitchOverride
```

`gl_texture_image`: `0x0c Width  0x10 Height  0x24 WidthLog2  0x28 HeightLog2
0x2c DepthLog2  0x44 TexFormat  0x5c RowStride  0x64 Data  0x6c Level  0x70 Face
0x74 intelImage->mt`.

The 48-byte face stride at 0x51466 (`lea (%edi,%edi,2),%eax` then
`0x28(%edx,%eax,4)`) pins `MAX_TEXTURE_LEVELS = 12` in the built Mesa, which
matches the shipped `mesa/src/mesa/main/config.h:104`. See §8 for the
contradiction this creates with the driver's own `MaxTextureLevels = 13`.

### 1.2 Word 0 — sampler state

Built at 0x2d373..0x2d58f. In C:

```c
w0 = 0;                                                  /* memset, 0x2d389 */

/* --- LOD bias, 0x2d38e .. 0x2d48d ------------------------------------- */
float bias = tObj->LodBias + texUnit->LodBias;           /* 0x2d38e/0x2d391 */
int   lodbiasi;
if (bias < -3.875f)      lodbiasi = 0;                   /* 0x2d39c/0x2d3a5 */
else {
        if (bias > 4.0f) bias = 4.0f;                    /* 0x2d3a7/0x2d3b4 */
        lodbiasi = (int)((bias + 3.875f) * 8.0f);        /* 0x2d3ba/0x2d3c0 */
        assert(lodbiasi <= 0x3f);                        /* 0x2d3df, str 0x2585b4 */
}

/* --- min filter / max LOD, 0x2d419 .. 0x2d4d9 -------------------------- */
int maxlod = intelObj->lastLevel - intelObj->firstLevel; /* 0x2d410 */
switch (tObj->MinFilter) {
case GL_NEAREST:                w0 |= 0x03fe0000;              break; /* 0x2d462 */
case GL_LINEAR:                 w0 |= 0x03fe0400;              break; /* 0x2d472 */
case GL_NEAREST_MIPMAP_NEAREST: w0 |= (lodbiasi<<21)|(maxlod<<17);          break; /* 0x2d482 */
case GL_LINEAR_MIPMAP_NEAREST:  w0 |= (lodbiasi<<21)|(maxlod<<17)|0x0400;   break; /* 0x2d494 */
case GL_NEAREST_MIPMAP_LINEAR:  w0 |= (lodbiasi<<21)|(maxlod<<17)|0x0200;   break; /* 0x2d4a9 */
case GL_LINEAR_MIPMAP_LINEAR:   w0 |= (lodbiasi<<21)|(maxlod<<17)|0x0600;   break; /* 0x2d4c3 */
}

/* --- anisotropy, 0x2d4dc .. 0x2d544 ------------------------------------ */
if (tObj->MaxAnisotropy > 1.0f) {
        w0 &= ~0x0c00;  w0 |= 0x2800;             /* min=2, mag=2 => "aniso" */
        if      (tObj->MaxAnisotropy <= 2.0f) w0 |= 0x00004000;
        else if (tObj->MaxAnisotropy <= 4.0f) w0 |= 0x00008000;
        else if (tObj->MaxAnisotropy <= 8.0f) w0 |= 0x0000c000;
        else                                  w0 |= 0x00010000;
}

/* --- mag filter, 0x2d546 ---------------------------------------------- */
if (tObj->MagFilter == GL_LINEAR) w0 |= 0x1000;          /* 0x2d557 */

/* --- wrap, 0x2d55e .. 0x2d58f ----------------------------------------- */
w0 |= translate_wrap(tObj->WrapS) << 6;                  /* 0x2d581 */
w0 |= translate_wrap(tObj->WrapT) << 3;                  /* 0x2d586 */
w0 |= translate_wrap(tObj->WrapR);                       /* 0x2d57b */
```

**Bit map of word 0**

| bits | field | values |
| --- | --- | --- |
| 2:0 | R wrap | see table below |
| 5:3 | **T wrap** | " |
| 8:6 | **S wrap** | " |
| 9 | interpolate between mip levels (trilinear) | |
| 11:10 | MIN filter | 0 nearest, 1 linear, **2 anisotropic** |
| 13:12 | MAG filter | 0 nearest, 1 linear, **2 anisotropic** |
| 16:14 | anisotropy ratio | 0 off, 1 = 2x, 2 = 4x, 3 = 8x, 4 = 16x |
| 20:17 | max LOD = `lastLevel - firstLevel` (0xf when not mipmapping) | |
| 26:21 | **LOD bias**, `bias = (code - 31)/8`, range −3.875 … +4.0 | |
| 30 | set for 8-bit surfaces by `Xpsb.so` only — never set by `psb_dri.so` | |
| 1, 27-29, 31 | never set by either driver — unknown | |

`translate_wrap` is the small function at **0x2d280**:

| GL enum | code |
| --- | --- |
| `GL_REPEAT` (0x2901) and anything unlisted | **0** |
| `GL_MIRRORED_REPEAT` (0x8370) | **1** |
| `GL_CLAMP` (0x2900), `GL_CLAMP_TO_EDGE` (0x812f), `GL_CLAMP_TO_BORDER` (0x812d) | **2** |
| `GL_MIRROR_CLAMP_EXT` (0x8742), `GL_MIRROR_CLAMP_TO_EDGE_EXT` (0x8743), `GL_MIRROR_CLAMP_TO_BORDER_EXT` (0x8912) | **3** |

**Border colour is not implemented.** `gl_texture_object::BorderColor` is never
read anywhere in `psb_set_texctrl`, and `GL_CLAMP_TO_BORDER` is silently folded
onto code 2 = clamp-to-edge. `GL_ARB_texture_border_clamp` *is* in the advertised
extension list (0x2b3468), so this is a conformance hole in the closed driver,
not a hardware statement. Whether the hardware has a border colour register is
**not determined**; nothing in either binary writes one.

**Contradictions to flag, loudly:**

1. `GL-IMPLEMENTATION.md` — *"bits 21-25 always set in every capture"*. They are
   the low five bits of the **LOD bias** field, and 0x1f is exactly bias 0.0.
   The document's own filter matrix (`0x03fe0090` etc.) is therefore
   `lodbias=0 (=31), maxlod=0xf`. Every capture had `glTexEnvf(GL_TEXTURE_LOD_BIAS)`
   at its default. Settling test: set a nonzero LOD bias and watch bits 26:21
   move in steps of 1/8.
2. `GL-IMPLEMENTATION.md` — *"Wrap is three 3-bit fields … `R[2:0]`, `S[5:3]`,
   `T[8:6]`"*. **S and T are the other way round.** `psb_dri.so` loads
   `tObj->WrapS` from 0x3c and shifts it by **6** (0x2d55e → 0x2d581), and
   `tObj->WrapT` from 0x40 and shifts it by **3** (0x2d569 → 0x2d586). This
   agrees exactly with `Xpsb.so`, which puts `uMode` at bits 8:6 and `vMode` at
   bits 5:3 (`Xpsb: 0x8448/0x845a`, see `emit-pixel-shader.md` §3.4). Two
   independent drivers against one capture note: **the capture note is wrong.**
   Settling test: a texture with `WRAP_S = REPEAT, WRAP_T = CLAMP_TO_EDGE`
   produces `w0 & 0x1f8 == 0x010`, the opposite gives `0x080`.
3. `Xpsb.so` sets bit 1 unconditionally and never sets bits 26:21 or 20:17 to
   anything but the fixed `0x001e0002`; `psb_dri.so` never sets bit 1 and always
   fills 26:21 with 31 for the non-mip filters. Both drivers work. So **bit 1 is
   a don't-care and bits 26:21 default sensibly at 0** — or `Xpsb.so` is running
   with a −3.875 LOD bias it does not care about, since it never mipmaps.
   Unresolved; the two candidate bits to try first when hand-building state.
4. `Xpsb.so`'s wrap table has a third entry, `Xpsb_clampGL = 7`
   (`Xpsb: .rodata 0xd508`). `psb_dri.so` never emits 7. What code 7 means is
   **not determined**; it is plausibly clamp-to-border, which would give the
   open driver a real `GL_CLAMP_TO_BORDER` — worth a hardware probe.

### 1.3 Word 1 — target class, format, size

```c
w1 = 0;
if (intelObj->imageOverride) {                    /* 0x2d595  texture-from-pixmap */
        assert(!intelObj->mt);                    /* 0x2d5ab, str 0x2585c5 */
        switch (intelObj->depthOverride) {        /* 0x2d5d8 */
        case 24: case 32: cpp = 4; fmt = 0x0c000000; break;   /* 0x2d5f2 */
        case 16:          cpp = 2; fmt = 0x05000000; break;   /* 0x2d62c */
        default: assert(0);                                   /* 0x2d602 */
        }
        assert(intelObj->pitchOverride ==
               (((firstImage->Width) + 31) & ~31) * cpp);      /* 0x2d64e, str 0x2585d4 */
        w1  = 0x60000000 | fmt
            | ((firstImage->Width  - 1) << 12)
            |  (firstImage->Height - 1);
        dword2 = intelObj->0x1f8;  dword3 = intelObj->0x1f4;
        w0 |= 0x001e0000;                         /* 0x2d6b9  max LOD = 0xf */
} else {
        w1  = translate_tex_format(image->TexFormat->MesaFormat) /* jump table, §2 */
            | mt->hwtextype;                      /* 0x2d787  mt+0x1bc */
        if ((w1 & 0xe0000000) > 0x40000000) {     /* 0x2d790 — the linear 2D class */
                dword2 = 0;
                dword3 = mt->linear_region->buffer;            /* 0x2d7ad, mt+0x1ac */
                w1 |= ((image->Width - 1) << 12) | (image->Height - 1);
                if (tObj->MinFilter > 0x26ff)                  /* 0x2d7db */
                        w0 = (w0 & ~0x001e0000)
                           | (first_incomplete_level << 17);   /* 0x2d82c */
        } else {                                  /* 0x2d83e — twiddled / cube / 3D */
                dword2 = 0;
                dword3 = mt->twiddled_region->buffer;          /* mt+0x1b0 */
                w1 |= (image->WidthLog2  << 16)
                   |  (image->DepthLog2  << 12)
                   |  (image->HeightLog2);
        }
}
```

**Bit map of word 1**

| bits | field |
| --- | --- |
| 11:0 | height − 1 *(linear class)* / `log2(height)` *(all other classes)* |
| 15:12 | `log2(depth)` — 3D only, 0 otherwise |
| 23:12 | width − 1 *(linear class only)* |
| 21:16 | `log2(width)` *(non-linear classes)* |
| 28:24 | hardware pixel format (§2) |
| 31:29 | **`hwtextype`** — target class + layout |

`hwtextype` is set once, in `psb_miptree_create` at 0x4acdb..0x4ad59:

| value | bits 31:29 | meaning | set at |
| --- | --- | --- | --- |
| `0x00000000` | 0b000 | 2D, **twiddled** | 0x51694 (promotion, §5) |
| `0x20000000` | 0b001 | 3D, twiddled | 0x4ad1a (`GL_TEXTURE_3D`) |
| `0x40000000` | 0b010 | cube map, twiddled | 0x4ad22 (`GL_TEXTURE_CUBE_MAP`) |
| `0x60000000` | 0b011 | 2D/1D/RECT, **linear** | 0x4ad54 (`GL_TEXTURE_1D/2D`, `GL_TEXTURE_RECTANGLE_ARB`) |

Anything else asserts (`psb_tex_layout.c` via 0x4ad2a). Bit 31 is never set by
either driver — **the fourth combination of the field is unknown.**

`GL-IMPLEMENTATION.md`'s target table agrees value for value. It also agrees on
the width-first order, on `log2` sizes for the mipmapped form, and it correctly
guessed that the "third subfield ORed in at bit 12" of the mipmapped form is a
real field — it is **`DepthLog2`** (0x2d874, `image + 0x2c`), zero for 2D and
cube.

`GL_TEXTURE_RECTANGLE` gets `hwtextype = 0x60000000`, i.e. **exactly the same
descriptor as an ordinary linear 2D texture**. This corroborates the capture
note "there is no rectangle target bit, only a different delivery mechanism".

---

## 2. The format table

`translate_tex_format`, `psb_state_texctrl.c:83`, inlined into `psb_set_texctrl`
at 0x2d6c5. It is a jump table on `image->TexFormat->MesaFormat`:

```
0x2d6ce:  cmpl   $0x25,(%eax)                 ; MesaFormat > 0x25 -> assert(0)
0x2d6d5:  mov    -0x629cc(%ebx,%eax,4),%eax   ; table at .rodata 0x258628, 38 entries
0x2d6de:  jmp    *%eax
```

Each arm is literally `mov $0xNN000000,%eax`. Decoded with
`fmtwork/jt.py` (ported to python3, run against the in-tree copy of the blob):

| MesaFormat | Mesa symbol | arm | hw code |
| --- | --- | --- | --- |
| 1 | `_mesa_texformat_rgba8888_rev` | 0x2d6f4 | 0x0d |
| 2 | `_mesa_texformat_argb8888` | 0x2d6ea | 0x0c |
| 6 | `_mesa_texformat_rgb565` | 0x2d702 | 0x05 |
| 9 | `_mesa_texformat_argb4444` | 0x2d712 | 0x02 |
| 12 | `_mesa_texformat_argb1555` | 0x2d70a | 0x04 |
| 14 | `_mesa_texformat_al88` | 0x2d6e0 | 0x07 |
| 17,18,19 | `a8`, `l8`, `i8` | 0x2d774 | 0x00 |
| 21 | `_mesa_texformat_ycbcr` | 0x2d722 | 0x1d |
| 22 | `_mesa_texformat_ycbcr_rev` | 0x2d71a | 0x1c |
| 25 | `_mesa_texformat_z16` | 0x2d72a | 0x09 |
| 34,35 | `rgb_dxt1`, `rgba_dxt1` | 0x2d732 | 0x14 |
| 36 | `_mesa_texformat_rgba_dxt3` | 0x2d73a | 0x15 |
| 37 | `_mesa_texformat_rgba_dxt5` | 0x2d742 | 0x16 |
| everything else (0,3,4,5,7,8,10,11,13,15,16,20,23,24,26-33) | | 0x2d74a | `assert(0)` |

`psbChooseTextureFormat` at **0x3bacc** decides which Mesa format an
`internalFormat`/`format`/`type` triple lands on. Decoded in full:

```
1, GL_LUMINANCE, GL_LUMINANCE4..16 (0x803f-0x8042)   -> l8
2, GL_LUMINANCE_ALPHA, 0x8043-0x8048                 -> al88
GL_ALPHA, GL_ALPHA4..ALPHA16 (0x803b-0x803e)         -> a8
GL_INTENSITY, GL_INTENSITY4..16 (0x8049-0x804d)      -> i8
GL_R3_G3_B2 (0x2a10), GL_RGB4 (0x804f), GL_RGB5      -> rgb565
GL_RGBA2 (0x8055), GL_RGBA4 (0x8056)                 -> argb4444
GL_RGB5_A1 (0x8057)                                  -> argb1555
GL_DEPTH_COMPONENT, DEPTH_COMPONENT16/24/32          -> z16
GL_YCBCR_MESA (0x8757), type 8_8_MESA or UNSIGNED_BYTE -> ycbcr, else ycbcr_rev
GL_RGB_S3TC (0x83a0), GL_RGB4_S3TC (0x83a1)          -> rgb_dxt1
GL_RGBA_S3TC (0x83a2), GL_RGBA4_S3TC (0x83a3)        -> rgba_dxt3
GL_COMPRESSED_RGB_S3TC_DXT1_EXT  (0x83f0)            -> rgb_dxt1
GL_COMPRESSED_RGBA_S3TC_DXT1_EXT (0x83f1)            -> rgba_dxt1
GL_COMPRESSED_RGBA_S3TC_DXT3_EXT (0x83f2)            -> rgba_dxt3
GL_COMPRESSED_RGBA_S3TC_DXT5_EXT (0x83f3)            -> rgba_dxt5

3, GL_RGB, GL_RGB8/10/12/16 (0x8051-0x8054), GL_COMPRESSED_RGB (0x84ed):
        type 3_3_2 / 2_3_3_REV / 5_6_5 / 5_6_5_REV -> rgb565
        type 4_4_4_4 / 4_4_4_4_REV                 -> argb4444
        type 5_5_5_1 / 1_5_5_5_REV                 -> argb1555
        otherwise                                  -> argb8888
4, GL_RGBA, GL_BGRA, GL_RGBA8/10_A2/12/16 (0x8058-0x805b), GL_COMPRESSED_RGBA:
        type 4_4_4_4 / 4_4_4_4_REV                 -> argb4444
        type 5_5_5_1 / 1_5_5_5_REV                 -> argb1555
        otherwise                                  -> argb8888
anything else:  fprintf(stderr, "unexpected texture format %s in %s\n", ...); return NULL
```

This confirms `GL-IMPLEMENTATION.md`'s promotion observations exactly
(RGB8/10/12/16 → ARGB8888, RGB4/RGB5 → RGB565, ALPHA16 → 8-bit, and the
`internalformat 4` type dependence), and adds the compressed and depth arms.

### 2.1 Cross-check with `Xpsb.so`

`Xpsb.so`'s inline compare chain (`emit-pixel-shader.md` §3.1) produces the same
codes from Render `PICT_*` formats:

| `Xpsb.so` | hw code | `psb_dri.so` | agreement |
| --- | --- | --- | --- |
| `PICT_a8` | 0x00 | `a8`/`l8`/`i8` | **yes** |
| `PICT_x1r5g5b5`, `a1r5g5b5` | 0x04 | `argb1555` | **yes** |
| `PICT_r5g6b5` | 0x05 | `rgb565` | **yes** |
| `PICT_x8r8g8b8`, `a8r8g8b8` | 0x0c | `argb8888` | **yes** |
| `PICT_x8b8g8r8`, `a8b8g8r8` | 0x0d | `rgba8888_rev` | **yes** — both are the dword `0xAABBGGRR` |
| NV12 chroma plane (interleaved U,V bytes) | **0x07** | `al88` | **yes** — AL88 *is* two interleaved 8-bit channels |
| `YUY2` | 0x1c | `ycbcr_rev` | **yes** |
| `UYVY` | 0x1d | `ycbcr` | **yes** |

The NV12-chroma / AL88 coincidence is a strong independent confirmation of code
0x07: two completely different code paths in two different binaries pick the same
number for "two 8-bit channels interleaved".

`Xpsb.so` does not know 0x02 (4444), 0x09 (Z16) or 0x14-0x16 (DXT); `psb_dri.so`
does not know a distinct alpha/no-alpha split. Neither driver emits codes
0x01, 0x03, 0x06, 0x08, 0x0a, 0x0b, 0x0e-0x13, 0x17-0x1b, 0x1e, 0x1f — the field
is five bits wide, so 19 of 32 codes are **unexplored**.

### 2.2 The shader-side format table — where the channel swizzle lives

There is a **second, independent per-format dispatch**, `psb_translate_texform_uf`
at **0x348a5** (`psb_use_compiler.c`, name string 0x259220), jump table at
`.rodata` **0x25916c**, 38 entries indexed by the same `MesaFormat` enum. It fills
a 0x24-byte `UNIFLEX_TEXTURE_FORMAT` record that is handed to the UniFlex/USSE
shader compiler, one per texture unit, in a loop over **8 units**
(0x34d9c..0x34dce, guarded by the fragment program's sampler-used mask at
`fp + 0x124 + unit*4`).

| MesaFormat | arm | `+0x00` R | `+0x04` G | `+0x08` B | `+0x0c` A | `+0x10` swizzle | `+0x1c` |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `rgba8888_rev` | 0x34a5f | 1 | 1 | 1 | 1 | 0x60a | −1 |
| `argb8888` | 0x349d9 | 1 | 1 | 1 | 1 | 0x60a | −1 |
| `rgb888` (dead arm) | 0x34a1c | 1 | 1 | 1 | 8 | 0x60a | −1 |
| `rgb565` | 0x34aa2 | 1 | 1 | 1 | 8 | 0x60a | −1 |
| `argb4444` | 0x34b28 | 1 | 1 | 1 | 1 | 0x60a | −1 |
| `argb1555` | 0x34ae5 | 1 | 1 | 1 | 1 | 0x60a | −1 |
| `al88` | 0x34996 | 1 | 7 | 7 | 1 | **0x600** | −1 |
| `a8` | 0x34953 | 1 | 7 | 7 | 7 | **0x053** | −1 |
| `l8` | 0x348cd | 1 | 7 | 7 | 8 | **0x600** | −1 |
| `i8` | 0x34910 | 1 | 7 | 7 | 7 | **0x000** | −1 |
| `ycbcr` | 0x34bae | 0xa | 0xa | 0xa | 8 | 0x688 | 0 |
| `ycbcr_rev` | 0x34b6b | 0xa | 0xa | 0xa | 8 | 0x688 | 0 |
| `z16` | 0x34bf1 | 3 | 7 | 7 | 8 | 0x600 | −1 |
| `rgb_dxt1` | 0x34c34 | 1 | 1 | 1 | 8 | 0x60a | −1 |
| `rgba_dxt1/3/5` | 0x34c74 | 1 | 1 | 1 | 1 | 0x60a | −1 |
| everything else | 0x34cb4 | | | | | `assert(0)`, `psb_use_compiler.c:269` | |

`+0x14` is always 0, `+0x18` always 4, `+0x20` always 0.

**This is the direct code-level confirmation of `GL-IMPLEMENTATION.md`'s
behavioural inference that "the channel swizzle lives in the fragment program,
not the descriptor".** `GL_ALPHA`, `GL_LUMINANCE` and `GL_INTENSITY` all carry
hardware format code 0x00 and identical descriptors, and are told apart *here*, by
three different swizzle words (0x053, 0x600, 0x000) baked into three different
compiled shaders. Channel *type* 1 appears to mean "real channel", 7 "absent",
8 "constant 1.0", 3 "depth", 0xa "YUV" — that reading is **inference** from which
formats use which; nothing names the constants.

The `+0x10` word reads consistently as four 3-bit source selectors, LSB first:

| value | fields | reading |
| --- | --- | --- |
| 0x000 | (0,0,0,0) | replicate channel 0 to RGBA — **intensity** |
| 0x600 | (0,0,0,3) | RRR,A — **luminance / luminance-alpha / depth** |
| 0x60a | (2,1,0,3) | BGRA → RGBA — matches `0xAARRGGBB` in little-endian memory |
| 0x688 | (0,1,2,3) | identity — YUV, converted by shader arithmetic |
| 0x053 | (3,2,1,0) | full reversal — **does not fit** the pattern for `a8` |

The 0x053 arm is the one that does not decode cleanly and is **not determined**.
Settling test: render an `GL_ALPHA8` texture with `GL_REPLACE` and dump the
compiled USE program; the swizzle will be visible in the sample instruction.

Two further asserts, run over all 8 units after every shader compile
(`psb_use_compiler.c:444` at 0x354c7 and `:445` at 0x354f7):

```
assert(uf_hw.asTextureUnpackFormat[i].eFormat == UNIFLEX_TEXTURE_UNPACK_FORMAT_NATIVE);  /* == 0 */
assert(uf_hw.asTextureUnpackFormat[i].bNormalise == 0x0);
```

The driver is checking that the compiler never had to emit shader-side unpack or
normalisation instructions for any format it supports. That splits the work
cleanly:

> **Numeric unpacking (5:6:5 → float, 1:5:5:5 → float, DXT block decode, YUV
> fetch) is done by the TAG in hardware. Only the channel *swizzle* is shader
> side.** An open driver must therefore emit a per-format swizzle in the fragment
> program but needs no unpack code at all.

### 2.3 Renderability

`psb_dri.so` has a second, much smaller format switch for render targets, at
**0x4b710** (`intel_region` → renderbuffer format):

```c
switch (rb->region->cpp) {
case 1: *out = { 0, 0x00000000, 9 }; break;   /* 0x4b72d */
case 2: *out = { 0, 0x05000000, 3 }; break;   /* 0x4b743 */
case 4: *out = { 0, 0x0c000000, 0 }; break;   /* 0x4b759 */
}
```

So the only formats reachable as a colour target are **0x00 (8-bit), 0x05
(RGB565) and 0x0c (ARGB8888)**. The third value (9/3/0) is a second enum whose
meaning is not determined here — it is likely the ISP/PBE output-format code and
belongs to the render-target track.

Corroborating from the open DRI common code shipped in the same binary,
`driNewRenderbuffer` asserts (string 0x256a94)

```
format == 0x1908 || format == 0x8050 || format == 0x8058 ||
format == 0x81A5 || format == 0x81A6 || format == 0x81A7 || format == 0x8D48
```

i.e. `GL_RGBA`, `GL_RGB5`, `GL_RGBA8`, `GL_DEPTH_COMPONENT16/24/32`,
`GL_STENCIL_INDEX8`. That is open Mesa, not the psb backend, and the full story
belongs to the render-target track.

Filterability is **not determined from the binary**: nothing in `psb_set_texctrl`
gates the filter fields on the format. Z16 is the obvious candidate for
"point-sampled only". Settling test: bind a Z16 texture with `GL_LINEAR` and
compare against a software reference.

---

## 3. Mipmapping

### 3.1 Level count and the LOD fields

- Number of levels is `intelObj->lastLevel - intelObj->firstLevel`, computed by
  the inlined `intel_calculate_first_last_level` at 0x51226..0x5127a from
  `BaseLevel`, `MaxLevel`, `MinLod`, `MaxLod`, `LodBias` and `_MaxLevel`, and
  stored at `intelObj + 0x1e0 / 0x1e4`.
- That count lands in **word 0 bits 20:17** (`shl $0x11` at 0x2d48a). The value
  0xF used for the two non-mipmapping filters is therefore "15 levels", i.e. the
  saturated maximum. `GL-IMPLEMENTATION.md`'s reading — *"max LOD = mip level
  count − 1; 0xF when mipmapping is off"* — is **confirmed exactly**, and so is
  `emit-pixel-shader.md`'s note that `Xpsb.so` hard-codes `0x001e0000`.
- `GL_TEXTURE_MIN_LOD` / `GL_TEXTURE_MAX_LOD` are folded into `firstLevel` /
  `lastLevel` by that same inlined helper; there is **no separate LOD clamp
  register**. Fractional MinLod/MaxLod are therefore quantised to whole levels.
- The trilinear bit is **bit 9** (`or $0x2,%ah` at 0x2d4ac and 0x2d4c6). Bit 10
  is "linear within a level", bit 12 is "mag linear". All three orthogonal,
  matching the capture's 6x2 matrix.
- LOD bias: §1.2. `ctx->Const.MaxTextureLodBias` is set to **4.0f** at 0x372cb,
  exactly the clamp used at 0x2d3a7.

**Confirmed on the part.** Every claim in this section now has a hardware test
behind it (`driver/test/sgx_egl_mip.c`, and `xpsb_tex_state_mode()` for the
encoding). A twiddled chain of any power-of-two size from 2 to 2048 selects
every one of its levels exactly as a reference rasteriser does, with the level
count written to bits 20:17 as `nlevels - 1`; leaving the field at its
saturated 0xF makes the hardware read level 0 and nothing else, so "0xF means
not mipmapped" is confirmed from the hardware side as well as the code side.
Bit 9 selects between the two levels either side of the computed LOD and is
orthogonal to bits 10 and 12, as the 6x2 matrix says.

### 3.2 Level layout in memory

Two layouts exist, because there are two backing surfaces.

**Twiddled surface — the one the hardware reads when mipmapping.**
`psb_miptree_layout` 2D path, 0x3c00d..0x3c185. The twiddled byte offset of
level *n* is accumulated at 0x3c14c:

```c
twiddled_texels = 0;
for (level = first; level <= last; level++) {
        psb_miptree_set_level_info(mt, level, 1,
                                   linear_texels * mt->cpp,   /* linear offset  */
                                   w, h, 1,
                                   twiddled_texels,           /* twiddled offset */
                                   ALIGN(w, 32));             /* level pitch     */
        linear_texels   += ALIGN(next_pow2(w), 32) * next_pow2(h);   /* 0x3c131 */
        twiddled_texels += h * w;                                    /* 0x3c14c */
        w = minify(w); h = minify(h);                                /* 0x3bfa0 */
}
```

`psb_miptree_set_level_info` at **0x4aa21** stores
`mt->level[l].twiddled_offset = arg * mt->cpp` (0x4aa70). So:

> **`offset(n) = cpp * sum_{i<n} (w_i * h_i)` — packed contiguously, no padding,
> no alignment between levels.**

This reproduces the capture in `GL-IMPLEMENTATION.md` byte for byte
(`L0 @0x0000  L1 @0x4000  L2 @0x5000  L3 @0x5400 …` for a 64x64 ARGB8888 chain).
**Agreement.** Because levels are twiddled, `w_i` and `h_i` are already powers of
two by construction (§5 forbids twiddling anything else), so this is the classic
`4/3 * w * h * cpp` chain.

**Linear surface — the staging copy.** Levels are laid out at
`ALIGN(next_pow2(w), 32) * next_pow2(h)` texels apart, but each level's *pitch*
is `ALIGN(w, 32)` texels (0x3c4d3 → arg 9 of `set_level_info`). The pow2 padding
in the stride between levels is otherwise pointless for a surface the driver only
ever memcpys into.

*Inference, and an important one:* the pow2-padded level stride in the **linear**
region only makes sense if the hardware's implicit mip chain for a linear surface
uses `ALIGN(next_pow2(w),32) * next_pow2(h)`. The driver never exercises that
path in practice (§5 promotes any mip-filtered POT texture to twiddled before it
is sampled), except for the NPOT case in §6.4 where it *does* emit a linear
descriptor with a nonzero max-LOD. Settling test: an NPOT 2D texture with a full
mip chain and `LINEAR_MIPMAP_LINEAR`, rendered minified — if level 1 shows up
where `ALIGN(next_pow2(w),32)*next_pow2(h)` predicts, the guess holds.

> **The settling test has been run, on the part, and the answer is a partial
> no.** `driver/test/sgx_egl_mip.c` builds a chain whose every level is a flat
> colour of its own and renders it at a texture-coordinate scale that puts the
> level of detail on each level in turn, so the colour that comes back names the
> level the hardware picked.
>
> The hardware **does** walk a chain on a linear surface — that much of §6.4 is
> settled, and it is not a driver bug. But it stops agreeing partway down:
>
> | base width | levels read correctly | first level wrong |
> | --- | --- | --- |
> | 48 | 0, 1, 2 | 3 |
> | 100 | 0, 1, 2, 3 | 4 |
> | 1000 | 0 … 5 | 6 |
> | 17, 3, 6 | 0 | 1 |
>
> Levels 1 and 2 of the 48 chain land **exactly** where the inferred stride
> predicts, and nowhere else — placing level 1 at `ALIGN(w,32)*h` instead reads
> the gap and comes back black — so the `next_pow2` in both axes is real, and
> for the first few levels the inference is confirmed. What is *not* confirmed
> is where it stops: 48 and 100 both break at the level where `ALIGN(16,32)`
> first inflates a level from 16 texels to 32, but removing that alignment does
> not put the failing level right either. Neither sum locates it.
>
> The 32-texel alignment is separately known to be real for level 0 — a 320-wide
> texture uploaded at a `next_pow2` pitch of 512 instead of `ALIGN(320,32)` =
> 320 renders level 0 as garbage, because the descriptor has no pitch field and
> the hardware derives it from the width. So the pitch rule and the level-stride
> rule are not the same rule, and the level-stride rule below the third or
> fourth level is still unknown.
>
> Consequence for the driver: `sgx_resource.c` lays a linear chain out the
> blob's way, and `sgx_pipe.c` tells the sampler it has **one** level. A chain
> that is right for three levels and garbage below them is worse than no chain.
> Power-of-two textures are twiddled and mipmap correctly at every size from 2
> to 2048; non-power-of-two ones sample their base level.

**There is exactly one address per texture unit.** `dword3` is the region's BO
and `dword2` is 0 (0x2d7a0/0x2d83e). No per-level, per-face or per-slice
relocation exists anywhere. The hardware computes all sub-offsets from
`log2(w)`, `log2(h)`, `log2(d)` and the max-LOD field. `GL-IMPLEMENTATION.md`'s
"Mip levels need no extra relocations" is **confirmed from the code side**.

---

## 4. Cube maps and 3D textures

Both are **supported in hardware**, both are **always twiddled**, both **require
power-of-two dimensions**, and cube additionally requires **square faces**.

### 4.1 Cube maps

`psb_miptree_layout` cube path, 0x3c1b8..0x3c36b:

```c
GLuint align   = mt->compressed ? 3 : 0;                    /* 0x3c1bf */
GLuint pitch   = (mt->width0 + align) & ~align;             /* 0x3c1d4 */
GLuint facepad = (pitch <= 16) ? 4 : 0x800;                 /* 0x3c1df — in BYTES */
GLuint faceal  = facepad / mt->cpp - 1;                     /* 0x3c1f3 */

assert(mt->width0 == mt->height0);      /* 0x3c1fc, str "lvlWidth == lvlHeight" */
mt->pitch = pitch;                      /* 0x3c234 */

for (level = first; level <= last; level++)
        psb_miptree_set_level_info(mt, level, 6, 0, w, h, 1, 0, pitch);

texels = 0;
for (face = 0; face < 6; face++) {
        h = mt->height0; w = pitch;
        for (level = first; level <= last; level++) {
                psb_miptree_set_image_offset(mt, level, face, texels, 0);
                texels += (mt->compressed && w > 3 ? w >> 2 : 1) * h;
                w = ALIGN(minify(w), align);
                h = w;
        }
        texels = (texels + faceal) & ~faceal;    /* 0x3c33e — align face start */
}
```

- `psb_miptree_set_image_offset` at **0x4a96d** stores
  `mt->level[l].image_offset[face] = y * mt->pitch + x`; here `y = 0`, so the
  array holds a plain texel offset.
- The offset getters, **0x4a551** (linear) and **0x4a59c** (twiddled), both do
  `image_offset[face] * mt->cpp + level_offset` for cube. Since `level_offset` is
  0 for all cube levels, the entire addressing lives in `image_offset[][]`.
- **Face stride = `ALIGN(sum of all level texel counts, facepad/cpp)` texels**,
  where `facepad` is **2048 bytes** for base widths above 16, and 4 bytes at or
  below 16.

`GL-IMPLEMENTATION.md` reports *"six faces contiguous at stride `W*H*4`; 64x64
cube = 98304 bytes"*. For a single-level 64x64 ARGB8888 cube that is
`64*64*4 = 16384` bytes per face, already a multiple of 2048, so the two agree.
**This is a refinement, not a contradiction:** the capture happened to use a size
where the 2 KiB face alignment is a no-op. A 24x24x4-byte cube would expose it
(`24*24*4 = 2304` → padded to 4096).

Only one relocation is emitted, confirming "face offsets are computed in
hardware" — but note the hardware must be using the *same* 2 KiB face alignment
rule, otherwise a 24x24 cube would render wrong. That is the first thing to test.

### 4.2 3D textures

`psb_miptree_layout` 3D path, 0x3c370..0x3c49f:

```c
mt->pitch = mt->width0;                      /* 0x3c38e — no 32-align, no pow2 */
texels = 0;
for (level = first; level <= last; level++) {
        psb_miptree_set_level_info(mt, level, d, texels * cpp, w, h, d,
                                   texels, w);
        for (i = 0; i < d; i++)
                psb_miptree_set_image_offset(mt, level, i, i * w * h, 0);
        texels += w * h * d;
        w = minify(w); h = minify(h); d = minify(d);
}
mt->total_height = ALIGN(texels, mt->pitch) / mt->pitch;
```

Slices are contiguous at `w*h*cpp`, levels contiguous at `w*h*d*cpp`, one BO, one
relocation. `image->DepthLog2` goes into word 1 bits 15:12. All matches the
capture. `ctx->Const.Max3DTextureLevels` is **9** (0x372df), i.e. a maximum 3D
texture of **256x256x256**.

---

## 5. Twiddling — the central question, answered

**Both linear and twiddled 2D surfaces are supported by the hardware.** The
selector is `hwtextype` (word 1 bits 31:29): `0b011` = linear, `0b000` =
twiddled. Cube and 3D have no linear form.

The choice is made in `intel_finalize_mipmap_tree`, 0x5157b..0x517dc:

```c
mt = intelObj->mt;

if (!is_pow2(mt->width0) || !is_pow2(mt->height0) || !is_pow2(mt->depth0)) {
        if (mt->hwtextype == 0x20000000 ||       /* 3D   */
            mt->hwtextype == 0x40000000)         /* cube */
                return GL_FALSE;                 /* 0x517cf/0x517dc */
        if (mt->compressed)
                return GL_FALSE;                 /* 0x515c8 -> 0x517ad */
        goto no_twiddle;                         /* stays linear forever */
}

if (!mt->twiddled_region) {
        if (mt->hwtextype == 0x20000000 || mt->hwtextype == 0x40000000) {
                mt->twiddled_region = intel_region_alloc(...);   /* 0x515ec */
        } else if (mt->validate_count <= 99 &&                   /* 0x51634 */
                   (tObj->MinFilter == GL_NEAREST ||             /* 0x5163c */
                    tObj->MinFilter == GL_LINEAR) &&
                   !mt->compressed) {                            /* 0x51649 */
                mt->validate_count++;            /* stay linear this frame */
                goto no_twiddle;
        } else {
                mt->twiddled_region = intel_region_alloc(...);   /* 0x5165a */
                mt->hwtextype = 0;                               /* 0x51694 */
        }
}
assert(!(mt->twiddled_region && mt->hwtextype == 0x60000000));   /* 0x516a3 */

no_twiddle:
if (mt->twiddled_region && mt->dirty_levels) {
        intel_region_map(mt->linear_region);
        intel_region_map(mt->twiddled_region);
        for (face = 0; face < nr_faces; face++)
                for (lvl = intelObj->firstLevel; lvl <= intelObj->lastLevel; lvl++)
                        if (mt->dirty_levels & (1 << lvl))
                                psb_twiddle_texture(mt, face, lvl);   /* 0x5175c */
        intel_region_unmap(mt->linear_region);
        intel_region_unmap(mt->twiddled_region);
        mt->dirty_levels = 0;
}
```

`mt->validate_count` (mt+0x1b8) is reset to 0 on **every write map** of the
texture (`psb_miptree_image_map` at 0x4a8e8). So the rule is:

> A power-of-two, uncompressed, non-mipmapped 2D texture stays **linear** until
> it has survived **100 consecutive validations without being written**, at which
> point the driver allocates a second BO, twiddles into it, and flips
> `hwtextype` to 0. Mipmap filters, compression, cube and 3D go twiddled
> immediately. NPOT never goes twiddled.

This is a **static-texture optimisation heuristic**, not a hardware constraint.
`GL-IMPLEMENTATION.md` says *"the stock driver couples twiddling to mipmapping
and the two could not be separated"* — the coupling is real but it is only one of
three triggers, and the 100-frame counter explains why it looked deterministic in
short captures. Both surfaces exist simultaneously; the twiddle costs a second BO
of the same size for the lifetime of the texture.

### 5.1 The swizzle

**Confirmed on the part.** The forward mapping — Y into the even bit of each
pair, X into the odd, over the low `min(log2w, log2h)` bits, with the longer
axis' remaining bits above the interleaved block — is implemented in
`xpsb_twiddle_index()` and renders **byte-identical to a reference rasteriser**
for a patterned level 0 at 2, 8, 32, 128 and 512 square. A flat level proves
nothing here, since it looks the same however its texels are ordered; the test
uses a level with structure in it for exactly that reason.

`psb_twiddle_texture` at **0x3d96d**:

```c
if (mt->compressed) {
        log2w = ceil_log2(mt->level[l].width  >> 2);   /* 4x4 blocks */
        log2h = ceil_log2(mt->level[l].height >> 2);
        cpp   = mt->cpp << 2;      /* 2->8 (DXT1), 4->16 (DXT3/5) */
        pitch = mt->level[l].pitch >> 2;
} else {
        log2w = ceil_log2(mt->level[l].width);
        log2h = ceil_log2(mt->level[l].height);
        cpp   = mt->cpp;
        pitch = mt->level[l].pitch;
}
src = linear_region_map   + psb_miptree_image_offset(mt, face, level);
dst = twiddled_region_map + psb_miptree_image_offset_twiddled(mt, face, level);

if (mt->hwtextype == 0x20000000) {                 /* 0x3daa3 */
        log2d = ceil_log2(mt->level[l].depth);
        assert(cpp <= 16);                         /* 0x3dae5, psb_twiddling.c:1233 */
        goto *twiddle3d_by_cpp[cpp];               /* table .rodata 0x259cc0, 17 entries */
} else {
        assert(cpp <= 16);
        goto *twiddle2d_by_cpp[cpp];               /* table .rodata 0x259d04, 17 entries */
}
```

Both tables have live entries only at `cpp = 1, 2, 4, 8, 16`; everything else is
the "unsupported" arm (0x3e554 / 0x3f31d). `cpp = 8` and `cpp = 16` exist purely
for **DXT block twiddling**.

The de-swizzle helper for 2D is **0x3c518**:

```c
/* untwiddle2d(GLuint index /*eax*/, GLuint log2w /*edx*/,
 *             GLuint log2h, GLuint *x, GLuint *y)  */
GLuint n = MIN(log2w, log2h), c = 0;
*x = *y = 0;
while (index && c != n) {
        *y |= ( index       & 1) << c;      /* 0x3c560 — bit 0 -> Y */
        *x |= ((index >> 1) & 1) << c;      /* 0x3c567 — bit 1 -> X */
        index >>= 2;  c++;
}
if (log2w > log2h) *x |= index << c;        /* 0x3c589 */
else               *y |= index << c;        /* 0x3c591 */
```

and the caller reads `src[y * pitch + x]` (0x3e624, `imul pitch, y`; `add x`).

> **The twiddle is Morton order with Y in the even bit positions and X in the odd
> ones.** For a square texture, twiddled offset bit 0 = y0, bit 1 = x0,
> bit 2 = y1, bit 3 = x1, … For a non-square texture the interleave runs for
> `min(log2w, log2h)` pairs and the remaining high bits of the longer axis are
> appended contiguously above it.

Independently confirmed by the unrolled 4x4 fast path at 0x3e6c7..0x3e753, which
emits, in order, `(y0,x0) (y1,x0) (y0,x1) (y1,x1) (y2,x0) (y3,x0) (y2,x1)
(y3,x1) (y0,x2) …` — exactly that bit assignment.

`GL-IMPLEMENTATION.md` established twiddling by reconstruction (0/4096 mismatches)
but did not record which axis owns the LSB. This pins it. Note that for a square
texture the wrong choice produces a **transposed** image, so their reconstruction
must have used this order.

The 3D helper is **0x3c59e**, same shape with a 3-way interleave:
`bit 0 -> y, bit 1 -> x, bit 2 -> z`, running for `min(log2w, log2h, log2d)`
triples. This is corroborated a third time by the 4x4x4 gather table at
`.rodata 0x259d60` = `{0, 8, 2, 10, 32, 40, 34, 42}`, whose entries decode to
exactly `m bit0 = row, m bit1 = col, m bit2 = slice`.

---

## 6. Non-power-of-two, pitch, and the stride rule

### 6.1 The pitch rule — and a correction

`intelTexImage` computes the CPU-side row stride at 0x505b4..0x505ed:

```c
if (!compressed) pitch = ALIGN(pitch, 4);             /* 0x505ba */
if (target == GL_TEXTURE_1D || GL_TEXTURE_2D || GL_TEXTURE_RECTANGLE_ARB)
        pitch = ALIGN(pitch, 32);                     /* 0x505de */
texImage->RowStride = pitch;                          /* 0x505ed */
```

`psb_miptree_layout` passes `ALIGN(w, 32)` as each level's pitch (0x3c4d3 → arg 9
of `psb_miptree_set_level_info`), and `psb_set_texctrl`'s texture-from-pixmap
assert is literally

```
intelObj->pitchOverride == (((firstImage->Width) + ((32) - 1)) & ~((32) - 1)) * cpp
```

(`.rodata` 0x2585d4, checked at 0x2d64e). That is **the same rule `Xpsb.so`
asserts** (`emit-pixel-shader.md` §3.2: `bpp * ALIGN(w,32) == stride`) and the
same rule the DDX's `psbExaSrfInfo` enforces. Three independent code paths in two
binaries agree:

> **stride = cpp * ALIGN(width, 32). There is no pitch field; the hardware
> derives the stride from the width field alone.**

**Contradiction with `GL-IMPLEMENTATION.md`.** That document states *"stride is
implicit, `ALIGN(next_pow2(W), 32)` texels"*. For `W = 96` the two rules differ:
`ALIGN(96,32) = 96` versus `ALIGN(128,32) = 128`. The `next_pow2` in the driver
appears **only in the linear region's per-level allocation stride** (0x3c4c7:
`-0x24 = ALIGN(next_pow2(w), 32)`), which over-allocates but is never used as a
row pitch. The capture note almost certainly inferred the rule from a BO size.
The `ALIGN(w,32)` rule wins on three counts of direct evidence, including one
assert string that spells it out in C.

> **Settled on hardware.** The proposed test was run, at width **72** rather
> than 96 (72 discriminates identically — `ALIGN(72,32) = 96` against
> `ALIGN(next_pow2(72),32) = 128` — and fits the 16384-byte texture BO at
> 72x32). The same image was uploaded three times, laid out at three candidate
> row strides, and rendered with `drmquad -D 72 -J 32 -I <file>`; each texel's
> colour depends only on its row, so a wrong stride shears the bands. Counting
> non-uniform rows over the quad's interior:
>
> | row stride uploaded | non-uniform interior rows |
> | --- | --- |
> | 72 texels (contiguous) | 42 / 64 |
> | **96 texels = `ALIGN(72,32)`** | **0 / 64** |
> | 128 texels = `ALIGN(next_pow2(72),32)` | 32 / 64 |
>
> The hardware reads **`ALIGN(w,32)`**. `GL-IMPLEMENTATION.md`'s
> `ALIGN(next_pow2(W),32)` is wrong and has been corrected there. Since no pitch
> was written anywhere in this test, it also confirms directly that **there is no
> pitch field** — the hardware derives the stride from the width field alone.
> Test data in `work/texfmt/lay{72,96,128}.bin`.

### 6.2 What is padded, and to what

`psb_miptree_layout` 2D path:

- `mt->pitch = ALIGN(next_pow2(width0), 32)` (0x3c055) — the **region allocation**
  pitch only.
- level *n* pitch = `ALIGN(w_n, 32)` — the **row** pitch actually used.
- level *n* linear offset advances by `ALIGN(next_pow2(w_n),32) * next_pow2(h_n)`.

So a 48x40 texture is backed by storage sized as 64x64 but stored with a 64-texel
row pitch (`ALIGN(48,32) = 64`, which happens to coincide) and described to the
hardware as 48x40. `GL-IMPLEMENTATION.md`'s "48x40 stored as 64x64" is right
about the allocation.

### 6.3 What the hardware requires

- **Linear 2D (`hwtextype = 3`) takes arbitrary width and height.** The size
  fields are `w-1` and `h-1`, 12 bits each — up to 4096. `Xpsb.so` drives 720- and
  1088-pixel video surfaces through exactly this path.
- **Twiddled 2D, cube and 3D require power-of-two**, because the size fields are
  `log2()` and the Morton interleave has no meaning otherwise. Enforced at
  0x51587..0x515ab.
- **Cube additionally requires square faces** (`assert(lvlWidth == lvlHeight)`,
  0x3c1fc).
- `GL_ARB_texture_non_power_of_two` is present in the driver's second, conditional
  extension array at `.data.rel.ro` 0x2b3418.

`Xpsb.so`'s `psbExaSrfInfo` refusing NPOT for repeat wrapping is therefore a
**Render-side decision, not a hardware limit** — but it is a plausible one, since
a linear NPOT surface has no `log2` to wrap against. Whether the hardware can do
`GL_REPEAT` on an NPOT linear surface is **not determined**; the natural guess is
that repeat is implemented by masking the coordinate against `2^log2(w)-1` and
therefore only works on the twiddled/log2 forms. Settling test: NPOT 2D texture,
`GL_REPEAT`, texture coordinates in [0,3] — if the wrap point lands at
`next_pow2(w)` instead of `w`, the mask theory holds.

### 6.4 The NPOT + mipmap corner

An NPOT 2D texture with a mipmapping min filter falls through
`intel_finalize_mipmap_tree` at 0x517c1 → 0x515c0 → 0x516d9 → 0x517b4 and
**succeeds while remaining linear**. `psb_set_texctrl` then emits
`hwtextype = 3`, the `(w-1)/(h-1)` size form, *and* a nonzero max-LOD in bits
20:17 (0x2d7db..0x2d839). This is the only configuration in which the hardware is
asked to walk a mip chain on a linear surface. It is either a driver bug or
evidence that the hardware can do it — see the inference in §3.2.

---

## 7. The upload path

### 7.1 `glTexImage2D`

`intelTexImage` at roughly 0x50440..0x50930. Sequence:

1. `psbChooseTextureFormat` picks the Mesa format; `texImage->RowStride =
   ALIGN(width, 32)` (§6.1).
2. If `intelObj->mt` is absent or does not match, `psb_miptree_create`
   (0x4aca5) allocates it — including running `psb_miptree_layout` and allocating
   the **linear** region with `intel_region_alloc` (0x4b281, DRM buffer flags
   `0x16000003`, 64-byte alignment).
3. `intel_miptree_match_image` (0x4a4ad) checks whether this image fits the
   object's tree. If it does, `intelImage->mt` takes a reference (0x50658).
4. `_mesa_validate_pbo_teximage` / `..._compressed_teximage` unpacks the client
   pointer.
5. **If the image is backed by the tree**, `psb_miptree_image_map(mt, face,
   level, &stride, GL_TRUE)` at 0x4a86f is called with the write flag, and
   `texImage->Data` becomes a **pointer directly into the mapped GPU buffer**
   (0x5076d). The map sets `mt->dirty_levels |= 1 << level` and resets
   `mt->validate_count = 0` (0x4a8e2/0x4a8e8).
   **Otherwise** `texImage->Data = malloc(...)` in system memory (0x507ea).
6. For compressed formats, a plain `memcpy` of the client blocks (0x5080f).
   For everything else, `texImage->TexFormat->StoreImage(...)` — Mesa's
   `_mesa_texstore_*` — is called indirectly through `TexFormat + 0x1c`
   (0x50894). **All format conversion, channel swizzling and packing is Mesa
   software.**
7. At draw time `intel_finalize_mipmap_tree` runs. For images that were stored
   into malloc'd memory, `copy_image_data_to_tree` calls
   `intel_miptree_image_data` (0x4a5d3) → `intel_region_data` (0x4b604), which is
   a **row-by-row `memcpy`** (0x4b697/0x4b6af) — never a blit. The system-memory
   copy is then `_mesa_align_free`d (0x5152e).
8. If the surface is twiddled, `psb_twiddle_texture` runs over every dirty level
   (§5) — another full CPU pass, source and destination both mapped.

**The 2D engine is never used for texture upload.** There is no `intel_blit.c`
call anywhere in this path; `intel_blit.c` exists in the binary but serves buffer
swaps and clears.

### 7.2 `glTexSubImage2D`

Same machinery (`intelTexSubImage`, strings at 0x260681 / 0x260670). The relevant
consequence is in `psb_miptree_image_map`:

```c
if (flags & 2)                          /* write access, 0x4a8d1 */
        mt->dirty_levels |= 1 << level; /* 0x4a8e2 — the WHOLE level */
```

> A partial update marks the entire mip level dirty, so the next validate
> re-twiddles the whole level, not the touched rectangle. It also resets
> `validate_count`, so a texture updated more often than every 100 frames never
> gets promoted to twiddled at all.

### 7.3 `glGenerateMipmapEXT` / `GL_GENERATE_MIPMAP`

`_mesa_generate_mipmap` and `_mesa_generate_mipmap_level` are exported
(dynsym 56378 / 66489) and `GL_SGIS_generate_mipmap` is in the advertised list
(0x2b3578). Mip generation is therefore **software**, on the CPU, through Mesa's
generic path, landing in the same upload path per level.

---

## 8. Sampler limits

`_mesa_init_constants` sets the Mesa defaults at 0x57287; the driver then
overrides at **0x372ad**:

| constant | value | address |
| --- | --- | --- |
| `MaxTextureLevels` | **13** → `GL_MAX_TEXTURE_SIZE = 4096` | 0x372d5 |
| `Max3DTextureLevels` | **9** → 256x256x256 | 0x372df |
| `MaxCubeTextureLevels` | **13** → 4096 | 0x372e9 |
| `MaxTextureCoordUnits` | **8** | 0x372c1 |
| `MaxTextureImageUnits` | **8** | 0x372b7 |
| `MaxTextureUnits` | **8** | 0x372ad |
| `MaxTextureLodBias` | **4.0f** | 0x372cb |
| `MaxTextureMaxAnisotropy` | **16.0f** | 0x48b61 |
| `MaxTextureRectSize` | 2048 (Mesa default, not overridden) | 0x572a8 |

This confirms `GL-IMPLEMENTATION.md`'s `MAX_TEXTURE_UNITS = MAX_TEXTURE_IMAGE_UNITS
= MAX_TEXTURE_COORDS = 8` and `MAX_TEXTURE_SIZE = 4096`.

**A latent bug worth recording**, because an open driver must not copy it:
`MaxTextureLevels = 13` but the built Mesa has `MAX_TEXTURE_LEVELS = 12`
(the `Image[face][level]` face stride is 48 bytes = 12 pointers, 0x51466, and
`mesa/src/mesa/main/config.h:104` says 12). A complete mip chain from 4096 needs
level 12 and would index one past the array. A single-level 4096 texture is fine.

Anisotropy: `GL_EXT_texture_filter_anisotropic` is advertised (0x2b3548) and the
hardware field is three bits with five used values, so **16x is the maximum**.
Nothing suggests a per-axis or fractional ratio.

---

## 9. Compressed textures

**DXT is sampled natively by the hardware.** Three lines of evidence:

1. `translate_tex_format` has real arms for `rgb_dxt1`/`rgba_dxt1` → **0x14**,
   `rgba_dxt3` → **0x15**, `rgba_dxt5` → **0x16** (0x2d732/0x2d73a/0x2d742).
   Everything else in that table asserts; these do not.
2. `psb_twiddle_texture` has dedicated `cpp = 8` and `cpp = 16` arms in both
   jump tables — exactly the DXT1 and DXT3/5 block sizes — and twiddles at
   **4x4-block granularity** (`width >> 2`, `height >> 2`, `pitch >> 2` at
   0x3d9bb/0x3d9e9/0x3da14).
3. `intelTexImage` `memcpy`s the compressed blocks verbatim (0x5080f); nothing
   decompresses them on the upload path.

The exported `fetch_ext_rgba_dxt*` symbols are **Mesa's software fetch hooks**,
used by `glGetTexImage`, by the software rasteriser fallback, and by
`_mesa_generate_mipmap` — not by the hardware sampling path.

`GL_EXT_texture_compression_s3tc` is **not** in the driver's `card_extensions[]`
array (`.data.rel.ro` 0x2b3440..0x2b3598; the string at `.rodata` 0x25abcc is
referenced only from Mesa's own global extension table at 0x2b4918). The driver
calls `_mesa_init_texture_s3tc`, and the driconf option `force_s3tc_enable` is
present (`.rodata` 0x25aca2 area, XML at 0x25f6c9), so S3TC becomes visible only
when `libtxc_dxtn` loads or the option is forced. That is why
`glCompressedTexImage2D(GL_COMPRESSED_RGB_S3TC_DXT1_EXT, …)` returned
`GL_INVALID_ENUM` in the captures — **the hardware path is there and complete;
only the advertisement is gated.**

`GL_ARB_texture_compression` *is* advertised (0x2b3470), which is why the generic
`GL_COMPRESSED_RGB`/`GL_COMPRESSED_RGBA` internal formats work — they are simply
promoted to ARGB8888 by `psbChooseTextureFormat` (0x3bd45/0x3bd90).

No PVRTC path exists anywhere in `psb_dri.so`. No FXT1 either — the Mesa formats
exist but hit the assert arm.

---

## 10. Format table

`bpp` is bytes per texel, or bytes per 4x4 block for the compressed formats.
"Confidence": **high** = read out of the disassembly *and* corroborated by a
second source; **med** = read out of the disassembly once; **low** = inference.

| code | bpp | memory layout | Mesa format | reachable GL internalformat | confidence |
| --- | --- | --- | --- | --- | --- |
| 0x00 | 1 | single 8-bit channel | `a8` / `l8` / `i8` | `GL_ALPHA*`, `GL_LUMINANCE*`, `GL_INTENSITY*`, 1 | **high** (also `Xpsb.so` `PICT_a8` and YV12/I420/NV12 luma) |
| 0x02 | 2 | `0xARGB` halfword | `argb4444` | `GL_RGBA4`, `GL_RGBA2`, 4 + `UNSIGNED_SHORT_4_4_4_4` | **high** |
| 0x04 | 2 | `A:1 R:5 G:5 B:5` halfword | `argb1555` | `GL_RGB5_A1`, 4 + `UNSIGNED_SHORT_5_5_5_1` | **high** (`Xpsb.so` `PICT_a1r5g5b5`) |
| 0x05 | 2 | `R:5 G:6 B:5` halfword | `rgb565` | `GL_RGB4`, `GL_RGB5`, `GL_R3_G3_B2`, 3 + `5_6_5` | **high** (`Xpsb.so` `PICT_r5g6b5`; also the 16-bit render target format) |
| 0x07 | 2 | two interleaved 8-bit channels | `al88` | `GL_LUMINANCE_ALPHA*`, 2 | **high** (`Xpsb.so` NV12 chroma) |
| 0x09 | 2 | 16-bit unsigned depth | `z16` | `GL_DEPTH_COMPONENT*` | **med** |
| 0x0c | 4 | `0xAARRGGBB` dword | `argb8888` | `GL_RGB8/10/12/16`, `GL_RGBA8/12/16`, 3, 4, `GL_COMPRESSED_*` | **high** (`Xpsb.so` `PICT_a8r8g8b8`; also the 32-bit render target format) |
| 0x0d | 4 | `0xAABBGGRR` dword | `rgba8888_rev` | *not reachable from GL* — `psbChooseTextureFormat` never returns it | **high** (`Xpsb.so` `PICT_a8b8g8r8`) |
| 0x14 | 8/block | DXT1 4x4 block, twiddled by block | `rgb_dxt1`, `rgba_dxt1` | `GL_COMPRESSED_RGB(A)_S3TC_DXT1_EXT`, `GL_RGB_S3TC`, `GL_RGB4_S3TC` — gated on the extension | **med** |
| 0x15 | 16/block | DXT3 4x4 block | `rgba_dxt3` | `GL_COMPRESSED_RGBA_S3TC_DXT3_EXT`, `GL_RGBA_S3TC`, `GL_RGBA4_S3TC` | **med** |
| 0x16 | 16/block | DXT5 4x4 block | `rgba_dxt5` | `GL_COMPRESSED_RGBA_S3TC_DXT5_EXT` | **med** |
| 0x1c | 2 | `Y U Y V` (YUY2 byte order) | `ycbcr_rev` | `GL_YCBCR_MESA` + `GL_UNSIGNED_SHORT_8_8_REV_MESA` | **high** (`Xpsb.so` `YUY2`) |
| 0x1d | 2 | `U Y V Y` (UYVY byte order) | `ycbcr` | `GL_YCBCR_MESA` + `GL_UNSIGNED_SHORT_8_8_MESA` / `UNSIGNED_BYTE` | **high** (`Xpsb.so` `UYVY`) |
| 0x01, 0x03, 0x06, 0x08, 0x0a, 0x0b, 0x0e-0x13, 0x17-0x1b, 0x1e, 0x1f | — | — | — | never emitted by either driver | **unknown** |

### 10.1 Verified on hardware

Every code in the table above was read out of the driver or `Xpsb.so`; none had
been *executed*. They have now been driven directly on the reference machine.

The format code lives in **bits [28:24]** of the texture state word at heap
`+0x34C`: the word is `0x60000000 | (code << 24) | (W-1) << 12 | (H-1)`.
`test/drmquad.c` gained a `-G <code>` option to write it raw
(`work/drmquad-texfmt-override.patch`); `-G 0x0c` reproduces the default render
byte for byte, which validates the field placement.

Sampling the centre texel — the source texel is the dword `0xFF1414C8`, i.e.
A=255 R=20 G=20 B=200 — gives:

| code | centre RGB | reading |
| --- | --- | --- |
| `0x0c` | `20 20 200` | `0xAARRGGBB` — **argb8888 confirmed** |
| `0x0d` | `200 20 20` | R and B exchanged — **`0xAABBGGRR` confirmed on hardware**, the code the table marked "not reachable from GL" |
| `0x00` | `0 0 200` | one 8-bit channel; 200 = `0xC8`, the low byte of the little-endian dword — **single channel confirmed** |
| `0x07` | `0 20 200` | two channels, `0xC8` and `0x14` — **al88 confirmed** |
| `0x02` | `68 204 136` | 32-bit texel reinterpreted as two 16-bit texels, consistent with argb4444 |
| `0x04` | `41 49 66` | consistent with argb1555 |
| `0x05` | `16 154 66` | consistent with rgb565 |
| `0x14` `0x15` `0x16` | `16 154 66` | all three identical, and identical to `0x05` |
| `0x1c` | `200 20 255` | **YUV→RGB converted in the texture unit** — no RGB reading of the source dword produces this |
| `0x1d` | `20 200 20` | likewise, and distinct from `0x1c`, matching the YUY2/UYVY byte-order difference |

Three results are new:

1. **`0x0d` works** and is exactly the byte-reversed 8888 the disassembly said
   it was. An open driver can use it to accept `GL_BGRA` uploads without the
   CPU swizzle `_mesa_texstore_argb8888` currently does.
2. **`0x1c`/`0x1d` do YUV colour conversion in hardware.** Both produce values
   unreachable by any RGB interpretation of the source bytes, and they differ
   from each other. That is a free YUV sampler for a video path.
3. **The DXT block decoder is real, and the block sizes are confirmed.** Feeding
   uncompressed data made `0x14`-`0x16` look identical to `0x05`, but that was a
   coincidence of the data. Two constructed blocks settle it — `-I` tiles raw
   bytes over the texture buffer, and because every block is identical the
   block-twiddle order does not matter.

   *Is it decoding indices at all?* A DXT1 block with `color0` = red
   (`0xF800`), `color1` = blue (`0x001F`) and **all indices = 1**
   (`0x55555555`) must decode to `color1` everywhere, while the same bytes read
   as rgb565 give red:

   | code | result |
   | --- | --- |
   | `0x05` rgb565 | `255 0 0` — red, the first halfword |
   | `0x14` `0x15` `0x16` | `0 0 255` — **blue: the indices were decoded** |

   *8-byte or 16-byte blocks?* A 16-byte pattern whose first half decodes to
   blue and whose second half is a green block (`color0` = `0x07E0`, indices 0):

   | code | centre | image |
   | --- | --- | --- |
   | `0x14` | `0 0 255` blue — colour from bytes 0-7 | **8-byte blocks** |
   | `0x15` | `0 255 0` green — colour from bytes 8-15 | **16-byte blocks** |
   | `0x16` | `0 255 0` green | 16-byte blocks, image byte-identical to `0x15` |

   So `0x14` is DXT1 (8-byte) and `0x15`/`0x16` are the 16-byte formats whose
   colour half is the *second* eight bytes — exactly the DXT3/DXT5 layout.

   *DXT3 or DXT5?* Settled with an alpha-consuming fragment program. SOP2's
   colour select 1 (`w1[8:6]`) takes the value **3 = `s1a`**, the alpha of
   source 1, so `sop2.skipinv.end o0, pa1, pa0, s1a.comp, zero, …`
   (`0x818400C5A0000080`) multiplies the texture colour by the *complement* of
   its own alpha — alpha 0 leaves the colour, alpha 1 blacks it out. Feeding a
   uniform-green colour half and an alpha half of `00 FF 00 00 00 00 00 00`:

   | code | interior histogram | reading |
   | --- | --- | --- |
   | `0x15` | green 3520 px **+ black 576 px** | some texels opaque — **4 bits of alpha per texel** |
   | `0x16` | green 4096 px, uniform | every texel took `alpha0 = 0x00` — **endpoints + indices** |

   Under DXT3 those bytes make texels 2 and 3 opaque and the rest transparent —
   2 of 16, and the measured 576/4096 is 14%, against 12.5% expected before
   filtering. Under DXT5 the same bytes are `alpha0 = 0x00`, `alpha1 = 0xFF`
   and all-zero indices, so every texel selects `alpha0` and the image is
   uniform. That is exactly the two encodings, so **`0x15` is DXT3 and `0x16`
   is DXT5, confirmed on hardware** — matching the driver's own format table.

   (Uniform alpha halves of `0x00` or `0xFF` render identically under both
   encodings, which is why the first attempt could not separate them.)

   Test blocks: `work/texfmt/`.

No format wedged the GPU; every run completed and the machine stayed healthy.

Channel *semantics* are not in the descriptor: `GL_ALPHA`, `GL_LUMINANCE` and
`GL_INTENSITY` all use code 0x00 and are told apart by the fragment program's
swizzle. `GL_BGRA` uploads are CPU-swizzled by `_mesa_texstore_argb8888`. Both
observations from `GL-IMPLEMENTATION.md` are consistent with the code: nothing in
`psb_set_texctrl` depends on the base format.

---

## 11. What an open implementation would have to write

Ordered by how much work each item is, and with the pieces that can simply be
copied from Mesa called out.

**Free — take from Mesa.**

- Format selection: a `ChooseTextureFormat` hook with the table in §2 and the
  `MESA_FORMAT_* → hw code` map in §10.
- All texel packing: `_mesa_texstore_argb8888`, `_mesa_texstore_rgb565`,
  `_mesa_texstore_argb4444`, `_mesa_texstore_argb1555`, `_mesa_texstore_al88`,
  `_mesa_texstore_a8/l8/i8`, `_mesa_texstore_z16`, `_mesa_texstore_ycbcr`. The
  closed driver uses precisely these and nothing else.
- Mip generation, `glGetTexImage`, and the software fallback fetch hooks,
  including `fetch_ext_rgba_dxt*`.
- The `_mesa_texformat_*` structs themselves.

**Must be written — layout.**

1. A mipmap tree with **two** backing buffers per texture: a linear staging
   surface and (when twiddled) a second surface of the same size. Fields needed
   per level: linear offset, twiddled offset, width, height, depth, pitch,
   `nr_images`, and a per-image (face/slice) offset array.
2. Linear layout: row pitch `cpp * ALIGN(w, 32)`; level *n* at
   `sum_{i<n} cpp * ALIGN(next_pow2(w_i), 32) * next_pow2(h_i)`.
3. Twiddled layout: level *n* at `cpp * sum_{i<n} (w_i * h_i)`, contiguous.
4. Cube layout: face stride `ALIGN(sum of level texel counts, 2048/cpp)` texels
   (4/cpp when the base width is 16 or less), image offsets in a per-level array,
   faces in GL enum order, square power-of-two faces only.
5. 3D layout: pitch = `width0` exactly, slices contiguous at `w*h`, levels
   contiguous at `w*h*d`.
6. Buffer allocation: one BO per surface, DRM flags `0x16000003`, alignment 64.

**Must be written — the twiddler.** A `linear → Morton` pass for
`cpp ∈ {1, 2, 4, 8, 16}`, 2D and 3D, with the bit assignment of §5.1
(bit 0 = y, bit 1 = x, bit 2 = z for 3D), non-square handled by appending the
longer axis's surplus bits above the interleave, and compressed formats twiddled
at 4x4-block granularity with `cpp` scaled by 4. The closed driver unrolls this
into 16x16, 4x4 and per-texel loops; a straightforward per-texel loop with a
precomputed interleave table is adequate and far shorter.

A policy decision is needed for *when* to twiddle. The closed driver's
"100 clean validations" heuristic is defensible; a simpler open policy is: twiddle
when the min filter mipmaps, when the format is compressed, or for cube/3D
(all mandatory), and otherwise stay linear. That skips the second BO entirely for
the common streaming-texture case.

**Must be written — the per-format shader swizzle.** §2.2. The sample instruction
returns hardware-unpacked, already-normalised channels; the fragment program must
apply a four-way source selector to turn them into `RGBA`. Five distinct swizzles
cover every supported format: identity, `BGRA→RGBA`, `RRRA`, `RRRR`, and whatever
0x053 turns out to be for `GL_ALPHA`. No unpack and no normalise code is needed —
the driver asserts the vendor compiler never emits any.

**Must be written — the descriptor.** The three live dwords of §1
(`uTextureStateSize == 3`), in particular:

- word 0: wrap codes from the table in §1.2, filter bits 13:10, anisotropy
  16:14, max LOD 20:17, LOD bias 26:21 as `(int)((clamp(bias,-3.875,4)+3.875)*8)`.
- word 1: `hwtextype << 29 | fmt << 24` plus either `(w-1)<<12 | (h-1)` (linear)
  or `log2w<<16 | log2d<<12 | log2h` (everything else).
- one `PSB_RELOC_OP_OFFSET` relocation per unit for the surface base address,
  raw and unshifted (`emit-pixel-shader.md` §3.6). No per-level, per-face or
  per-slice relocation.

**Deliberately not needed.**

- No 2D-engine blit path for uploads. `memcpy` and `_mesa_texstore_*` are what
  the vendor driver does, and the surfaces are CPU-mappable.
- No hardware DXT compressor. DXT data arrives already compressed and is copied
  verbatim.
- No software DXT decompressor for the sampling path — the hardware does it.

**Open questions an implementation will hit.**

| question | why it matters | how to settle it |
| --- | --- | --- |
| Does `GL_REPEAT` work on a linear NPOT surface? | decides whether NPOT needs a pow2-padded twiddled copy | NPOT texture, `GL_REPEAT`, coords in [0,3]; see where the seam lands |
| Can a linear surface carry a mip chain, and at what level stride? | decides whether NPOT mipmapping is possible at all | §3.2 settling test |
| What is wrap code 7 (`Xpsb_clampGL`)? | possibly a real `GL_CLAMP_TO_BORDER` | emit code 7 with a distinctive border colour candidate register |
| Is there a border colour register? | `GL_ARB_texture_border_clamp` is advertised but unimplemented | sweep the unknown descriptor dwords / TAG registers |
| Word 0 bits 1, 27-29, 31 and word 1 bit 31 | five unexplored bits in the sampler state | bit sweep against a known-good draw |
| Shader swizzle word 0x053 for `GL_ALPHA` | the one arm of §2.2 that does not decode as four 3-bit selectors | dump the compiled USE program for an `GL_ALPHA8` texture |
| 19 unassigned format codes | the field is 5 bits and only 13 codes are known | bit sweep with a known texel pattern; expect at least sRGB and float variants to be absent |
| Does the hardware use the same 2 KiB cube face alignment? | a 24x24 cube renders wrong if not | 24x24 cube map with per-face colours |
| Are 16 sampler slots real? | doubles the usable texture units | requires a hand-built descriptor block; the vendor driver cannot reach it |
