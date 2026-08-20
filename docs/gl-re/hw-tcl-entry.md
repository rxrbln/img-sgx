# The hardware TCL entry point — `0x4626C` reversed

Copyright (C) 2026 Rene Rebe <rene@exactco.de>

Target: `upstream/src/xpsb-glx_0.19-0ubuntu1ppa10.04/xpsb-glx-0.19/dri/psb_dri.so`
(ELF32 i386 PIC DSO, local symbols stripped, md5 `678f5ccd98ff93d352c1e0b1aeda8bce`).
All addresses are link-time VMAs. For the first `PT_LOAD` (vaddr 0 … 0x2b1370)
VMA == file offset. `_GLOBAL_OFFSET_TABLE_` = `0x2baff4`, so a PIC reference
`lea -0xNNNN(%ebx)` after the thunk at `0x1ead7` resolves to `0x2baff4 - 0xNNNN`.

This document closes the single largest hole listed in `vertex-pipeline.md`
§8.3: *"the hardware TCL path is entirely unreversed; `0x4626c` is the funnel."*
Everything here is static analysis only — **no capture of this path exists**,
because reaching it needs a draw of more than 4999 vertices (`vertex-pipeline.md`
§1.1) and the reference machine was unavailable.

Confidence markers used throughout:

* **CONFIRMED** — read directly off the disassembly, or off shipped source that
  the binary provably links.
* **LIKELY** — inference; the reasoning is always stated.
* **not determined** — I could not settle it. There are several.

---

## 0. The one-paragraph answer

`0x4626C` is **not** a hardware submission routine, a command-stream builder or
a DMA packer. It is a private, hardware-TCL-only **re-implementation of
`clip_vb()`** — the same open-source Tungsten Graphics `clip/clip_context.c`
function the software path uses at `0xdcc4a` — with the software primitive
pipeline, the vertex-header builder and the `clip_vb_state` callback surgically
removed. Its first argument is a `struct clip_context *`, not an opaque driver
object; the `call *0x8(%edx)` is `clip->callbacks.validate_state(clip->callbacks.driver)`,
i.e. the driver's state-atom runner, not a render vtable. After that it force-installs
the `clip_noop` renderer over the hardware renderer, allocates a vertex block from
`psb_vb.c`, runs `vf_emit_vertices` and then walks `VB->Primitive[]` exactly as
`clip_vb` does, calling `set_prim` / `draw_prim` / `draw_indexed_prim` /
`release_vertices` on the *same* `pbr_*` vtable as the software path. **The
hardware TCL path therefore reaches the identical submission chain already
documented in `scene-management.md` and `vertex-pipeline.md` §5–§6.** What
differs is entirely *state*: the vertex layout, the viewport, and the vertex
USSE/PDS program — all of which are (re-)emitted from inside the
`validate_state` call at `0x46288`.

---

## 1. Argument 1 is `struct clip_context *`

`vertex-pipeline.md` §1.1 calls the first argument "`psb->[0x13ba0]`, some
driver object". It is the clip context. **CONFIRMED** two independent ways.

### 1.1 Provenance

```
48d26:  movl  %edx,-0x18(%ebp)              ; callbacks.driver       = ctx
48d29:  lea   -0x2721a4(%ebx),%eax          ; = 0x48E50
48d2f:  movl  %eax,-0x10(%ebp)              ; callbacks.validate_state
48d32:  lea   -0x272ec4(%ebx),%eax          ; = 0x48130
48d38:  movl  %eax,-0x14(%ebp)              ; callbacks.set_vb_state
48d3b:  lea   -0x18(%ebp),%eax
48d41:  call  dd23d <clip_create@@Base>
48d46:  mov   0x8(%ebp),%ecx
48d49:  mov   %eax,0x13ba0(%ecx)            ; ctx->[0x13ba0] = clip_create(&cb)
```

`struct clip_callbacks` from the shipped `clip/clip_context.h` is
`{ void *driver; void (*set_vb_state)(...); void (*validate_state)(void*); }`
at +0x0/+0x4/+0x8. So:

| slot | value | what it is |
| --- | --- | --- |
| `clip->callbacks.driver` (+0x00) | `GLcontext *` | |
| `clip->callbacks.set_vb_state` (+0x04) | **`0x48130`** | `ctx[0x13bc4] = *vb_state; ctx[0x13af0] \|= 2` |
| `clip->callbacks.validate_state` (+0x08) | **`0x48E50`** | run the state atoms, then set the engine mode |

### 1.2 Offset proof

Every offset `0x4626C` touches lands exactly on a `struct clip_context` field,
using the layout from `clip/clip_context.h` under `#define CLIP_PRIVATE`
(i386, `VF_ATTRIB_MAX` = 32, `sizeof(struct vf_attr_map)` = 12):

| offset | field | site in `0x4626C` |
| --- | --- | --- |
| `+0x000` | `callbacks.driver` | `46283` |
| `+0x008` | `callbacks.validate_state` | `46288` |
| `+0x030` | `vb_prims` | `46493` (cleared) |
| `+0x0f8` | `hw` (the hardware `clip_render *`) | `4628e` |
| `+0x0fc` | `hw_attrs[32]` | `462b7` |
| `+0x27c` | `hw_attr_count` | `462c2` |
| `+0x280` | `hw_vertex_size` | `462ce` |
| `+0x284` | `hw_vf` | `462da` |
| `+0x288` | `noop` (the `clip_noop` `clip_render *`) | `46298`, `462a9` |
| `+0x420` | `vb.render` | `462af`, `462fd`, … |
| `+0x424` | `vb.render_prim` | `462e6`, `463da` |
| `+0x428` | `vb.vf` | `462e0`, `46335`, `4635a` |
| `+0x42c` | `vb.attrs` | `462bc` |
| `+0x430` | `vb.attr_count` | `462c8` |
| `+0x434` | `vb.vertex_size` | `462d4`, `4630d`, `46465` |
| `+0x438` | `vb.verts` | `4631d`, `46343`, `4646f`, `46482` |
| `+0x43c` | `in_vb` (GLboolean) | `4648c` (cleared) |
| `+0x43d` | `revalidate` (GLboolean) | `462f6` (cleared) |

