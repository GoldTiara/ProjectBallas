// SPDX-License-Identifier: GPL-3.0-or-later
#include "game/game_catalog.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>

#include "iso/iso9660.h"

namespace ballas::game {

namespace {

uint32_t le32(std::span<const uint8_t> d, size_t at) {
  return at + 4 <= d.size() ? uint32_t(d[at]) | uint32_t(d[at + 1]) << 8 | uint32_t(d[at + 2]) << 16 |
                                  uint32_t(d[at + 3]) << 24
                            : 0;
}
uint16_t le16(std::span<const uint8_t> d, size_t at) {
  return at + 2 <= d.size() ? uint16_t(d[at] | d[at + 1] << 8) : 0;
}

std::string upper(std::string_view s) {
  std::string out(s);
  for (char& ch : out) ch = char(std::toupper(uint8_t(ch)));
  return out;
}

std::string lower(std::string_view s) {
  std::string out(s);
  for (char& ch : out) ch = char(std::tolower(uint8_t(ch)));
  return out;
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && std::isspace(uint8_t(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(uint8_t(s.back()))) s.remove_suffix(1);
  return s;
}

// The text of a fixed-size, NUL-padded field.
std::string field(std::span<const uint8_t> d, size_t at, size_t n) {
  std::string s;
  for (size_t k = 0; k < n && at + k < d.size() && d[at + k]; ++k) s += char(d[at + k]);
  return s;
}

std::optional<int> to_int(std::string_view s) {
  int v = 0;
  s = trim(s);
  const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc() || p != s.data() + s.size()) return std::nullopt;
  return v;
}

std::array<uint32_t, 256> crc_table() {
  std::array<uint32_t, 256> t{};
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t c = i;
    for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    t[i] = c;
  }
  return t;
}

bool read_file(const iso::Image& disc, std::string_view path, std::vector<uint8_t>& out) {
  const auto e = disc.find(path);
  return e && disc.read_file(*e, out);
}

}  // namespace

// ---------------------------------------------------------------------------
// GameText

uint32_t GameText::hash(std::string_view key) {
  static const auto table = crc_table();
  uint32_t c = 0xFFFFFFFFu;
  for (char ch : key) c = table[(c ^ uint8_t(std::toupper(uint8_t(ch)))) & 0xFF] ^ (c >> 8);
  return c;
}

bool GameText::load(std::span<const uint8_t> d) {
  main_.clear();
  // Version 4 (8-bit), then "TABL": the tables (name[8], offset); MAIN first.
  if (d.size() < 12 || le16(d, 0) != 4 || std::memcmp(d.data() + 4, "TABL", 4) != 0) return false;
  if (le32(d, 8) < 12) return false;
  const size_t tkey = le32(d, 12 + 8);  // the MAIN table's TKEY (other tables have a name first)
  if (tkey + 8 > d.size() || std::memcmp(d.data() + tkey, "TKEY", 4) != 0) return false;
  const size_t keys_size = le32(d, tkey + 4);
  const size_t tdat = tkey + 8 + keys_size;
  if (tdat + 8 > d.size() || std::memcmp(d.data() + tdat, "TDAT", 4) != 0) return false;
  const size_t text_start = tdat + 8, text_end = std::min(d.size(), text_start + le32(d, tdat + 4));
  for (size_t k = 0; k + 8 <= keys_size; k += 8) {
    const size_t at = text_start + le32(d, tkey + 8 + k);
    if (at >= text_end) continue;
    std::string s;
    for (size_t p = at; p < text_end && d[p]; ++p) s += char(d[p]);
    main_[le32(d, tkey + 8 + k + 4)] = std::move(s);
  }
  return !main_.empty();
}

std::string GameText::get(std::string_view key) const {
  const auto it = main_.find(hash(key));
  if (it == main_.end()) return {};
  // Drop ~x~ markup (colours, button icons) and quotes around titles.
  std::string out;
  for (size_t k = 0; k < it->second.size(); ++k) {
    if (it->second[k] == '~') {
      const size_t end = it->second.find('~', k + 1);
      if (end == std::string::npos) break;
      k = end;
      continue;
    }
    out += it->second[k];
  }
  std::string_view v = trim(out);
  if (v.size() >= 2 && v.front() == '\'' && v.back() == '\'') v = v.substr(1, v.size() - 2);
  return std::string(v);
}

