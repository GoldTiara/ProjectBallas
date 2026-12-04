// SPDX-License-Identifier: GPL-3.0-or-later
#include "game/patches.h"

#include <cstdio>
#include <string>

#include "runtime/dispatch.h"
#include "runtime/memory.h"

namespace ballas::game {

namespace {

constexpr uint32_t kOverlayMpeg = 1;  // mpeg.nm

// Movie player entry in mpeg.nm: play(const char* name, ...). After playback
// it resets the frame state with two calls into the main executable.
constexpr uint32_t kPlayMovie = 0x0089AB60;
constexpr uint32_t kAfterMovieGet = 0x00248ED0;  // returns a handle, takes 0
constexpr uint32_t kAfterMovieSet = 0x00247610;  // (handle, 0, 1)

std::string guest_string(Context& c, uint32_t addr, size_t max = 256) {
  std::string s;
  for (size_t i = 0; i < max; ++i) {
    const char ch = char(mem::read<uint8_t>(c, addr + uint32_t(i)));
    if (!ch) break;
    s += ch;
  }
  return s;
}

void set_arg(Context& c, int reg, uint32_t v) { c.gpr[reg].sd[0] = int64_t(int32_t(v)); }

void skip_movie(Context& c) {
  std::fprintf(stderr, "[patch] skipping movie \"%s\"\n", guest_string(c, c.gpr[4].uw[0]).c_str());
  const Reg128 ra = c.gpr[31];
  set_arg(c, 4, 0);
  rt::call(c, kAfterMovieGet);
  set_arg(c, 4, c.gpr[2].uw[0]);
  set_arg(c, 5, 0);
  set_arg(c, 6, 1);
  rt::call(c, kAfterMovieSet);
  c.gpr[31] = ra;
}

}  // namespace

void install_patches(const PatchOptions& options) {
  if (options.skip_movies) rt::add_override(kOverlayMpeg, kPlayMovie, skip_movie);
}

}  // namespace ballas::game
