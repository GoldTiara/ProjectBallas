// SPDX-License-Identifier: GPL-3.0-or-later
#include "config/fixes.h"

namespace ballas::config {

namespace {

constexpr FixInfo kFixes[] = {
    {fix_id::kFullColour, "24-bit colour output",
     "Shows frames in the full colour they were drawn with instead of the PS2's dithered 16-bit output. "
     "Needs the Vulkan renderer.",
     FixKind::Enhancement, true, true},
    {fix_id::kAlignRadiosity, "Align the radiosity glow",
     "The game draws its radiosity glow a few pixels up and to the left of the scene, which leaves a dark halo "
     "around characters and objects against a bright sky. This samples those passes centred.",
     FixKind::Fix, true, true},
    {fix_id::kSkipMovies, "Skip movies",
     "Skips the intro and other movies, which cannot play yet (there is no MPEG-2 decoder).", FixKind::Workaround,
     true, false},
};

}  // namespace

std::span<const FixInfo> fixes() { return kFixes; }

const FixInfo* find_fix(std::string_view id) {
  for (const FixInfo& f : kFixes)
    if (f.id == id) return &f;
  return nullptr;
}

std::string_view fix_kind_name(FixKind kind) {
  switch (kind) {
    case FixKind::Fix: return "fix";
    case FixKind::Enhancement: return "enhancement";
    case FixKind::Workaround: return "workaround";
  }
  return "?";
}

}  // namespace ballas::config
