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
| `RwFrame` | parent frame at +0x04, private flags at +0x03 (0x04: this subtree's LTMs are stale), modelling matrix at +0x10, LTM at +0x50. RenderWare syncs LTMs lazily: the 3D markers (`C3dMarker`) scale their frame just before drawing, so at the render callback the LTM is still the unscaled one; the high-level renderer works it out from the modelling matrices when stale. |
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
| `0x182850` | 3 | water (see "Water and plants"), through `0x3C58F0` |
| `0x26FAA0` | 41 | entities drawn late (alpha, fading) through `0x2927A0` |
| `0x117700`, `0x116180` | 3 | effects through `0x3C4DF0` and `0x3C5000` (probable shadows or particles) |
| `0x2EF180` | 2 (Im2D, Im3D) | screen-space pass (probable post effects) |
| `0x298500` | 1 | not identified |

One more atomic pipeline (`0xC7A294`) ran outside `0x246C00`, from
`0x246EE0`.

### The frame's DMA packet

RenderWare builds the frame's GS work as one DMA packet, written in the
scratchpad: the write pointer is at gp + 0x1080 (`0x700020F0`-style values),
filling one 8 KB half at a time while DMA channel 8 (fromSPR) copies the
other out to main memory. VIF1 sends the packet one frame later, so the GS
draws frame N while the CPU builds frame N+1, and a snapshot of GS memory
taken at a function's start on the CPU shows the previous frame. To see what
a part of the frame drew, the packet write pointer at the function's start
is followed through the scratchpad copy to its main-memory address, and GS
memory is read when the VIF1 DMA reaches the first tag at or past it.

In main memory the game keeps two packets (`0xAE7F00` and `0xBA5B00` in the
opening) and alternates between them, so the same point comes back every
other frame. When the game runs slower than the PS2 would, it can build two
frames into the same packet before the GS gets to it (only the newer one is
sent), and the GS can read the packet at the point while the CPU is building
the next frame into the other one. A frame's point is only taken once the
frame function has returned (`0x246ED0`), and then the newest frame with a
point there.

A point can also fall inside a tag's data rather than at a tag. In the intro
cutscene's top-down shot of the taxi, with the world taken over, nothing the
game draws after the point ends a tag before the post effects: one `cnt` tag
carries the depth clear, the point and the colour filter's passes, which use
the Z buffer's memory as scratch. Merged at the next tag, the world landed
after the filter, failed its depth test against the filter's leftovers and
the filter brightened the previous frame again each time, until the screen
was white. The DMA walk now stops inside a tag's data at an address the VIF1
observer asks for (the next point past the tag), so the world is merged at
the point itself.

Snapshots of the 3D frame buffer (FBP 0x8C0, CT32; Z at 0x1A40, Z24) taken
that way, with the world's atomics skipped, show the order:

| Point | Frame buffer holds |
|---|---|
| `0x246C00`, `0x26F9B0`, `0x26FB60` starts | the sky gradient only (cleared, no depth written) |
| `0x182850` start | sky and the player (peds come from the entity lists) |
| `0x2EF180`, `0x298500` starts | plus shadows and the far water and sea plane |
| `0x246ED0` start (after `0x246C00` returns) | the same: the 3D scene before any post effect |
| `0x246FC0` start | the colour filter applied, sun and coronas drawn |
| end of frame | the HUD and text on top |

Depth is cleared to 0 and greater is nearer (ZTST GEQUAL). A point at view
distance w gets z = zScale / w + zShift, with zScale and zShift in the
camera (below). The high-level renderer merges the world in at the
`0x26F9B0` point: after the sky, before anything that depth-tests against
the world.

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
| `0xC79D18` | RenderWare's lit pipeline: cutscene props and some objects (render callbacks `0x379218` and `0x291D80`) | `0x3A9DA0` / `0x3927F0` |
| `0xC79CB0` | RenderWare's skinned pipeline: animated cutscene props (the suitcases at the airport) | `0x3AA170` / `0x3927F0` |
| `0xC7A294` | the building pipeline's twin (its mesh callback differs only in VU addresses and sizes): interiors such as the airport, and atomics drawn from `0x246EE0` | `0x4BFBC0` / `0x4BF380` / `0x4BFBB0` |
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
| 3 | V4-32 | skin: four weights whose low 10 bits hold (bone + 1) * 4 |

These match librwgta's description of the game's pipelines (`rsps2.cpp`) and
were checked on the capture: every drawn atomic decodes, and its vertices fall
inside its bounding sphere with the scale above.

## Textures

A raster's +0x24 points to its upload packet: a count n, then from +0x10 n
pairs of DMA tags, a `cnt` that sets BITBLTBUF and a `ref` with the transfer
(TRXPOS, TRXREG, TRXDIR and the IMAGE data), each with VIF `DIRECT`. The
pixels are often uploaded in another format than the texture's (a 4-bit
texture as 16-bit pixels), relying on the GS swizzle. The first upload is
level 0; later ones are the palette (and mipmaps). The uploads' addresses
are relative to the raster (the first DBP is 0), and +0x44 holds the
palette's offset from level 0 in GS blocks. TEX0 at +0x3C gives the format
(PSM, TBW, CPSM, CSM); its TBP0 and CBP are where the texture cache last put
the raster, and are stale or zero when the game has not drawn with it (as
when the high-level renderer draws the world instead). In the reference capture, 566 rasters are
4-bit, 62 8-bit, 11 16-bit and 2 32-bit; all decode.

