// SPDX-License-Identifier: GPL-3.0-or-later
#include "config/fixes.h"

namespace ballas::config {

namespace {

constexpr FixInfo kFixes[] = {
    {fix_id::kFullColour, "24-bit colour output",
     "Shows frames in the full colour they were drawn with instead of the PS2's dithered 16-bit output. "
     "Needs the Vulkan renderer.",
     FixKind::Enhancement, true, true},
    {fix_id::kRemoveRadiosityHalo, "Remove the radiosity halo",
     "The game adds a blurred, brightened copy of the frame back over it (radiosity). Next to dark objects the sky "
     "gets less of that glow, which shows as a dark halo around characters against a bright sky. This drops the "
     "glow, as PCSX2's patch for this game does. Off by default: the glow is part of the game's look.",
     FixKind::Fix, false, true},
    {fix_id::kAlignRadiosity, "Centre the radiosity glow",
     "The game's radiosity glow samples its blurred copy of the frame off centre, so the glow lands a few pixels up "
     "and left of what it came from and leaves a dark ghost beside edges against the sky. This centres it and keeps "
     "the glow's colours and strength.",
     FixKind::Fix, true, true},
    {fix_id::kWidescreen, "Widescreen",
     "Turns on the game's own 16:9 mode (made for widescreen TVs, with the HUD drawn to match) and shows the picture "
     "at 16:9, with the view widened at the sides instead of cut at the top and bottom as the PS2 did.",
     FixKind::Enhancement, true, true},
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
