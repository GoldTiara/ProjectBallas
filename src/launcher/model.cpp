// SPDX-License-Identifier: GPL-3.0-or-later
#include "launcher/model.h"

#include <algorithm>
#include <filesystem>

#include "common/versions.h"
#include "game/disc.h"

namespace ballas::launcher {

IsoCheck check_iso(const std::string& path) {
  IsoCheck out;
  if (path.empty()) {
    out.message = "Choose your own copy of the game (a PS2 disc image).";
    return out;
  }
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec)) {
    out.state = IsoCheck::State::Missing;
    out.message = "File not found.";
    return out;
  }
  game::Disc disc;
  std::string err;
  if (!game::load_disc(path, disc, &err)) {
    out.state = IsoCheck::State::Invalid;
    out.message = "Not a readable PS2 game disc: " + err;
    return out;
  }
  if (const KnownVersion* v = find_known_version(disc.elf_sha1)) {
    out.state = IsoCheck::State::Supported;
    out.serial = std::string(v->serial);
    out.message = std::string(v->serial) + ", " + std::string(v->region) + ", version " + std::string(v->disc_version) +
                  ": supported.";
  } else {
    out.state = IsoCheck::State::Unknown;
    out.message = disc.boot_path + ": a version ProjectBallas does not know. It may run, without game patches.";
  }
  return out;
}

bool Model::load(const std::string& settings_path, const std::string& mods_dir, std::string* err) {
  settings_path_ = settings_path;
  mods_dir_ = mods_dir;
  ini_ = {};
  settings_ = {};
  const bool ok = config::load_settings(settings_path, settings_, ini_, err);
  iso_ = check_iso(settings_.iso_path);
  rescan_mods();
  return ok;
}

bool Model::save(std::string* err) { return config::save_settings(settings_path_, settings_, ini_, err); }

void Model::set_iso(const std::string& path) {
  settings_.iso_path = path;
  iso_ = check_iso(path);
  replan();
}

bool Model::can_play() const {
  return iso_.state == IsoCheck::State::Supported || iso_.state == IsoCheck::State::Unknown;
}

void Model::rescan_mods() {
  scan_ = mods::scan(mods_dir_);
  replan();
}

void Model::replan() {
  plan_ = mods::plan(scan_, settings_.mods,
                     iso_.state == IsoCheck::State::Unknown ? std::string_view{"unknown"} : std::string_view{iso_.serial});
}

bool Model::mod_enabled(std::string_view id) const {
  return std::find(settings_.mods.begin(), settings_.mods.end(), id) != settings_.mods.end();
}

void Model::set_mod_enabled(std::string_view id, bool on) {
  auto& order = settings_.mods;
  order.erase(std::remove(order.begin(), order.end(), id), order.end());
  if (on) order.emplace_back(id);
  replan();
}

void Model::move_mod(std::string_view id, int delta) {
  auto& order = settings_.mods;
  const auto it = std::find(order.begin(), order.end(), id);
  if (it == order.end()) return;
  const long from = it - order.begin();
  const long to = std::clamp(from + delta, 0L, long(order.size()) - 1);
  if (to == from) return;
  std::string moved = *it;
  order.erase(it);
  order.insert(order.begin() + to, std::move(moved));
  replan();
}

std::string Model::problem(std::string_view id) const {
  for (const mods::Problem& p : plan_.problems)
    if (p.id == id) return p.reason;
  return {};
}

}  // namespace ballas::launcher
