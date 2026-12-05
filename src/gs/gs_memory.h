// SPDX-License-Identifier: GPL-3.0-or-later
//
// GS local memory: 4 MB organised in 8 KB pages of 32 blocks of 256 bytes,
// each block split in 4 columns of 64 bytes. Every pixel format (PSM) maps
// (x, y) to an address through its own page size, block order and column
// layout ("swizzle"). Buffers are addressed by a base pointer in blocks
// (256 bytes) and a width in units of 64 pixels.
#pragma once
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
