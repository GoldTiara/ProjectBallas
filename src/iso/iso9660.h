// SPDX-License-Identifier: GPL-3.0-or-later
//
// Read-only ISO 9660 image reader. PS2 DVDs are "UDF bridge" discs: ISO 9660
// and UDF describe the same files, and ISO 9660 covers everything the game uses.
// Nothing is extracted to disk: files are read straight from the user's ISO.
#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/file.h"

namespace ballas::iso {

constexpr uint32_t kSectorSize = 2048;

struct Entry {
  std::string name;  // without the ";1" suffix
  uint32_t lba = 0;
  uint32_t size = 0;
  bool is_dir = false;
};

struct VolumeInfo {
  std::string system_id;
  std::string volume_id;
  std::string volume_set_id;
  std::string publisher;
  std::string preparer;
  std::string application;
  std::string creation_date;  // "YYYY-MM-DD HH:MM:SS"
  uint32_t volume_blocks = 0;
  uint16_t block_size = 0;
};

class Image {
 public:
  bool open(const std::string& path, std::string* error = nullptr);

  const VolumeInfo& volume() const { return vol_; }
  const Entry& root() const { return root_; }
  uint64_t image_size() const { return file_.size(); }

  // Lists a directory, skipping "." and "..".
  bool list(const Entry& dir, std::vector<Entry>& out) const;

  // Looks up a path such as "SYSTEM/CDSTREAM.IRX" or "cdrom0:\\SLUS_209.46;1".
  // Matching is case-insensitive, like on the PS2.
  std::optional<Entry> find(std::string_view path) const;

  // Walks the whole tree in pre-order. Paths use '/' as separator.
  void walk(const std::function<void(const std::string& path, const Entry&)>& fn) const;

  bool read(const Entry& e, uint64_t offset, std::span<uint8_t> out) const;
  bool read_file(const Entry& e, std::vector<uint8_t>& out) const;
  bool read_sectors(uint32_t lba, uint32_t count, std::span<uint8_t> out) const;

 private:
  void walk_dir(const Entry& dir, const std::string& prefix,
                const std::function<void(const std::string&, const Entry&)>& fn, int depth) const;

  ReadOnlyFile file_;
  VolumeInfo vol_;
  Entry root_;
};

// Normalizes a PS2 path ("cdrom0:\\SLUS_209.46;1") to "SLUS_209.46".
std::string normalize_ps2_path(std::string_view path);

}  // namespace ballas::iso
