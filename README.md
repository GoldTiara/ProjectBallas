# ProjectBallas

Static recompilation of **GTA San Andreas for PlayStation 2** into a native executable (Linux first, with a Vulkan renderer; Windows later).

## Legal notice

This repository **contains nothing from the game**: no executable, no assets, and no code generated from the executable. To use it you need an original copy of the game and an ISO image dumped from your own disc. All game-derived code is generated locally from your ISO and must never be committed (see `.gitignore`).

Supported version: **SLUS-20946 (NTSC-U) v3.00**, executable SHA-1 `5a4edc609864c9058ddfe9c7c4fa29a589236d32`.

## Status

The game boots from the user's ISO, runs through recompiled EE code, and is playable with picture and sound: menus, cutscenes and free roam work. Rendering is at the PS2's native resolution by default and still has known artifacts; an experimental high-resolution mode exists but is slow and leaves the game's effects at PS2 resolution. Architecture, current state and roadmap are in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

| Component | Location | Status |
|---|---|---|
| ISO 9660 reader (read-only, no extraction) | `src/iso/` | done |
| ELF32 parser (EE and IRX, including `.iopmod`) | `src/elf/elf.*` | done |
| `.NM` overlay parser (CodeWarrior MWo3 format) | `src/elf/mwo3.*` | done |
| R5900 decoder/disassembler (MIPS III, MMI, COP0, COP1, COP2/VU0 macro) | `src/r5900/` | done |
| `ballas-inspect` | `tools/ballas-inspect/` | done |
| Disc/module loader (main ELF + overlays) and game patches | `src/game/` | done |
| Function discovery (`ballas-analyze`) | `src/analysis/`, `tools/ballas-analyze/` | done |
| Instruction semantics (shared by interpreter and generated code) | `src/r5900/semantics.h` | done (a few unused MMI ops pending) |
| Reference interpreter and runtime dispatch | `src/runtime/` | done |
| C++ generator (`ballas-recomp`) | `src/recomp/`, `tools/ballas-recomp/` | done |
| Differential tests (interpreter vs generated code) | `tests/difftest/` | done |
| HLE EE kernel (threads on host fibers, semaphores, alarms, INTC, DMAC, timers, VSYNC) and SIF RPC | `src/ee/`, `src/host/fiber*` | done |
| VIF0/VIF1, VU0 micro mode, VU1 interpreter | `src/vu/` | done |
| VU1 microprogram compiler (`ballas-recomp --vu1`) | `src/vu/vu_core.h`, `src/recomp/vu_emitter.*` | done |
| VU differential test (compiled vs interpreter) | `tests/vu_difftest/` | done |
| GIF and GS (software reference rasterizer) | `src/gs/` | done |
| GS on the GPU (Vulkan compute shaders on emulated GS memory) | `src/gs/vulkan/` | works; experimental 2x-4x resolution and anti-aliasing (slow) |
| High-level renderer: engine map, data bridge (native PS2 geometry and textures to host buffers) | `src/hlr/`, `src/game/sa_engine.h`, `docs/ENGINE_MAP.md` | in progress: stages 1-4 of 7 done and 5-7 under way; `--hlr` draws the world natively, lit and fogged as the game does, and merges it into the game's frame under the effects, colour filter and HUD, with the sea, the grass, the moving fog and the headlights' beams; the plan is to move everything there and later remove the GS emulator's drawing path; widescreen, draw distance and optional PC textures from your own copy |
| Window and input (SDL3 + Vulkan, keyboard and gamepad) | `src/host/`, `src/iop/pad.*` | done |
| PC controls: keys per job and context, mouse camera | `src/input/`, `src/game/player_view.*`, `docs/CONTROLS.md` | done; the mouse turns the camera directly, both ways |
| IOP services in HLE (disc, module loading, pads, memory card) | `src/iop/hle_servers.*`, `src/iop/memcard.*` | partial |
| Audio driver HLE (IOPAUDIO): sound banks, streamed radio/speech/cutscene tracks (every channel of a track, so the car radio plays), software mixer with band-limited resampling, output delay held near 50 ms | `src/iop/audio_driver.*`, `src/audio/`, `src/host/audio_out.*` | done; overall volume still to tune |
| Settings file, fix registry, mod manifests and load order | `src/config/`, `src/mods/` | done; mods are found and checked but not applied yet |
| Launcher (pick the ISO, settings, fixes, mods), Dear ImGui on SDL3 + Vulkan | `src/launcher/` | done |
| In-game developer menu (F1): time, weather, vehicles, teleport, missions, cutscenes, weapons, cheats, console | `src/devmenu/`, `src/game/dev_tools.*`, `src/game/script_bridge.*`, `docs/GAMEPLAY_MAP.md` | done; runs its actions as scripts in the game's own script engine |
| Fullscreen (borderless at the desktop resolution; launcher option and `[video] fullscreen`, F11 switches in game) | `src/host/display_vulkan.cpp` | done |
| Performance overlay (F3): FPS, 1% and 0.1% lows, frame-time graph, CPU, RAM, GPU, VRAM, where each frame's time goes | `src/perf/`, `src/devmenu/perf_overlay.*` | done; GPU use and sensors on drivers that report DRM fdinfo and hwmon (xe, i915, amdgpu) |
| Video playback (IPU) | | not started (intro movies are skipped) |
| Saves (memory card in slot 1, a folder on the PC) | `src/iop/memcard.*` | done |