Twelve independent hits, no misses. **CONFIRMED.**

The `struct clip_render` vtable offsets used are equally unambiguous
(`clip_context.h`): `+0x08 start_render`, `+0x0c allocate_vertices`,
`+0x10 set_prim`, `+0x14 emit_state`, `+0x18 draw_prim`,
`+0x1c draw_indexed_prim`, `+0x20 clear_rect`, `+0x24 release_vertices`,
`+0x28 flush`, `+0x2c destroy`.

---

## 2. Signature and calling convention

```c
/* cdecl, i386 SysV, no return value (%eax dead at 0x4649a) */
void psb_hw_clip_vb( struct clip_context *clip,     /* 0x08(%ebp) */
                     struct vertex_buffer *VB );    /* 0x0c(%ebp) */
```

**CONFIRMED**: `push %ebp; mov %esp,%ebp; push %edi/%esi/%ebx; sub $0x3c,%esp`,
callee-saved registers restored, `ret` with no `%eax` set-up, caller `0x52F57`
does not use the result and returns a hard `$0x0` (`GL_FALSE`) at `0x52F5C`.
Frame: `0x3c` bytes of locals + outgoing args; the stack is not aligned to 16,
so this is `-mpreferred-stack-boundary=2` code like the rest of the driver.

`%ebx` is loaded with the GOT base at `0x4627a` and then **never used** —
evidence that a PIC reference (an `assert` or a `_mesa_printf`) was present in
the source and optimised away. That is why the function carries no string and
cannot be attributed to a source file (§9).

Local slots:

| slot | use |
| --- | --- |
| `-0x10(%ebp)` | `GLuint first` — out-param of `clip_prim_info` |
| `-0x14(%ebp)` | `GLuint incr` — out-param of `clip_prim_info` |
| `-0x20(%ebp)` | byte offset into `VB->Primitive[]` (steps by 12) |
| `-0x24(%ebp)` | `prim->start` |
| `-0x28(%ebp)` | loop counter `i` |
| `-0x2c(%ebp)` | cached `&incr` |
| `-0x34(%ebp)` | copy of `incr` for the `divl` |

---

## 3. Annotated disassembly

### 3.1 Block A — validate driver state (`0x4626C`–`0x4628A`)

```
4626c:  push %ebp / mov %esp,%ebp / push edi,esi,ebx / sub $0x3c,%esp
46275:  call 1ead7 <__i686.get_pc_thunk.bx>
4627a:  add  $0x274d7a,%ebx                 ; ebx = 0x2baff4 (unused)
46280:  mov  0x8(%ebp),%edx                 ; clip
46283:  mov  (%edx),%eax                    ; clip->callbacks.driver == ctx
46285:  mov  %eax,(%esp)
46288:  call *0x8(%edx)                     ; clip->callbacks.validate_state(ctx)
                                            ; == 0x48E50
```

This is `clip_vb`'s `clip->callbacks.validate_state( clip->callbacks.driver )`
verbatim. **CONFIRMED.**

`0x48E50` is (**CONFIRMED**):

```c
static void psb_validate_state( GLcontext *ctx )      /* name inferred */
{
   psb_run_atoms( ctx );                              /* 0x4F3EF */
   if (ctx->[0x13b88] == ctx->[0x13b84])
        intel_frame_set_mode( ctx->[0x13b8c], 3 );    /* 0x51860, hw 3D mode */
   else intel_frame_set_mode( ctx->[0x13b8c], 4 );    /* swrast 3D mode */
}
```

`0x4F3EF` is the state-atom runner already described in `state-model.md`:

```
4f3fa:  edi = ctx + 0x13aec                 ; [0] = Mesa dirty, [1] = psb dirty
4f403:  if (ctx->[0x13b7c]) skip the ctx snapshot          ; metaops active (LIKELY)
4f457:  for (i = 0; i < ctx->[0x13af8]; i++) {
4f45d:      atom = ctx->[0x13af4][i];
4f463:      if ((atom->mesa_mask & dirty[0]) || (atom->psb_mask & dirty[1]))
4f475:          atom->emit( ctx );                        ; *0xc(atom)
        }
4f480:  dirty[0] = dirty[1] = 0;
```

**This is where every hardware register write, every PDS/USSE upload and every
MTE/ISP state block on the hardware TCL path happens.** `0x4626C` itself
performs none. See §7.

`0x51860` = `intel_frame_set_mode(tracker, mode)`, `intel_frame_tracker.c:158/195`
(assert strings at `0x260778` / `0x260730`). Two `%ebx`-relative jump tables:

```
exit table  0x260748  [0..5] = { 0x51906, 0x51906, 0x51906, 0x518c7, 0x518b2, 0x51906 }
entry table 0x260760  [0..5] = { 0x5197f, 0x5192a, 0x5191e, 0x519be, 0x51992, 0x51a0c }
```

