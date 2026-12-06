// SPDX-License-Identifier: GPL-3.0-or-later
//
// GS local memory addressing, shared by the GS compute shaders. A port of
// src/gs/gs_memory.cpp: keep the two in step.
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

layout(std430, set = 0, binding = 0) buffer Vram { uint vram[]; };  // 4 MB

const uint kMask = (4u << 20) - 1u;

const uint PSMCT32 = 0x00u, PSMCT24 = 0x01u, PSMCT16 = 0x02u, PSMCT16S = 0x0Au;
const uint PSMT8 = 0x13u, PSMT4 = 0x14u, PSMT8H = 0x1Bu, PSMT4HL = 0x24u, PSMT4HH = 0x2Cu;
const uint PSMZ32 = 0x30u, PSMZ24 = 0x31u, PSMZ16 = 0x32u, PSMZ16S = 0x3Au;

const uint kBlock32[32] = uint[](0, 1, 4, 5, 16, 17, 20, 21, 2, 3, 6, 7, 18, 19, 22, 23,
                                 8, 9, 12, 13, 24, 25, 28, 29, 10, 11, 14, 15, 26, 27, 30, 31);
const uint kBlockZ32[32] = uint[](24, 25, 28, 29, 8, 9, 12, 13, 26, 27, 30, 31, 10, 11, 14, 15,
                                  16, 17, 20, 21, 0, 1, 4, 5, 18, 19, 22, 23, 2, 3, 6, 7);
const uint kBlock16[32] = uint[](0, 2, 8, 10, 1, 3, 9, 11, 4, 6, 12, 14, 5, 7, 13, 15,
                                 16, 18, 24, 26, 17, 19, 25, 27, 20, 22, 28, 30, 21, 23, 29, 31);
const uint kBlock16S[32] = uint[](0, 2, 16, 18, 1, 3, 17, 19, 8, 10, 24, 26, 9, 11, 25, 27,
                                  4, 6, 20, 22, 5, 7, 21, 23, 12, 14, 28, 30, 13, 15, 29, 31);
const uint kBlockZ16[32] = uint[](24, 26, 16, 18, 25, 27, 17, 19, 28, 30, 20, 22, 29, 31, 21, 23,
                                  8, 10, 0, 2, 9, 11, 1, 3, 12, 14, 4, 6, 13, 15, 5, 7);
const uint kBlockZ16S[32] = uint[](24, 26, 8, 10, 25, 27, 9, 11, 16, 18, 0, 2, 17, 19, 1, 3,
                                   28, 30, 12, 14, 29, 31, 13, 15, 20, 22, 4, 6, 21, 23, 5, 7);

uint bits(uint64_t v, int lo, int n) { return uint((v >> lo) & ((uint64_t(1) << n) - 1ul)); }

uint col_word(uint x, uint row) { return (x >> 1) * 4u + row * 2u + (x & 1u); }

uint col_word_packed(uint x, uint row_in_col, uint column) {
  uint half_ = row_in_col >> 1;
  uint swp = ((half_ ^ (column & 1u)) != 0u) ? 4u : 0u;
  return col_word((x & 7u) ^ swp, row_in_col & 1u);
}

uint addr32(uint bp, uint bw, uint x, uint y, uint psm) {
  uint page = (x >> 6) + (y >> 5) * bw;
  uint i = ((y >> 3) & 3u) * 8u + ((x >> 3) & 7u);
  uint block = bp + page * 32u + (psm >= PSMZ32 ? kBlockZ32[i] : kBlock32[i]);
  uint word = ((y & 7u) >> 1) * 16u + col_word(x & 7u, y & 1u);
  return (block * 256u + word * 4u) & kMask;
}

uint addr16(uint bp, uint bw, uint x, uint y, uint psm) {
  uint page = (x >> 6) + (y >> 6) * bw;
  uint i = ((y >> 3) & 7u) * 4u + ((x >> 4) & 3u);
  uint t = psm == PSMCT16S ? kBlock16S[i] : psm == PSMZ16 ? kBlockZ16[i] : psm == PSMZ16S ? kBlockZ16S[i] : kBlock16[i];
  uint block = bp + page * 32u + t;
  uint xx = x & 15u;
  uint h = ((y & 7u) >> 1) * 32u + col_word(xx & 7u, y & 1u) * 2u + (xx >> 3);
  return (block * 256u + h * 2u) & kMask;
}

