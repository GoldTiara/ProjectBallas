// SPDX-License-Identifier: GPL-3.0-or-later
#include "hlr/ps2_texture.h"

#include <cstring>

#include "game/sa_engine.h"
#include "gs/gif.h"
#include "gs/gs.h"
#include "gs/gs_memory.h"

namespace ballas::hlr {

namespace {

uint32_t bits(uint64_t v, int lo, int n) { return uint32_t((v >> lo) & ((1ull << n) - 1)); }

// PS2 alpha (0x80 = opaque) to host alpha.
uint32_t expand_alpha(uint32_t a) { return a >= 0x80 ? 0xFF : a * 2; }

uint32_t from_ct32(uint32_t p) { return (p & 0xFFFFFF) | (expand_alpha(p >> 24) << 24); }

uint32_t from_ct16(uint32_t p) {
  const uint32_t r = p & 31, g = (p >> 5) & 31, b = (p >> 10) & 31;
  const uint32_t a = (p & 0x8000) ? 0xFF : 0;
  return ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16) | (a << 24);
}

}  // namespace

TextureDecoder::TextureDecoder() : gs_(std::make_unique<gs::Gs>()), gif_(std::make_unique<gs::Gif>(*gs_)) {}
TextureDecoder::~TextureDecoder() = default;

bool TextureDecoder::decode(const Guest& g, uint32_t raster, Image& out, std::string& error) {
  namespace off = game::sa::off;
  if (!g.valid(raster, off::kRasterPaletteOffset + 4)) { error = "raster out of memory"; return false; }
  const uint64_t tex0 = uint64_t(g.u32(raster + off::kRasterTex0)) | (uint64_t(g.u32(raster + off::kRasterTex0 + 4)) << 32);
  return decode(g, g.u32(raster + off::kRasterUpload), tex0, g.u32(raster + off::kRasterPaletteOffset),
                g.u32(raster + off::kRasterWidth), g.u32(raster + off::kRasterHeight), out, error);
}

bool TextureDecoder::decode(const Guest& g, uint32_t packet, uint64_t tex0, uint32_t palette_offset, uint32_t width,
                            uint32_t height, Image& out, std::string& error) {
  if (!g.valid(packet, 16)) { error = "raster has no upload packet"; return false; }
  const uint32_t pairs = g.u32(packet);
  if (pairs == 0 || pairs > 16) { error = "unexpected upload count"; return false; }
  if (width == 0 || height == 0 || width > 2048 || height > 2048) { error = "bad raster size"; return false; }

  // Replay the transfers. Each tag carries VIF DIRECT with its own size; the
  // data goes to the GIF as PATH2 would send it.
  uint32_t first_dbp = ~0u;
  uint32_t t = packet + 16;
  for (uint32_t k = 0; k < 2 * pairs; ++k) {
    const uint8_t* tag = g.ptr(t, 16);
    if (!tag) { error = "upload tag out of memory"; return false; }
    uint32_t w[4];
    std::memcpy(w, tag, 16);
    const uint32_t qwc = w[0] & 0xFFFF, id = (w[0] >> 28) & 7;
    const bool direct = (w[3] >> 24) == 0x50 && (w[3] & 0xFFFF) == qwc;
    if (!direct || (k % 2 == 0 ? id != 1 : id != 3)) { error = "upload packet not in the expected shape"; return false; }
    const uint32_t src = id == 1 ? t + 16 : w[1];
    const uint8_t* data = g.ptr(src, qwc * 16);
    if (!data) { error = "upload data out of memory"; return false; }
    if (k == 0) {
      // The first cnt sets BITBLTBUF: its DBP is where level 0 starts.
      uint32_t q[8];
      std::memcpy(q, data, 32);
      if (qwc >= 2 && q[6] == 0x50) first_dbp = bits(uint64_t(q[4]) | (uint64_t(q[5]) << 32), 32, 14);
    }
    gif_->write(2, reinterpret_cast<const uint32_t*>(data), qwc * 4);
    t += id == 1 ? 16 + qwc * 16 : 16;
  }
  if (first_dbp == ~0u) { error = "upload packet does not set BITBLTBUF first"; return false; }
  gs_->sync();
  const gs::Memory& mem = gs_->mem();

  // The uploads are relative to the raster's own start, which is level 0,
  // with the palette at a fixed offset from it. TEX0's own addresses are
  // where the texture cache last put the raster, if it ever did: unused.
  const uint32_t psm = bits(tex0, 20, 6), tbw = bits(tex0, 14, 6);
  const uint32_t tbp = first_dbp, cbp = (first_dbp + palette_offset) & 0x3FFF;
  const uint32_t cpsm = bits(tex0, 51, 4), csm = bits(tex0, 55, 1);
  if (!gs::psm_valid(psm)) { error = "bad texture format"; return false; }

  uint32_t clut[256] = {};
  if (gs::psm_indexed(psm)) {
    if (csm) { error = "CSM2 palettes are not supported"; return false; }
    const bool t8 = psm == gs::kPsmT8 || psm == gs::kPsmT8H;
    const bool ct32 = cpsm == gs::kPsmCt32 || cpsm == gs::kPsmCt24;
    for (uint32_t i = 0; i < (t8 ? 256u : 16u); ++i) {
      uint32_t x, y;
      gs::clut_csm1_position(t8, i, x, y);
      const uint32_t v = mem.read(ct32 ? gs::kPsmCt32 : cpsm, cbp, 1, x, y);
      clut[i] = ct32 ? from_ct32(v) : from_ct16(v);
    }
  }

  out.width = width;
  out.height = height;
  out.psm = psm;
  out.rgba.resize(size_t(width) * height);
  for (uint32_t y = 0; y < height; ++y) {
    for (uint32_t x = 0; x < width; ++x) {
      const uint32_t raw = mem.read(psm, tbp, tbw, x, y);
      uint32_t c;
      switch (psm) {
        case gs::kPsmCt32: c = from_ct32(raw); break;
        case gs::kPsmCt24: c = (raw & 0xFFFFFF) | 0xFF000000u; break;
        case gs::kPsmCt16: case gs::kPsmCt16S: c = from_ct16(raw); break;
        default: c = clut[raw & 255]; break;
      }
      out.rgba[size_t(y) * width + x] = c;
    }
  }
  return true;
}

}  // namespace ballas::hlr