An `RwTexture` keeps its raster at +0, the dictionary it was loaded into at
+4 and its name at +0x10. The game's texture store, `CTxdStore`, keeps its
dictionaries in a `CPool` whose pointer is at gp+0xF64 (`0x66C7D4`): the
pool holds the objects (+0), one flag byte per slot (+4, 0x80 when the slot
is free) and the slot count (+8, 3610). Each slot is 12 bytes: the
`RwTexDictionary`, a 16-bit reference count, the 16-bit index of the parent
dictionary (-1 for none) and the key of the dictionary's name. The key is
`CKeyGen`'s: the CRC-32 of the upper-case name without its final inversion
(`vehicle.txd` is `0xDB3AE563`). From a texture's dictionary, the store gives
its name's key, which also names the PC release's `.txd` files.

## Vehicle paint

Vehicle materials carry marker colours (RGB 3CFF00 primary, FF00AF
secondary, 00FFFF tertiary, FF00FF quaternary) that stay in the RpMaterial.
The vehicle pipeline's mesh callback (`0x500310`) swaps them for the paint
of the vehicle being drawn while it builds the DMA packet: the four bytes
at gp + 0x9E4 are indices into the colour table at `0x7B7EB0` (RwRGBA
entries), and only RGB is replaced. The same callback does the lights and
paint jobs. A texture whose name starts with `#` is first replaced by the
paint job texture at gp + 0x9E8 (when set). Materials whose texture is the
lights texture (gp + 0x9CC) carry marker colours for the front left, front
right, rear left and rear right light (RGB FFAF00, 00FFC8, B9FF00, FF3C00):
the callback turns them white, and for each light whose byte at gp + 0x9F0
+ i is set it uses the lit texture at gp + 0x9D0 and surface properties at
`0x5FC370` (ambient 16, no diffuse), so a light that is on shows at full
brightness.

## Skinned peds

A ped atomic (pipeline `0xC7A504`) has its `RpHAnimHierarchy` at atomic +
0x7C: flags (0x3000: update the matrices and LTMs; 0x4000, local-space
matrices, is clear), the node count at +0x04 and at +0x08 the nodes' world
matrices (`RwMatrix`, 64 bytes each). Its geometry has the `RpSkin` at
+0x64: bone count, used-bone count, the used bones' ids (bytes), then at
+0x0C the inverse bind matrices, one `RwMatrix` per bone. CJ in the capture
has 32 nodes and bones; bone 23 is not used by any vertex and is the one
missing from the used list.

Each vertex has up to four weights, stored as floats whose low 10 bits hold
the bone as (bone + 1) * 4, so a zero weight reads as bone -1. The bone is a
hierarchy node index: a vertex goes to the world as the weighted sum of
vertex * inverse bind[b] * world matrix[b]. With the 10 bits cleared the
weights sum to slightly less than one (0.99993 is common): in world
coordinates (in the thousands) that is up to 20 cm, so the high-level
renderer skins relative to the atomic's position and divides by the sum of
the weights. Checked on the capture: CJ's skinned mesh in the HLR matches
the frame the game drew.

## Lights

