// SPDX-License-Identifier: GPL-3.0-or-later
#include "assets/rw_txd.h"

#include <algorithm>
#include <cstring>

namespace ballas::assets {

namespace {

constexpr uint32_t kChunkStruct = 0x01;
constexpr uint32_t kChunkTextureNative = 0x15;
constexpr uint32_t kChunkTexDictionary = 0x16;

// RenderWare raster format bits.
constexpr uint32_t kFormatPixelMask = 0x0F00;
constexpr uint32_t kFormat1555 = 0x0100, kFormat565 = 0x0200, kFormat4444 = 0x0300, kFormatLum8 = 0x0400,
                   kFormat8888 = 0x0500, kFormat888 = 0x0600, kFormat555 = 0x0A00;
constexpr uint32_t kFormatPal8 = 0x2000, kFormatPal4 = 0x4000;

constexpr uint32_t fourcc(char a, char b, char c, char d) {
  return uint32_t(uint8_t(a)) | uint32_t(uint8_t(b)) << 8 | uint32_t(uint8_t(c)) << 16 | uint32_t(uint8_t(d)) << 24;
}

uint32_t u32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint16_t u16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }

struct Chunk {
  uint32_t type = 0, size = 0;
  std::span<const uint8_t> data;
};

// The chunk at the start of d; false if it does not fit.
bool chunk_at(std::span<const uint8_t> d, Chunk& c) {
  if (d.size() < 12) return false;
  c.type = u32(d.data());
  c.size = u32(d.data() + 4);
  if (c.size > d.size() - 12) return false;
  c.data = d.subspan(12, c.size);
  return true;
}

std::string fixed_string(const uint8_t* p, size_t n) {
  const char* s = reinterpret_cast<const char*>(p);
  return std::string(s, strnlen(s, n));
}

uint32_t pack(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | g << 8 | b << 16 | a << 24; }
uint32_t expand(uint32_t v, int bits) { return bits == 8 ? v : (v * 255 + ((1u << bits) - 1) / 2) / ((1u << bits) - 1); }

bool parse_native(std::span<const uint8_t> d, NativeTexture& t, std::string& error) {
  if (d.size() < 88) return error = "texture header too short", false;
  const uint32_t platform = u32(d.data());
  if (platform != 8 && platform != 9) return error = "not a Direct3D texture (platform " + std::to_string(platform) + ")", false;
  t.name = fixed_string(d.data() + 8, 32);
  t.mask = fixed_string(d.data() + 40, 32);
  t.raster_format = u32(d.data() + 72);
  const uint32_t field = u32(d.data() + 76);
  t.width = u16(d.data() + 80);
  t.height = u16(d.data() + 82);
  const uint8_t levels = d[85], flags = d[87];
  if (platform == 9) {
    t.d3d_format = field;
    t.alpha = flags & 1;
    if (field == fourcc('D', 'X', 'T', '1')) t.compression = 1;
    else if (field == fourcc('D', 'X', 'T', '3')) t.compression = 3;
    else if (field == fourcc('D', 'X', 'T', '5')) t.compression = 5;
  } else {
    t.alpha = field != 0;
    t.compression = flags;
  }
  if (t.width == 0 || t.height == 0 || levels == 0) return error = "empty texture " + t.name, false;
  size_t at = 88;
  const size_t palette = t.raster_format & kFormatPal8 ? 256 * 4 : t.raster_format & kFormatPal4 ? 32 * 4 : 0;
  if (palette) {
    if (d.size() < at + palette) return error = "palette cut short in " + t.name, false;
    t.palette.assign(d.begin() + at, d.begin() + at + palette);
    at += palette;
  }
  if (d.size() < at + 4) return error = "no pixels in " + t.name, false;
  const uint32_t size = u32(d.data() + at);
  at += 4;
  if (size > d.size() - at) return error = "pixels cut short in " + t.name, false;
  t.level0.assign(d.begin() + at, d.begin() + at + size);
  return true;
}

void decode_dxt(const NativeTexture& t, RgbaImage& out) {
  const uint32_t bw = std::max(1u, (t.width + 3) / 4), bh = std::max(1u, (t.height + 3) / 4);
  const size_t block = t.compression == 1 ? 8 : 16;
  for (uint32_t by = 0; by < bh; ++by)
    for (uint32_t bx = 0; bx < bw; ++bx) {
      const uint8_t* b = t.level0.data() + (size_t(by) * bw + bx) * block;
      uint8_t alpha[16];
      std::fill(alpha, alpha + 16, 255);
      if (t.compression == 3) {
        for (int i = 0; i < 16; ++i) alpha[i] = uint8_t(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
      } else if (t.compression == 5) {
        uint32_t a[8] = {b[0], b[1]};
        if (a[0] > a[1])
          for (int i = 1; i < 7; ++i) a[i + 1] = ((7 - i) * a[0] + i * a[1]) / 7;
        else {
          for (int i = 1; i < 5; ++i) a[i + 1] = ((5 - i) * a[0] + i * a[1]) / 5;
          a[6] = 0, a[7] = 255;
        }
        uint64_t bits = 0;
        for (int i = 0; i < 6; ++i) bits |= uint64_t(b[2 + i]) << (8 * i);
        for (int i = 0; i < 16; ++i) alpha[i] = uint8_t(a[(bits >> (3 * i)) & 7]);
      }
      const uint8_t* cb = b + (block - 8);
      const uint16_t c0 = u16(cb), c1 = u16(cb + 2);
      uint32_t r[4], g[4], bl[4], a[4] = {255, 255, 255, 255};
      auto rgb = [](uint16_t c, uint32_t& r, uint32_t& g, uint32_t& b) {
        r = expand(c >> 11, 5), g = expand((c >> 5) & 63, 6), b = expand(c & 31, 5);
      };
      rgb(c0, r[0], g[0], bl[0]);
      rgb(c1, r[1], g[1], bl[1]);
      if (c0 > c1 || t.compression != 1) {
        r[2] = (2 * r[0] + r[1]) / 3, g[2] = (2 * g[0] + g[1]) / 3, bl[2] = (2 * bl[0] + bl[1]) / 3;
        r[3] = (r[0] + 2 * r[1]) / 3, g[3] = (g[0] + 2 * g[1]) / 3, bl[3] = (bl[0] + 2 * bl[1]) / 3;
      } else {
        r[2] = (r[0] + r[1]) / 2, g[2] = (g[0] + g[1]) / 2, bl[2] = (bl[0] + bl[1]) / 2;
        r[3] = g[3] = bl[3] = 0, a[3] = 0;
      }
      const uint32_t idx = u32(cb + 4);
      for (int i = 0; i < 16; ++i) {
        const uint32_t x = bx * 4 + (i & 3), y = by * 4 + i / 4;
        if (x >= t.width || y >= t.height) continue;
        const uint32_t k = (idx >> (2 * i)) & 3;
        out.rgba[size_t(y) * t.width + x] = pack(r[k], g[k], bl[k], t.compression == 1 ? a[k] : alpha[i]);
      }
    }
}

}  // namespace

bool parse_txd(std::span<const uint8_t> data, std::vector<NativeTexture>& out, std::string& error) {
  out.clear();
  Chunk dict, info;
  if (!chunk_at(data, dict) || dict.type != kChunkTexDictionary) return error = "not a texture dictionary", false;
  if (!chunk_at(dict.data, info) || info.type != kChunkStruct || info.size < 2)
    return error = "texture dictionary without its count", false;
  const uint32_t count = u16(info.data.data());
  std::span<const uint8_t> rest = dict.data.subspan(12 + info.size);
  for (uint32_t i = 0; i < count; ++i) {
    Chunk tex, body;
    if (!chunk_at(rest, tex)) return error = "texture " + std::to_string(i) + " cut short", false;
    rest = rest.subspan(12 + tex.size);
    if (tex.type != kChunkTextureNative) continue;
    if (!chunk_at(tex.data, body) || body.type != kChunkStruct) return error = "texture without data", false;
    NativeTexture t;
    if (!parse_native(body.data, t, error)) return false;
    out.push_back(std::move(t));
  }
  return true;
}

bool decode_texture(const NativeTexture& t, RgbaImage& out, std::string& error) {
  out.width = t.width;
  out.height = t.height;
  const size_t pixels = size_t(t.width) * t.height;
  out.rgba.assign(pixels, 0);
  const uint8_t* p = t.level0.data();
  auto need = [&](size_t bytes) {
    if (t.level0.size() >= bytes) return true;
    error = "pixels cut short in " + t.name;
    return false;
  };
  if (t.compression) {
    if (t.compression != 1 && t.compression != 3 && t.compression != 5)
      return error = "unknown compression in " + t.name, false;
    const size_t blocks = size_t(std::max(1u, (t.width + 3) / 4)) * std::max(1u, (t.height + 3) / 4);
    if (!need(blocks * (t.compression == 1 ? 8 : 16))) return false;
    decode_dxt(t, out);
    return true;
  }
  if (!t.palette.empty()) {
    const bool pal4 = t.raster_format & kFormatPal4;
    if (!need(pal4 ? (pixels + 1) / 2 : pixels)) return false;
    const uint32_t entries = uint32_t(t.palette.size() / 4);
    for (size_t i = 0; i < pixels; ++i) {
      uint32_t k = pal4 ? (p[i / 2] >> (4 * (i & 1))) & 15 : p[i];
      if (k >= entries) k = 0;
      const uint8_t* c = t.palette.data() + k * 4;
      out.rgba[i] = pack(c[0], c[1], c[2], t.alpha ? c[3] : 255);
    }
    return true;
  }
  switch (t.raster_format & kFormatPixelMask) {
    case kFormat8888:
    case kFormat888:
      if (!need(pixels * 4)) return false;
      for (size_t i = 0; i < pixels; ++i) {
        const uint8_t* c = p + i * 4;
        const bool a = (t.raster_format & kFormatPixelMask) == kFormat8888;
        out.rgba[i] = pack(c[2], c[1], c[0], a ? c[3] : 255);
      }
      return true;
    case kFormat1555:
    case kFormat555:
    case kFormat565:
    case kFormat4444: {
      if (!need(pixels * 2)) return false;
      const uint32_t f = t.raster_format & kFormatPixelMask;
      for (size_t i = 0; i < pixels; ++i) {
        const uint16_t v = u16(p + i * 2);
        if (f == kFormat565)
          out.rgba[i] = pack(expand(v >> 11, 5), expand((v >> 5) & 63, 6), expand(v & 31, 5), 255);
        else if (f == kFormat4444)
          out.rgba[i] = pack(expand((v >> 8) & 15, 4), expand((v >> 4) & 15, 4), expand(v & 15, 4), expand(v >> 12, 4));
        else
          out.rgba[i] = pack(expand((v >> 10) & 31, 5), expand((v >> 5) & 31, 5), expand(v & 31, 5),
                             f == kFormat1555 && !(v & 0x8000) ? 0 : 255);
      }
      return true;
    }
    case kFormatLum8:
      if (!need(pixels)) return false;
      for (size_t i = 0; i < pixels; ++i) out.rgba[i] = pack(p[i], p[i], p[i], 255);
      return true;
    default:
      return error = "unknown raster format in " + t.name, false;
  }
}

}  // namespace ballas::assets
