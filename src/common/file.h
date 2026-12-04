// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

namespace ballas {

// Read-only random-access file. Never opened for writing:
// the user's ISO must not be modified.
class ReadOnlyFile {
 public:
  ReadOnlyFile() = default;
  ~ReadOnlyFile();
  ReadOnlyFile(const ReadOnlyFile&) = delete;
  ReadOnlyFile& operator=(const ReadOnlyFile&) = delete;
  ReadOnlyFile(ReadOnlyFile&& o) noexcept;
  ReadOnlyFile& operator=(ReadOnlyFile&& o) noexcept;

  bool open(const std::string& path);
  bool is_open() const { return fp_ != nullptr; }
  uint64_t size() const { return size_; }

  // Reads exactly out.size() bytes at offset. Returns false on short data.
  bool read(uint64_t offset, std::span<uint8_t> out) const;

 private:
  std::FILE* fp_ = nullptr;
  uint64_t size_ = 0;
};

// Reads a whole host file (for small files, e.g. tests).
bool read_whole_file(const std::string& path, std::vector<uint8_t>& out);

}  // namespace ballas
