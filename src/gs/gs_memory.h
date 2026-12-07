// SPDX-License-Identifier: GPL-3.0-or-later
//
// GS local memory: 4 MB organised in 8 KB pages of 32 blocks of 256 bytes,
// each block split in 4 columns of 64 bytes. Every pixel format (PSM) maps
// (x, y) to an address through its own page size, block order and column
// layout ("swizzle"). Buffers are addressed by a base pointer in blocks
// (256 bytes) and a width in units of 64 pixels.
#pragma once
#include <algorithm>
#include <cstdint>
#include <memory>

namespace ballas::gs {

// Pixel storage modes (the PSM field of FRAME, ZBUF, TEX0 and BITBLTBUF).
enum Psm : uint32_t {
  kPsmCt32 = 0x00,
  kPsmCt24 = 0x01,
  kPsmCt16 = 0x02,
  kPsmCt16S = 0x0A,
  kPsmT8 = 0x13,
  kPsmT4 = 0x14,
  kPsmT8H = 0x1B,
  kPsmT4HL = 0x24,
  kPsmT4HH = 0x2C,
  kPsmZ32 = 0x30,
  kPsmZ24 = 0x31,
  kPsmZ16 = 0x32,
  kPsmZ16S = 0x3A,
};

// Half-open range of 256-byte blocks.
struct BlockRange {
  uint32_t lo = 0, hi = 0;
  bool empty() const { return lo >= hi; }
  bool overlaps(const BlockRange& o) const { return !empty() && !o.empty() && lo < o.hi && o.lo < hi; }
  void add(const BlockRange& o) {
    if (o.empty()) return;
    if (empty()) *this = o;
    else { lo = std::min(lo, o.lo); hi = std::max(hi, o.hi); }
  }
};

// Blocks touched by rows 0..height-1 of a buffer (conservative).
inline BlockRange buffer_blocks(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t width, uint32_t height) {
  uint32_t pw = 64, ph = 32;
  switch (psm) {
    case kPsmCt16: case kPsmCt16S: case kPsmZ16: case kPsmZ16S: ph = 64; break;
    case kPsmT8: pw = 128; ph = 64; break;
    case kPsmT4: pw = 128; ph = 128; break;
    default: break;
  }
  const uint32_t stride = std::max<uint32_t>(1, (psm == kPsmT8 || psm == kPsmT4) ? bw / 2 : bw);
  const uint32_t cols = std::max(stride, (width + pw - 1) / pw);
  const uint32_t rows = (height + ph - 1) / ph;
  return {bp, bp + rows * cols * 32};
}

// True for the palettised formats (T8, T4 and their high/low variants).
inline bool psm_indexed(uint32_t psm) {
  return psm == kPsmT8 || psm == kPsmT4 || psm == kPsmT8H || psm == kPsmT4HL || psm == kPsmT4HH;
}

// Where palette entry i sits in a CSM1 CLUT: a 16x16 image for 8-bit
// textures, with entries 8-15 and 16-23 of every 32 swapped, or an 8x2 image
// for 4-bit ones.
inline void clut_csm1_position(bool t8, uint32_t i, uint32_t& x, uint32_t& y) {
  if (t8) {
    const uint32_t j = (i & ~0x18u) | ((i & 0x08) << 1) | ((i & 0x10) >> 1);
    x = j & 15;
    y = j >> 4;
  } else {
    x = i & 7;
    y = i >> 3;
  }
}

// Bits per pixel of a format (24-bit formats occupy 32).
int psm_bits(uint32_t psm);
bool psm_valid(uint32_t psm);

class Memory {
 public:
  static constexpr uint32_t kSize = 4u << 20;

  Memory() : bytes_(new uint8_t[kSize]()) {}

  uint8_t* data() { return bytes_.get(); }
  const uint8_t* data() const { return bytes_.get(); }

  // Byte address of 32-bit and 16-bit pixels, and the nibble address of
  // 4-bit pixels (8-bit pixels use the byte address).
  static uint32_t addr32(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t psm = kPsmCt32);
  static uint32_t addr16(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t psm = kPsmCt16);
  static uint32_t addr8(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y);
  static uint32_t nibble4(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y);

  // Reads and writes a pixel's raw value in the given format. Formats that
  // live in part of a 32-bit word (24, 8H, 4HL, 4HH) touch only their bits.
  uint32_t read(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) const;
  void write(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t v);

 private:
  uint32_t r32(uint32_t a) const;
  void w32(uint32_t a, uint32_t v);

  std::unique_ptr<uint8_t[]> bytes_;
};

}  // namespace ballas::gs
