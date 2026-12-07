// SPDX-License-Identifier: GPL-3.0-or-later
//
// Lists for the developer menu, read from the user's own disc when the game
// starts (nothing from the game is stored in the repository):
//
//   vehicles   DATA/VEHICLES.IDE (model id, model name, class) with the
//              display name from TEXT/AMERICAN.GXT
//   missions   DATA/SCRIPT/MAIN.SCM: the mission table, each mission's
//              script name, and its title (the text the main script shows
//              just before launching it)
//   cutscenes  the .CUT entries of ANIM/CUTS.IMG
//
// Plus small built-in tables (weapons, weather kinds, places to teleport to)
// that are plain facts about the game, not data copied from it.
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ballas::iso {
class Image;
}

namespace ballas::game {

// The game's text (GXT, version 4 with 8-bit text): keys are CRC32-hashed.
class GameText {
 public:
  bool load(std::span<const uint8_t> gxt);
  // The MAIN table's text for key, with the game's ~x~ markup removed, or
  // an empty string.
  std::string get(std::string_view key) const;
  size_t size() const { return main_.size(); }
  static uint32_t hash(std::string_view key);  // the game's key hash (CRC32, upper case, no final xor)

 private:
  std::unordered_map<uint32_t, std::string> main_;
};

struct VehicleInfo {
  int model = 0;
  std::string model_name;  // e.g. "landstal"
  std::string kind;        // car, bike, bmx, heli, plane, boat, train, mtruck, quad, trailer
  std::string name;        // display name (from the game's text), or the model name
};

struct MissionInfo {
  int index = 0;           // the number load_and_launch_mission takes
  std::string script;      // the mission script's name, e.g. "SWEET1"
  std::string title;       // e.g. "Tagging up Turf", or empty
};

struct WeaponInfo {
  int type;
  int model;
  int ammo;  // a sensible amount to give
  const char* name;
};

struct PlaceInfo {
  const char* name;
  float x, y;
};

std::span<const WeaponInfo> weapons();
std::span<const char* const> weather_names();  // index = weather type
std::span<const PlaceInfo> places();

class GameCatalog {
 public:
  // Reads everything it can from the disc; what is missing stays empty.
  void load(const iso::Image& disc);
  // The same from files already read (empty spans are skipped).
  void load_parts(std::span<const uint8_t> gxt, std::string_view vehicles_ide, std::span<const uint8_t> main_scm,
                  std::span<const uint8_t> cuts_img_header);

  const GameText& text() const { return text_; }
  const std::vector<VehicleInfo>& vehicles() const { return vehicles_; }
  const std::vector<MissionInfo>& missions() const { return missions_; }
  const std::vector<std::string>& cutscenes() const { return cutscenes_; }

  const VehicleInfo* find_vehicle(std::string_view name_or_model) const;
  const MissionInfo* find_mission(std::string_view name_or_index) const;

  // Parsers, exposed for tests.
  static std::vector<VehicleInfo> parse_vehicles_ide(std::string_view text);
  static std::vector<MissionInfo> parse_missions(std::span<const uint8_t> main_scm, const GameText& text);
  static std::vector<std::string> parse_img_cutscenes(std::span<const uint8_t> img_header);

 private:
  GameText text_;
  std::vector<VehicleInfo> vehicles_;
  std::vector<MissionInfo> missions_;
  std::vector<std::string> cutscenes_;
};

}  // namespace ballas::game
