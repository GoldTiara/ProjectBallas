// SPDX-License-Identifier: GPL-3.0-or-later
//
// Decodes a PS2 RwRaster into RGBA8.
//
// A raster keeps its pixels and palette as the DMA packet that uploads them
// to GS memory, often in a different pixel format from the texture's own
// (a 4-bit texture uploaded as 16-bit pixels, say), since the GS swizzles on
// the way in. Rather than undo every combination, the decoder replays the
// packet into a private copy of GS memory with the emulator's own GIF and GS
// code, then reads the texture back through its TEX0 (format, width, palette
// layout) like the GS's texture unit would. Only level 0 is decoded: the host
// builds its own mipmaps.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "hlr/guest.h"

namespace ballas::gs {
class Gs;
class Gif;
}  // namespace ballas::gs

namespace ballas::hlr {

struct Image {
  uint32_t width = 0, height = 0;
  std::vector<uint32_t> rgba;  // R, G, B, A bytes in memory order; alpha 0x80 on the PS2 becomes 0xFF
  uint32_t psm = 0;           // the texture's GS pixel format
};

class TextureDecoder {
 public:
  TextureDecoder();
  ~TextureDecoder();

  // Decodes the RwRaster at `raster`. Fails with `error` set when the raster
  // has no upload packet or it is not in the expected shape.
  bool decode(const Guest& g, uint32_t raster, Image& out, std::string& error);

  // The same from the parts, for tests: an upload packet (count, then tag
  // pairs), the texture's TEX0 as the raster stores it (its format; the
  // addresses are ignored) and the palette's offset from the texture in GS
  // blocks.
  bool decode(const Guest& g, uint32_t packet, uint64_t tex0, uint32_t palette_offset, uint32_t width,
              uint32_t height, Image& out, std::string& error);

 private:
  std::unique_ptr<gs::Gs> gs_;
  std::unique_ptr<gs::Gif> gif_;
};

}  // namespace ballas::hlr
