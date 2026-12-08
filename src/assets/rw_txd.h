// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reads RenderWare texture dictionaries (.txd) of the PC release: a
// TexDictionary chunk holding Direct3D native textures (platform 8 or 9),
// each with its name, mask, raster format and mip levels. Level 0 is
// decoded to RGBA8 (DXT1/3/5, 8888, 888, 1555, 555, 565, 4444, LUM8 and 4-
// or 8-bit palettes); the renderer builds its own mipmaps.
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ballas::assets {

struct RgbaImage {
  uint32_t width = 0, height = 0;
  std::vector<uint32_t> rgba;  // R, G, B, A bytes in memory order
};

struct NativeTexture {
  std::string name, mask;
  uint32_t raster_format = 0;  // RenderWare's: pixel format, palette and mipmap bits
  uint32_t d3d_format = 0;     // D3D9's format (a FourCC for DXT), 0 on D3D8
  uint32_t width = 0, height = 0;
  uint32_t compression = 0;    // 1, 3 or 5 for DXT, else 0
  bool alpha = false;          // the texture uses its alpha
  std::vector<uint8_t> palette;  // RGBA, 16 or 256 entries
  std::vector<uint8_t> level0;   // the first mip level as stored
};

// The textures of a dictionary, without decoding them. False with error set
// when the data is not a dictionary of Direct3D textures.
bool parse_txd(std::span<const uint8_t> data, std::vector<NativeTexture>& out, std::string& error);

// Decodes a texture's level 0. False with error set for a format it does
// not know.
bool decode_texture(const NativeTexture& t, RgbaImage& out, std::string& error);

}  // namespace ballas::assets
