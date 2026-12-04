// SPDX-License-Identifier: GPL-3.0-or-later
#include "common/file.h"

#include <utility>

#if defined(_WIN32)
#define BALLAS_FSEEK _fseeki64
#define BALLAS_FTELL _ftelli64
#else
#define BALLAS_FSEEK fseeko
#define BALLAS_FTELL ftello
#endif

namespace ballas {

ReadOnlyFile::~ReadOnlyFile() {
  if (fp_) std::fclose(fp_);
}

ReadOnlyFile::ReadOnlyFile(ReadOnlyFile&& o) noexcept
    : fp_(std::exchange(o.fp_, nullptr)), size_(std::exchange(o.size_, 0)) {}

ReadOnlyFile& ReadOnlyFile::operator=(ReadOnlyFile&& o) noexcept {
  if (this != &o) {
    if (fp_) std::fclose(fp_);
    fp_ = std::exchange(o.fp_, nullptr);
    size_ = std::exchange(o.size_, 0);
  }
  return *this;
}

bool ReadOnlyFile::open(const std::string& path) {
  if (fp_) std::fclose(fp_);
  fp_ = std::fopen(path.c_str(), "rb");
  if (!fp_) return false;
  if (BALLAS_FSEEK(fp_, 0, SEEK_END) != 0) return false;
  size_ = static_cast<uint64_t>(BALLAS_FTELL(fp_));
  return true;
}

bool ReadOnlyFile::read(uint64_t offset, std::span<uint8_t> out) const {
  if (!fp_ || offset > size_ || out.size() > size_ - offset) return false;
  if (BALLAS_FSEEK(fp_, static_cast<int64_t>(offset), SEEK_SET) != 0) return false;
  return std::fread(out.data(), 1, out.size(), fp_) == out.size();
}

bool read_whole_file(const std::string& path, std::vector<uint8_t>& out) {
  ReadOnlyFile f;
  if (!f.open(path)) return false;
  out.resize(static_cast<size_t>(f.size()));
  return f.read(0, out);
}

}  // namespace ballas