## Building

Requires CMake 3.24+, a C++20 compiler (clang recommended), SDL3, the Vulkan headers and loader, `glslc` (shaderc) and optionally Ninja.

```bash
CXX=clang++ cmake -S . -B build -G Ninja
```

```bash
cmake --build build
```

```bash
ctest --test-dir build
```

Tests use synthetic data only. `ballas_difftest` builds a synthetic EE program, recompiles it with `ballas-recomp` during the build, and checks that the generated C++ matches the interpreter on random inputs.

## Usage

```bash
./build/ballas-inspect info path/to/game.iso
```

Other commands:

- `ballas-inspect ls <iso> [dir]`: list files on the disc.
- `ballas-inspect disasm <iso> <address> [count] [--overlay NAME] [--raw]`: disassemble the executable or an overlay (e.g. `--overlay init`).
- `ballas-inspect stats <iso> [--overlay NAME]`: instruction histogram.
- `ballas-analyze <iso> [-o build/functions.toml]`: discover functions in the executable and all overlays. The map is derived from the game, so keep it under `build/` (never commit it).
- `ballas-recomp <iso> -o build/generated`: generate C++ for the executable and all overlays. The output is derived from the game: keep it under `build/` and never commit or share it.
- `ballas-hlr-export <capture-dir> <out-dir> [--atomic <addr>]... [--limit <n>] [--render <w>x<h> [--gs-depth]]`: decode the atomics of a `--trace-frame` capture (all the ones it drew, by default) with the high-level renderer's data bridge and write them as an OBJ scene with TGA textures, to check the decoders in any 3D viewer (`tools/frame-trace/render_blender.py` renders it through the game's camera). `--render` also draws them through the game's camera with the Vulkan renderer into `render.ppm`; `--gs-depth` renders as `--hlr` does for merging (no MSAA) and adds each pixel's GS depth in `render.z`. The output is derived from the game: keep it under `build/`.

### Running the game

```bash
./build/ballas
```

Without a disc image this opens the launcher: choose your ISO, the fixes,
mods, video and audio options, then Play. The choices are saved in
`~/.config/projectballas/settings.ini`. To skip the launcher, give the ISO
directly, or use `--no-launcher` to start the one saved in the settings:

```bash
./build/ballas path/to/game.iso
```

Command-line options override the settings for one run and are never saved.
The settings file and the format of community mods are described in
[docs/MODS.md](docs/MODS.md).

Without generated code the runner executes the game in the reference
interpreter, which is slow. For full speed, generate the C++ and link it in
(the output comes from the game: keep it under `build/`):

```bash
./build/ballas-recomp path/to/game.iso -o build/generated
```

```bash
cmake -S . -B build -DBALLAS_GENERATED_DIR=$PWD/build/generated && cmake --build build
```