| mode | entering | leaving |
| --- | --- | --- |
| 3 | `ctx[0x13b84]->start_render(render, 0)` — the `pbr_*` hardware renderer | `ctx[0x13b84]->flush(render, finished_frame)` = `pbr_flush` `0x2673D` |
| 4 | `intel_flush_renderbuffers`, then `ctx[0x13b80]->start_render(render, 0)` — the swrast renderer | `ctx[0x13b80]->flush(...)` |

So `pbr_start_render` (`0x26DBD`) — and hence `psb_scene_create` — is reached
from *inside* `0x4626C`, on the first draw after a flush. **CONFIRMED.**

### 3.2 Block B — inlined `clip_validate_state`, noop branch only (`0x4628B`–`0x462F8`)

```
4628e:  mov  0xf8(%ecx),%eax                ; clip->hw
46298:  mov  0x288(%ecx),%eax               ; clip->noop
462a1:  call dd682 <clip_noop_set_hw_render@@Base>   ; noop->hw = clip->hw
462af:  mov  %edx,0x420(%edi)               ; clip->vb.render      = clip->noop
462bc:  mov  clip+0xfc,0x42c(%edi)          ; clip->vb.attrs       = clip->hw_attrs
462c8:  mov  0x27c(%edi),… ->0x430(%edi)    ; clip->vb.attr_count  = clip->hw_attr_count
462d4:  mov  0x280(%edi),… ->0x434(%edi)    ; clip->vb.vertex_size = clip->hw_vertex_size
462e0:  mov  0x284(%edi),… ->0x428(%edi)    ; clip->vb.vf          = clip->hw_vf
462f3:  call *0x10(%edx)                    ; vb.render->set_prim(render, vb.render_prim)
462f6:  movb $0x0,0x43d(%edi)               ; clip->revalidate = 0
```

Compare with `clip_context.c`'s `clip_validate_state()`:

```c
   clip->prim_pipe_active = clip_pipe_validate_state( clip->prim );
   if (clip->prim_pipe_active) { ...prim pipe branch... }
   else {
      clip_noop_set_hw_render( clip->noop, clip->hw );
      clip->vb.render     = clip->noop;
      clip->vb.attrs      = clip->hw_attrs;
      clip->vb.attr_count = clip->hw_attr_count;
      clip->vb.vertex_size= clip->hw_vertex_size;
      clip->vb.vf         = clip->hw_vf;
   }
   clip->vb.render->set_prim( clip->vb.render, clip->vb.render_prim );
   clip->revalidate = 0;
```

It is the *else* branch, **unconditionally, and without the
`if (clip->revalidate)` guard**. **CONFIRMED.** Consequences in §6.

### 3.3 Block C — allocate and emit the vertex block (`0x462FD`–`0x46367`)

```
462fd:  edx = clip->vb.render
46306:  eax = VB->[0x04]                    ; VB->Count
4630d:  eax = clip->vb.vertex_size
4631a:  call *0xc(%edx)                     ; verts = render->allocate_vertices(
                                            ;             render, vertex_size, VB->Count)
4631d:  clip->vb.verts = eax

46323:  arg3 = 0
4632b:  arg2 = VB + 0x74                    ; VB->AttribPtr
46335:  arg1 = clip->vb.vf
4633e:  call d8000 <vf_set_sources@@Base>   ; vf_set_sources(vf, VB->AttribPtr, 0)

46343:  arg3 = clip->vb.verts
46350:  arg2 = VB->Count
4635a:  arg1 = clip->vb.vf
46363:  call d809e <vf_emit_vertices@@Base> ; vf_emit_vertices(vf, VB->Count, verts)

46368:  if (VB->[0x70] /* PrimitiveCount */ == 0) goto 46452
```

Byte-for-byte `clip_vb`'s allocate / bind / emit sequence. **CONFIRMED.**

### 3.4 Block D — the primitive loop (`0x46372`–`0x4644C`)

```
46372:  i = 0;  off = 0;  tmp = &incr
loop 46386:
4638c:  p    = VB->Primitive + off
4638f:  mode = (GLubyte)p->[0]              ; _mesa_prim.mode, an 8-bit bitfield
46392:  start= p->[4]                       ; -0x24(%ebp)
463a9:  call dcb01 <clip_prim_info@@Base>   ; clip_prim_info(mode, &first, &incr)
                                            ; return value DISCARDED (as in clip_vb)
463bd:  count = p->[8]
463c1:  if (first > count)          goto next          ; trim() -> 0
463ce:  edx = (count - first) % incr        ; the classic divl
463d3:  length = count - edx
463d5:  if (length == 0)            goto next
463da:  if (clip->vb.render_prim != mode) {
463e2:      clip->vb.render_prim = mode;
463f5:      render->set_prim( render, mode );          ; *0x10
        }
463fb:  if (VB->Elts /* +0x08 */) {
4641c:      render->draw_indexed_prim( render, VB->Elts + start, length );   ; *0x1c
        } else {
46438:      render->draw_prim( render, start, length );                      ; *0x18
        }
next 4643b:
4643b:  i++;  off += 0xc
46449:  if (i < VB->PrimitiveCount) goto loop
```

Identical to `clip_vb`'s loop, including the discarded `clip_prim_info` return
and the `trim()` open-coded as `count - (count - first) % incr`. **CONFIRMED.**

`0xc` per iteration confirms `sizeof(struct _mesa_prim)` = 12 with `mode` as
the low byte of the leading bitfield word.

### 3.5 Block E — epilogue (`0x46452`–`0x464A1`)

