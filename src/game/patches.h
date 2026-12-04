// SPDX-License-Identifier: GPL-3.0-or-later
//
// Native overrides for specific game functions (SLUS-20946 v3.00).
//
// Addresses here identify functions in the user's own executable; nothing
// from the game is copied.
#pragma once

namespace ballas::game {

struct PatchOptions {
  // Skip the FMV player (mpeg.nm). Movies need IPU (MPEG-2) emulation, which
  // does not exist yet.
  bool skip_movies = true;
};

void install_patches(const PatchOptions& options);

}  // namespace ballas::game
