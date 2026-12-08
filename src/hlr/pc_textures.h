// SPDX-License-Identifier: GPL-3.0-or-later
//
// The PC release's textures as a texture source for the high-level renderer
// (option pc_textures): the user's own copy of the game, read where it is.
#pragma once
#include <string>

#include "assets/pc_textures.h"
#include "hlr/frame.h"

namespace ballas::hlr {

class PcTextureSource : public TextureSource {
 public:
  // Indexes the game folder; false with error set when it is not one.
  bool open(const std::string& game_dir, std::string& error) { return pc_.open(game_dir, error); }
  size_t dictionaries() const { return pc_.dictionaries(); }

  bool find(uint32_t txd_key, std::string_view name, Image& out) override {
    assets::RgbaImage img;
    if (!pc_.find(txd_key, name, img)) return false;
    out.width = img.width;
    out.height = img.height;
    out.rgba = std::move(img.rgba);
    out.psm = 0;
    return true;
  }

 private:
  assets::PcTextures pc_;
};

}  // namespace ballas::hlr