// ---------------------------------------------------------------------------
// Parsers

std::vector<VehicleInfo> GameCatalog::parse_vehicles_ide(std::string_view text) {
  std::vector<VehicleInfo> out;
  bool in_cars = false;
  while (!text.empty()) {
    const size_t nl = text.find('\n');
    std::string_view line = trim(text.substr(0, nl));
    text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
    if (line.empty() || line[0] == '#') continue;
    if (line == "cars") {
      in_cars = true;
      continue;
    }
    if (line == "end") {
      in_cars = false;
      continue;
    }
    if (!in_cars) continue;
    // id, model, txd, type, handling, game name, anims, class, ...
    std::vector<std::string_view> f;
    while (!line.empty()) {
      const size_t comma = line.find(',');
      f.push_back(trim(line.substr(0, comma)));
      line = comma == std::string_view::npos ? std::string_view{} : line.substr(comma + 1);
    }
    if (f.size() < 6) continue;
    const auto id = to_int(f[0]);
    if (!id) continue;
    VehicleInfo v;
    v.model = *id;
    v.model_name = lower(f[1]);
    v.kind = lower(f[3]);
    v.name = std::string(f[5]);  // the text key until load() looks it up
    out.push_back(std::move(v));
  }
  return out;
}

std::vector<MissionInfo> GameCatalog::parse_missions(std::span<const uint8_t> s, const GameText& text) {
  // The header is a chain of jumps (0002, int32 target) over its segments:
  // global variables, models, then the missions: a segment byte, the main
  // script's size, the largest mission, the mission count (u16), the
  // exclusive mission count (u16), the most locals, the missions' offsets.
  auto jump_target = [&](size_t at) -> std::optional<size_t> {
    if (le16(s, at) != 0x0002 || at + 7 > s.size() || s[at + 2] != 0x01) return std::nullopt;
    return size_t(int32_t(le32(s, at + 3)));
  };
  const auto models = jump_target(0);
  const auto missions_seg = models ? jump_target(*models) : std::nullopt;
  if (!missions_seg) return {};
  const size_t h = *missions_seg + 8;
  const uint32_t main_size = le32(s, h);
  const uint16_t count = le16(s, h + 8);
  if (h + 16 + size_t(count) * 4 > s.size() || main_size > s.size()) return {};
  std::vector<MissionInfo> out(count);
  std::vector<uint32_t> offsets(count);
  for (uint16_t k = 0; k < count; ++k) offsets[k] = le32(s, h + 16 + size_t(k) * 4);
  for (uint16_t k = 0; k < count; ++k) {
    out[k].index = k;
    // Its name: 03A4 script_name, near the start, with an 8-byte text label.
    const size_t end = std::min<size_t>(k + 1 < count ? offsets[k + 1] : s.size(), offsets[k] + 512);
    for (size_t p = offsets[k]; p + 11 <= end; ++p)
      if (s[p] == 0xA4 && s[p + 1] == 0x03 && s[p + 2] == 0x09) {
        out[k].script = field(s, p + 3, 8);
        break;
      }
  }
  // Titles: the main script shows a mission's title (00BA print_big with a
  // text label) shortly before 0417 load_and_launch_mission_internal; take
  // the label seen most often before each mission's launches.
  std::vector<std::map<std::string, int>> votes(count);
  for (size_t p = 0; p + 4 <= main_size; ++p) {
    if (s[p] != 0x17 || s[p + 1] != 0x04) continue;
    int n = -1;
    if (s[p + 2] == 0x04) n = int8_t(s[p + 3]);
    else if (s[p + 2] == 0x05) n = int16_t(le16(s, p + 3));
    if (n < 0 || n >= count) continue;
    for (size_t q = p; q > 3 && q + 400 > p; --q)
      if (s[q - 3] == 0xBA && s[q - 2] == 0x00 && s[q - 1] == 0x09) {
        ++votes[n][field(s, q, 8)];
        break;
      }
  }
  for (uint16_t k = 0; k < count; ++k) {
    int best = 0;
    for (const auto& [key, n] : votes[k]) {
      std::string t = text.get(key);
      if (n > best && !t.empty()) {
        best = n;
        out[k].title = std::move(t);
      }
    }
  }
  return out;
}

