# ProjectBallas

Static recompilation of **GTA San Andreas for PlayStation 2** into a native executable (Linux first, with a Vulkan renderer; Windows later). Academic project.

## Legal notice

This repository **contains nothing from the game**: no executable, no assets, and no code generated from the executable. To use it you need an original copy of the game and an ISO image dumped from your own disc. All game-derived code is generated locally from your ISO and must never be committed (see `.gitignore`).

Supported version: **SLUS-20946 (NTSC-U) v3.00**, executable SHA-1 `5a4edc609864c9058ddfe9c7c4fa29a589236d32`.

## Status

Phase 1 in progress (EE recompiler). See the architecture and roadmap in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

| Component | Location | Status |
|---|---|---|
| ISO 9660 reader (read-only, no extraction) | `src/iso/` | done |
| ELF32 parser (EE and IRX, including `.iopmod`) | `src/elf/elf.*` | done |
| `.NM` overlay parser (CodeWarrior MWo3 format) | `src/elf/mwo3.*` | done |
| R5900 decoder/disassembler (MIPS III, MMI, COP0, COP1, COP2/VU0 macro) | `src/r5900/` | done |
| `ballas-inspect` | `tools/ballas-inspect/` | done |
| Disc/module loader (main ELF + overlays) | `src/game/` | done |
| Function discovery (`ballas-analyze`) | `src/analysis/`, `tools/ballas-analyze/` | done |

## Building

Requires CMake 3.24+, a C++20 compiler (clang recommended) and optionally Ninja.

```bash
CXX=clang++ cmake -S . -B build -G Ninja
```

```bash
cmake --build build
```

```bash
./build/ballas_tests
```

Tests use synthetic data only.

## Usage

```bash
./build/ballas-inspect info path/to/game.iso
```

Other commands:

- `ballas-inspect ls <iso> [dir]`: list files on the disc.
- `ballas-inspect disasm <iso> <address> [count] [--overlay NAME] [--raw]`: disassemble the executable or an overlay (e.g. `--overlay init`).
- `ballas-inspect stats <iso> [--overlay NAME]`: instruction histogram.
- `ballas-analyze <iso> [-o build/functions.toml]`: discover functions in the executable and all overlays. The map is derived from the game, so keep it under `build/` (never commit it).

## License

GPL-3.0-or-later. See [LICENSE](LICENSE).