uint addr8(uint bp, uint bw, uint x, uint y) {
  uint page = (x >> 7) + (y >> 6) * (bw >> 1);
  uint block = bp + page * 32u + kBlock32[((y >> 4) & 3u) * 8u + ((x >> 4) & 7u)];
  uint column = (y >> 2) & 3u;
  uint xx = x & 15u;
  uint b = column * 64u + col_word_packed(xx, y & 3u, column) * 4u + ((y & 3u) >> 1) + 2u * (xx >> 3);
  return (block * 256u + b) & kMask;
}

uint nibble4(uint bp, uint bw, uint x, uint y) {
  uint page = (x >> 7) + (y >> 7) * (bw >> 1);
  uint block = bp + page * 32u + kBlock16[((y >> 4) & 7u) * 4u + ((x >> 5) & 3u)];
  uint column = (y >> 2) & 3u;
  uint xx = x & 31u;
  uint n = column * 128u + col_word_packed(xx, y & 3u, column) * 8u + ((y & 3u) >> 1) + 2u * (xx >> 3);
  return (block * 512u + n) & (kMask * 2u + 1u);
}

uint r32(uint a) { return vram[(a & kMask) >> 2]; }

// Replaces the bits of `mask` in the word at byte address a. Atomic because
// 16-, 8- and 4-bit pixels written by different invocations share words.
void wmask(uint a, uint mask, uint v) {
  uint i = (a & kMask) >> 2;
  atomicAnd(vram[i], ~mask);
  atomicOr(vram[i], v & mask);
}

// Reads a pixel of any format through READ(byte address), so a shader can
// read textures from a copy of memory with the same code.
#define DEFINE_MEM_READ(NAME, READ) \
uint NAME(uint psm, uint bp, uint bw, uint x, uint y) { \
  switch (psm) { \
    case PSMCT32: case PSMZ32: return READ(addr32(bp, bw, x, y, psm)); \
    case PSMCT24: case PSMZ24: return READ(addr32(bp, bw, x, y, psm)) & 0xFFFFFFu; \
    case PSMT8H: return READ(addr32(bp, bw, x, y, PSMCT32)) >> 24; \
    case PSMT4HL: return (READ(addr32(bp, bw, x, y, PSMCT32)) >> 24) & 15u; \
    case PSMT4HH: return READ(addr32(bp, bw, x, y, PSMCT32)) >> 28; \
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: { \
      uint a = addr16(bp, bw, x, y, psm); \
      return (READ(a) >> ((a & 2u) * 8u)) & 0xFFFFu; \
    } \
    case PSMT8: { \
      uint a = addr8(bp, bw, x, y); \
      return (READ(a) >> ((a & 3u) * 8u)) & 0xFFu; \
    } \
    case PSMT4: { \
      uint n = nibble4(bp, bw, x, y); \
      return (READ(n >> 1) >> ((n & 7u) * 4u)) & 15u; \
    } \
    default: return 0u; \
  } \
}
DEFINE_MEM_READ(mem_read, r32)

void mem_write(uint psm, uint bp, uint bw, uint x, uint y, uint v) {
  switch (psm) {
    case PSMCT32: case PSMZ32: vram[addr32(bp, bw, x, y, psm) >> 2] = v; return;
    case PSMCT24: case PSMZ24: wmask(addr32(bp, bw, x, y, psm), 0xFFFFFFu, v); return;
    case PSMT8H: wmask(addr32(bp, bw, x, y, PSMCT32), 0xFF000000u, v << 24); return;
    case PSMT4HL: wmask(addr32(bp, bw, x, y, PSMCT32), 0x0F000000u, v << 24); return;
    case PSMT4HH: wmask(addr32(bp, bw, x, y, PSMCT32), 0xF0000000u, v << 28); return;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: {
      uint a = addr16(bp, bw, x, y, psm);
      uint sh = (a & 2u) * 8u;
      wmask(a, 0xFFFFu << sh, v << sh);
      return;
    }
    case PSMT8: {
      uint a = addr8(bp, bw, x, y);
      uint sh = (a & 3u) * 8u;
      wmask(a, 0xFFu << sh, v << sh);
      return;
    }
    case PSMT4: {
      uint n = nibble4(bp, bw, x, y);
      uint sh = (n & 7u) * 4u;
      wmask(n >> 1, 15u << sh, v << sh);
      return;
    }
    default: return;
  }
}
