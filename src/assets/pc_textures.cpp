// SPDX-License-Identifier: GPL-3.0-or-later
#include "assets/pc_textures.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <fstream>

#include "assets/img_archive.h"

namespace ballas::assets {

namespace fs = std::filesystem;

namespace {

std::string lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = char(std::tolower(uint8_t(c)));
  return out;
}

// The entry of `dir` named `name` in any case (the PC release's names mix
// cases, and Linux file systems tell them apart).
fs::path find_entry(const fs::path& dir, std::string_view name) {
  std::error_code ec;
  if (fs::exists(dir / name, ec)) return dir / name;
  const std::string want = lower(name);
  for (const auto& e : fs::directory_iterator(dir, ec))
    if (lower(e.path().filename().string()) == want) return e.path();
  return {};
}

// The dictionary name of a file name ending in .txd (any case), or "".
std::string txd_stem(std::string_view file) {
  const std::string l = lower(file);
  return l.size() > 4 && l.ends_with(".txd") ? l.substr(0, l.size() - 4) : std::string();
}

}  // namespace

uint32_t name_key(std::string_view name) {
  static const auto table = [] {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  uint32_t key = 0xFFFFFFFFu;
  for (char ch : name) key = table[(key ^ uint8_t(std::toupper(uint8_t(ch)))) & 0xFF] ^ (key >> 8);
  return key;
}

bool is_pc_game_dir(const std::string& dir) {
  if (dir.empty()) return false;
  const fs::path models = find_entry(dir, "models");
  return !models.empty() && !find_entry(models, "gta3.img").empty();
}

PcTextures::PcTextures() = default;
PcTextures::~PcTextures() = default;

bool PcTextures::open(const std::string& game_dir, std::string& error) {
  std::lock_guard lock(mutex_);
  archives_.clear();
  sources_.clear();
  dicts_.clear();
  const fs::path models = find_entry(game_dir, "models");
  if (!is_pc_game_dir(game_dir)) {
    error = "no models/gta3.img in " + game_dir;
    return false;
  }
  // Loose dictionaries first, then the archives: the game loads the
  // archives' copies of a name it finds in both.
  std::error_code ec;
  for (const auto& e : fs::recursive_directory_iterator(models, ec)) {
    if (!e.is_regular_file()) continue;
    const std::string stem = txd_stem(e.path().filename().string());
    if (!stem.empty()) sources_[name_key(stem)] = Source{-1, 0, e.path().string()};
  }
  for (const char* name : {"gta3.img", "gta_int.img", "player.img", "cutscene.img"}) {
    const fs::path p = find_entry(models, name);
    if (p.empty()) continue;
    auto img = std::make_unique<ImgArchive>();
    if (!img->open(p.string())) continue;
    const int index = int(archives_.size());
    for (uint32_t i = 0; i < img->entries().size(); ++i) {
      const std::string stem = txd_stem(img->entries()[i].name);
      if (!stem.empty()) sources_[name_key(stem)] = Source{index, i, {}};
    }
    archives_.push_back(std::move(img));
  }
  return true;
}

PcTextures::Dictionary* PcTextures::load(uint32_t txd_key) {
  Dictionary& d = dicts_[txd_key];
  if (d.loaded) return &d;
  d.loaded = true;
  const auto it = sources_.find(txd_key);
  if (it == sources_.end()) return &d;
  std::vector<uint8_t> bytes;
  if (it->second.archive >= 0) {
    ImgArchive& img = *archives_[size_t(it->second.archive)];
    if (!img.read(img.entries()[it->second.entry], bytes)) return &d;
  } else {
    std::ifstream f(it->second.path, std::ios::binary);
    bytes.assign(std::istreambuf_iterator<char>(f), {});
  }
  std::vector<NativeTexture> textures;
  std::string error;
  parse_txd(bytes, textures, error);  // keeps what it read before an error
  for (NativeTexture& t : textures) {
    const std::string key = lower(t.name);
    d.textures.emplace(key, std::move(t));
  }
  return &d;
}

bool PcTextures::find(uint32_t txd_key, std::string_view name, RgbaImage& out) {
  std::lock_guard lock(mutex_);
  Dictionary* d = load(txd_key);
  const auto it = d->textures.find(lower(name));
  if (it == d->textures.end()) return false;
  std::string error;
  return decode_texture(it->second, out, error);
}

}  // namespace ballas::assets