std::vector<std::string> GameCatalog::parse_img_cutscenes(std::span<const uint8_t> d) {
  // "VER2", entry count, then 32-byte entries: offset, size (sectors), name[24].
  std::vector<std::string> out;
  if (d.size() < 8 || std::memcmp(d.data(), "VER2", 4) != 0) return out;
  const uint32_t n = le32(d, 4);
  for (uint32_t k = 0; k < n && 8 + size_t(k) * 32 + 32 <= d.size(); ++k) {
    std::string name = field(d, 8 + size_t(k) * 32 + 8, 24);
    const size_t dot = name.rfind('.');
    if (dot == std::string::npos || lower(name.substr(dot)) != ".cut") continue;
    out.push_back(upper(name.substr(0, dot)));
  }
  std::sort(out.begin(), out.end());
  return out;
}

// ---------------------------------------------------------------------------

void GameCatalog::load(const iso::Image& disc) {
  std::vector<uint8_t> gxt, ide, scm, cuts;
  read_file(disc, "TEXT/AMERICAN.GXT", gxt);
  read_file(disc, "DATA/VEHICLES.IDE", ide);
  read_file(disc, "DATA/SCRIPT/MAIN.SCM", scm);
  if (const auto img = disc.find("ANIM/CUTS.IMG")) {
    cuts.resize(8);
    if (disc.read(*img, 0, cuts) && std::memcmp(cuts.data(), "VER2", 4) == 0) {
      cuts.resize(8 + size_t(le32(cuts, 4)) * 32);
      if (!disc.read(*img, 0, cuts)) cuts.clear();
    } else {
      cuts.clear();
    }
  }
  load_parts(gxt, std::string_view(reinterpret_cast<const char*>(ide.data()), ide.size()), scm, cuts);
  std::fprintf(stderr, "[dev] catalog: %zu vehicles, %zu missions, %zu cutscenes, %zu texts\n", vehicles_.size(),
               missions_.size(), cutscenes_.size(), text_.size());
}

void GameCatalog::load_parts(std::span<const uint8_t> gxt, std::string_view vehicles_ide,
                             std::span<const uint8_t> main_scm, std::span<const uint8_t> cuts_img_header) {
  if (!gxt.empty()) text_.load(gxt);
  if (!vehicles_ide.empty()) {
    vehicles_ = parse_vehicles_ide(vehicles_ide);
    for (VehicleInfo& v : vehicles_) {
      std::string name = text_.get(v.name);
      v.name = name.empty() ? v.model_name : name;
    }
    std::sort(vehicles_.begin(), vehicles_.end(),
              [](const VehicleInfo& a, const VehicleInfo& b) { return a.name < b.name; });
  }
  if (!main_scm.empty()) missions_ = parse_missions(main_scm, text_);
  if (!cuts_img_header.empty()) cutscenes_ = parse_img_cutscenes(cuts_img_header);
}

const VehicleInfo* GameCatalog::find_vehicle(std::string_view key) const {
  const auto id = to_int(key);
  const std::string k = lower(trim(key));
  for (const VehicleInfo& v : vehicles_)
    if ((id && v.model == *id) || v.model_name == k || lower(v.name) == k) return &v;
  return nullptr;
}

const MissionInfo* GameCatalog::find_mission(std::string_view key) const {
  const auto id = to_int(key);
  const std::string k = upper(trim(key));
  for (const MissionInfo& m : missions_)
    if ((id && m.index == *id) || upper(m.script) == k || upper(m.title) == k) return &m;
  return nullptr;
}

// ---------------------------------------------------------------------------
// Built-in tables.

