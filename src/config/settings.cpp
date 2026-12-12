// SPDX-License-Identifier: GPL-3.0-or-later
#include "config/settings.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>

#include "config/fixes.h"

namespace ballas::config {

namespace {

std::vector<std::string> split_list(std::string_view s) {
  std::vector<std::string> out;
  while (!s.empty()) {
    const size_t comma = s.find(',');
    std::string_view item = s.substr(0, comma);
    s = comma == std::string_view::npos ? std::string_view{} : s.substr(comma + 1);
    while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
    while (!item.empty() && item.back() == ' ') item.remove_suffix(1);
    if (!item.empty()) out.emplace_back(item);
  }
  return out;
}

std::string xdg_dir(const char* var, const char* home_suffix) {
  if (const char* v = std::getenv(var); v && *v) return v;
  if (const char* home = std::getenv("HOME"); home && *home) return std::string(home) + home_suffix;
  return ".";
}

}  // namespace

bool Settings::fix(std::string_view id) const {
  if (auto it = fixes.find(id); it != fixes.end()) return it->second;
  const FixInfo* f = find_fix(id);
  return f && f->default_on;
}

void Settings::set_fix(std::string_view id, bool on) { fixes.insert_or_assign(std::string(id), on); }

void Settings::read(const Ini& ini) {
  iso_path = ini.get_or("game", "iso", iso_path);
  renderer = ini.get_or("video", "renderer", renderer);
  scale = std::clamp(ini.get_int("video", "scale", scale), 1, 4);
  anti_aliasing = ini.get_bool("video", "anti_aliasing", anti_aliasing);
  draw_distance = std::clamp(ini.get_int("video", "draw_distance", draw_distance), 100, 300);
  high_level_renderer = ini.get_bool("video", "high_level_renderer", high_level_renderer);
  pc_textures = ini.get_bool("video", "pc_textures", pc_textures);
  pc_game_dir = ini.get_or("video", "pc_game_dir", pc_game_dir);
  window_width = ini.get_int("video", "width", window_width);
  window_height = ini.get_int("video", "height", window_height);
  fullscreen = ini.get_bool("video", "fullscreen", fullscreen);
  audio = ini.get_bool("audio", "enabled", audio);
  control_scheme = ini.get_or("controls", "scheme", control_scheme);
  if (control_scheme != "pc" && control_scheme != "ps2") control_scheme = "pc";
  mouse_sensitivity = std::clamp(ini.get_int("controls", "mouse_sensitivity", mouse_sensitivity), 10, 400);
  invert_mouse_y = ini.get_bool("controls", "invert_mouse_y", invert_mouse_y);
  performance_overlay = ini.get_or("overlay", "performance", performance_overlay);
  if (performance_overlay != "off" && performance_overlay != "fps" && performance_overlay != "compact" &&
      performance_overlay != "full")
    performance_overlay = "off";
  performance_corner = ini.get_or("overlay", "performance_corner", performance_corner);
  if (const Ini::Section* s = ini.section("fixes"))
    for (const auto& e : s->entries) set_fix(e.key, ini.get_bool("fixes", e.key, fix(e.key)));
  if (auto order = ini.get("mods", "order")) mods = split_list(*order);
}

void Settings::write(Ini& ini) const {
  ini.set("game", "iso", iso_path);
  ini.set("video", "renderer", renderer);
  ini.set_int("video", "scale", scale);
  ini.set_bool("video", "anti_aliasing", anti_aliasing);
  ini.set_int("video", "draw_distance", draw_distance);
  ini.set_bool("video", "high_level_renderer", high_level_renderer);
  ini.set_bool("video", "pc_textures", pc_textures);
  ini.set("video", "pc_game_dir", pc_game_dir);
  ini.set_int("video", "width", window_width);
  ini.set_int("video", "height", window_height);
  ini.set_bool("video", "fullscreen", fullscreen);
  ini.set_bool("audio", "enabled", audio);
  ini.set("controls", "scheme", control_scheme);
  ini.set_int("controls", "mouse_sensitivity", mouse_sensitivity);
  ini.set_bool("controls", "invert_mouse_y", invert_mouse_y);
  ini.set("overlay", "performance", performance_overlay);
  ini.set("overlay", "performance_corner", performance_corner);
  // Every known fix is written, so the file shows what can be changed.
  for (const FixInfo& f : config::fixes()) ini.set_bool("fixes", f.id, fix(f.id));
  for (const auto& [id, on] : fixes)
    if (!find_fix(id)) ini.set_bool("fixes", id, on);
  std::string order;
  for (const std::string& m : mods) order += (order.empty() ? "" : ", ") + m;
  ini.set("mods", "order", order);
}

bool load_settings(const std::string& path, Settings& settings, Ini& ini, std::string* err) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) return true;
  if (!ini.load(path, err)) return false;
  settings.read(ini);
  return true;
}

bool save_settings(const std::string& path, const Settings& settings, Ini& ini, std::string* err) {
  settings.write(ini);
  return ini.save(path, err);
}

std::string default_settings_path() { return xdg_dir("XDG_CONFIG_HOME", "/.config") + "/projectballas/settings.ini"; }

std::string default_mods_dir() { return xdg_dir("XDG_DATA_HOME", "/.local/share") + "/projectballas/mods"; }
std::string default_memcard_dir() { return xdg_dir("XDG_DATA_HOME", "/.local/share") + "/projectballas/memcard1"; }

}  // namespace ballas::config
