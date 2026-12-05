// SPDX-License-Identifier: GPL-3.0-or-later
//
// EE memory access used by both the interpreter and generated code.
//
// Address map (games run with the kernel's default TLB setup):
//   0x00000000-0x01FFFFFF  RDRAM (32 MB), also mirrored at 0x2xxxxxxx
//                          (uncached), 0x3xxxxxxx (uncached accelerated),
//                          0x8xxxxxxx (kseg0) and 0xAxxxxxxx (kseg1)
//   0x70000000-0x70003FFF  scratchpad (16 KB)
//   everything else        hardware registers / BIOS, through Hooks
#pragma once
#include <cstdint>
#include <cstring>

#include "runtime/context.h"

namespace ballas::mem {

// Physical address of a virtual one. The 0x2/0x3 segments are RDRAM mirrors
// (uncached and uncached accelerated): masking 0x3xxxxxxx with 0x1FFFFFFF
// alone would land in the hardware register range.
inline uint32_t phys_addr(uint32_t addr) {
  return (addr >> 28) == 3 ? addr & 0x0FFFFFFFu : addr & 0x1FFFFFFFu;
}

// Returns a host pointer for a fast-path access, or nullptr for MMIO.
inline uint8_t* host_ptr(Context& c, uint32_t addr) {
  if ((addr & 0xFFFFC000u) == 0x70000000u) return c.scratch + (addr & (kScratchSize - 1));
  const uint32_t phys = phys_addr(addr);
  if (phys < kRdramSize) return c.rdram + phys;
  return nullptr;
}

template <typename T>
inline T read(Context& c, uint32_t addr) {
  if (uint8_t* p = host_ptr(c, addr)) {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
  }
  return static_cast<T>(c.hooks->mmio_read(c, phys_addr(addr), int(sizeof(T))));
}

template <typename T>
inline void write(Context& c, uint32_t addr, T v) {
  if (uint8_t* p = host_ptr(c, addr)) {
    std::memcpy(p, &v, sizeof(T));
    return;
  }
  c.hooks->mmio_write(c, phys_addr(addr), static_cast<uint64_t>(v), int(sizeof(T)));
}

inline void read128(Context& c, uint32_t addr, Reg128& out) {
  addr &= ~15u;
  if (uint8_t* p = host_ptr(c, addr)) {
    std::memcpy(&out, p, 16);
    return;
  }
  c.hooks->mmio_read128(c, phys_addr(addr), out);
}

inline void write128(Context& c, uint32_t addr, const Reg128& v) {
  addr &= ~15u;
  if (uint8_t* p = host_ptr(c, addr)) {
    std::memcpy(p, &v, 16);
    return;
  }
  c.hooks->mmio_write128(c, phys_addr(addr), v);
}

}  // namespace ballas::mem
