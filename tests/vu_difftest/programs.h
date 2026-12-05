// SPDX-License-Identifier: GPL-3.0-or-later
//
// Random VU1 microprograms for the compiled-program differential test. The
// generator (gen.cpp) and the test (vu_difftest.cpp) build the same programs
// from the same seed.
#pragma once
#include <bit>
#include <cstdint>
#include <cstring>
#include <random>

#include "r5900/disasm.h"

namespace vu_difftest {

constexpr int kPrograms = 300;
constexpr uint32_t kMicroSize = 16384;

// Fills micro with program number `index`. Returns the number of pairs.
inline int make_program(int index, uint8_t* micro) {
  std::mt19937 rng(0x5eed0000u + uint32_t(index));
  auto rnd = [&](uint32_t n) { return uint32_t(rng() % n); };
  const uint32_t kExt[] = {0x30, 0x31, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3C, 0x3D, 0x3E, 0x3F, 0x40,
                           0x41, 0x42, 0x43, 0x64, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x78, 0x79, 0x7A,
                           0x7C, 0x7D, 0x7E, 0x68, 0x69, 0x7B};
  auto random_upper = [&]() {
    for (;;) {
      uint32_t w = rng() & 0x01FFFFFFu;
      if ((w & 0x3F) >= 0x30 && (w & 0x3F) < 0x3C) continue;  // lower-only macro forms
      if ((w & 0x3F) >= 0x3C && (((w & 3) | ((w >> 4) & 0x7C)) >= 0x30)) continue;
      const auto in = ballas::r5900::decode(0x4A000000u | w, 0);
      if (in.op == ballas::r5900::Op::INVALID) continue;
      if (rnd(8) == 0) w = 0x2FF;         // NOP
      if (rnd(6) == 0) w |= 0x80000000u;  // I bit
      return w;
    }
  };
  auto random_lower = [&]() -> uint32_t {
    const uint32_t dest = rnd(16) << 21, t = rnd(32) << 16, f = rnd(32) << 11;
    switch (rnd(9)) {
      case 0: return 0x8000033Cu;
      case 1: { const uint32_t ops[] = {0x00, 0x01, 0x04, 0x05}; return (ops[rnd(4)] << 25) | dest | t | f | rnd(2048); }
      case 2: return ((0x08 + rnd(2)) << 25) | t | f | rnd(1u << 15);
      case 3: { const uint32_t ops[] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x1A, 0x1B, 0x1C};
                return (ops[rnd(12)] << 25) | (rng() & 0x01FFFFFFu); }
      case 4: { const uint32_t fn[] = {0x30, 0x31, 0x32, 0x34, 0x35};
                return 0x80000000u | t | f | (rnd(16) << 6) | fn[rnd(5)]; }
      default: {
        const uint32_t ext = kExt[rnd(sizeof kExt / 4)];
        return 0x80000000u | dest | t | f | ((ext >> 2) << 6) | 0x3C | (ext & 3);
      }
    }
  };
  std::memset(micro, 0, kMicroSize);
  const uint32_t nop[2] = {0x8000033Cu, 0x2FF};
  for (uint32_t pc = 0; pc < kMicroSize; pc += 8) std::memcpy(micro + pc, nop, 8);
  const int n = 4 + int(rnd(60));
  bool prev_branch = false;
  for (int i = 0; i < n; ++i) {
    uint32_t up = random_upper();
    if (i == n - 1) up |= 0x40000000u;  // E
    uint32_t lo;
    bool branch = false;
    if (up & 0x80000000u) {
      lo = std::bit_cast<uint32_t>(float(int(rnd(200)) - 100) / 8);
    } else if (!prev_branch && i + 2 < n - 1 && rnd(5) == 0) {
      // A forward branch that lands on or before the E pair.
      const uint32_t ops[] = {0x20, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F};
      const uint32_t target = uint32_t(i + 2) + rnd(uint32_t(n - 1 - (i + 2)) + 1);
      const uint32_t off = (target - uint32_t(i) - 1) & 0x7FF;
      lo = (ops[rnd(7)] << 25) | (rnd(16) << 16) | (rnd(16) << 11) | off;
      branch = true;
    } else {
      lo = random_lower();
    }
    prev_branch = branch;
    std::memcpy(micro + i * 8, &lo, 4);
    std::memcpy(micro + i * 8 + 4, &up, 4);
  }
  return n;
}

}  // namespace vu_difftest
