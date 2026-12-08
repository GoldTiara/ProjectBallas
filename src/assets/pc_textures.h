// SPDX-License-Identifier: GPL-3.0-or-later
//
// Textures from the user's own copy of the PC release, found by the name of
// their dictionary and their own name, as the PS2 game names them.
//
// The index is built from the game folder the user picks: every .txd in the
// IMG archives of models/ and every loose .txd under models/. Dictionaries
// are keyed by the game's own key for names (CKeyGen: the CRC-32 of the
// upper-case name, without its final inversion), which is what the PS2
// game keeps for each loaded dictionary. A dictionary is read the first time
// one of its textures is asked for. Nothing is copied out of the folder.
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "assets/rw_txd.h"

namespace ballas::assets {

class ImgArchive;

// The game's key for a name (CKeyGen::GetUppercaseKey).
uint32_t name_key(std::string_view name);

// Whether `dir` looks like the PC game's folder (it has models/gta3.img).
bool is_pc_game_dir(const std::string& dir);

class PcTextures {
 public:
  PcTextures();
  ~PcTextures();

  // Indexes the game folder (the one holding models/); false with error set
  // when it has no models/gta3.img.
  bool open(const std::string& game_dir, std::string& error);
  size_t dictionaries() const { return sources_.size(); }

  // The texture `name` (any case) of the dictionary whose key is `txd_key`,
  // decoded; false when the folder has no such texture.
  bool find(uint32_t txd_key, std::string_view name, RgbaImage& out);

 private:
  struct Source {
    int archive = -1;  // index in archives_, or -1 for a loose file
    uint32_t entry = 0;
    std::string path;  // a loose file
  };
  struct Dictionary {
    bool loaded = false;
    std::map<std::string, NativeTexture> textures;  // by lower-case name
  };
  Dictionary* load(uint32_t txd_key);

  std::mutex mutex_;
  std::vector<std::unique_ptr<ImgArchive>> archives_;
  std::unordered_map<uint32_t, Source> sources_;
  std::unordered_map<uint32_t, Dictionary> dicts_;
};

}  // namespace ballas::assets