```
46452:  edx = clip->vb.render
4645e:  arg4 = VB->Count
46465:  arg3 = clip->vb.vertex_size
4646f:  arg2 = clip->vb.verts
4647c:  call *0x24(%edx)                    ; render->release_vertices(render, verts,
                                            ;         vertex_size, VB->Count)
46482:  clip->vb.verts = NULL
4648c:  clip->in_vb    = 0                  ; (+0x43c)
46493:  clip->vb_prims = 0                  ; (+0x30)
4649a:  epilogue, ret
```

The function ends at `0x464A1`. `0x464A2`/`0x464A3` are `nop` padding.
**CONFIRMED.**

---

## 4. Callee inventory

Direct calls:

| site | target | purpose |
| --- | --- | --- |
| `46275` | `0x1ead7` | `__i686.get_pc_thunk.bx` |
| `46288` | **indirect** `*0x8(clip)` → `0x48E50` | run all state atoms, then select engine mode 3 or 4 |
| `462a1` | `0xdd682` `clip_noop_set_hw_render` | `noop->hw = clip->hw` (open source, `clip_noop.c`) |
| `462f3` | **indirect** `*0x10(render)` → `0xdd5f2` `noop_set_prim` | latch GL prim, translate `LINE_LOOP`/`QUADS`/`QUAD_STRIP`, forward to `pbr_set_prim` |
| `4631a` | **indirect** `*0xc(render)` → `0xdd5d0` `noop_allocate_vertices` | forward to `pbr_allocate_vertices` `0x26C9F` |
| `4633e` | `0xd8000` `vf_set_sources` | bind `VB->AttribPtr[]` as the emit sources, `start = 0` |
| `46363` | `0xd809e` `vf_emit_vertices` | build `VB->Count` hardware vertices into `verts` |
| `463a9` | `0xdcb01` `clip_prim_info` | `first`/`incr` per GL primitive mode |
| `4641c` | **indirect** `*0x1c(render)` → `0xddb20` `noop_split_indexed_prim` | split at `hw->limits.max_indices` (16384) with strip/fan replay, then `noop_draw_indexed_prim` → `pbr_draw_indexed_prim` `0x26896` |
| `46438` | **indirect** `*0x18(render)` → `0xdd6ff` `noop_draw_prim` | translate `LINE_LOOP`/quads, else forward to `pbr_draw_prim` `0x26A0F` |
| `4647c` | **indirect** `*0x24(render)` → `0xdd659` `noop_release_vertices` | forward to `pbr_release_vertices` `0x267E2` |

The `clip_noop` vtable is built by `clip_create_noop_render` at `0xdd690`
(**CONFIRMED**, `%ebx` = `0x2baff4`):

| slot | value | function |
| --- | --- | --- |
| `+0x00 name` / `+0x04 max_indices` | 0 / 0 | left zero by `_mesa_calloc(0x38)` |
| `+0x08 start_render` | `NULL` (explicit `movl $0`) | — |
| `+0x0c allocate_vertices` | `0xDD5D0` | `noop_allocate_vertices` |
| `+0x10 set_prim` | `0xDD5F2` | `noop_set_prim` |
| `+0x14 emit_state` | `NULL` | never invoked anywhere |
| `+0x18 draw_prim` | `0xDD6FF` | `noop_draw_prim` |
| `+0x1c draw_indexed_prim` | `0xDDB20` | `noop_split_indexed_prim` |
| `+0x20 clear_rect` | `NULL` | — |
| `+0x24 release_vertices` | `0xDD659` | `noop_release_vertices` |
| `+0x28 flush` | `NULL` | — |
| `+0x2c destroy` | `0xDD8CD` | `noop_destroy_context` |

`clip->hw`, the renderer `noop` forwards to, is one of two objects, chosen by
state atom 2 (`0x2D124`) which calls `clip_set_render` at `0x2D18F`:

```
2d147:  if (ctx->[0x13b7c])                      render = ctx->[0x13b84];   /* metaops (LIKELY) */
2d158:  else if (ctx->[0x13bd8] != 0)            render = ctx->[0x13b80];   /* fallback mask */
2d161:  else if ((u16)ctx->[0x13bc8] & ctx->[0x13bd4]) render = ctx->[0x13b80];
2d174:  else                                     render = ctx->[0x13b84];
2d17a:  if (ctx->[0x13b88] != render) { clip_set_render(ctx->[0x13ba0], render);
                                        ctx->[0x13b88] = render; }
```

| object | created at | vtable |
| --- | --- | --- |
| `ctx[0x13b84]` — **hardware** | `pbr_create_context` `0x26678` (`psb_render.c`) | name `0x2A57EB` (`""`), `max_indices = 0x4000`, `start_render 0x26DBD`, `allocate_vertices 0x26C9F`, `set_prim 0x26AA1`, `emit_state NULL`, `draw_prim 0x26A0F`, `draw_indexed_prim 0x26896`, `clear_rect NULL`, `release_vertices 0x267E2`, `flush 0x2673D`, `destroy 0x26FDF` |
| `ctx[0x13b80]` — **swrast** | `0x53166`, `_mesa_calloc(0x48)`; **LIKELY** `intel_swrast.c` from the `swrender_*` names of its slots, although `binary-map.md` §1.6 tiles that address into `intel_metaops.c` | name `0x2A57EB` (`""`), `max_indices = 0xffffffff`, `start_render 0x5315C`, `allocate_vertices 0x53F62` (`swrender_allocate_vertices`), `set_prim 0x5314E`, `draw_prim 0x53BD9` (`swrender_draw_prim`), `draw_indexed_prim 0x537EB` (`swrender_draw_indexed_prim`), `release_vertices 0x53211`, `flush 0x53161`, `destroy 0x531EE` |

