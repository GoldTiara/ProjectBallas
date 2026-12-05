// SPDX-License-Identifier: GPL-3.0-or-later
#include "gs/gs_memory.h"

#include <cstring>

namespace ballas::gs {

namespace {

constexpr uint32_t kMask = Memory::kSize - 1;

// Order of the 32 blocks inside a page, indexed [block row][block column].
constexpr uint8_t kBlock32[4][8] = {
    {0, 1, 4, 5, 16, 17, 20, 21},
    {2, 3, 6, 7, 18, 19, 22, 23},
    {8, 9, 12, 13, 24, 25, 28, 29},
    {10, 11, 14, 15, 26, 27, 30, 31},
};
constexpr uint8_t kBlockZ32[4][8] = {
    {24, 25, 28, 29, 8, 9, 12, 13},
    {26, 27, 30, 31, 10, 11, 14, 15},
    {16, 17, 20, 21, 0, 1, 4, 5},
    {18, 19, 22, 23, 2, 3, 6, 7},
};
constexpr uint8_t kBlock16[8][4] = {
    {0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15},
    {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31},
};
constexpr uint8_t kBlock16S[8][4] = {
    {0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27},
    {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31},
};
constexpr uint8_t kBlockZ16[8][4] = {
    {24, 26, 16, 18}, {25, 27, 17, 19}, {28, 30, 20, 22}, {29, 31, 21, 23},
    {8, 10, 0, 2}, {9, 11, 1, 3}, {12, 14, 4, 6}, {13, 15, 5, 7},
};
constexpr uint8_t kBlockZ16S[8][4] = {
    {24, 26, 8, 10}, {25, 27, 9, 11}, {16, 18, 0, 2}, {17, 19, 1, 3},
    {28, 30, 12, 14}, {29, 31, 13, 15}, {20, 22, 4, 6}, {21, 23, 5, 7},
};

// Word inside a 32-bit column (2 rows of 8 pixels): pixel pairs interleave
// between the two rows.
constexpr uint32_t col_word(uint32_t x, uint32_t row) { return (x >> 1) * 4 + row * 2 + (x & 1); }

// 8- and 4-bit columns hold 4 rows. Rows 2-3 of even columns, and rows 0-1
// of odd columns, have their two groups of 4 pixels swapped.
constexpr uint32_t col_word_packed(uint32_t x, uint32_t row_in_col, uint32_t column) {
  const uint32_t half = row_in_col >> 1;
  const uint32_t swap = (half ^ (column & 1)) ? 4 : 0;
  return col_word((x & 7) ^ swap, row_in_col & 1);
}

}  // namespace

bool psm_valid(uint32_t psm) {
  switch (psm) {
    case kPsmCt32: case kPsmCt24: case kPsmCt16: case kPsmCt16S: case kPsmT8: case kPsmT4:
    case kPsmT8H: case kPsmT4HL: case kPsmT4HH: case kPsmZ32: case kPsmZ24: case kPsmZ16:
    case kPsmZ16S:
      return true;
    default:
      return false;
  }
}

int psm_bits(uint32_t psm) {
  switch (psm) {
    case kPsmCt16: case kPsmCt16S: case kPsmZ16: case kPsmZ16S: return 16;
    case kPsmT8: return 8;
    case kPsmT4: return 4;
    default: return 32;
  }
}

uint32_t Memory::addr32(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t psm) {
  const auto& table = psm >= kPsmZ32 ? kBlockZ32 : kBlock32;
  const uint32_t page = (x >> 6) + (y >> 5) * bw;
  const uint32_t block = bp + page * 32 + table[(y >> 3) & 3][(x >> 3) & 7];
  const uint32_t word = ((y & 7) >> 1) * 16 + col_word(x & 7, y & 1);
  return (block * 256 + word * 4) & kMask;
}

uint32_t Memory::addr16(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t psm) {
  const uint8_t (*table)[4] = kBlock16;
  if (psm == kPsmCt16S) table = kBlock16S;
  else if (psm == kPsmZ16) table = kBlockZ16;
  else if (psm == kPsmZ16S) table = kBlockZ16S;
  const uint32_t page = (x >> 6) + (y >> 6) * bw;
  const uint32_t block = bp + page * 32 + table[(y >> 3) & 7][(x >> 4) & 3];
  const uint32_t xx = x & 15;
  const uint32_t half = ((y & 7) >> 1) * 32 + col_word(xx & 7, y & 1) * 2 + (xx >> 3);
  return (block * 256 + half * 2) & kMask;
}

uint32_t Memory::addr8(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {
  const uint32_t page = (x >> 7) + (y >> 6) * (bw >> 1);
  const uint32_t block = bp + page * 32 + kBlock32[(y >> 4) & 3][(x >> 4) & 7];
  const uint32_t column = (y >> 2) & 3;
  const uint32_t xx = x & 15;
  const uint32_t byte = column * 64 + col_word_packed(xx, y & 3, column) * 4 + ((y & 3) >> 1) + 2 * (xx >> 3);
  return (block * 256 + byte) & kMask;
}

uint32_t Memory::nibble4(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {
  const uint32_t page = (x >> 7) + (y >> 7) * (bw >> 1);
  const uint32_t block = bp + page * 32 + kBlock16[(y >> 4) & 7][(x >> 5) & 3];
  const uint32_t column = (y >> 2) & 3;
  const uint32_t xx = x & 31;
  const uint32_t nib = column * 128 + col_word_packed(xx, y & 3, column) * 8 + ((y & 3) >> 1) + 2 * (xx >> 3);
  return (block * 512 + nib) & (kMask * 2 + 1);
}

uint32_t Memory::r32(uint32_t a) const {
  uint32_t v;
  std::memcpy(&v, bytes_.get() + (a & kMask & ~3u), 4);
  return v;
}

void Memory::w32(uint32_t a, uint32_t v) { std::memcpy(bytes_.get() + (a & kMask & ~3u), &v, 4); }

uint32_t Memory::read(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) const {
  switch (psm) {
    case kPsmCt32: case kPsmZ32: return r32(addr32(bp, bw, x, y, psm));
    case kPsmCt24: case kPsmZ24: return r32(addr32(bp, bw, x, y, psm)) & 0xFFFFFF;
    case kPsmT8H: return r32(addr32(bp, bw, x, y)) >> 24;
    case kPsmT4HL: return (r32(addr32(bp, bw, x, y)) >> 24) & 15;
    case kPsmT4HH: return r32(addr32(bp, bw, x, y)) >> 28;
    case kPsmCt16: case kPsmCt16S: case kPsmZ16: case kPsmZ16S: {
      uint16_t v;
      std::memcpy(&v, bytes_.get() + addr16(bp, bw, x, y, psm), 2);
      return v;
    }
    case kPsmT8: return bytes_[addr8(bp, bw, x, y)];
    case kPsmT4: {
      const uint32_t n = nibble4(bp, bw, x, y);
      return (bytes_[n >> 1] >> ((n & 1) * 4)) & 15;
    }
    default: return 0;
  }
}

void Memory::write(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t v) {
  switch (psm) {
    case kPsmCt32: case kPsmZ32: w32(addr32(bp, bw, x, y, psm), v); return;
    case kPsmCt24: case kPsmZ24: {
      const uint32_t a = addr32(bp, bw, x, y, psm);
      w32(a, (r32(a) & 0xFF000000u) | (v & 0xFFFFFF));
      return;
    }
    case kPsmT8H: {
      const uint32_t a = addr32(bp, bw, x, y);
      w32(a, (r32(a) & 0x00FFFFFFu) | (v << 24));
      return;
    }
    case kPsmT4HL: case kPsmT4HH: {
      const uint32_t a = addr32(bp, bw, x, y);
      const uint32_t shift = psm == kPsmT4HL ? 24 : 28;
      w32(a, (r32(a) & ~(15u << shift)) | ((v & 15) << shift));
      return;
    }
    case kPsmCt16: case kPsmCt16S: case kPsmZ16: case kPsmZ16S: {
      const uint16_t h = uint16_t(v);
      std::memcpy(bytes_.get() + addr16(bp, bw, x, y, psm), &h, 2);
      return;
    }
    case kPsmT8: bytes_[addr8(bp, bw, x, y)] = uint8_t(v); return;
    case kPsmT4: {
      const uint32_t n = nibble4(bp, bw, x, y);
      uint8_t& b = bytes_[n >> 1];
      const uint32_t shift = (n & 1) * 4;
      b = uint8_t((b & ~(15u << shift)) | ((v & 15) << shift));
      return;
    }
    default: return;
  }
}

}  // namespace ballas::gs
