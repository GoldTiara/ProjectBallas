// SPDX-License-Identifier: GPL-3.0-or-later
//
// The developer menu's actions (time, weather, vehicles, teleport, missions,
// cutscenes, weapons, cheats), as text commands. The ImGui menu and the
// --dev command-line option both go through execute(), so everything the
// menu does can also be scripted for headless runs and tests.
//
// Most commands become short scripts in the game's own bytecode, run by the
// ScriptBridge; a few act on memory directly (freezing the clock). status()
// reads the game's state for display.
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "game/game_catalog.h"
#include "game/script_bridge.h"
#include "runtime/context.h"

namespace ballas::game {

struct GameStatus {
  bool in_game = false;  // the main script runs and the player exists
  int hour = 0, minute = 0;
  int weather_old = 0, weather_new = 0, weather_forced = -1;
  bool on_mission = false;
  bool have_position = false;
  float x = 0, y = 0, z = 0;
  float heading = 0;  // degrees, 0 = north
};

class DevTools {
 public:
  DevTools(Context& c, ScriptBridge& bridge, const GameCatalog& catalog);

  GameStatus status() const;

  // Runs one command (see help()). Returns false when it was not accepted;
  // *message says what happened either way.
  bool execute(std::string_view line, std::string* message);

  // Once a vblank: keeps the frozen clock in place.
  void tick();

  bool clock_frozen() const { return frozen_clock_.has_value(); }
  bool god_mode() const { return god_mode_; }
  bool never_wanted() const { return never_wanted_; }
  float time_scale() const { return time_scale_; }

  static const char* help();

  // Builds a command's script without running it (nullopt and *error on a
  // bad command, or for commands that need no script). For tests.
  std::optional<std::vector<uint8_t>> compile(std::string_view line, std::string* error);

 private:
  bool run_script(const char* name, std::vector<uint8_t> code, std::string* message, std::string done);

  Context& c_;
  ScriptBridge& bridge_;
  const GameCatalog& catalog_;
  std::optional<std::pair<int, int>> frozen_clock_;
  bool god_mode_ = false, never_wanted_ = false;
  float time_scale_ = 1.0f;
};

// Splits "a b  'c d'" into words (single or double quotes group words).
std::vector<std::string> split_command(std::string_view line);

}  // namespace ballas::game
