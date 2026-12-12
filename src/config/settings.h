// SPDX-License-Identifier: GPL-3.0-or-later
//
// User settings: where the ISO is, video and audio options, which fixes are
// on and which mods load in what order. Stored as an INI file (see
// docs/MODS.md for the layout), read by the runner and edited by the launcher.
// Command-line options override them for one run.
#pragma once
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "config/ini.h"

namespace ballas::config {

struct Settings {
  // [game]
  std::string iso_path;
  // [video]
  std::string renderer = "vulkan";  // vulkan | software
  int scale = 1;                    // resolution as a multiple of the PS2's (1-4, Vulkan only)
  bool anti_aliasing = false;       // draw at twice the resolution and average down (Vulkan only)
  int draw_distance = 100;          // percent of the game's own (100-300)
  bool high_level_renderer = false; // draw the world natively (--hlr; experimental)
  bool pc_textures = false;         // the PC release's textures, with the high-level renderer
  std::string pc_game_dir;          // the user's PC copy of the game (the folder holding models/)
  int window_width = 1280, window_height = 960;
  bool fullscreen = false;
  // [audio]
  bool audio = true;
  // [controls]
  std::string control_scheme = "pc";  // pc (keys per job, mouse look) | ps2 (fixed keys for pad buttons)
  int mouse_sensitivity = 100;        // percent of the PC version's default speed (10-400)
  bool invert_mouse_y = false;
  // [overlay]
  std::string performance_overlay = "off";       // off | fps | compact | full (F3 cycles in game)
  std::string performance_corner = "top-left";   // top-left | top-right | bottom-left | bottom-right
  // [fixes]: only fixes the user changed; the rest take their default.
  std::map<std::string, bool, std::less<>> fixes;
  // [mods] order: enabled mods, in load order (later ones win on conflicts).
  std::vector<std::string> mods;

  bool fix(std::string_view id) const;
  void set_fix(std::string_view id, bool on);

  void read(const Ini& ini);
  // Writes every known key into ini, keeping whatever else it holds.
  void write(Ini& ini) const;
};

// Loads path into settings (and the raw file into ini, so it can be written
// back). A missing file is not an error: the defaults stay.
bool load_settings(const std::string& path, Settings& settings, Ini& ini, std::string* err);
bool save_settings(const std::string& path, const Settings& settings, Ini& ini, std::string* err);

// $XDG_CONFIG_HOME/projectballas/settings.ini (~/.config/... by default).
std::string default_settings_path();
// $XDG_DATA_HOME/projectballas/mods (~/.local/share/... by default).
std::string default_mods_dir();
// $XDG_DATA_HOME/projectballas/memcard1: the memory card in slot 1, a
// folder per save.
std::string default_memcard_dir();

}  // namespace ballas::config