On the hardware TCL path `clip->hw` is **LIKELY always** `ctx[0x13b84]`, the
`pbr_*` renderer: the caller's own predicates at `0x52E87` / `0x52E94` /
`0x52EA1` test exactly the same three conditions as `0x2D124` and route to the
software TNL whenever they would select `ctx[0x13b80]`. Not *proven*, because
`0x4626C` reads `clip->hw` rather than recomputing it, and atom 2 only re-runs
when `ctx[0x13af0] & 0x74` is set.

---

## 5. What is read from `struct vertex_buffer`

`VB` is `&tnl->vb` (`tnl+0x440`). Offsets are relative to `VB`, from Mesa 7.4
`tnl/t_context.h:192` (i386, `MAX_TEXTURE_COORD_UNITS` = 8):

| offset | field | read at | used for |
| --- | --- | --- | --- |
| `+0x04` | `GLuint Count` | `46306`, `46350`, `4645e` | `allocate_vertices` count, `vf_emit_vertices` count, `release_vertices` count |
| `+0x08` | `GLuint *Elts` | `463fb` | indexed vs. non-indexed dispatch |
| `+0x6c` | `const struct _mesa_prim *Primitive` | `4638c`, `463b7` | primitive array base |
| `+0x70` | `GLuint PrimitiveCount` | `46368`, `46449` | loop bound |
| `+0x74` | `GLvector4f *AttribPtr[]` | `4632b` | passed whole to `vf_set_sources` |

Per `_mesa_prim` element (12 bytes): `+0x0` `mode` (low byte of the bitfield
word), `+0x4` `start`, `+0x8` `count`.

**`VB->Size`, `ObjPtr`, `ClipPtr`, `ClipMask`, `ClipOrMask`, `EdgeFlag`,
`ColorPtr[1]`, `SecondaryColorPtr[1]` are never read.** That is the direct
signature of the missing `build_vertex_headers()` and of the missing
`prim_pipe_active` branch — see §6.

Writes into `VB`: **none.** The one write that the hardware path needs,
`VB->AttribPtr[0] = VB->ObjPtr`, is done by the caller at `0x52F09` before the
call.

---

## 6. Differences from `clip_vb` (`0xdcc4a`) and what they imply

`clip_vb` is open source and compiled into this same binary. Diffing the two
gives a precise list.

| # | `clip_vb` does | `0x4626C` | consequence |
| --- | --- | --- | --- |
| 1 | scans `VB->Primitive[]` building `prims \|= 1 << reduced_prim[mode]`, updates `clip->vb_prims`, calls `clip_pipe_invalidate` | **absent** | the primitive-class mask is not recomputed; `clip->vb_prims` is only *cleared* at `0x46493` |
| 2 | `update_vb_state()` → `callbacks.set_vb_state(driver, &vb_state)` | **absent** | `ctx[0x13bc4]` is not updated and psb dirty bit `0x2` is not set from here; the driver is never told about `VB->ClipOrMask` |
| 3 | `if (clip->revalidate) clip_validate_state(clip)` | **inlined unconditionally, `else` branch only** | the prim pipeline can never be selected on this path |
| 4 | `clip->prim_pipe_active` branch: `AttribPtr[BFC0/BFC1/CLIP_POS]` + `build_vertex_headers()` | **absent** | no `vertex_header` attribute, no clip masks, no edge flags |
| 5 | `clip->in_vb = 1` before the work | **absent**; only `in_vb = 0` at the end | `assert(!clip->in_vb)` in `clip_set_*` cannot fire from inside this call |
| 6 | leaves `clip->revalidate` at 0 after validating | sets `revalidate = 0` **without** running `clip_pipe_validate_state` | `clip->prim_pipe_active` keeps a stale value |

Reading (1)+(3)+(4) together: **the hardware TCL path bypasses the entire
software primitive pipeline.** No `clip_pipe_clip`, `_cull`, `_twoside`,
`_offset`, `_unfilled`, `_wide`, `_stipple`, `_flatshade`, `_emit`. That is
consistent with, and is the mechanism behind, the eight predicate tests the
caller performs at `0x52E49`–`0x52EB4` before it dares to take this path — the
path is only legal when none of those CPU stages would be needed.
**CONFIRMED** for the absence, **LIKELY** for "that is why the predicates exist".

Difference (6) looks like a latent hazard: a hardware-TCL draw consumes the
`revalidate` flag but leaves `prim_pipe_active` untouched, so a subsequent
*software* `clip_vb` will skip `clip_validate_state` and use whatever
`clip->vb.*` this function installed (`hw_attrs` / `hw_vf` / the noop render).
In practice `psb_calculate_vertex_format` calls `clip_set_hw_vertex_format`
(which sets `revalidate = 1`) whenever the layout word or the attribute map
changes, and switching between the paths always changes the layout (§8), so the
hazard is **LIKELY** unreachable — but it is not structurally prevented.
**Not determined** whether any state sequence can actually hit it.

---

## 7. Where the draw goes — and the answer to "command stream or DMA?"

Neither, directly. `0x4626C` builds nothing itself. The chain from the
indirect calls, all **CONFIRMED**:

