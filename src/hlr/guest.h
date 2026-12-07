// SPDX-License-Identifier: GPL-3.0-or-later
//
// Read-only view of the game's main memory for the high-level renderer: the
// live RDRAM while the game runs, or a ram.bin from --trace-frame in tools.
// Reads outside RDRAM fail instead of wrapping, so a bad pointer in a
// structure shows up as an error rather than as garbage.
#pragma once
#include <cstdint>
#include <cstring>

namespace ballas::hlr {

class Guest {
 public:
  Guest(const uint8_t* ram, uint32_t size) : ram_(ram), size_(size) {}

  // Physical RDRAM offset of a guest address (KSEG0/1 and the uncached
  // mirrors fold onto it), or ~0 when the address is not RDRAM.
  uint32_t phys(uint32_t addr) const {
    const uint32_t seg = addr >> 28;
    if (seg != 0 && seg != 2 && seg != 3 && seg != 8 && seg != 0xA) return ~0u;
    const uint32_t p = addr & 0x0FFFFFFF;
    return p < size_ ? p : ~0u;
  }
  bool valid(uint32_t addr, uint32_t bytes) const {
    const uint32_t p = phys(addr);
    return p != ~0u && bytes <= size_ - p;
  }
  const uint8_t* ptr(uint32_t addr, uint32_t bytes) const {
    return valid(addr, bytes) ? ram_ + phys(addr) : nullptr;
  }

  template <typename T>
  bool read(uint32_t addr, T& out) const {
    const uint8_t* p = ptr(addr, sizeof(T));
    if (!p) return false;
    std::memcpy(&out, p, sizeof(T));
    return true;
  }
  // Reads that return 0 when out of range (for walking structures whose
  // pointers are checked separately).
  uint32_t u32(uint32_t addr) const {
    uint32_t v = 0;
    read(addr, v);
    return v;
  }
  uint8_t u8(uint32_t addr) const {
    uint8_t v = 0;
    read(addr, v);
    return v;
  }
  float f32(uint32_t addr) const {
    float v = 0;
    read(addr, v);
    return v;
  }

 private:
  const uint8_t* ram_;
  uint32_t size_;
};

}  // namespace ballas::hlr