Atomics are lit with two `RpLight`s whose pointers are at gp + 0xCC
(ambient) and gp + 0xD0 (directional), gp being `0x66B870`. A light is
object type 3 with its kind in byte 1 (1 directional, 2 ambient) and flags
in byte 2 (1: lights atomics); its RGB colour is three floats at +0x18 and
its frame at +0x04, whose LTM's at vector is the direction a directional
light shines in. The game sets their colours for each entity before it
draws it (at sunset in the capture: ambient 0.04, directional 1.0), so they
are read when the atomic is drawn. The skin pipeline's light setup
(`0x3A98C0`) only lights geometry with flag 0x20 and writes the lights into
a block at the pointer in gp + 0x11F0 for the microprogram. RenderWare's
lighting (ambient plus directional times the clamped cosine) reproduces the
player's shading at the reference frame. When the directional light is on,
the setup also adds the directional lights in the list at `0x679BF0`, as
many as gp + 0xD4 says, whether or not they are flagged on: cutscenes light
their actors and props with these (at the airport the actors are lit from
the front by them, while the main light comes from behind), and free roam
has none. The setup takes each light's direction from its frame's modelling
matrix (+0x30), not the LTM. RenderWare's own lit pipelines (`0xC79D18`,
rigid, and `0xC79CB0`, skinned) light with the same setup. Two flags guard
the upload: gp - 0x3510 (set by `0x3AAF60`, which the entity list code
calls when it changes the lights) and gp - 0x350C. The rigid pipeline's
setup (`0x3A9B60`) always uploads and sets them to 0 and to whether the
geometry is lit; the skinned pipelines' (`0x3A9BA0`) upload only when the
first is set or the second clear, then set them to 0 and 1, and otherwise
leave the vertex unit with the lights it last got.

Cutscene vehicles (the taxi in the intro) are drawn through the rigid
pipeline `0xC79D18` with geometry that carries skin weights and no bones:
the pipeline ignores the weights, and, having no MatFX, adds no environment
map, so the paint shows plain.

Vehicles (geometry flags 0x77: lit, not prelit) go through RenderWare's
generic light setup (`0x392098`), which walks the world's light list
(`RpWorld` + 0x3C, linked through each light's +0x34; `0x389988` calls
`0x393F98` per light) and lights with every light whose flag 1 is set:
the two above and up to six extra directional lights (`0xCA1FD0` onwards in
the capture) that the game switches on for some entities and off again, so
the list is read when the atomic is drawn. Their materials' surface
properties are at `RpMaterial` + 0x0C (ambient, specular, diffuse); car
bodies have an ambient coefficient of 0.5 (0.2 on some dark parts), which
scales the ambient light.

## Building colours (day and night)

The building pipeline's mesh callback (`0x4CEF00`) uploads, with every
mesh, the constants its VU program colours vertices with: VU memory 0x3CE
holds the day/night balance (gp + 0x1470: 0 by day, 1 at night, between
around dawn and dusk; 0.27 at 06:44) and one minus gp + 0xC4C (0 by day,
about 1 at midnight, though the "always midnight" cheat leaves it at 0);
0x3CF an ambient colour, the bytes at gp - 0x2F80 divided by 255.1 (dark
grey by day, (20, 20, 37) at midnight). Then 0x3FB gets the material colour
times 1/507 when the material has a texture or 1/255 when not (alpha
always times 1/507, the float at gp - 0x7EF4), and 0x3FC the material's
ambient coefficient times 255 (gp - 0x7EF0).

The microprogram for meshes with day and night colours (at `0x170` in VU1
memory) splits each V4-16 colour into its day byte (low) and night byte
(high), and computes, in bytes:

    rgb = min(mix(day, night, balance) * material + ambient * 255 * coefficient, 255)
    a   = mix(day alpha, night alpha, 1 - [gp + 0xC4C]) * material alpha

The variant for RGBA prelight (V4-8) is the same without the night colour.
Meshes are drawn with blending on and TEST 0x5140B: alpha test GEQUAL 0x40
(one half) with AFAIL FB_ONLY, so texels below one half still blend their
colour in but write no depth, which gives foliage its soft edges.
The GS then modulates the texture by the colour with 128 as 1.0, so on a
textured mesh the prelight comes out at byte / 255 times the material
colour, as it does untextured, while the ambient term counts twice as much
and the sum can brighten the texture up to twice. Reading the prelight with
0x80 as 1.0, as the high-level renderer first did, made buildings twice as
bright where the prelight is below 0x80 and left them black at night where
the ambient colour is what lights them.

