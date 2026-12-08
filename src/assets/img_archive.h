// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reads the game's IMG archives (version 2, as on the PS2 and PC releases of
// San Andreas): "VER2", an entry count, then 32-byte entries (offset and
// size in 2048-byte sectors, the size as two 16-bit halves of which the
// game uses the larger, and a 24-byte name), then the files.
#pragma once
#include <cstdint>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace ballas::assets {

class ImgArchive {
 public:
  struct Entry {
    uint32_t offset = 0;  // sectors
    uint32_t size = 0;    // sectors
    std::string name;     // as stored
  };
  static constexpr uint32_t kSector = 2048;

  // Opens the archive at path and reads its directory; false if it is not a
  // version 2 archive.
  bool open(const std::string& path);
  // Reads the directory from the first bytes of an archive (for tests).
  static bool parse_directory(std::span<const uint8_t> data, std::vector<Entry>& out);

  const std::vector<Entry>& entries() const { return entries_; }
  // Reads one entry's bytes.
  bool read(const Entry& e, std::vector<uint8_t>& out);

 private:
  std::ifstream file_;
  std::vector<Entry> entries_;
};

}  // namespace ballas::assets
