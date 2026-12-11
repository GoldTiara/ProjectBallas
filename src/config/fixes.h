// SPDX-License-Identifier: GPL-3.0-or-later
//
// The corrections ProjectBallas offers on top of the original game. Each has
// a stable id, used as its key in the settings file ([fixes] section) and by
// the launcher, which lists them from this table.
#pragma once
#include <span>
#include <string_view>

namespace ballas::config {

enum class FixKind {
  Fix,          // corrects a bug of the original game or of the PS2 output
  Enhancement,  // goes beyond what the PS2 showed
  Workaround,   // hides something ProjectBallas cannot run yet
};

struct FixInfo {
  std::string_view id;
  std::string_view title;
  std::string_view description;
  FixKind kind;
  bool default_on;
  // Can be switched while the game runs (for an in-game menu); otherwise it
  // takes effect at the next start.
  bool live;
};

std::span<const FixInfo> fixes();
const FixInfo* find_fix(std::string_view id);
std::string_view fix_kind_name(FixKind kind);

// Ids of the built-in fixes, for code that applies them.
namespace fix_id {
inline constexpr std::string_view kAlignRadiosity = "align_radiosity";
inline constexpr std::string_view kFullColour = "full_colour";
inline constexpr std::string_view kRemoveRadiosityHalo = "remove_radiosity_halo";
inline constexpr std::string_view kSkipMovies = "skip_movies";
inline constexpr std::string_view kWidescreen = "widescreen";
}  // namespace fix_id

}  // namespace ballas::config