## Environment maps

A material's MatFX data is at `RpMaterial` + 0x1C (0 without effects). The
first effect's kind is at +0x20 of that data (2: environment map), with the
map's frame at +0x00 (0: the camera's), its `RwTexture` at +0x04
(`xvehicleenv128` on cars, `vehicleenvmap128` on the bike) and the
coefficient at +0x08 (1.0 on car bodies, 0.0 on parts that do not reflect).

Vehicles also carry the vehicle pipeline's own plugin data: gp - 0x2C4C
holds its offset in `RpMaterial` (0x48), where each material has a pointer
to five bytes (or 0 for the defaults at `0x865150`): scale x and y, scroll
x and y (signed, in eighths) and the shininess (unsigned, in 1/255). The
vehicle mesh callback (`0x5073C0`) turns the shininess into the reflection's
strength; car bodies have 20 to 38 (about 0.08 to 0.15), so the reflection
is faint. The scroll terms are taken modulo 50 units of the vehicle's
position (`0x507924` on), which moves the map as the car drives. The
high-level renderer multiplies the MatFX coefficient by the shininess and
uses a camera-space sphere map; the exact coordinates the microprogram
computes are not mapped. The reflection also follows the light on the
surface: in a street in shade at 10:16 (ambient 0.19, directional 0.23),
the cars the PS2 renderer draws match the high-level renderer's without
any reflection, and the reflection scaled by the vertex's light brings the
lit ones in line too. The light block the vehicle pipeline sends the
microprogram (written through gp + 0x11F0 by `0x391B78`) holds the inverse
of the atomic's matrix, then each light's colour (w: kind, 1 directional,
2 ambient) and a directional light's world direction.

Translucent atomics (vehicle bodies with windows among them) are drawn from
an alpha-sorted list (`0x292340` from `0x2701D8`, walking the list at
`0x7B81B0` with `0x292740`), whose per-atomic callback is the stub
`0x292350`, a `j` to `AtomicDefaultRenderCallBack`.

## Immediate-mode drawing (sky, clouds, shadows, effects)

The high-level renderer collects both paths (`src/hlr/immediate.*`) and,
with `--hlr`, takes over everything drawn before the world point.

- `0x34FEF8` is `RwRenderStateSet(state, value)`: 1 raster, 6 z test, 8 z
  write, 0xA/0xB source/destination blend, 0xC vertex alpha, 0xE fog,
  0x14 cull.
- RenderWare Im3D: `0x36A410` `RwIm3DTransform(vertices, count, matrix,
  flags)` (36-byte vertices: position at +0x00, RGBA8 at +0x0C, u and v at
  +0x1C and +0x20; it ORs 0x18 into the flags), `0x369D28`
  `RwIm3DRenderIndexedPrimitive(type, indices, count)` (3 triangle list, 1
  line list), `0x369EB8` `RwIm3DRenderPrimitive(type)` (the transformed
  vertices in order; 1 line list, 2 polyline, 3 triangle list, 4 strip, 5
  fan), `0x36A4B8` `RwIm3DEnd`. About seven batches a frame.
- The moving fog (foggy and rainy weather) is the loop at `0x2F2098`: up to
  350 patches, each a camera-facing quad, written six vertices at a time
  into the temporary buffer and drawn with `RwIm3DRenderPrimitive(3)` every
  510 vertices (`0x2F22A0`). In fog it is about 450 large, nearly
  transparent quads a frame, which at 3x with AA cost the GS about 35 ms.
- The sky gradient is `0x2EDD70`, called just before `0x246C00`: it fills
  the game's temporary buffer (vertices at gp + 0x1294, u16 indices at the
  pointer in gp - 0x34B4, counts at gp + 0x158 and gp + 0x154) with five
  world-space quads around the camera (`0x2ED9C0` adds one) and draws them
  through `0x2F5CF0` with Im3D (no texture, no depth test or write).
  `0x2E1260` draws three Im3D line lists inside `0x246C00`.
