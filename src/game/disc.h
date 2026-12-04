// SPDX-License-Identifier: GPL-3.0-or-later
//
// Loads what the analysis and recompiler need from the user's disc: the boot
// executable and the MWo3 overlays, as in-memory code modules.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "elf/elf.h"
#include "elf/mwo3.h"
#include "iso/iso9660.h"

namespace ballas::game {

// A loadable code module: the main executable or one overlay. Overlays share
// the same load address, so a module is identified by (overlay_id, address).
struct Module {
  std::string name;
  uint32_t overlay_id = 0;   // 0 = main executable
  uint32_t base = 0;         // load address
  uint32_t code_start = 0;   // start of the region that may contain code
  uint32_t code_end = 0;     // end of that region
  uint32_t mem_size = 0;     // including BSS
  std::vector<uint8_t> bytes;  // file-backed contents (no BSS)

  bool contains(uint32_t addr) const { return addr >= base && addr < base + bytes.size(); }
  uint32_t word(uint32_t addr) const;  // addr must satisfy contains(addr)
  uint32_t end() const { return base + uint32_t(bytes.size()); }
};

struct Disc {
  iso::Image image;
  std::map<std::string, std::string> system_cnf;
  std::string boot_path;
  std::vector<uint8_t> elf_bytes;
  elf::File elf;
  std::string elf_sha1;
};

bool load_disc(const std::string& iso_path, Disc& out, std::string* error);

// Main executable as a module (first PT_LOAD segment with file contents).
bool load_main_module(const Disc& d, Module& out, std::string* error);

// All root-level .NM overlays, sorted by overlay id.
bool load_overlay_modules(const Disc& d, std::vector<Module>& out, std::vector<mwo3::Overlay>* meta,
                          std::string* error);

std::map<std::string, std::string> parse_system_cnf(const std::vector<uint8_t>& data);

}  // namespace ballas::game
