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
//   0x18 start of the static constructor table (absolute address)
//   0x1C end of that table (equal to the start when there are none)
//   0x20 NUL-terminated ASCII name
// The whole file, header included, is loaded at the load address: text starts
// at load + 0x40, data follows text, BSS follows data. The ELF reserves exactly
// header + text + data + BSS for each overlay, which confirms this layout.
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
  uint32_t ctors_start = 0;
  uint32_t ctors_end = 0;
  std::string name;

  uint32_t file_size() const { return kHeaderSize + text_size + data_size; }
  uint32_t mem_size() const { return file_size() + bss_size; }
  uint32_t text_start() const { return load_addr + kHeaderSize; }
  uint32_t text_end() const { return text_start() + text_size; }
  uint32_t ctor_count() const { return (ctors_end - ctors_start) / 4; }
};

bool parse(std::span<const uint8_t> data, Overlay& out, std::string* error = nullptr);

}  // namespace ballas::mwo3
