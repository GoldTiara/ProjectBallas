// SPDX-License-Identifier: GPL-3.0-or-later
#include "iso/iso9660.h"

#include <algorithm>
#include <cctype>

#include "common/bytes.h"

namespace ballas::iso {

namespace {

bool parse_record(const uint8_t* r, size_t avail, Entry& e, bool& is_self_or_parent) {
  const uint8_t len = r[0];
  if (len < 34 || len > avail) return false;
  e.lba = rd32le(r + 2);
  e.size = rd32le(r + 10);
  e.is_dir = (r[25] & 0x02) != 0;
  const uint8_t name_len = r[32];
  if (33u + name_len > len) return false;
  is_self_or_parent = (name_len == 1 && (r[33] == 0 || r[33] == 1));
  std::string name(reinterpret_cast<const char*>(r + 33), name_len);
  if (auto semi = name.find(';'); semi != std::string::npos) name.resize(semi);
  if (!name.empty() && name.back() == '.') name.pop_back();  // "FILE." with no extension
  e.name = std::move(name);
  return true;
}

bool iequals(std::string_view a, std::string_view b) {
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
           return std::toupper(static_cast<unsigned char>(x)) ==
                  std::toupper(static_cast<unsigned char>(y));
         });
}

}  // namespace

std::string normalize_ps2_path(std::string_view path) {
  if (auto colon = path.find(':'); colon != std::string_view::npos) path.remove_prefix(colon + 1);
  std::string out(path);
  std::replace(out.begin(), out.end(), '\\', '/');
  if (auto semi = out.find(';'); semi != std::string::npos) out.resize(semi);
  while (!out.empty() && out.front() == '/') out.erase(out.begin());
  return out;
}

bool Image::open(const std::string& path, std::string* error) {
  auto fail = [&](const char* msg) {
    if (error) *error = msg;
    return false;
  };
  if (!file_.open(path)) return fail("could not open file");

  // Look for the Primary Volume Descriptor starting at sector 16.
  uint8_t pvd[kSectorSize];
  bool found = false;
  for (uint32_t s = 16; s < 64; ++s) {
    if (!file_.read(uint64_t(s) * kSectorSize, pvd)) return fail("truncated image");
    if (std::memcmp(pvd + 1, "CD001", 5) != 0) return fail("not an ISO 9660 image");
    if (pvd[0] == 1) { found = true; break; }
    if (pvd[0] == 255) break;  // terminator
  }
  if (!found) return fail("Primary Volume Descriptor not found");

  vol_.system_id = fixed_str(pvd + 8, 32);
  vol_.volume_id = fixed_str(pvd + 40, 32);
  vol_.volume_blocks = rd32le(pvd + 80);
  vol_.block_size = rd16le(pvd + 128);
  vol_.volume_set_id = fixed_str(pvd + 190, 128);
  vol_.publisher = fixed_str(pvd + 318, 128);
  vol_.preparer = fixed_str(pvd + 446, 128);
  vol_.application = fixed_str(pvd + 574, 128);
  const char* d = reinterpret_cast<const char*>(pvd + 813);
  vol_.creation_date = std::string(d, 4) + "-" + std::string(d + 4, 2) + "-" + std::string(d + 6, 2) +
                       " " + std::string(d + 8, 2) + ":" + std::string(d + 10, 2) + ":" +
                       std::string(d + 12, 2);
  if (vol_.block_size != kSectorSize) return fail("block size is not 2048");

  bool dot = false;
  if (!parse_record(pvd + 156, 34, root_, dot)) return fail("invalid root record");
  root_.name.clear();
  root_.is_dir = true;
  return true;
}

bool Image::read_sectors(uint32_t lba, uint32_t count, std::span<uint8_t> out) const {
  if (out.size() < uint64_t(count) * kSectorSize) return false;
  return file_.read(uint64_t(lba) * kSectorSize, out.first(size_t(count) * kSectorSize));
}

bool Image::read(const Entry& e, uint64_t offset, std::span<uint8_t> out) const {
  if (offset > e.size || out.size() > e.size - offset) return false;
  return file_.read(uint64_t(e.lba) * kSectorSize + offset, out);
}

bool Image::read_file(const Entry& e, std::vector<uint8_t>& out) const {
  out.resize(e.size);
  return read(e, 0, out);
}

bool Image::list(const Entry& dir, std::vector<Entry>& out) const {
  out.clear();
  if (!dir.is_dir) return false;
  std::vector<uint8_t> data(dir.size);
  if (!read(dir, 0, data)) return false;

  size_t pos = 0;
  while (pos < data.size()) {
    const uint8_t len = data[pos];
    if (len == 0) {
      // Records never cross a sector boundary: skip to the next sector.
      pos = (pos / kSectorSize + 1) * kSectorSize;
      continue;
    }
    Entry e;
    bool self_or_parent = false;
    if (!parse_record(&data[pos], data.size() - pos, e, self_or_parent)) return false;
    if (!self_or_parent) out.push_back(std::move(e));
    pos += len;
  }
  return true;
}

std::optional<Entry> Image::find(std::string_view raw_path) const {
  const std::string path = normalize_ps2_path(raw_path);
  Entry cur = root_;
  size_t start = 0;
  std::vector<Entry> children;
  while (start < path.size()) {
    size_t slash = path.find('/', start);
    std::string_view part =
        std::string_view(path).substr(start, slash == std::string::npos ? std::string::npos : slash - start);
    start = slash == std::string::npos ? path.size() : slash + 1;
    if (part.empty()) continue;
    if (!list(cur, children)) return std::nullopt;
    auto it = std::find_if(children.begin(), children.end(),
                           [&](const Entry& c) { return iequals(c.name, part); });
    if (it == children.end()) return std::nullopt;
    cur = *it;
  }
  return cur;
}

void Image::walk_dir(const Entry& dir, const std::string& prefix,
                     const std::function<void(const std::string&, const Entry&)>& fn, int depth) const {
  if (depth > 32) return;  // guard against malformed images
  std::vector<Entry> children;
  if (!list(dir, children)) return;
  for (const Entry& c : children) {
    std::string p = prefix.empty() ? c.name : prefix + "/" + c.name;
    fn(p, c);
    if (c.is_dir) walk_dir(c, p, fn, depth + 1);
  }
}

void Image::walk(const std::function<void(const std::string&, const Entry&)>& fn) const {
  walk_dir(root_, "", fn, 0);
}

}  // namespace ballas::iso
