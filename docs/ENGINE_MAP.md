# Map of the game's renderer

Stage 1 of the high-level renderer: where SLUS-20946 draws, and the
RenderWare objects it draws from. The constants are in
[`src/game/sa_engine.h`](../src/game/sa_engine.h). This page holds addresses,
offsets and counts only, nothing from the game itself.

## How it was found

`ballas --trace-frame <vblank>[+<count>] <dir>` records every recompiled
function the game enters between two vblanks (address, return address, stack
pointer, a0-a3; through the entry hooks), every DMA transfer it starts to
VIF1 or the GIF with the tags of its chain, and RDRAM at the end.
[`tools/frame-trace/analyze.py`](../tools/frame-trace/analyze.py) reads a
capture: `tree` prints the call tree under a function (a call's parent is the
nearest earlier call with a higher stack pointer), `pipelines` lists the
RenderWare pipelines that ran with their callers and callbacks, and `atomics`
finds the atomics in RAM and prints their geometry, materials and textures.

The reference capture is free roam in Los Santos, vblanks 4800-4801, run with
`--scale 1 --no-aa` (the high-resolution modes are too slow to trace at). The
capture is derived from the game: keep it under `build/`.

The route from DMA back to objects: the VIF1 chain kicked at frame start
calls per-mesh DMA templates in the heap; the templates belong to
`RwResEntry` blocks (destroy notify `0x38FE08`) whose owner is an
`RpGeometry`, and the geometries are referenced by `RpAtomic`s, which carry
the frame sync callback `0x38CAC8`. From there the call trace gives the
functions that take atomics as their first argument.

## Objects

The layouts match RenderWare 3.x on PS2. Offsets are in `sa::off`.

| Object | What was checked |
|---|---|
| `RpAtomic` | object type 1; frame at +0x04; sync callback at +0x10; geometry at +0x18; bounding sphere at +0x1C; render callback at +0x48; interpolator from +0x4C (time and its reciprocal 1.0); empty sector list at +0x64; pipeline at +0x6C. 1422 in RAM in the reference capture. |
| `RwFrame` | modelling matrix at +0x10, world matrix (LTM) at +0x50; for static buildings both hold the same orthonormal matrix with a position in world units (Los Santos coordinates). |
| `RpGeometry` | flags at +0x08 (bit 24 marks native PS2 data, which every drawn geometry has); triangle, vertex, morph-target and UV-set counts at +0x10-0x1C; materials (array, count) at +0x20; mesh header at +0x54; morph targets at +0x5C. |
| `RwResEntry` | 24-byte header (link, size, owner, owner ref, destroy notify) followed by the PS2 instance data: the mesh count, a zero, then a pointer to each mesh's DMA template. |
| `RpMaterial` | texture at +0x00, colour at +0x04, pipeline at +0x08. |
| `RwTexture` | raster at +0x00, name at +0x10, mask name at +0x30, filter and addressing at +0x50. |
| `RwRaster` | pixels at +0x04, palette at +0x08, width, height, depth and stride at +0x0C-0x18; world textures are mostly 128x128 at 4 or 8 bits with a palette. |

## Frame

`0x246C00` draws the 3D scene once a frame. Its calls, in order, with what
each did in the reference capture:

| Call | Pipelines run | Role |
|---|---|---|
| `0x2E1260` | 6 (Im3D line lists) | sky or clouds (probable) |
| `0x2EC370` | 1 (`0xC79DE8`) | sky or background, through `0x3C5000` |
| `0x26F9B0` | 10 | first entity list (`0x26FFE0` per entity) |
| `0x26FB60` | 118 | main entity list (`0x270050` per entity): most of the world |
| `0x182850` | 3 | through `0x3C5000`/`0x3C58F0`; not identified |
| `0x26FAA0` | 41 | entities drawn late (alpha, fading) through `0x2927A0` |
| `0x117700`, `0x116180` | 3 | effects through `0x3C4DF0` and `0x3C5000` (probable shadows or particles) |
| `0x2EF180` | 2 (Im2D, Im3D) | screen-space pass (probable post effects) |
| `0x298500` | 1 | not identified |

One more atomic pipeline (`0xC7A294`) ran outside `0x246C00`, from
`0x246EE0`.

## Drawing an atomic

```
entity list -> 0x2313C0 (entity)                 renders the entity's atomic or clump
            -> 0x379518 RpClumpRender (clump)     for clumps (vehicles, peds)
            -> atomic->renderCallBack (atomic)    0x379218 AtomicDefaultRenderCallBack,
                                                  or a game callback that calls it
            -> 0x36B878 RxPipelineExecute (atomic->pipeline, atomic, 1)
            -> 0x3912A8 PS2All node body, which calls the pipeline's callbacks:
                 object setup  (return address 0x39135C)
                 instance      (0x39157C)
                 mesh bridge   (0x3915E8), once per mesh: texture upload
                               (0x369650 with the raster), GS state, then the
                               mesh's DMA into the packet
                 mesh post     (0x3915FC)
                 finalize      (0x39143C, always 0x363ED8)
```