std::span<const WeaponInfo> weapons() {
  static constexpr WeaponInfo kWeapons[] = {
      {1, 331, 1, "Brass knuckles"},  {2, 333, 1, "Golf club"},      {3, 334, 1, "Nightstick"},
      {4, 335, 1, "Knife"},           {5, 336, 1, "Baseball bat"},   {6, 337, 1, "Shovel"},
      {7, 338, 1, "Pool cue"},        {8, 339, 1, "Katana"},         {9, 341, 1, "Chainsaw"},
      {14, 325, 1, "Flowers"},        {15, 326, 1, "Cane"},          {16, 342, 10, "Grenades"},
      {17, 343, 10, "Tear gas"},      {18, 344, 10, "Molotovs"},     {22, 346, 200, "Pistol"},
      {23, 347, 200, "Silenced pistol"}, {24, 348, 100, "Desert Eagle"}, {25, 349, 100, "Shotgun"},
      {26, 350, 100, "Sawn-off shotgun"}, {27, 351, 100, "Combat shotgun"}, {28, 352, 500, "Micro SMG"},
      {29, 353, 500, "SMG"},          {30, 355, 500, "AK-47"},       {31, 356, 500, "M4"},
      {32, 372, 500, "Tec-9"},        {33, 357, 50, "Country rifle"}, {34, 358, 50, "Sniper rifle"},
      {35, 359, 20, "Rocket launcher"}, {36, 360, 20, "Heat-seeking RPG"}, {37, 361, 500, "Flamethrower"},
      {38, 362, 1000, "Minigun"},     {39, 363, 10, "Satchel charges"}, {41, 365, 500, "Spray can"},
      {42, 366, 500, "Fire extinguisher"}, {43, 367, 50, "Camera"},  {44, 368, 1, "Night vision goggles"},
      {45, 369, 1, "Thermal goggles"}, {46, 371, 1, "Parachute"},
  };
  return kWeapons;
}

std::span<const char* const> weather_names() {
  static constexpr const char* kNames[] = {
      "Extra sunny (LS)",     "Sunny (LS)",          "Extra sunny smog (LS)", "Sunny smog (LS)",
      "Cloudy (LS)",          "Sunny (SF)",          "Extra sunny (SF)",      "Cloudy (SF)",
      "Rainy (SF)",           "Foggy (SF)",          "Sunny (LV)",            "Extra sunny (LV)",
      "Cloudy (LV)",          "Extra sunny (country)", "Sunny (country)",     "Cloudy (country)",
      "Rainy (country)",      "Extra sunny (desert)", "Sunny (desert)",       "Sandstorm (desert)",
      "Underwater",           "Extra colours 1",     "Extra colours 2",
  };
  return kNames;
}

std::span<const PlaceInfo> places() {
  // Approximate spots (x, y); the teleport finds the ground height there.
  static constexpr PlaceInfo kPlaces[] = {
      {"Grove Street (Johnson house)", 2495.0f, -1687.0f},
      {"Ganton gym", 2229.0f, -1722.0f},
      {"Los Santos downtown", 1480.0f, -1640.0f},
      {"Santa Maria Beach pier", 370.0f, -2040.0f},
      {"Vinewood", 1000.0f, -1100.0f},
      {"Los Santos airport", 1642.0f, -2335.0f},
      {"Mount Chiliad summit", -2321.0f, -1637.0f},
      {"Angel Pine", -2155.0f, -2400.0f},
      {"San Fierro: Doherty garage", -2026.0f, 156.0f},
      {"San Fierro downtown", -1980.0f, 870.0f},
      {"San Fierro airport", -1422.0f, -287.0f},
      {"Bayside marina", -2465.0f, 2335.0f},
      {"Las Venturas Strip", 2027.0f, 1340.0f},
      {"Las Venturas airport", 1477.0f, 1240.0f},
      {"Fort Carson", -150.0f, 1100.0f},
      {"Las Barrancas", -790.0f, 1500.0f},
      {"El Quebrados", -1480.0f, 2620.0f},
      {"Verdant Meadows airstrip", 400.0f, 2500.0f},
      {"Area 69 (restricted)", 214.0f, 1900.0f},
      {"Sherman Dam", -900.0f, 2000.0f},
      {"Montgomery", 1330.0f, 340.0f},
      {"Palomino Creek", 2280.0f, 70.0f},
      {"Dillimore", 680.0f, -540.0f},
      {"Blueberry", 230.0f, -150.0f},
  };
  return kPlaces;
}

}  // namespace ballas::game
