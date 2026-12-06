// SPDX-License-Identifier: GPL-3.0-or-later
#include "mods/mods.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

#include "config/ini.h"

namespace ballas::mods {

namespace fs = std::filesystem;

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

// A path inside the mod's directory: relative, without "..".
bool safe_relative(std::string_view p) {
  if (p.empty()) return true;
  const fs::path path(p);
  if (path.is_absolute() || path.has_root_name()) return false;
  for (const auto& part : path)
    if (part == "..") return false;
  return true;
}

bool contains(const std::vector<std::string>& v, std::string_view s) {
  return std::find(v.begin(), v.end(), s) != v.end();
}

}  // namespace

bool valid_mod_id(std::string_view id) {
  if (id.empty() || id.size() > 64 || id.front() == '.') return false;
  for (char ch : id)
    if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.')) return false;
  return true;
}

bool parse_manifest(std::string_view text, const std::string& dir, Manifest& out, std::string* err) {
  config::Ini ini;
  if (!ini.parse(text, err)) return false;
  out = {};
  out.dir = dir;
  out.id = ini.get_or("mod", "id", "");
  if (!valid_mod_id(out.id)) {
    if (err) *err = out.id.empty() ? "missing [mod] id" : "invalid id \"" + out.id + "\"";
    return false;
  }
  out.name = ini.get_or("mod", "name", out.id);
  out.version = ini.get_or("mod", "version", "");
  out.author = ini.get_or("mod", "author", "");
  out.description = ini.get_or("mod", "description", "");
  out.api = ini.get_int("mod", "api", 0);
  if (out.api <= 0) {
    if (err) *err = "missing or invalid [mod] api";
    return false;
  }
  out.games = split_list(ini.get_or("mod", "games", ""));
  out.requires_ = split_list(ini.get_or("mod", "requires", ""));
  out.conflicts = split_list(ini.get_or("mod", "conflicts", ""));
  out.files_dir = ini.get_or("content", "files", "");
  out.native = ini.get_or("content", "native", "");
  if (!safe_relative(out.files_dir) || !safe_relative(out.native)) {
    if (err) *err = "[content] paths must stay inside the mod's directory";
    return false;
  }
  return true;
}

Scan scan(const std::string& mods_dir) {
  Scan out;
  std::error_code ec;
  if (!fs::is_directory(mods_dir, ec)) return out;
  std::set<std::string> seen;
  for (const auto& entry : fs::directory_iterator(mods_dir, ec)) {
    if (!entry.is_directory(ec)) continue;
    const fs::path dir = entry.path();
    const fs::path manifest = dir / "mod.ini";
    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
      out.errors.push_back(dir.filename().string() + ": no mod.ini");
      continue;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    Manifest m;
    std::string err;
    if (!parse_manifest(ss.str(), dir.string(), m, &err)) {
      out.errors.push_back(dir.filename().string() + ": " + err);
      continue;
    }
    if (!seen.insert(m.id).second) {
      out.errors.push_back(dir.filename().string() + ": another installed mod already has the id " + m.id);
      continue;
    }
    out.mods.push_back(std::move(m));
  }
  std::sort(out.mods.begin(), out.mods.end(), [](const Manifest& a, const Manifest& b) { return a.id < b.id; });
  std::sort(out.errors.begin(), out.errors.end());
  return out;
}

Plan plan(const Scan& scan, const std::vector<std::string>& enabled, std::string_view serial) {
  Plan out;
  std::vector<std::string> loaded;
  std::set<std::string_view> seen;
  for (const std::string& id : enabled) {
    if (!seen.insert(id).second) continue;  // listed twice: the first place counts
    const auto it = std::find_if(scan.mods.begin(), scan.mods.end(), [&](const Manifest& m) { return m.id == id; });
    if (it == scan.mods.end()) {
      out.problems.push_back({id, "not installed"});
      continue;
    }
    const Manifest& m = *it;
    if (m.api != kApiVersion) {
      out.problems.push_back({id, "written for mod API " + std::to_string(m.api) + ", this build has " +
                                      std::to_string(kApiVersion)});
      continue;
    }
    if (!serial.empty() && !m.games.empty() && !contains(m.games, serial)) {
      out.problems.push_back({id, "not made for " + std::string(serial)});
      continue;
    }
    std::string why;
    for (const std::string& r : m.requires_)
      if (!contains(loaded, r)) why = "needs " + r + " enabled and earlier in the order";
    for (const std::string& other : loaded) {
      const auto o = std::find_if(scan.mods.begin(), scan.mods.end(), [&](const Manifest& x) { return x.id == other; });
      if (contains(m.conflicts, other) || contains(o->conflicts, m.id)) why = "conflicts with " + other;
    }
    if (!why.empty()) {
      out.problems.push_back({id, why});
      continue;
    }
    loaded.push_back(id);
    out.load.push_back(&m);
  }
  return out;
}

}  // namespace ballas::mods