- The game's own primitive batch at `0x836CF0`: count at +0x00, elements
  from +0x10 (at most 256), element type at +0x6810. `0x3C5000` flushes it
  (jump table at `0x651160`, one renderer per type, through VU1 pipelines)
  and zeroes the count; `0x3C52C0` changes the type (flushing first).
  Types 1 and 2 are sprites (40 bytes: world position, width, height, u0
  v0 u1 v1 as u16 4.12, RGBA8, then cos and sin of the rotation), added by
  `0x3C45D0`; the clouds (`0x2EC370`) use them. Types 8 and 9 are
  triangles (60 bytes: three positions, three s16 4.12 UV pairs, three
  RGBA8), added by `0x3C4DF0`: 113 a frame from the shadows (`0x117700`)
  and 42 from `0x298500`.

A sprite's width and height are half sizes in screen pixels (of a 640x448
screen) times the view distance, so in the camera's plane they span
width x tan(half fov x) / 320 units (and likewise with 224 for the height)
at any distance; the low clouds are 320 x 640 by 40 x 448 at 800 units
ahead, at z = 40, following the camera. The rotation stores sin at +0x20
and cos at +0x24.

In a walk at sunrise the frame's immediate batches were: the sky (Im3D, 20
vertices, no texture, blending off as vertex alpha is off); the three line
lists (white, vertex alpha 0x02 to 0x52, between z 500 and 600); the low
clouds (sprites, additive: source and destination blend one, no depth
test); after the world point, shadows and other triangles (type 9, with
depth test and no depth writes); after the frame function, sprites for
the sun and coronas.

The flush's jump table (`0x651160`, indexed by type) sends types 0 and 1
to `0x3C43A0` (sprites), 2 to `0x58E8B0`, 3 and 4 to `0x4ADBF0`, 5 and 7 to
`0x58DCD0`, 6 to `0x4ACFF0`, 8 to `0x4B1A30` and 9 to `0x5A27B0`; each runs
a pipeline with the current RenderWare render states (the shadows' type 9
draws with whatever blend is set when the batch is flushed). Of the GS
ALPHA settings a walk uses, none subtracts: shadows darken through their
blend (source alpha, inverse source alpha on a dark colour) and lights
add.