```
0x4626C
 ├─ *0x8(clip)  -> 0x48E50 -> 0x4F3EF  state atoms  (all hardware programming)
 │                        -> 0x51860  intel_frame_set_mode(3)
 │                                    -> pbr_start_render 0x26DBD -> psb_scene_create
 ├─ *0xc  -> noop_allocate_vertices 0xDD5D0
 │            -> pbr_allocate_vertices 0x26C9F   (psb_render.c)
 │                 -> psb_vb.c sub-allocator      (LIKELY psb_vbm_alloc_vb)
 ├─ vf_emit_vertices 0xD809E     -> writes the packed float record into the vertex BO
 ├─ *0x10 -> noop_set_prim 0xDD5F2 -> pbr_set_prim 0x26AA1
 │                                    -> hw_prim_tab[mode] @0x258040 -> pbr->[0x3c]
 ├─ *0x18 -> noop_draw_prim 0xDD6FF -> pbr_draw_prim 0x26A0F
 │                                    -> identity index array, then 0x26896
 ├─ *0x1c -> noop_split_indexed_prim 0xDDB20 -> pbr_draw_indexed_prim 0x26896
 │                 -> psb_scene_draw_elements 0x27FA0   (psb_scene_draw.c)
 │                 -> psb_ta_index_list      0x3B890   (psb_ta.c)  <- THE draw record
 └─ *0x24 -> noop_release_vertices 0xDD659 -> pbr_release_vertices 0x267E2
                  -> 0x3F382 (LIKELY psb_vbm_release_vb, psb_vb.c)
```

That is exactly the chain `vertex-pipeline.md` §5–§6 and
`scene-management.md` §8 already document for the software path. **The
hardware TCL path produces the same 7-dword draw record, the same 16-bit index
buffer, the same scene, and the same single submission function `0x37B51`.**
There is no second command-stream builder and no alternative submission
routine. **CONFIRMED.**

Two members of that chain deserve a note because the hardware path exercises
them more than the software one does:

**`pbr_draw_prim` `0x26A0F`** — never described before. `VB->Elts` is `NULL`
for a plain `glDrawArrays`, and 5000+ vertices from `glDrawArrays` is the
canonical way into this path, so this is the *primary* entry on the hardware
path (**LIKELY**). It maintains an identity index array in `pbr->[0x34]` with
capacity `pbr->[0x38]`:

```
26a2c:  if (pbr->[0x38] < start + nr) {         /* grow */
26a31:      pbr->[0x38] = 0x100;
26a3e:      free(pbr->[0x34]);
26a4a:      while (pbr->[0x38] < start + nr) pbr->[0x38] *= 2;
26a59:      pbr->[0x34] = malloc(4 * pbr->[0x38]);
26a6c:      for (i = 0; i < pbr->[0x38]; i++) pbr->[0x34][i] = i;
        }
26a94:  pbr_draw_indexed_prim( render, pbr->[0x34] + start, nr );
```

So **`glDrawArrays` is converted to `glDrawElements` with an identity `GLuint`
index list on the CPU**, then folded down to 16-bit indices by
`psb_scene_draw_elements`. **CONFIRMED.** Note the growth path `free()`s before
computing the new size and starts from `0x100` each time — it never shrinks
below a doubling of the request, so it is correct, just wasteful.

**`pbr_draw_indexed_prim` `0x26896`** — tracks `max(index)+1` into
`pbr->[0x40]` (`vertices_used`), expands `GL_LINE_STRIP` to a line list
(`2n-2`), then asserts **`ctx->[0x13af0] == 0`** (`psb_render.c:344`) before
calling `psb_scene_draw_elements`. That assert is load-bearing for this
document: it means **every psb dirty bit must have been consumed before the
first `draw_*` call**, which is precisely what the `validate_state` at
`0x46288` guarantees. **CONFIRMED.**

### 7.1 Hardware register writes and PDS/USSE setup

**Inside `0x4626C`: none.** No MMIO, no BO map, no relocation, no PDS or USSE
word is written by any instruction between `0x4626C` and `0x464A1`.
**CONFIRMED.**

They happen one level down, in the atom runner reached from `0x46288`. The
caller sets exactly two dirty bits before calling (`0x52F33`, `0x52F3D`):

```
ctx->[0x13aec] |= 0x01000000        ; _NEW_BUFFERS   (mtypes.h:2735)
ctx->[0x13af0] |= 0x00000002        ; psb private bit 1
```

Cross-referencing the atom table in `state-model.md` §"The seventeen atoms"
(masks read off the binary there; the intersection below is arithmetic on those
masks, **CONFIRMED**; the *interpretation* is **LIKELY**):

| atom | emit | fires because | what it programs |
| --- | --- | --- | --- |
| 1 | `0x2B652` | `_NEW_BUFFERS` | `clip_set_state()` — and it sets `clip->revalidate = 1` |
| 4 | `0x2ED5C` | `_NEW_BUFFERS` | `clip_set_viewport()` — CPU-side `vf` scale/translate |
| 8 | `0x2DAAD` | psb `0x242 & 2` | `psb_calculate_vertex_format` — **rebuilds the vertex layout every hardware-TCL draw** |
| 9 | `0x2D940` | psb `0x00100002 & 2` | the **primitive-pipeline** vertex format → `clip_set_prim_vertex_format()` (not a PDS program) |
| 10 | `0x2BFDF` | `_NEW_BUFFERS` | ISP: depth, stencil, polygon offset, object type |
| 11 | `0x2BC07` | `_NEW_BUFFERS` | cull / front face / shade model |
| 12 | `0x2BE59` | `_NEW_BUFFERS` | **the hardware viewport transform (6 floats)** |
| 16 | `0x2D1A8` | `_NEW_BUFFERS` | scissor rectangle |

