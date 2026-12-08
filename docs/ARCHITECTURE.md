# ProjectBallas: disc analysis and recompilation architecture

Written December 4, 2026; last updated December 6, 2026. Sections 1 to 3 describe the disc and prior art, section 4 the architecture as planned, with notes where the implementation went another way, and section 5 where things stand.

Goal: statically recompile GTA San Andreas for PS2 into a native Linux executable with a Vulkan renderer, then Windows, mods and optional bug fixes. Hard rule: nothing from the game (executable, assets, code generated from it) goes into any repository; users supply their own ISO and everything derived from it is generated on their machine.

## 1. What is on the disc

The input is a single ISO (`gta.iso`, 4.52 GB, ISO 9660 + UDF bridge). Everything was read directly from the ISO without modifying it.

| Item | Value |
|---|---|
| Volume | SAN_ANDREAS, Rockstar North, created 2005-08-24 |
| SYSTEM.CNF | `BOOT2 = cdrom0:\SLUS_209.46;1`, `VER = 3.00`, `VMODE = NTSC` |
| Region / version | NTSC-U (SLUS-20946), version 3.00. The dates (July/August 2005) suggest the post-"Hot Coffee" re-release; not confirmed |
| Executable | `SLUS_209.46`, 5,684,592 bytes |
| ELF SHA-1 | `5a4edc609864c9058ddfe9c7c4fa29a589236d32` |
| ELF MD5 | `25028a54d4d1aac041557be7b6ca5e53` |
| Files | 299 files in 28 directories |

Contents by directory:

- **Root:** the ELF, 8 `.NM` overlays, `SYSTEM.CNF`, `STREAM.INI`.
- **SYSTEM/:** `IOPRP300.IMG` (IOP reboot image) and 8 IRX modules.
- **MODELS/:** `GTA3.IMG`, `GTA3_1.IMG`, `GTA_INT.IMG`, `CUTSCENE.IMG`, `PLAYER.IMG`, TXDs and DFFs in RenderWare's native PS2 format, `.COL` collision, `EFFECTS.FXP`.
- **DATA/:** `.DAT`, `.IDE`, `.IPL`, `HANDLING.CFG`, `SCRIPT/MAIN.SCM` and `SCRIPT.IMG` (mission scripts), `PATHS/CARREC.IMG`.
- **ANIM/:** `PED.IFP`, `CUTS.IMG`. **TEXT/:** `AMERICAN.GXT`.
- **AUDIO/:** SFX `.PAK` banks, configs and about 2.4 GB of streams (radio, cutscenes, ambience).
- **MOVIES/:** `OPEN1.PSS` and `VCNTSC.PSS` (MPEG-2 + ADPCM, decoded by the IPU).

## 2. The main executable

- Little-endian MIPS ELF32, flags R5900 / eabi64 / mips3, entry point `0x00100008`.
- Built with **Metrowerks CodeWarrior** (`MW MIPS C Compiler 2.4.1.01`), not GCC. That changes the prologue patterns, jump tables and conventions the recompiler must recognize.
- **Stripped** (empty `.symtab`). Function discovery must be heuristic.
- One main segment at `0x00100000`: 0x56B900 bytes in the file, 0x78E400 in memory (about 2.2 MB of BSS).
- **8 empty segments at `0x0088E400`**, one per overlay. Each one's memory size matches its `.NM` file.

Approximate instruction counts (linear sweep over a segment that mixes code and data, so these are estimates):

| Category | Count | Implication |
|---|---|---|
| 32-bit words in the segment | 1,420,864 | Code + data mixed |
| Distinct JAL targets | ~7,300 | Order of magnitude of the function count |
| FPU (COP1) | ~250,000 | The R5900 FPU is not IEEE: no inf/NaN, denormals flushed, different rounding |
| LQ / SQ (128-bit) | ~44,600 | 128-bit registers are mandatory |
| MMI (integer SIMD) | ~2,000 | Needs translation to host SIMD |
| COP2 / VU0 macro | ~1,400 (+ ~1,000 lqc2/sqc2) | Translation to SSE/NEON |
| VCALLMS | 24 | The game also runs **VU0 microprograms**, not only macro mode |
| LD / SD (64-bit) | ~39,600 | Common in memcpy and structs |

### `.NM` overlays

All share a 0x40-byte header with magic `MWo3` (CodeWarrior overlay format): magic, id, load address (always `0x0088E400`), text size, data size, BSS size, the static constructor table bounds and the name. The whole file, header included, is loaded at `0x0088E400`, so text starts at `0x0088E440`; the ELF reserves exactly header + text + data + BSS for each overlay. Field details are in `src/elf/mwo3.h`.

