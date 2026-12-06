// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the launcher shows and changes, without any UI: the settings file, a
// check of the chosen disc image, and the installed mods with their load
// order. The window (launcher/ui.*) only draws this and calls its setters,
// so the same model can back an in-game menu later.
#pragma once
#include <string>
#include <string_view>

#include "config/ini.h"
#include "config/settings.h"
#include "mods/mods.h"

namespace ballas::launcher {

struct IsoCheck {
  enum class State {
    Empty,      // no path chosen
    Missing,    // the file does not exist
    Invalid,    // not a PS2 game disc we can read
    Unknown,    // a PS2 disc, but not a version we know (runs without patches)
    Supported,  // a known version
  };
  State state = State::Empty;
  std::string message;  // one line for the user
  std::string serial;   // disc serial when known, e.g. SLUS-20946
};

// Opens the image read-only and identifies the game executable on it.
IsoCheck check_iso(const std::string& path);

class Model {
 public:
  // Reads the settings file (a missing file gives the defaults) and scans the
  // mods folder.
  bool load(const std::string& settings_path, const std::string& mods_dir, std::string* err);
  bool save(std::string* err);

  const std::string& settings_path() const { return settings_path_; }
  const std::string& mods_dir() const { return mods_dir_; }
  config::Settings& settings() { return settings_; }
  const config::Settings& settings() const { return settings_; }

  void set_iso(const std::string& path);
  const IsoCheck& iso() const { return iso_; }
  // A disc that can start: a known version, or an unknown one (with a warning).
  bool can_play() const;

  void rescan_mods();
  const mods::Scan& scan() const { return scan_; }
  const mods::Plan& plan() const { return plan_; }
  bool mod_enabled(std::string_view id) const;
  // Enabling puts the mod last in the load order.
  void set_mod_enabled(std::string_view id, bool on);
  // Moves an enabled mod earlier (delta < 0) or later in the load order.
  void move_mod(std::string_view id, int delta);
  // Why an enabled mod will not load; empty when it loads or is disabled.
  std::string problem(std::string_view id) const;

  void reset_fixes() { settings_.fixes.clear(); }

 private:
  void replan();

  std::string settings_path_, mods_dir_;
  config::Ini ini_;
  config::Settings settings_;
  IsoCheck iso_;
  mods::Scan scan_;
  mods::Plan plan_;
};

}  // namespace ballas::launcher