Everything the GS draws before the world point (sky, clouds, the line
lists) moves to the high-level renderer together, since the merge there
would cover it: those batches are drawn first, without depth, writing a GS
depth so the merge takes their pixels. After the world point the game
batch's sprites and triangles (shadows, particles) are taken too: drawn
after the opaque atomics and before translucent ones, depth tested against
the world with a small bias towards the camera (the shadows, which lie a
hair above the ground, are also moved a few centimetres plus 0.2% of
their distance towards it, or they flicker against the ground in a float
depth buffer), without depth writes, and
leaving the GS depth as the world wrote it. Im3D after the world point
(the moving fog, the headlights' beams) is taken the same way.
Everything after the frame function stays with the game for now.

## Post effects: colour filter and radiosity

After the frame function, `0x2469F8` calls `0x246EE0`, which ends with the
post effects (`0x514210`, 2000 calls in a dawn frame). Its colour filter is
`0x51A670(pass1, pass2)`, two `RwRGBA` passed by value from the time cycle
((0x70, 0x69, 0x5F, 0x7B) and (0x86, 0x54, 0x07, 0x7E) at 06:30). It builds
its own GIF packets, each pass as 20 sprites 32 pixels wide over the
640x448 frame:

1. Copy the frame (page 0x46) into a second buffer (page 0xD2, PSMZ24,
   FBMSK 0xFF000000), texture modulated by 0x7F7F7F: B = frame * 127/128.
2. Draw B over the frame, modulated by pass 1's RGB, with ALPHA
   (Cs - 0) * 0x80 / 128 + 0: frame = B * pass1 / 128.
3. Draw B again offset by one texel (u, v + 1), modulated by pass 2's RGB,
   with ALPHA (Cs - 0) * FIX / 128 + Cd and FIX = pass 2's alpha:
   frame += B' * pass2 / 128 * alpha2 / 128, clamped to 255.

So per channel the filter is about frame * (pass1 + pass2 * alpha2 / 128) /
128, with a one-pixel blur in the second term: at dawn about (2.0, 1.5,
0.7), the warm, bright look. The radiosity glow follows: the frame is
copied to page 0xD2 again, halved twice (sprites reading it from texel 2),
darkened by a fixed colour with ALPHA (Cd - Cs) * 1 + Cd on the quarter-size
copy, and added back over the frame with FIX 0x11 from a quarter-size
texture (`Gs::radiosity_pass` recognises these sprites for the fixes). The
passes sample off centre: the halvings read from texel 2.5 (sprites over
321x225, then 161x113, with UVs 2.5 to 640.5 and 2.5 to 320.5) and the
upscale from texel 0.5 (each 32-pixel strip reads 8 texels from 0.5), so the
glow comes back about 4 pixels up and left of what it came from, a dark
ghost beside edges against the sky. Fix `align_radiosity` moves each halving
back a texel and the upscale a quarter texel, which centres it (measured
against frames without the glow). The HUD is drawn after both, by `0x2B00B0` from `0x246FC0`.

## Camera

The game's `Scene` is at `0x66CA78`: the `RpWorld` and then the `RwCamera`
(`0xC6E340` in the capture) the 3D scene is drawn with. The camera is object
type 4 with a frame at +0x04 (its LTM gives the position and the right, up
and at vectors; RenderWare's right points to the screen's left), the
projection type at +0x14, the view window at +0x68 (tan of the half field of
view along x and y: 0.70 and 0.525 in free roam, a 70-degree horizontal view
at 4:3), the view offset at +0x78, the near, far and fog distances at
+0x80 (0.1, 450 and about 37 in the capture), and zScale and zShift at +0x8C
and +0x90 (1677758.75 and -2050.5): the GS depth of a point at view distance
w is zScale / w + zShift, about 0xFFF971 at the near plane and 1678 at the
far one.

`0x111F50` (camera, rect, f12, f13) sets the camera's view window through
`RwCameraSetViewWindow` (`0x33DB50`) to (f12, f12 / f13): f12 is the tan
of half the horizontal view (from the field of view at gp - 0x6570, in
degrees) and f13 the aspect ratio, which `0x1130D0` reads into gp + 0xFC
each frame: 16:9 when the options menu's widescreen byte (`0x7004EF`) is
set, else 5:4 when the byte at `0x6FF0CD` is (it is in normal play), else
4:3; one caller passes 4:3 itself. So the game's widescreen mode keeps the
horizontal view and narrows the vertical one. In that mode it still draws
640x448, for a TV that stretches the picture, and squeezes the weapon icon,
clock and money to match, but not the radar or the zone names.

The game does not cull entities with that view window but with frustum
normals of its own: `CCamera::CalculateDerivedValues` (`0x21EE10`, camera
and a mirror flag) works them out from the field of view at gp - 0x6570
into the camera (`TheCamera` is at `0x6FF090`) at +0xB00, in camera space
(x right, y ahead, z up): left and right (+-cos, -sin, 0) for half the
horizontal view, then bottom and top. It rotates them to world space at
+0xB40 (+0xB80 for the mirror) with the view matrix at +0x980, and their
distances to the camera's position at +0xBC0 (+0xBD0).
`CCamera::IsSphereVisible` (`0x115350`) tests against the ones at +0xB00.
With a wider view window the side planes have to move out too, or props
at the sides vanish in both renderers; the widescreen fix does that.

Fog is RenderWare's: with the fog render state on (`RwRenderStateSet`
state 14), a vertex keeps all of its colour up to the camera's fog distance
and none of it at the far plane, linearly between, and the rest is the fog
colour (state 15, packed as A << 24 | R << 16 | G << 8 | B). The game sets
both from its time cycle every frame: (191, 145, 103) with the fog from 40
units at dawn, (5, 5, 16) from about 100 units at night; the far plane
stays near 450.

The frame code (`0x2467B0` on) sets the scene camera's far plane each
frame with `RwCameraSetFarClipPlane` (`0x33DD98`) from the time cycle's
current far distance (float at `0x707390`), then its fog plane (+0x88)
from the time cycle's fog distance (`0x707394`), capped at a tenth of an
integer far distance at gp - 0x2B70 when the flag at gp + 0x1670 is set.
What is drawn and streamed is found by scanning the view frustum over the
world's grid of sectors (`0x5941C0` area, one callback per cell, `0x272C00`
for the 30 x 30 grid of 200-unit cells at `0x727300`): the frustum is
rasterised cell by cell, so a far plane far beyond the map makes the scan
visit millions of cells. The loading screens' camera has such a plane;
doubling it froze the game in a fade with a million callback calls a
frame.