Atoms 0, 2, 3, 5, 6, 7, 13, 14 and 15 do **not** fire: neither `_NEW_BUFFERS`
nor psb bit 1 is in their masks. In particular the 0x150-byte MTE state block
(atom 15, `COLOR` / psb `0x05460200`) is *not* re-emitted by this preamble.

Atom 1 is why §6 difference (3)/(6) matters: it runs on **every** hardware-TCL
draw (the caller forces `_NEW_BUFFERS`) and sets `clip->revalidate = 1`, which
`0x4626C` then clears at `0x462F6` after doing the noop-branch work by hand.
The inlined `clip_validate_state` is therefore a *required* replacement, not an
optimisation. **CONFIRMED** given the atom-1 mask from `state-model.md`.

This is internally coherent and is the strongest structural evidence in this
document. Atom 8 reads `*g_hwtnl` (`0x2bb280`), which the caller has left at 1
on this path, and therefore takes the **hardware** branch of
`psb_calculate_vertex_format` (`vertex-pipeline.md` §3.1) — position
`EMIT_4F`, *untransformed*. Because the CPU no longer applies
`EMIT_4F_VIEWPORT`, the hardware viewport transform (atom 12) must be
programmed, and `_NEW_BUFFERS` is what forces it. Atom 9 rebuilds the vertex
map the CPU primitive pipeline uses. **The two dirty
bits the caller sets are exactly the set needed to switch the hardware from
"consume pre-transformed screen-space vertices" to "run a vertex program".**

**Determined since, and then corrected.** An earlier reading of the capture said
the vertex PDS program is four dwords at heap `+0x4610` and that the hardware
path differs by "exactly one extra `DOUTD`". Both are wrong. `+0x4610` is
**entirely zero on the software path**, and none of the instruction words there
is emitted by either uploader — they come from `emit_mte_state`,
`emit_input_const_state` and one unnamed emitter. The program at `+0x4610`
exists only on the hardware path, and its two `DOUTD`s are the two halves of a
single 17-dword transfer split at the sixteen-dword burst limit, not one DMA
plus a constants DMA.

**How the uploaders are reached is now answered.** The only call site of
`upload_vs_pds_primary_hw` is inside `0x29DD9` — a **per-vertex-buffer PDS
program cache** with a build-on-miss tail. It walks an MRU list at
`state+0x3f8`, matching on `vb->[0x14]` and, when `*g_hwtnl` is set, also
`vb->[0x18]`; on the software path it matches `vb->[0x10]` instead. A miss
builds a new program. The vertex stride in bytes is stashed at `state+0x4b0`
on the way in.

Both uploaders emit **byte-identical PDS code** — the same five literal words in
the same order. They differ only in where the USE program comes from and in four
data-segment dwords, and those four are exactly the four the hardware capture
saw change. Full derivation, with the field-by-field capture cross-check, in
[`../work/vertex-pds/`](../work/vertex-pds/README.md). (Atom 9 is *not* the
link — it builds the CPU primitive-pipeline format; see
`hw-tcl-vertex-format.md` §5.5.) That question is now closed; what remains
around it is a `psb_state_mteusse.c` matter, not a `0x4626C` one.

---

## 8. Caller-side setup, `0x52DA0` — the hardware-TCL-only preamble

For completeness, the code between the last predicate and the call. All
**CONFIRMED** unless marked.

```
52ee0:  g_A /* ebx+0xf268 */ = 1                   ; sticky latch, only on this edge
52eea:  flag = 0
52ef1:  call 0x2E864( ctx )        ; psb_state_vertprog.c, first function of the file
52efc:  call 0x2E7F2( ctx )        ; psb_state_vertex.c
52f04:  call 0x2ED23( ctx )        ; _mesa_load_state_parameters(ctx, vp->Parameters)
52f09:  VB->AttribPtr[0] = VB->ObjPtr             ; tnl+0x44c -> tnl+0x4b4
52f15:  ctx->[0x14104] = ctx->[0x14108] = ctx->[0x1410c] = 1
52f33:  ctx->[0x13aec] |= _NEW_BUFFERS
52f3d:  ctx->[0x13af0] |= 0x2
52f44:  call 0x4626C( ctx->[0x13ba0], &tnl->vb )
52f5c:  return GL_FALSE
```

* `0x2E864` — first function of `psb_state_vertprog.c` (file range
  `0x2e864`–`0x2f317`, `binary-map.md` §1.6). It begins
  `if (ctx->[0x12510] == 0 || ctx->[0x12510] == ctx->[0x12e18]) call 0x34246(ctx);`
  and then builds a 0x40-byte descriptor on the stack from
  `ctx->[0x13ac8]->[8]` (the current `gl_vertex_program`). This is the
  `position_invariant` / vertex-program-state path of `vertex-pipeline.md` §2.
* `0x2E7F2` — `psb_state_vertex.c`. Lazily `_mesa_calloc(0x88)`s an object,
  hangs it off `ctx->[0x14114]->[0xc]`, back-links it (`obj->[0x20] = owner`),
  calls `0x2E72C(ctx, owner, obj)`, and caches it in `ctx->[0x14118]`.
  `ctx->[0x14118]` is read at `0x293A7`, `0x295DC`, `0x2E0E7`, `0x42556` —
  `0x42556` is inside `psb_vs.c`. **LIKELY** the per-vertex-program hardware
  state / PDS cache object.
* `0x2ED23` — `_mesa_load_state_parameters(ctx, ctx->[0x13ac8]->[8]->[0x16c])`,
  i.e. refresh the vertex program's `gl_program_parameter_list` from GL state.
