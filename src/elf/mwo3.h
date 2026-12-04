// SPDX-License-Identifier: GPL-3.0-or-later
//
// GTA SA ".NM" overlays (Metrowerks CodeWarrior "MWo3" format).
//
// Layout observed on SLUS-20946 v3.00 (0x40-byte header):
//   0x00 "MWo3"
//   0x04 overlay id (1..8; ELF program header [id] reserves its memory)
//   0x08 load address (0x0088E400 for all of them)
//   0x0C text size
//   0x10 initialized data size
//   0x14 BSS size
//   0x18 pointer A (probably start of the static constructor table)
//   0x1C pointer B (probably end of that table)
//   0x20 NUL-terminated ASCII name
// The body (text + data) follows the header and is copied to the load
// address. Pointers A/B are not confirmed yet.
#pragma once
#include <cstdint>
#include <span>
#include <string>

namespace ballas::mwo3 {

constexpr uint32_t kHeaderSize = 0x40;

struct Overlay {
  uint32_t id = 0;
  uint32_t load_addr = 0;
  uint32_t text_size = 0;
  uint32_t data_size = 0;
  uint32_t bss_size = 0;
  uint32_t ptr_a = 0;
  uint32_t ptr_b = 0;
  std::string name;

  uint32_t body_offset() const { return kHeaderSize; }
  uint32_t body_size() const { return text_size + data_size; }
  uint32_t mem_size() const { return text_size + data_size + bss_size; }
  uint32_t text_end() const { return load_addr + text_size; }
};

bool parse(std::span<const uint8_t> data, Overlay& out, std::string* error = nullptr);

}  // namespace ballas::mwo3