`ballas-hlr-export` writes this camera next to the scene, and
`tools/frame-trace/render_blender.py` renders the scene through it in Blender.
The result lines up with the frame the PS2 renderer drew at the same vblank:
the same walls, trees, bike and player, without the game's lighting and
colour filter.

## Water and plants

A capture at Santa Maria Beach (the pier, noon) shows the water in
`0x182850`: it walks the water blocks near the camera (`0x186740`, 26
calls), subdivides each quad recursively by distance (`0x185890`) and
emits the pieces through `0x185DD0`, which adds them with `0x3C5360` to a
second primitive batch at `0x83D510` (count at +0x00, elements of 96
bytes from +0x10, at most 24, element type at +0x910; `0x3C5AC0` changes
the type and `0x3C59C0` reserves an element). The water adds type 2
elements (`0x3C5360`) and type 3 ones (`0x3C5590`, from `0x185878`);
types 0 and 1 (`0x3C5480` from `0x184DD4`, `0x3C5750` from `0x1849B0`)
have other layouts, did not occur at the pier and stay with the GS. Both water
types hold the same quad: x, y, width and height (floats) at +0x00; u and
v at the (x, y) corner and the change in u and v across the quad at +0x10;
an RGBA8 colour at +0x20; and four corner heights at +0x30, for the
corners (x, y), (x, y + h), (x + w, y + h) and (x + w, y). Type 3, the
pieces nearest the camera, differs: `0x3C5590` stores half the width and
height, and the change in u and v across the quad divided by those
halves, so a type 3 quad spans 2w by 2h; it also fills +0x40 to +0x5F
(zeros on calm water), which is never uploaded. `0x3C58F0` flushes the
batch through `0x3C5900` (and `0x3C5AC0` and `0x3C5BA0` when the type
changes or it fills up), which all call `0x3C6860` (elements, count, 0,
primitive). That runs pipeline `0xC7A0C0` (object setup `0x3C6640`, mesh
`0x3C6060`), whose instancing uploads per quad the first qword, the
colour, the heights, a qword of zeros and the UVs (five VU quadwords, 12
quads a call).

Its vertex program (485 instructions) only expands each quad into two
triangles, (x, y + h), (x, y), (x + w, y + h) and (x + w, y + h), (x, y),
(x + w, y), with the heights as z, the quad's colour on every corner
(times about 0.5 from VU address 1019, so 255 is the GS's 1.0) and STQ
from the UVs with q = 1; it then transforms, clips and fogs them like the
other pipelines. The waves are already in the heights the CPU computes;
on calm water they are 0. The high-level renderer reads these quads at
`0x3C6860` (`hlr::read_water_batch`).
The far sea plane is drawn the same way at the end of `0x182850`
(`0x189080`).

`0x489870`, called from `0x246C00` just before `0x2EF180`, is the plant
manager (grass and small plants on the ground near the player): it adds
84-byte triangle records (three corners, the model and plant count, scale,
texture, RGBA8 colour, intensity and its variation, a seed, the scale
variation and the wind bend) to a batch at `0x847600` with `0x48CC80`, and
`0x48CE10` flushes it through `0x48CA90`, which runs a custom pipeline
(gp + 0x1358) that places the plants on the vertex unit. `0x4895A0`
updates it each frame from `0x243728`, with the camera position stored at
`0x847590`.

The batch holds a count (+0x00), at most 48 records from +0x04, and a
type (+0xFC4, 0 to 3) that picks one of four card tables (pointers at
+0xFC8 to +0xFD4); `0x48CF70` changes the type and `0x48CF10` reserves a
record. `0x48CA90` (records, count, table or 0, 0) stores the table at
gp + 0x1368 and, when it is not 0, has the pipeline send it again with the
program's constants (`0x48BFA0`): to VU address 733 a GIF tag template (a
strip of four textured, fogged, blended vertices a loop: ST, then RGBAQ
once, then ST and XYZ2 four times), to 734 the fade (far / (far - near),
-1 / (far - near), from the squared distances at gp - 0x31A4 and
gp - 0x31A8), the wind sway (gp + 0x134C) and 1, to 735 the camera
position from `0x847590` and a flag that has the program turn the cards
into floats, and from 736 the table: 192 quadwords of s16 in 1/4096ths,
four models of eight cards, each card four corners and two UV quadwords.
The records go up six quadwords each (`0x48BE48`): the corners with
+0x50, +0x4C and a packed word (model times 48 in bits 11 and up, the plant
count below), the colour, +0x28 to +0x34, and +0x40 to +0x48 with the seed
(+0x3C and +0x3D packed the same way).