| Id | File | Likely purpose |
|---|---|---|
| 1 | MPEG.NM | PSS video (IPU) |
| 2 | CREDITS.NM | Credits |
| 3 | INIT.NM | Initialization |
| 4 | CLOTHES.NM | Clothes changes |
| 5 | JPEG.NM | JPEG decoding |
| 6 | FILELOAD.NM | File loading |
| 7 | MC.NM | Memory card (saves) |
| 8 | CUTSCENE.NM | Cutscenes |

Since all 8 share the same address, the recompiler must emit each overlay as a separate module, and the runtime dispatches calls into `0x0088E400+` according to the overlay currently loaded.

### IOP modules

- `IOPRP300.IMG`: SYSMEM, LOADCORE, SIFCMD, SIFMAN, THREADMAN, IOMAN, MODLOAD, FILEIO, CDVDMAN, CDVDFSV, LOADFILE, TIMEMANI, ROMDRV, EESYNC, SYSCLIB, STDIO.
- Standard Sony modules: SIO2MAN, PADMAN, MCMAN, MCSERV, LIBSD, SDRDRV.
- **Rockstar's own:** `CDSTREAM.IRX` (disc streaming, `cdvd_stream` v1.01) and `IOPAUDIO.IRX` (audio engine, `iop_audio` v1.03, uses libsd, cdvdman and cdstream). Neither is publicly documented; they are the hardest part on the IOP side.

## 3. Prior art