So one hook on `0x379218` (or on `RxPipelineExecute` for every pipeline) sees
every atomic with its world matrix, geometry, materials and textures, before
any of it turns into VIF packets. That is where the high-level renderer takes
over.

## Pipelines

| Pipeline | Used by | Callbacks (setup / mesh / post) |
|---|---|---|
| `0xC7A2FC` | buildings and other static world atomics (1071 atomics, default render callback) | `0x4CF770` / `0x4CEF00` / `0x4CF760` |
| `0xC7A1C4` | vehicles (render callbacks `0x291050`, `0x2911A0`, `0x290CB0`, `0x290E10`) | `0x392408` / `0x500310`, `0x5073C0` / `0x5002D0`, `0x507340` |
| `0xC7A504` | skinned peds: render callback `0x291CA0`, drawn from entity render `0x19B990` (14 atomics) | `0x510440` / `0x50FAB0` / `0x5101A0` |
| `0xC79D18` | 8 atomics (render callbacks `0x379218` and `0x291D80`); not drawn in the capture | |
| `0xC7A294` | atomics drawn from `0x246EE0`, outside the scene | `0x4BFBC0` / `0x4BF380` / `0x4BFBB0` |
| `0xC79DE8`, `0xC7A058`, `0xC7A0C0` | immediate geometry through `0x3C5000`, not atomics | `0x3C4180`/`0x3C3A70`, `0x5A2590`/`0x5A1E40`, `0x3C6640`/`0x3C6060` |
| `0xC79C48`, `0xC79C7C` | RwIm3D triangle and line lists (`0x369D28`) | `0x394438` / `0x3945D0` / `0x394F78` |
| `0xC79CE4` | RwIm2D (`0x36A410`), node body `0x38DF00` | |

## Instance data

A native geometry (flag bit 24) keeps no vertex arrays. `RpGeometry+0x60`
holds a count and one `RwResEntry` per mesh of its mesh header; the entry's
+0x20 points to the mesh's DMA template, a chain of `ref` (and `cnt`) tags
ending with `ret`. Each tag's VIF codes unpack one input attribute of a batch
into VU1 memory (`STCYCL` 3/1 or 4/1: one quadword slot per attribute), then
`ITOP` gives the batch's vertex count and `MSCALF` runs the microprogram. The
unpack count can exceed ITOP by one (rounded up to an even number); ITOP is
the count. Every batch is a triangle strip; a vertex whose position has a
non-zero w (the ADC flag, 0x8000) closes no triangle.

| Slot | Format | Meaning |
|---|---|---|
| 0 | V4-16 | position: xyz in 1/128 (world, buildings) or 1/1024 (vehicles, skinned peds); w is ADC |
| 1 | V2-16 (V4-16 with a second set) | texture coordinates in 1/4096 |
| 2 | V4-16 unsigned | day and night colours: the low byte of each component is day, the high byte night |
| 2 or 3 | V4-8 unsigned | RGBA colour |
| 2 or 3 | V4-8 signed | normal in 1/127 |
| 3 | V4-32 | skin: four weights whose low 10 bits carry the bone index |

These match librwgta's description of the game's pipelines (`rsps2.cpp`) and
were checked on the capture: every drawn atomic decodes, and its vertices fall
inside its bounding sphere with the scale above.

## Textures

A raster's +0x24 points to its upload packet: a count n, then from +0x10 n
pairs of DMA tags, a `cnt` that sets BITBLTBUF and a `ref` with the transfer
(TRXPOS, TRXREG, TRXDIR and the IMAGE data), each with VIF `DIRECT`. The
pixels are often uploaded in another format than the texture's (a 4-bit
texture as 16-bit pixels), relying on the GS swizzle. The first upload is
level 0; later ones are the palette (and mipmaps). TEX0 at +0x3C is where
the texture cache last put the raster: its TBP0 minus the first upload's DBP
gives the offset to apply to CBP. In the reference capture, 566 rasters are
4-bit, 62 8-bit, 11 16-bit and 2 32-bit; all decode.

## Camera

The game's `Scene` is at `0x66CA78`: the `RpWorld` and then the `RwCamera`
(`0xC6E340` in the capture) the 3D scene is drawn with. The camera is object
type 4 with a frame at +0x04 (its LTM gives the position and the right, up
and at vectors; RenderWare's right points to the screen's left), the
projection type at +0x14, the view window at +0x68 (tan of the half field of
view along x and y: 0.70 and 0.525 in free roam, a 70-degree horizontal view
at 4:3), the view offset at +0x78 and the near, far and fog distances at
+0x80 (0.1, 450 and about 37 in the capture).

`ballas-hlr-export` writes this camera next to the scene, and
`tools/frame-trace/render_blender.py` renders the scene through it in Blender.
The result lines up with the frame the PS2 renderer drew at the same vblank:
the same walls, trees, bike and player, without the game's lighting and
colour filter.

## Not yet mapped

- Which of the unnamed entity-list and effect functions is which (roads,
  water, shadows, particles, HUD). The next captures should cover a frame
  with water, peds close up, night lighting and the HUD on screen.
- Skinned peds (RpSkin) and the vehicle environment map.
- The colour filter and the distant-scene blur, which the PC port does in
  shaders.
