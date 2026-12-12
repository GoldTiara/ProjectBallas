# Settings, fixes and mods

This describes the files the runner (`ballas`) reads and the launcher
edits. Nothing here contains game data: settings point at the user's own ISO,
and mods are installed by the user.

## Settings file

`$XDG_CONFIG_HOME/projectballas/settings.ini` (by default
`~/.config/projectballas/settings.ini`; `--config <file>` picks another). The
launcher writes it when the user saves or presses Play; the runner reads it,
and command-line options override it for one run without being saved. A missing
file means the defaults below.

```ini
[game]
iso = /home/me/games/gta-sa.iso   # used when no ISO is given on the command line

[video]
renderer = vulkan                 # vulkan | software
scale = 1                         # resolution as a multiple of the PS2's: 1-4 (vulkan only)
anti_aliasing = false             # draw at twice the resolution and average down (vulkan only)
draw_distance = 100               # how far the camera sees, in percent of the game's own: 100-300
pc_textures = false               # the PC release's textures (with the high-level renderer)
pc_game_dir =                     # your PC copy of the game, the folder holding models/
width = 1280                      # window size
height = 960
fullscreen = false                # not applied yet

[audio]
enabled = true

[overlay]
performance = off                 # performance overlay: off | fps | compact | full (F3 cycles it in game)
performance_corner = top-left     # top-left | top-right | bottom-left | bottom-right

[fixes]                           # see `ballas --list-fixes`
align_radiosity = true
full_colour = true
remove_radiosity_halo = false
widescreen = true
skip_movies = true

[mods]
order = widescreen-hud, better-radar   # enabled mods, in load order
```

Keys the runner does not know are kept when the launcher writes the file back;
comments are not.

## Fixes

Fixes are built into ProjectBallas and listed in one table
(`src/config/fixes.cpp`), which the launcher and `ballas --list-fixes` read.
Each has a stable id (its key under `[fixes]`), a title and description, a
kind and a default:

| id | kind | default | what it does |
|---|---|---|---|
| `align_radiosity` | fix | on | centres the radiosity glow, which the game samples off centre: a few pixels up and left of what it came from, it left a dark ghost beside edges against the sky |
| `full_colour` | enhancement | on | 24-bit output instead of the PS2's dithered 16-bit frame (`--ps2-colour` turns it off) |
| `remove_radiosity_halo` | fix | off | drops the radiosity glow, which leaves a dark halo around characters against a bright sky; off by default because the glow is part of the game's look |
| `widescreen` | enhancement | on | turns on the game's own 16:9 mode and shows the picture at 16:9, with the camera's view widened at the sides instead of cut at the top and bottom as on the PS2, and the HUD squeezed back to its 4:3 shape (`--fix widescreen=off` keeps 4:3) |
| `skip_movies` | workaround | on | skips movies, which cannot play yet (`--play-movies` turns it off) |

`--fix <id>=on|off` sets any of them for one run. A fix marked `live` can be
switched while the game runs, for a future in-game menu.

Fixes that change what the game looks like are on by default because they
correct the PS2's output, not the game. Fixes that change gameplay should be
off by default, so the original behaviour stays the baseline.

## Mods

Mods live in `$XDG_DATA_HOME/projectballas/mods` (by default
`~/.local/share/projectballas/mods`; `--mods-dir <dir>` picks another), one
directory each, with a `mod.ini` manifest:

```ini
[mod]
id = better-radar            # lowercase letters, digits, - _ . ; unique
name = Better radar
version = 1.2.0
author = someone
description = Sharper radar icons.
api = 1                      # mod API version the mod was written for
games = SLUS-20946           # disc serials it supports; omit for any
requires = base-textures     # mods that must be enabled and come earlier
conflicts = other-radar      # mods it cannot load with

[content]
files = files                # replacement files for the disc (relative path)
native = radar.so            # native hooks (relative path)
```

The launcher's Mods tab and `ballas --list-mods` show what is installed and
enabled; in the launcher mods are switched on and reordered. At start the runner
works out a load plan: it walks `[mods] order`, and leaves out (with a reason)
any mod that is not installed, targets another mod API or another disc,
requires a mod that is not loading before it, or conflicts with one that is.
Later mods win when two change the same thing.

### What is planned, and why the manifest looks like this

Only discovery and the load plan exist so far; no mod content is applied.
The manifest already names the two kinds of content we expect, so mods written
now keep working:

- **Replacement files** (`files`): a directory mirroring the disc layout.
  The CD HLE (`src/iop/`) will serve a file from the highest mod in the load
  order that has it, and from the ISO otherwise. The ISO itself is never
  modified. This covers textures, models, text and scripts packed in the
  game's archives once archive-level overrides exist (per-entry overrides of
  `.img` archives come later).
- **Native hooks** (`native`): a shared library with a C entry point,
  `ballas_mod_init(const BallasModApi*)`, through which a mod can register
  function overrides by address (the mechanism `src/game/patches.cpp` uses
  today), read and write guest memory, and add its own settings. The API is
  versioned by `api`; a build loads only mods of its own version, which is
  why the manifest states it.

Mods are made by the community and must not contain files from the game.