- **[PS2Recomp](https://github.com/ran-j/PS2Recomp)** (ran-j): static recompiler from PS2 ELF to C++, with an analyzer that writes a TOML config, a runtime and an IRX executor with HLE fallbacks. Supports MMI and VU0 macro; GS and VU are stubs and the project calls itself experimental. Inspired by N64Recomp and XenonRecomp. Used as a reference only.
- **[N64Recomp](https://github.com/N64Recomp/N64Recomp) + [N64ModernRuntime](https://github.com/N64Recomp/N64ModernRuntime)**: the model to follow. Simple, reliable recompiler; separate runtime; functions overridable by mods. Zelda64Recomp is the mature example.
- **[XenonRecomp](https://github.com/hedge-dev/XenonRecomp)**: the same idea for Xbox 360; useful for how it makes recompiled functions easy to hook and how it handles SIMD (VMX).
- **[PCSX2](https://github.com/PCSX2/pcsx2)**: the reference for hardware behavior (EE, VU, VIF, GIF, GS, SPU2, IOP, IPU) and for the GS hardware renderer, which already has a Vulkan backend. GPL-3, compatible with this project.
- **[gta-reversed](https://github.com/gta-reversed/gta-reversed)**: function-by-function reverse engineering of the **PC** version of GTA SA. Same game source, different compiler, so it helps name PS2 functions and structures by comparison.
- **[re3](https://github.com/halpz/re3)** and **[librw](https://github.com/aap/librw)** (aap, MIT): RenderWare reimplementation that already reads native PS2 DFF/TXD. Basis for asset loading in the high-level renderer.
- **[vcs-ps2-binsync](https://www.github.com/GTAmodding/vcs-ps2-binsync)**: example of function mapping in a Rockstar PS2 binary (Vice City Stories).

No public decompilation or recompilation project for the PS2 version of SA was found.

## 4. Proposed architecture

Principle: the repository holds only tools, runtime and metadata (addresses, function boundaries, names). C++ generated from the ELF is derived from the game, so it is generated at build time from the user's ISO after the hash is verified. None of it is committed.

```
User ISO ──► ballas-iso (ISO9660 reader + hash check)
               │
               ├─► ELF + MWo3 overlays ──► ballas-analyze ──► function map (TOML, committed)
               │                                              │
               │                          ballas-recomp ◄─────┘
               │                                │  generated C++ (build/, never committed)
               │                                ▼
               └─► assets (read on demand from the ISO at runtime)
                                                │
   runtime: EE memory, HLE kernel, DMAC/INTC, SIF, VIF/VU/GIF, GS→Vulkan, IOP, SPU2, IPU
```

### 4.1 Loader and analysis

- In-house ISO reader (ISO 9660 is enough; the runtime reads sectors straight from the file, no extraction).
- ELF parser and `MWo3` overlay header parser.
- Symbol-less function discovery: JAL targets, CodeWarrior prologue/epilogue patterns, jump tables (`jr` fed by a table `lw`), function pointers in data (C++ vtables), and optional import of a Ghidra map.
- Detection of VU0/VU1 microprograms embedded in the ELF (looking for VIF `MPG` packets in DMA chains).

### 4.2 EE recompiler (MIPS R5900)

- C++20 output, one host function per game function, with a context holding 32 128-bit GPRs, HI/LO and HI1/LO1, FPU, VU0 and SA.
- Delay slots and branch-likely resolved at generation time.
- Indirect calls (`jalr`) through an address → function table, with an interpreter fallback (also useful for code the analyzer missed).
- FPU: PS2-compatible mode (inf/NaN clamping, denormal flush) on by default; can be relaxed per function later when safe.
- MMI and VU0 macro translated with portable intrinsics (SIMDe or equivalent) so x86-64 and ARM64 both work.
- VU0 micro mode and VU1: an interpreter first, then static recompilation of each identified microprogram (the set is fixed).
- Every function goes through an override table so mods and fixes can replace any function by address.
- Instruction semantics live in one header (`src/r5900/semantics.h`): one `op_<ID>(Context&, word, pc)` per instruction. The interpreter dispatches to them; generated code calls them with constant words, so the host compiler folds field decoding. Both therefore share the exact same behaviour. Builds use `-ffp-contract=off` because the EE has no fused multiply-add.
- Overlay code is called through `rt::call`, which picks the module from the MWo3 header currently loaded at 0x0088E400.
- Differential tests: a deterministic synthetic program (hand-written control flow plus random straight-line code covering every implemented op) is recompiled during the build and run against the interpreter from random states; registers, VU0 state and memory must match exactly. No ps2sdk toolchain is needed.

### 4.3 Runtime

- Memory: 32 MB RDRAM with mirrors (cached, uncached, uncached-accelerated), 16 KB scratchpad, mapped hardware registers.
- HLE EE kernel: threads (host fibers, as in N64ModernRuntime), semaphores, alarms, INTC and DMAC handlers, syscalls.
- DMAC, INTC, timers and VSYNC driven by a simple event scheduler. The guest clock follows the host clock (the game idles in real time between frames, except on loading screens, recognised by their near-zero VU1 work, where idle time is skipped); `--deterministic` makes guest time independent of the host so runs repeat exactly.
- SIF: RPC between EE and IOP.
- Game patches (`src/game/patches.*`) override a few functions of the known version, such as skipping the intro movies.
- Entry hooks (`rt::set_entry_hook` in `src/runtime/dispatch.h`): every recompiled function checks its own slot in a per-module table on entry, so host code can observe any function (with its arguments) or replace it, including functions the generated code calls directly, which the override table never sees. An empty slot costs one load and a predicted branch (no measurable slowdown). This is the base for the high-level renderer's hooks and for call tracing: `--trace-frame` (`src/game/frame_trace.*`) records every function entry with a0-a3 and every VIF1/GIF DMA chain over a few vblanks, plus RAM, for mapping the renderer (docs/ENGINE_MAP.md).

### 4.4 Graphics (Vulkan)

Two levels, in this order:

1. **Accurate baseline (low level):** DMAC → VIF1 → VU1 → GIF → GS translated to Vulkan (primitives, 4 MB local VRAM, CLUTs, blending, alpha test, render-to-texture). This gets everything on screen, including HUD and effects, and serves as the correctness reference. PCSX2's hardware renderer is the main reference.
2. **High level (later):** hook RenderWare and game render functions (atomics, Im2D/Im3D) and draw with our own Vulkan renderer, using librw-style geometry and texture loading. This enables real widescreen, high resolution without artifacts, longer draw distance and graphics mods.

Stack: SDL3 for window, input and audio, and plain Vulkan (volk and VMA were considered but are not used).

**As implemented:** the baseline is a GS emulator rather than a PCSX2-style hardware renderer. `Gs` (`src/gs/gs.*`) decodes registers and assembles primitives; a backend does the pixel work. The software backend in `gs.cpp` is the correctness reference. The Vulkan backend (`src/gs/vulkan/`) rasterizes in compute shaders straight into an emulated 4 MB GS local memory, with the GS's own swizzled formats, so render-to-texture, CLUT loads and readbacks behave exactly as on hardware. Guest-visible memory stays at the PS2's resolution and exactly as on hardware; higher resolution lives in a shadow beside it (`gs_hires.glsl`). Every 16- or 32-bit pixel a primitive draws keeps N x N sub-samples (N = scale x AA factor) plus a stamp: the memory value they were drawn with and whether it was drawn as colour or depth. The sub-samples describe the pixel only while memory still holds the stamped value, so transfers, local copies and the CPU invalidate the shadow without tracking. Each pixel gets one invocation per sub-sample plus one that runs the exact native pipeline (dithering included), so local memory comes out bit for bit as at scale 1 (a unit test checks this). Textures that are render targets with a valid colour shadow are sampled at high resolution (level 0 only); a depth shadow is never sampled as colour, since a cleared buffer can match a stale depth stamp. The display is built on the GPU (`gs_display.comp`): it reads the shadow where valid and memory elsewhere, and averages 2x2 sub-samples per output pixel with AA. The game's final frame is 16-bit with dithering; its sub-samples keep 24-bit colour, so the output has full colour (`--ps2-colour` shows the 16-bit frame instead). Measured with every frame displayed, 1x runs as fast as before the shadow existed, but 2x costs about 3-4x the GPU time, 3x about 6x and 2x with AA about 10x, since every pixel walks its run's primitives once per sub-sample. The result also looks little better than 1x: geometry edges are sharper, but the game's own effects (the distant-scene blur, the colour filter) go through low-resolution copies and stay at PS2 resolution, and the textures are the PS2's. So this mode stays experimental, and the way to PC-like quality is the high-level renderer (option 2 above). An earlier benchmark that skipped building the displayed frame hid these costs; headless runs now build it too. Tiles are drawn in parallel, so a primitive that samples its own frame (the game's in-place downsamples) reads a snapshot of memory taken just before it, which matches the GS's raster order; the software reference does the same, since the GS samples through its texture cache rather than the pixels it has just written (reading them smeared colours into trails in cutscenes). The window shows the frame one step late, so the CPU records the next frame while the GPU draws the current one.

### 4.5 IOP

**As implemented:** there is no IOP processor emulation. Every IOP service the game calls over SIF RPC is replaced in C++ on the host (`src/iop/`): disc access (CDVDFSV, which also serves the streaming reads), module loading, the heap, pads, and the audio driver. Rockstar's IOPAUDIO protocol turned out to be a per-frame table exchange, which was reverse engineered from the EE side (CAEAudioHardware). `AudioDriver` (`src/iop/audio_driver.*`) loads SFX banks and streamed tracks from the ISO, decodes SPU ADPCM and drives a software mixer (`src/audio/`) whose output goes to SDL3 (`src/host/audio_out.*`). The state the game sees does not depend on the mixer, so headless and deterministic runs are unaffected. Memory cards answer "no card" and there is no IPU yet. The original plan follows.

- R3000A interpreter running the original IRX modules read from the ISO (the R3000 is simple and slow, so interpretation is fine) alongside HLE of the IOPRP300 system modules.
- HLE at the host boundary: CDVDMAN and CDSTREAM read sectors from the ISO; PADMAN uses gamepads via SDL3; MCMAN/MCSERV store saves as files.
- Audio: run IOPAUDIO, LIBSD and SDRDRV for real on top of an SPU2 emulation (reference: PCSX2's SPU2). This avoids reverse engineering Rockstar's protocol up front. Audio HLE can come later.
- Video: the MPEG.NM overlay uses the IPU. Simple option: IPU HLE backed by an MPEG-2 decoder (libmpeg2 or FFmpeg).

### 4.6 Mods and fixes

**As implemented:** settings live in an INI file (`src/config/settings.*`) that the runner reads and the launcher writes; command-line options override it for one run. Fixes are built in and listed in one table (`src/config/fixes.*`) with an id, description, kind (fix, enhancement, workaround), default, and whether it can be switched while the game runs; the launcher and `--list-fixes` read that table, so a new fix needs only an entry there and the code that applies it. Fixes that correct the PS2's output default to on (24-bit colour), except the radiosity halo, whose fix also drops the glow the game's look depends on, so it defaults to off; gameplay fixes will default to off so the original behaviour stays the baseline. Community mods are directories with a `mod.ini` manifest (`src/mods/`): id, version, the mod API version and disc serials they target, requirements and conflicts, and the content they carry. The runner scans them and builds a load plan, but applies nothing yet. Formats are in [MODS.md](MODS.md). The plan for content:

- Replacement files: a mod's `files/` directory mirrors the disc, and the CD HLE serves the highest mod's copy before the ISO's (the ISO is never modified).
- Native hooks: a shared library with a versioned C entry point that registers function overrides by address (the mechanism the game patches use), with names from the function map (helped by gta-reversed).
- A launcher (`src/launcher/`, decided 2026-12-06: Dear ImGui on SDL3 + Vulkan, vendored in `third_party/imgui`) opens when no ISO is given: it checks the chosen disc against the known versions, edits video, audio, fixes and the mod load order, and saves the settings before the game starts. Its logic (`launcher/model.*`) has no UI code, so an in-game menu for the fixes that can change live can reuse it. The launcher has its own window and Vulkan device; the game's display draws ImGui itself for the developer menu (section 4.7).

### 4.7 Developer menu

**As implemented:** F1 opens Dear ImGui over the game (`host::Display` draws it in a render pass after the blit, so the swapchain images are also colour attachments; while it is open the game gets a neutral pad). The menu (`src/devmenu/`) only builds UI: every button is a text command for `game::DevTools` (`src/game/dev_tools.*`), which the console tab and `--dev <vblank>:<command>` also accept, so everything the menu does can be tested headless. Most commands compile to a short script in MAIN.SCM's bytecode (`game::scm::Writer`) that `game::ScriptBridge` starts in the game's own script engine: at the entry of `CTheScripts::Process` it copies the script to a slot in the EE kernel's memory area, calls the game's `StartNewScript` and points the script's base address at the slot so its local jumps stay inside it. That way spawning a car, teleporting, launching a mission or playing a cutscene goes through the same code the game's missions use (model streaming, collision loading, mission space), instead of poking structures we only half know. A cutscene runs as a script of its own name, and missions and other cutscenes are refused until it has cleared: a mission started while one was still playing crashed the game, since many missions open with their own cutscene. State shown in the menu (clock, weather, player position, whether a mission runs) is read from memory; freezing the clock rewrites it each vblank. The lists come from the user's disc at start-up (`game::GameCatalog`: vehicles from VEHICLES.IDE with their names from the GXT, missions and their titles from MAIN.SCM, cutscenes from CUTS.IMG); weapons, weather kinds and places are small built-in tables. The addresses are in `src/game/sa_gameplay.h` and how they were found in [GAMEPLAY_MAP.md](GAMEPLAY_MAP.md). The Debug tab also switches the high-level renderer's developer views (`VulkanRenderer::DebugView`, `--hlr-debug`): the shaders take the view in a push constant and replace the world's colour with one stage of it (albedo, texture, the per-vertex lighting, day and night prelight, normals, a matcap, UV, depth, fog, the environment map, the mip level, a colour per draw, the pipeline, alpha), and a line-mode pipeline variant draws wireframe where the GPU has fillModeNonSolid. Only what the high-level renderer draws changes; the GS's own draws (HUD, water, the colour filter) stay as they are.

### 4.8 Controls

**As implemented:** keyboard and mouse play like the PC version by default (`[controls] scheme = pc`; `ps2` keeps one key per pad button). The PS2 game gives a pad button different jobs on foot and in a vehicle, so, as the PC version's control manager does, the runner reads each vblank what the player is doing (`game::read_player_view`: the pause flag, `CWorld::Players[0]`'s ped, its in-vehicle flag and the vehicle's subclass) and `input::PcControls` presses the pad buttons that do each key's job there (W is the left stick on foot and Cross in a vehicle). On foot with the follow camera, mouse motion sideways is written into the camera's horizontal angle; vertical motion, and all of it in vehicles and while aiming, becomes a right-stick push, since the follow camera eases its vertical angle back to the one the stick last set. The gamepad is merged on top. Bindings, settings and the game addresses with how they were found are in [CONTROLS.md](CONTROLS.md).

## 5. Roadmap and current state

| Phase | Deliverable | Done when | Status (2026-12-06) |
|---|---|---|---|
| 0. Tooling | ISO reader, hash check, ELF/MWo3 parser, R5900 disassembler | Full ELF and overlay report generated from the ISO | done |
| 1. Recompiler | Full EE decoding, function discovery, C++ emitter, differential tests | Test homebrew runs identically to the interpreter | done; the real game runs on generated code |
| 2. Minimal runtime | Memory, HLE kernel, threads, DMAC/INTC, SIF, CD HLE | Game boots, loads INIT.NM and reaches the main loop with logging | done |
| 3. IOP | R3000 interpreter + CD, pad and memory card HLE | Streaming and input work | streaming and input done through HLE (no R3000), with PC-style keyboard and mouse controls; memory cards missing |
| 4. Baseline graphics | Interpreted VIF1/VU1, GIF, GS → Vulkan | Logos, main menu and loading screen render | done, including bilinear/trilinear texture filtering, mipmaps, dithering and full-colour output; the radiosity glow (a blurred copy of the frame added back, which leaves a dark halo around characters against a bright sky) can be dropped with a fix, off by default since the glow is part of the look; the VU's MAX/MINI compare raw bits (denormals included) because the game's microcode uses MAX to copy integer colours, which had left shadows as single triangles; the software reference and the Vulkan renderer give the same frames through the opening cutscene and the first free roam |
| 5. Audio | SPU2 + IOPAUDIO, radio streams | Menu sound and in-car radio | done through IOPAUDIO HLE; overall volume still to tune |
| 6. Playable | Overlays (video, cutscenes, saves), stability | First mission completes | in progress: cutscenes and free roam work; no video playback or saves |
| 7. Performance | VU microprogram recompilation, high-level renderer, widescreen | Stable 60 fps at high resolution | VU1 recompilation done and the game holds its 30 fps; experimental 2x-4x resolution and AA in the GS emulator (slow, little gain); high-level renderer: stages 1-4 done (`--hlr` draws the world natively and merges it into the game's frame); widescreen through the game's own 16:9 mode with a wider view |
| 8. Windows | clang-cl/MSVC build | Parity with Linux | not started |
| 9. Mods and fixes | Hook API, optional fixes, launcher | First documented mods and fixes | in progress: settings file, fix registry, mod manifests with load order, the launcher and the in-game developer menu (F1) done; no file overrides or native mod API yet |

Next steps: rendering quality through a high-level renderer (hook RenderWare's rendering and draw the world natively at any resolution, with widescreen and anti-aliasing). Stage 1 is mapping the engine: entry hooks and the one-frame capture (`--trace-frame`) are done, and [ENGINE_MAP.md](ENGINE_MAP.md) maps the frame, RenderWare's objects (atomic, frame, geometry, material, texture, raster) and the path from an atomic to its pipeline's callbacks, with the constants in `src/game/sa_engine.h`. Still to map: water, shadows, effects and the colour filter. Stage 2, the data bridge (`src/hlr/`), is done: `decode_geometry` runs a mesh's DMA template (its VIF unpacks, batch by batch) on the host and turns the strips into triangle lists with positions, UVs, day/night colours, normals and skin weights; `TextureDecoder` replays a raster's upload packet into a private GS memory with the emulator's own GIF/GS code and reads it back through TEX0 and the palette, so every swizzled format comes out right; `read_atomic` gives the world matrix and pipeline. `ballas-hlr-export` decodes every atomic of a capture into an OBJ scene: all 170 atomics and 219 textures of the reference frame decode, and the scene matches the game's view of Los Santos. Stage 3, the first image, is done: `FrameCollector` hooks the frame function and `AtomicDefaultRenderCallBack` (observe only) to list the atomics the game draws each frame with the camera (`Scene.camera`, mapped in ENGINE_MAP.md); `SceneCache` keeps decoded geometry and textures keyed by address and checked against a fingerprint of their data, since the world streams; and `hlr::VulkanRenderer` (`src/hlr/vulkan/`) draws the list with a raster pipeline at 1440x1080 with 4x MSAA, mipmaps and 16x anisotropic filtering, reading the image back for the window (`--hlr`, F2 switches views). In free roam it costs about 1 ms of CPU and 3 ms of GPU per frame including the readback, and the image lines up with the PS2 renderer's (`--hlr-view` keeps this debug view). Stage 4, replacing draws, is done: with `--hlr` the collector makes the game's atomic render callback return at once for every atomic the new renderer draws (at first all but skinned peds, which needed their bones), so the GS never draws the world, and finds where in the frame it would have. The GS draws a frame while the CPU builds the next one, so that point is the packet write pointer when the first entity list starts (after the sky), followed out of the scratchpad into main memory and matched when the VIF1 DMA reaches it (ENGINE_MAP.md, "The frame's DMA packet"). There the renderer draws that frame's atomics with one pixel per GS sub-sample (640x448 times scale times AA) and a second target with the depth the PS2 would have written (zScale / w + zShift, from the camera), and `Gs::inject` merges both into the frame and depth buffer with the GS's depth test: `gs_inject.comp` writes the sub-samples into the high-resolution shadow and the centre one into local memory, so later draws and the display see the world as if the GS had drawn it, and the software reference does the same at scale 1 (a unit test checks they agree at scales 1 and 2 with AA). Everything the game draws afterwards then lands on top with the right occlusion: the player and peds, shadows, water, effects, the colour filter, coronas and the HUD. Decoding textures also stopped relying on the texture cache: a raster's palette sits at a fixed offset from it (+0x44), while TEX0's addresses are stale once the game stops drawing with the texture. Compared with the game's own world at the same frame, the merged image keeps the player, HUD and colour filter, has sharper textures (mipmaps, anisotropic filtering) and no longer costs the GS the world: a headless run at 2x with AA reached the reference frame in well under the 9 minutes the GS needed drawing the world itself. Still missing against the game's image: lighting (the ground and foliage come out brighter or black where only prelight is used), distance fog, vehicle paint colours. The GS backend and the high-level renderer share one Vulkan device (`gpu::VulkanDevice`, `src/gpu/`, with a single queue for graphics, compute and transfers), so the merge never leaves the GPU: the renderer copies its colour and GS depth into a device buffer and submits without waiting, and `gs_inject.comp` reads that buffer (`Layer::device_buffer`), ordered by the queue and a barrier at each side; a unit test checks it against the reference, and the image is identical to the earlier path through host memory, which stays for the software GS. Measured headless with `--stats` in free roam at 2x with AA (16 GS sub-samples a pixel), the game runs at 12.4 frames per second with `--hlr` against 2.3 without, since the GS no longer draws the world; the high-level renderer costs about 0.7 ms of CPU a frame. What the GS still draws at that scale (the sky, peds, full-screen effects) is the rest of the cost, and goes down as stage 5 moves more of it over. Still open: the window's display has its own device and gets each frame through host memory; sharing it too (the instance then needs the surface extensions) would present the GS's output without a readback. Stage 5 has started with vehicle paint: materials are read at draw time (per item, not with the cached geometry) and their marker colours replaced by the vehicle's colours from the game's table, as its pipeline does (ENGINE_MAP.md). Skinned peds, the player included, are next and done: when the game draws one, the collector reads its bones (the skin's inverse bind matrices times the animation hierarchy's world matrices, `read_skin_bones`) and the lights the game set for it (one ambient and one directional `RpLight`, from gp), and the renderer skins it on the GPU: a second vertex stream holds four weights and bones per vertex, and a per-frame storage buffer holds each item's lights and bone matrices, which a skinned variant of the vertex shader reads. Bones are kept relative to the atomic's position and the weights renormalised, since the game's weights lose their low bits to the bone index and world coordinates are in the thousands. The lighting is RenderWare's (ambient plus the directional light on the normal); at the reference frame the player matches the game's own image closely. Only atomics whose geometry the game has already instanced are taken over: the game builds the instance data the first time it draws a model, and skipping that first draw of a cutscene ped made the game's heap assert. Vehicles are lit the same way, with the world's lights that are on when the game draws them (RenderWare's generic light setup walks the world's light list; the game switches extra directional lights on and off per entity), and now match the game's shading at the reference frame. Materials with a MatFX environment map (vehicle chrome and paint use `vehicleenvmap128`) get it added in proportion to its coefficient, looked up as a sphere map with the normal in camera space; the MatFX data is at `RpMaterial` + 0x1C (an earlier reading at +0x20 missed car bodies, which do have it, with `xvehicleenv128` and a coefficient of 1). Used as is, that turned cars nearly white: the vehicle pipeline's mesh callback (`0x5073C0`) scales the reflection by a shininess byte from its own material plugin data (offset in gp - 0x2C4C; 20 to 38 out of 255 on car bodies), which the renderer now multiplies in, so the paint shows through with a faint reflection. Materials' ambient coefficient (`RpMaterial` + 0x0C, 0.5 on car bodies) now scales the ambient light too. That capture also showed car bodies missing from the high-level renderer: they are drawn through the game's alpha-sorted atomic list, whose per-atomic callback is a stub (`0x292350: j AtomicDefaultRenderCallBack`) that the analysis merged into the function before it, so it only ever ran in the interpreter, which followed the `j` itself and the entry hook never saw those atomics. The interpreter now leaves for recompiled code on `j` to a function start as it did on calls, so the hook fires and the stub's callees run compiled. Materials whose colour has alpha below 255 (car windows, lights) are drawn last with alpha blending and without depth writes, keeping the depth behind them for the GS; this needs the device's independentBlend feature, since the GS depth target is an integer image that cannot blend. The sky came next: the game draws the sky gradient with RenderWare's Im3D just before the frame function, and the clouds through its own primitive batch (sprites and triangles flushed by one function, which also draws shadows and many effects), so the collector now hooks `RwRenderStateSet`, `RwIm3DTransform`, `RwIm3DRenderIndexedPrimitive` and the batch flush, and records each batch in world space with its render states and the phase of the frame it came in (`src/hlr/immediate.*`). Sprites become quads facing the camera. Everything drawn before the world point (sky, line lists, clouds) is drawn by the high-level renderer first, without depth and with the game's blend, and skipped by the game with `--hlr`; it writes a GS depth so the merge takes those pixels, and the world then covers it. Shadows and particles followed through the same batch: after the world point its sprites and triangles are drawn after the opaque atomics, depth tested against the world with a small bias and blended with the game's render states (the shadows darken through source alpha and inverse source alpha; no GS blend in a walk subtracts), and skipped by the game; under the player they match the game's own. Stage 5 then ports the remaining categories (water, and the Im3D effects drawn after the world point). Stage 6 has started with the buildings' colours: the building pipeline's VU program (decoded in ENGINE_MAP.md) blends each vertex's day and night prelight by the time cycle's balance, multiplies it by the material colour and adds an ambient colour from the time cycle times the material's ambient coefficient, and the GS then reads 128 as 1.0 only for the texture's modulation. The high-level renderer had read the prelight with 0x80 as 1.0, which made buildings twice as bright by day where it is below 0x80 and black at night, where the ambient colour is most of their light; its vertex shader now computes the program's formula from per-frame constants the collector reads (the balance, the night alpha weight and the ambient colour, in a block of globals at the start of the per-frame buffer), and also applies RenderWare's linear fog from the camera's fog distance to its far plane with the fog colour render state. `--hlr-ab` alternates the world between the two renderers every `--dump-every` vblanks, so two consecutive dumps compare them on nearly the same scene through the same colour filter: at midnight and at dawn (the clock set and frozen) walls, ground and houses now match the game's within a few levels. Foliage then matched too once drawn as the GS does: the game's TEST register for these meshes passes alpha of at least one half for colour and depth and, on failure, still writes the colour (AFAIL FB_ONLY), with blending on, so the renderer draws meshes whose texture has transparent texels blended with depth writes for texels of at least one half, then their fringe (the rest) blended without depth writes, after every such mesh. The colour filter and the radiosity glow are mapped (ENGINE_MAP.md) and stay with the GS, which already applies them at the output resolution over the merged frame; a native output path for widescreen would have to port them. Water and the plants (grass near the player) are mapped too (ENGINE_MAP.md, "Water and plants"): the water is a quad tree of 96-byte quads in a second primitive batch whose vertex program makes the waves, and the plants are 84-byte triangle records placed by their own pipeline. They also stay with the GS, which draws them over the merged world at the output resolution with its depth (at the Santa Maria pier the sea matches between the two renderers); porting them needs their vertex programs decoded. Stage 7 has started with widescreen (`src/game/widescreen.*`, fix `widescreen`, on by default): the PS2 game has its own 16:9 mode for widescreen TVs, chosen by a byte of the options menu (ENGINE_MAP.md, "Camera"), in which it keeps drawing its 640x448 frame, squeezed for the TV to stretch. The fix holds that option on, the window shows the frame at the aspect ratio the game set, and an entry hook on the camera's setup (`0x111F50`) widens the horizontal view by the ratio over the one used without widescreen, so the vertical view stays as before and the sides show more (the game itself kept the horizontal view and cut the top and bottom). Everything that draws follows the camera, the GS and the high-level renderer alike, so the colour filter, water and effects need no change. The game squeezes part of its HUD for widescreen (the weapon icon, clock and money) but not the radar or the zone names and subtitles, which come out 4/3 too wide: next is squeezing those, then rendering more horizontal detail in widescreen (the GS's scale is the same along both axes, so the 640 columns are stretched over a 16:9 window), the draw distance and PC textures. Also open: guest RAM still drifts between the two renderers after about 3 minutes of play while the frames agree, most likely a GS readback that sees their small rounding differences. Then memory cards and video playback. In parallel: file overrides for mods, then the native mod API. The in-game developer menu is done (section 4.7); next for it: show money, health and the wanted level (`CWorld::Players` and the ped's in-vehicle fields are mapped in CONTROLS.md), a free camera, and the live-switchable fixes from the launcher's table. Controls (section 4.8) are done; next for them: find where the follow camera keeps its stick-set vertical angle so the mouse can move it directly too, check the vehicle subclass numbers on a car, plane and boat, and key rebinding in the launcher.

## 6. Decisions

- **License:** GPL-3.0-or-later (decided 2026-12-04).
- **Recompiler:** our own, with PS2Recomp as reference only (decided 2026-12-04).
- **Language and build:** C++20, CMake, clang. Python for analysis scripts (decided 2026-12-04).
- **Function map:** addresses and names are committed (metadata, not game code), keeping only what is needed.
- **Launcher UI:** Dear ImGui on SDL3 + Vulkan, vendored (MIT); no new system dependency, same code for Windows and for a later in-game menu (decided 2026-12-06).
- **Repository language:** English for code, docs and git history.