* `ctx->[0x14104] / [0x14108] / [0x1410c]` are three "force re-emit" flags,
  zeroed at context creation (`0x37256`) and consumed-and-cleared at `0x28151`,
  `0x2BCA1` and `0x29E56`/`0x29ECA`. **LIKELY** they force the three cached
  scene-state blocks to be rewritten for this draw.
* `ctx->[0x12510]` is settled here: the small function at `0x461F8` is

  ```
  46215:  prev = ctx->[0x12510]
  4621e:  ctx->[0x12510] = _mesa_get_fixed_func_vertex_program( ctx )
  46229:  if (ctx->[0x12e14]) ctx->[0x12e18] = that
  4623e:  if (changed && ctx->Driver.ProgramStringNotify)
  4625b:      ProgramStringNotify( ctx, GL_VERTEX_PROGRAM_ARB /*0x8620*/, prog )
  ```

  so **`ctx+0x12510` is the cached fixed-function vertex program**, and the
  hardware-path trigger at `0x52E03` reads "a vertex program object exists".
  This closes an open question in `vertex-pipeline.md` §1.1. **CONFIRMED.**

---

## 9. Corrections to existing documents

1. **`vertex-pipeline.md` §1.1** — `0x52F09` writes `VB->AttribPtr[0]`, not
   `VB->AttribPtr[VF_ATTRIB_CLIP_POS]`. `AttribPtr[]` begins at `VB+0x74`
   (`struct vertex_buffer` layout above), so `tnl+0x4b4` = `VB+0x74` =
   `AttribPtr[0]` = `VF_ATTRIB_POS`. The write is
   `VB->AttribPtr[VF_ATTRIB_POS] = VB->ObjPtr` — restoring the *object-space*
   position as input 0 of the vertex program, which is what a hardware TCL path
   must do. `CLIP_POS` would be `VB+0xc0`. **CONFIRMED.**
2. **`binary-map.md` §"function table", row `0004626c | 628 | intelEmitFillBlit`**
   — misattributed. The function at `0x4626C` ends at `0x464A1`. The real
   `intelEmitFillBlit` is the 60-byte stub at **`0x464A4`**, whose entire body is
   `__assert_fail("0", "intel_blit.c", 74, "intelEmitFillBlit")`
   (strings at `0x2A5C33`, `0x25A514`, `0x25A594`) — i.e. the fill blit is
   **unimplemented** in this driver. The assert-driven tiling merged the two.
   **CONFIRMED.**
3. **`binary-map.md` §1.6 file map** — the row boundary `psb_bufmgr.c` /
   `intel_blit.c` at `0x4626C` is an artefact. Neither `0x461F8` (the
   fixed-function vertex-program updater) nor `0x4626C` can belong to either
   file. Both contain no `assert()` and so are invisible to the tiling.
4. **`vertex-pipeline.md` §8.3** — "`ctx->[0x12510]`, likely *a hardware vertex
   program is bound*" is now settled: it is the cached fixed-function vertex
   program pointer (§8).

---

## 10. Open questions

* **The path has still never been executed.** Everything above is static. The
  experiment remains the one `vertex-pipeline.md` §8.3 names: a single
  `glDrawArrays` of more than 4999 vertices, with `PSB_*` tracing on. Until then
  the *behaviour* of atoms 8/9/12 under `*g_hwtnl == 1` is inferred from their
  code, not observed.
* **Source file of `0x4626C`: not determined.** It has no assert and no string.
  All 158 `.c`/`.h` strings in `.rodata` are accounted for by other spans, so it
  belongs to a file whose asserts all live elsewhere. `intel_swrast.c` and
  `psb_state_vertex.c` are the only plausible candidates by content; neither is
  supported by evidence.
* **Is `clip->hw` provably `ctx[0x13b84]` here?** §4. Atom 2's dirty mask
  (`0x74`) does not include the bit the caller sets (`0x2`), so `0x4626C`
  depends on atom 2 having run earlier under the same conditions. The known
  writer of `ctx[0x13bd4]` (`0x48FC9`, inside `tnl->Driver.RunPipeline`
  `0x48EB8`) does set `ctx[0x13af0] |= 0x4`, which *is* in `0x74`, so the
  common case is covered. A construction that changes the fallback mask without
  touching bits `0x74` would break it. **Not determined.**
* **The vertex PDS program.** Built by `upload_vs_pds_primary` (`0x40355`) and
  `upload_vs_pds_primary_hw` (`0x4252D`), assert-proven to `psb_vs.c`. This is
  the link from `psb_calculate_vertex_format`'s hardware layout (§3.1 of
  `vertex-pipeline.md`) to the vertex USSE's primary attributes, and it is the
  next thing worth reversing. (Atom 9 at `0x2D940` was previously recorded here
  as that link; it is not — it builds the CPU primitive-pipeline vertex format.)
* **`ctx+0x14118`** — the 0x88-byte object built by `0x2E7F2` and read by
  `psb_vs.c` at `0x42556`. Its layout is unknown.
* **`ctx+0x14104/8/c`** — three re-emit flags; which three blocks they force is
  inferred from the consumers, not proven.
* **Difference (6) of §6** — whether a stale `clip->prim_pipe_active` can ever
  be observed by a following software draw. **Not determined**; needs a
  state-sequence argument or a run-time check.
* **`clip_render.emit_state` (+0x14) and `clear_rect` (+0x20) are `NULL` in both
  renderers and are called from nowhere** in the binary. Whatever they were for
  in Tungsten's original `draw` module, this driver does not use them.
