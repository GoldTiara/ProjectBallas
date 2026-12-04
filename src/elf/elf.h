// SPDX-License-Identifier: GPL-3.0-or-later
//
// Little-endian ELF32 parser for the EE executable and IOP IRX modules.
#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ballas::elf {

constexpr uint16_t kTypeExec = 2;
constexpr uint16_t kTypeIrx = 0xFF80;  // relocatable IOP module
constexpr uint16_t kMachineMips = 8;
constexpr uint32_t kPtLoad = 1;
constexpr uint32_t kShtIopMod = 0x70000080;

struct Segment {
  uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

struct Section {
  std::string name;
  uint32_t type, flags, addr, offset, size, link, info, align, entsize;
};

struct Symbol {
  std::string name;
  uint32_t value, size;
  uint8_t info;
  uint16_t shndx;
};

// .iopmod header of IRX modules.
struct IopModInfo {
  uint32_t module_info, entry, gp, text_size, data_size, bss_size;
  uint16_t version;
  std::string name;
};

struct File {
  uint16_t type = 0, machine = 0;
  uint32_t entry = 0, flags = 0;
  std::vector<Segment> segments;
  std::vector<Section> sections;
  std::vector<Symbol> symbols;
  std::optional<IopModInfo> iopmod;

  const Section* find_section(std::string_view name) const;
};

bool parse(std::span<const uint8_t> data, File& out, std::string* error = nullptr);

// Describes MIPS e_flags, e.g. "mips3, R5900, eabi64".
std::string describe_mips_flags(uint32_t flags);

}  // namespace ballas::elf