Controls: by default the keyboard and mouse play like the PC version (the
launcher's Controls tab sets the scheme, mouse sensitivity and Y inversion; a
connected gamepad also works, with the usual PlayStation layout). Keys follow
what CJ is doing, read from the game: on foot W A S D move, the mouse turns the
camera, Space sprints, Left Shift jumps, F / Enter gets in, the left mouse
button fires, the right one aims and the wheel changes weapon; in a vehicle W
accelerates, S brakes, Space is the handbrake and Q / E look sideways; Esc
pauses. The full table, and the older one-key-per-button PS2 scheme, are in
[docs/CONTROLS.md](docs/CONTROLS.md).

`--pad-script "<first>-<last>:<inputs>,..."` plays scripted input by vblank
number (for headless runs), e.g. `--pad-script "3000-3005:start,3600-4200:lup+cross"`.
`--dump-ram <vblank>,... <dir>` writes main memory (32 MB, `ram_<vblank>.bin`)
at those vblanks, for finding game variables by comparing runs.

**Developer menu.** F1 (or the gamepad's guide button) opens a menu over the
game; while it is open the game gets no input. Its tabs:

- Player: health, armour, vehicle repair, saving the game anywhere outside a
  mission (opens the game's own save screen), god mode, money, wanted level,
  never wanted, weapon packs, single weapons, jetpack, parachute.
- World: time of day (and freezing the clock), weather, game speed.
- Vehicles: every vehicle on the disc, with the game's names; double-click
  (or Enter) spawns one in front of the player.
- Teleport: places around the map, coordinates (landing on the ground), and
  spots you save (kept in `~/.config/projectballas/teleports.txt`).
- Missions: every mission in MAIN.SCM with its title; starts one directly
  (out of story order, so keep a save) or fails the current one.
- Cutscenes: every cutscene on the disc, played where the player stands.
- Debug: renderer switches (full colour, radiosity glow, the high-level
  renderer, wireframe), the high-level renderer's views and runner
  statistics. The views replace the world's shading with one of its parts:
  albedo, texture, lighting, day and night prelight, normals, matcap, UV,
  depth, fog, reflection (environment map), mip level, a colour per draw,
  the pipeline a draw belongs to, and alpha. They need the high-level
  renderer drawing the world: F2 switches it at any time in the window, and
  "High-level renderer" in the launcher's video tab (or `--hlr`) starts the
  game with it on; the HUD and the colour filter
  stay on top. `--hlr-debug <view>` and `--hlr-wireframe` set them from the
  command line (`--hlr-debug matcap`; an unknown name lists the others).
- Console: the commands behind every button (`help` lists them), e.g.
  `time 22 0`, `weather 8`, `car infernus`, `tp 2495 -1687`, `mission 13`.

The menu acts through the game's own script engine: each action is a short
script in MAIN.SCM's bytecode that the runner starts in the game (see
[docs/GAMEPLAY_MAP.md](docs/GAMEPLAY_MAP.md)), so models stream in and
missions start just as the game does it. `--dev <vblank>:<command>` runs the
same commands from the command line (repeatable; for headless tests), e.g.
`--dev "7000:time 22 0" --dev "7100:car 411"`.

**Performance overlay.** F3 cycles a heads-up display in a corner of the
window: off, FPS only, compact, and full. It shows the frame rate and frame
time, the 1% and 0.1% lows (the frame rate of the slowest 1% / 0.1% of
frames over the last 10 s), the game thread's CPU use (it runs the EE, VU1
and the GS front end, so it is the one that limits the frame rate) and the
whole process's, the game's RAM, the GPU's load, temperature, clock and
power, VRAM in use, and in full mode a frame-time graph (green on target,
yellow up to twice the target, red beyond), where the game thread's time
goes each frame (recompiled code and GS front end, VU1, waiting for the GS
on the GPU, the high-level renderer's CPU work and GPU wait, presenting,
and sleeping ahead of the PS2 clock), the GS emulator's GPU time, draw
counts, game speed and resolution. The F1 menu's Performance tab has every
figure, the busiest threads and the overlay's settings (corner, graph
length, background). The mode and corner are kept in the settings file
(`[overlay] performance`, `performance_corner`), and the launcher's video tab
sets the mode too; `--perf off|fps|compact|full` sets it for one run. GPU
figures come from the kernel (DRM fdinfo and the card's hwmon sensors), so
they appear with drivers that report them (Intel xe and i915, amdgpu).

Other options:

- `--no-launcher`: start the ISO saved in the settings without showing the launcher (also the case with `--headless`).
- `--config <file>`: read settings from another file.
- `--memcard <dir>`: use that folder as the memory card in slot 1; `--no-memcard` runs without one. By default the card is `~/.local/share/projectballas/memcard1` (`$XDG_DATA_HOME`), except in `--deterministic` runs, which start without a card unless `--memcard` names one. Each save is a folder in it (`BASLUS-20946GTA50000`, with the save file, its icons and `icon.sys`), so saves can be backed up or copied as plain files. At start the game loads the newest save on the card by itself, as on the PS2.
- `--list-fixes`: list the fixes and whether each is on; `--fix <id>=on|off` sets one for this run.
- `--list-mods`, `--mods-dir <dir>`: list installed mods (by default in `~/.local/share/projectballas/mods`).
- `--headless`: no window or sound output.
- `--no-audio`: no sound output; `--audio-wav <file>` also writes the mixed sound to a WAV file (works headless).
- `--gs vulkan|software`: GS renderer (default `vulkan`; `software` is the slow reference rasterizer).
- `--scale 1-4`: experimental: resolution as a multiple of the PS2's (default 1). Vulkan only; also in the launcher and `[video] scale` in the settings. In widescreen the frame gets 4/3 as many columns as that, since the window stretches it to 16:9 (at 2x, 1920x896 instead of 1280x896). Costs about 3-4x the GPU time at 2x and 6x at 3x, and the game's own effects (distant blur, colour filter) stay at PS2 resolution.
- `--aa`, `--no-aa`: experimental anti-aliasing (twice the samples along each axis, averaged; `[video] anti_aliasing`); much cheaper than it was, but still several times the GPU time of the emulator without it. Sub-samples are capped at two per screen pixel along each axis (the screen's height, or the window's in the settings when headless): on a 1080-row screen, scale 3 with anti-aliasing draws 4 rows of sub-samples per PS2 row instead of 6, the same work as scale 2 with anti-aliasing, still shown at 3x.
- `--hlr`: experimental: the game's world (buildings, props, vehicles, the player and peds, the sky and clouds, shadows, particles, the sea and the grass) is drawn by the high-level renderer (Vulkan, with mipmaps and 16x anisotropic filtering) instead of the GS, one pixel per GS sub-sample (so `--scale` and `--aa` apply), and merged into the game's frame with its depth where the game would have drawn it. Some effects, the colour filter and the HUD are still drawn by the game on top. F2 switches back to the game's own world. For now the world has its textures, vehicle paint, distance fog and the buildings' day and night colours as the game's own VU program computes them (vehicle reflections are a first approximation); peds are skinned on the GPU, and peds and vehicles are lit with the game's lights. `--hlr-view` instead shows the high-level renderer's own image next to the PS2 renderer's (1440x1080, 4x MSAA; F2 switches; with `--headless --dump-frames` it saves its frames as `hlr_*.ppm`). `--hlr-ab` switches the world between the two renderers every `--dump-every` vblanks, so the dumped frames alternate between them on nearly the same scene, for comparing them through the game's own colour filter.
- `--ps2-colour`: show the game's 16-bit dithered frame as the PS2 does, instead of the 24-bit colour the Vulkan renderer keeps alongside it (the same as `--fix full_colour=off`).
- `--ps2-radiosity`: keep the game's radiosity glow (the default since 2026-12-07; the same as `--fix remove_radiosity_halo=off`). `--fix remove_radiosity_halo=on` drops it, which also removes the dark halo it leaves around characters against a bright sky. The glow is centred on what it came from (`--fix align_radiosity=on`, the default): the game samples it off centre, which left a ghost up and left of edges.
- `--pc-textures <dir>`: with `--hlr`, draw the world with the textures of the PC release, read from your own copy of it (`<dir>` is the folder holding `models/`; `[video] pc_textures` and `pc_game_dir`, also in the launcher, off by default). Each texture is found by the name of its dictionary and its own name, as the PS2 game loaded it; those the PC release lacks keep the PS2's. They load in the background: a texture shows the PS2 version for a moment the first time it appears. Nothing is copied out of that folder.
- `--draw-distance 100-300`: how far the camera sees, in percent of the game's own (default 100; `[video] draw_distance`, also in the launcher). The far plane and where the fog starts move out together, so the fog keeps its look; distant areas show their low-detail models from farther away, while detail streams in at the game's own distances. Costs the GS more unless `--hlr` draws the world.
- `--fix widescreen=off`: show the game at 4:3. By default the game runs in its own 16:9 mode (made for widescreen TVs: it draws its 640x448 frame squeezed for the TV to stretch), the window shows it at 16:9, and the camera sees more at the sides rather than less at the top and bottom as on the PS2 (and the game's own culling follows, so props and cars at the sides of the wider view stay drawn). The HUD, which the game leaves drawn for 4:3, is squeezed to keep its shape: the radar stays round and the text keeps its proportions. The game's own Display > Widescreen option works too when this is off.
- `--dump-frames <dir> [--dump-every <vblanks>] [--dump-from <vblank>]`: save displayed frames as PPM images (with `--dump-from`, only from that vblank on, and each file is named by its vblank). Frames are saved as the game drew them, so in widescreen they are squeezed (stretch them to 16:9 to view).
- `--play-movies`: try to play the intro movies (skipped by default; there is no IPU yet).
- `--deterministic`: fixed clock and guest time independent of the host, so runs repeat exactly (for debugging and benchmarks; with `--stats` it also prints a RAM hash).
- `--trace-syscalls`, `--trace-sif`: log EE syscalls and SIF RPC calls. `BALLAS_TRACE_AUDIO=1` logs the audio driver.
- `--trace-frame <vblank>[+<count>] <dir>`: capture the game's rendering over `count` vblanks (default 2): every recompiled function it enters with its arguments, the DMA chains it sends to VIF1 and the GIF, and RAM at the end. `tools/frame-trace/analyze.py` reads the capture (see [docs/ENGINE_MAP.md](docs/ENGINE_MAP.md)). The capture is derived from the game: keep it under `build/`. Run it with `--scale 1 --no-aa`.

The game runs on the host clock: when emulation falls behind it drops frames,
as a PS2 game does under load, and keeps its real speed. `--no-realtime`
takes GS and VU1 emulation time out of the guest clock instead, so the game
slows down rather than dropping frames. Loading screens (frames with almost
no 3D work) skip their idle time, so the game loads faster than on a PS2;
music still plays at its own pace there.
`--stats` prints the host time taken
by every 600 vblanks (10 s of game time). Headless runs still build every
frame the window would show, so their timings include the display.

### Compiled VU1 microprograms

The VU1 microprograms (vertex transform, lighting, clipping) are uploaded by
the game at run time, so they are compiled in two steps. First play with
`--vu-capture` to record each program the interpreter meets:

```bash
./build/ballas path/to/game.iso --vu-capture build/vu1_capture
```

Then compile them and point the build at the output:

```bash
./build/ballas-recomp --vu1 build/vu1_capture -o build/vu1_generated
```

```bash
cmake -S . -B build -DBALLAS_VU1_DIR=$PWD/build/vu1_generated && cmake --build build
```

A compiled program is used only while VU micro memory holds the exact words
it was compiled from; anything else runs in the interpreter, so capturing
more later only adds coverage (`--vu-capture` still records what is missing).
`--vu-check` runs every microprogram both ways and reports differences;
`--vu-interp` turns the compiled programs off. The captured programs and the
generated C++ come from the game: keep them under `build/` and never commit
or share them.

## License

GPL-3.0-or-later. See [LICENSE](LICENSE).

`third_party/imgui` is [Dear ImGui](https://github.com/ocornut/imgui) 1.93.1, unmodified, under the MIT license (`third_party/imgui/LICENSE.txt`).
