// SPDX-License-Identifier: GPL-3.0-or-later
#include "assets/img_archive.h"

#include <algorithm>
#include <cstring>

namespace ballas::assets {

namespace {
uint32_t u32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint16_t u16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
}  // namespace

bool ImgArchive::parse_directory(std::span<const uint8_t> d, std::vector<Entry>& out) {
  out.clear();
  if (d.size() < 8 || std::memcmp(d.data(), "VER2", 4) != 0) return false;
  const uint32_t count = u32(d.data() + 4);
  if (count > (d.size() - 8) / 32) return false;
  out.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t* p = d.data() + 8 + i * 32;
    Entry e;
    e.offset = u32(p);
    e.size = std::max<uint32_t>(u16(p + 4), u16(p + 6));
    const char* name = reinterpret_cast<const char*>(p + 8);
    e.name.assign(name, strnlen(name, 24));
    out.push_back(std::move(e));
  }
  return true;
}

bool ImgArchive::open(const std::string& path) {
  file_ = std::ifstream(path, std::ios::binary);
  if (!file_) return false;
  uint8_t head[8] = {};
  if (!file_.read(reinterpret_cast<char*>(head), 8) || std::memcmp(head, "VER2", 4) != 0) return false;
  const uint32_t count = u32(head + 4);
  if (count > 1u << 20) return false;
  std::vector<uint8_t> dir(8 + size_t(count) * 32);
  std::memcpy(dir.data(), head, 8);
  if (!file_.read(reinterpret_cast<char*>(dir.data() + 8), std::streamsize(dir.size() - 8))) return false;
  return parse_directory(dir, entries_);
}

bool ImgArchive::read(const Entry& e, std::vector<uint8_t>& out) {
  out.resize(size_t(e.size) * kSector);
  file_.clear();
  file_.seekg(std::streamoff(e.offset) * kSector);
  return bool(file_.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size())));
}

}  // namespace ballas::assets