The program (584 instructions, in the DMA packet at `0x5D2600`) seeds the
vertex unit's random number generator from each record and scatters its
plant count over the triangle (a square root for even spread), eight at a
time, picking a card of the model, a size, a colour and a sway for each;
sixteen plants at a time it builds their cards (with the wind bending the
tops and the fade in the alpha), projects them and kicks them. Many
random numbers are drawn only to be thrown away, so where the plants go
depends on the program's exact sequence.

The high-level renderer draws both. The plants are placed by running that
program itself on a private vertex unit (`hlr::PlantPlacer`): the records,
cards and constants laid out as the pipeline sends them, and a projection
of its own that keeps world coordinates in the output (x and y over w, w
from z, and the depth giving w back), so the GIF packets it kicks hold
the cards in world space to a few millimetres.

## HUD and 2D

| Address | What |
|---|---|
| `0x246FC0` | Draws the HUD (through `0x2B00B0`) and the text, after the post effects |
| `0x2472D0` | Draws what comes after the screen fade: `0x2B0340` (the zone and vehicle names, probably `CHud::DrawAfterFade`) and its text |
| `0x365540` | Im2D render: `a0` = `0x64FAA0`, `a1` = 0, `a2` = vertices, `a3` = count |
| `0x2A6F30` | `CFont::PrintString`: queues a string in the font buffer at `0x7C3100` |
| `0x2A6090` | Renders the font buffer: each string's settings, then a `0x2A5A30` (PrintChar) per glyph |
| `0x3C4840` | Adds a sprite to the 2D batch at `0x836CF0` |
| `0x3C5000` | Draws and empties a batch (`a0`), called when the type changes or it is full |
| `0x2A6090` | Draws the font's queue (read pointer in `s3`) and empties it |
| `0x2A5A30` | `CFont::PrintChar(f12 x, f13 y, ...)`: one glyph into the 2D batch; drops glyphs off the 640x448 screen. With a button set (gp + 0xAFC, from a `~` tag) it draws that button's sprite (`0x7C2F10` + 4 x index) through `CSprite2d::Draw` (`0x2B0A70`, Im2D) instead |
| `0x2AB410` | HUD, top right: weapon, clock, health and money |
| `0x2AA3E0` | HUD, top right: the wanted level's stars |
| `0x2AC870` | HUD, bottom left: the radar and its blips |
| `0x2ADF70` | HUD, top left: the help message box (draws the font's queue itself) |
| `0x2ACEB0` | HUD, bottom right: zone and vehicle names (from `0x2B0340`) |

Im2D vertices are 64 bytes, with x at +0 and y at +4 in 640x448 screen
pixels. CSprite2d builds its quads in the buffer at `0x7C3E80`; the HUD's
radar, icons and bars come through Im2D a quad at a time. Text does not:
its glyphs go into the 2D batch at `0x836CF0` (count at +0, 40-byte
elements from +0x10, at most 256, type at +0x6810), and a type 0 element
holds x (+0), y (+4), z (+8), w (+0xC), h (+0x10), UVs (+0x14 to +0x1A) and
RGBA (+0x1C). One flush can hold many strings. The font's queue is a buffer from
`0x7C3100` (write pointer at gp + 0xB08): each string is a 0x30-byte
header of settings and its text, and it is drawn at the end of the HUD, or
earlier by a part that draws it itself.

The game's 16:9 mode (`0x7004EF`) changes none of these, so the HUD is
stretched on a 16:9 screen. The widescreen fix squeezes them about the
centre, and the parts above that sit at an edge toward that edge (see
`src/game/widescreen.cpp`).

## Not yet mapped

- Which of the unnamed entity-list and effect functions is which (roads,
  particles, HUD). The next captures should cover peds close up and the
  HUD on screen.
- Where the water's colour and texture scroll come from (the CPU side,
  `0x182850`).
- Where the light colours come from (the time cycle and each entity's
  brightness), the extra point lights, and the vehicle environment map.
  The building pipeline's colour constants are mapped (see "Building
  colours"), but not the code that computes them from the time cycle.
- The distant-scene blur, and where the post effects' other modes
  (night vision, infrared, the heat haze) are chosen in `0x514210`.
