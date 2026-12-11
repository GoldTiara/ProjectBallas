// SPDX-License-Identifier: GPL-3.0-or-later
#include "iop/memcard.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <set>
#include <system_error>

#include "runtime/memory.h"

namespace ballas::iop {

namespace fs = std::filesystem;
using Call = ee::Sif::Call;

namespace {

// Results (libmc's sceMcRes*).
constexpr int32_t kOk = 0;
constexpr int32_t kNewFormattedCard = -1;
constexpr int32_t kNoEntry = -4;
constexpr int32_t kDenied = -5;
constexpr int32_t kNotEmpty = -6;
constexpr int32_t kNoHandle = -7;
constexpr int32_t kNoCard = -10;

// Open flags.
constexpr uint32_t kWrite = 0x0002;
constexpr uint32_t kCreateDir = 0x0040;
constexpr uint32_t kCreate = 0x0200;
constexpr uint32_t kTruncate = 0x0400;

// Entry attributes.
constexpr uint16_t kAttrDir = 0x8427;   // exists, subdirectory, read/write/execute
constexpr uint16_t kAttrFile = 0x8497;  // exists, closed, file, read/write/execute

// A PS2 card holds 8 MB in 1 KB clusters.
constexpr uint32_t kClusters = 8192;
constexpr uint32_t kClusterSize = 1024;
constexpr size_t kMaxFiles = 16;

uint32_t u32(const Call& c, size_t offset) {
  uint32_t v = 0;
  if (offset + 4 <= c.data.size()) std::memcpy(&v, c.data.data() + offset, 4);
  return v;
}
std::string str(const Call& c, size_t offset, size_t max) {
  std::string s;
  for (size_t i = offset; i < c.data.size() && i < offset + max && c.data[i]; ++i) s += char(c.data[i]);
  return s;
}
void write_ee(Context& ee, uint32_t addr, const void* data, size_t size) {
  const auto* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) mem::write<uint8_t>(ee, addr + uint32_t(i), p[i]);
}
void read_ee(Context& ee, uint32_t addr, void* data, size_t size) {
  auto* p = static_cast<uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) p[i] = mem::read<uint8_t>(ee, addr + uint32_t(i));
}

// '/'-separated card path without "." and ".." (which cannot climb above
// the card's root), always starting with '/'.
std::string normalise(const std::string& path) {
  std::vector<std::string> parts;
  size_t i = 0;
  while (i <= path.size()) {
    const size_t j = std::min(path.find('/', i), path.size());
    const std::string part = path.substr(i, j - i);
    if (part == "..") {
      if (!parts.empty()) parts.pop_back();
    } else if (!part.empty() && part != ".") {
      parts.push_back(part);
    }
    i = j + 1;
  }
  std::string out;
  for (const std::string& p : parts) out += "/" + p;
  return out.empty() ? "/" : out;
}

// '*' and '?' as on the card's own directory listing.
bool glob(const char* pattern, const char* name) {
  if (*pattern == 0) return *name == 0;
  if (*pattern == '*') return glob(pattern + 1, name) || (*name && glob(pattern, name + 1));
  if (*name == 0) return false;
  return (*pattern == '?' || *pattern == *name) && glob(pattern + 1, name + 1);
}

}  // namespace

// McTblGetDir: creation and modification times, size, attributes, name.
struct MemoryCards::Entry {
  uint8_t created[8] = {}, modified[8] = {};
  uint32_t size = 0;
  uint16_t attr = 0, reserved1 = 0;
  uint32_t reserved2 = 0, pda = 0;
  char name[32] = {};
};

MemoryCards::MemoryCards(fs::path root) : root_(std::move(root)), files_(kMaxFiles, nullptr) {
  trace_ = std::getenv("BALLAS_TRACE_MC") != nullptr;
}

MemoryCards::~MemoryCards() {
  for (std::FILE* f : files_)
    if (f) std::fclose(f);
}

fs::path MemoryCards::host_path(const std::string& card_path) const {
  const std::string path = normalise(!card_path.empty() && card_path[0] == '/' ? card_path : cwd_ + "/" + card_path);
  fs::path out = root_;
  size_t i = 1;
  while (i < path.size()) {
    const size_t j = std::min(path.find('/', i), path.size());
    std::string part = path.substr(i, j - i);
    // Characters a host file system may refuse.
    std::string safe;
    for (char ch : part) {
      if (ch == ':' || ch == '\\' || static_cast<unsigned char>(ch) < 0x20) {
        char hex[4];
        std::snprintf(hex, sizeof hex, "%%%02X", static_cast<unsigned char>(ch));
        safe += hex;
      } else {
        safe += ch;
      }
    }
    out /= safe;
    i = j + 1;
  }
  return out;
}

uint32_t MemoryCards::free_clusters() const {
  std::error_code ec;
  uint64_t used = 0;
  for (auto it = fs::recursive_directory_iterator(root_, ec); !ec && it != fs::recursive_directory_iterator();
       it.increment(ec)) {
    used += 1;  // every entry takes a directory slot
    if (it->is_regular_file(ec)) used += (it->file_size(ec) + kClusterSize - 1) / kClusterSize;
  }
  return used >= kClusters ? 0 : kClusters - uint32_t(used);
}

std::vector<uint8_t> MemoryCards::call(Call& c, Context& ee) {
  int32_t result = kOk;
  const uint32_t port = c.function == 0xFE ? 0 : u32(c, c.function == 0x01 ? 4 : 0);
  switch (c.function) {
    case 0xFE: {  // Init: result, mcserv and mcman versions
      std::vector<uint8_t> r(std::max<size_t>(c.recv_size, 12), 0);
      const uint32_t v[3] = {0, 0x216, 0x238};
      std::memcpy(r.data(), v, sizeof v);
      return r;
    }
    case 0x01: result = get_info(c, ee); break;
    case 0x02:
      result = present(port) ? open(c) : kNoCard;
      if (trace_) std::fprintf(stderr, "[mc] open '%s' flags 0x%x\n", str(c, 20, 64).c_str(), u32(c, 8));
      break;
    case 0x03: result = close(u32(c, 0)); break;
    case 0x04: result = seek(u32(c, 0), int32_t(u32(c, 16)), u32(c, 20)); break;
    case 0x05: result = read(c, ee); break;
    case 0x06: result = write(c, ee); break;
    case 0x0A: {  // Flush
      const uint32_t fd = u32(c, 0);
      result = fd < files_.size() && files_[fd] ? (std::fflush(files_[fd]), kOk) : kDenied;
      break;
    }
    case 0x0C: result = present(port) ? chdir(c, ee) : kNoCard; break;
    case 0x0D: result = present(port) ? get_dir(c, ee) : kNoCard; break;
    case 0x0E: result = present(port) ? set_info(c, ee) : kNoCard; break;
    case 0x0F: result = present(port) ? remove(c) : kNoCard; break;
    case 0x10: case 0x11: result = present(port) ? kOk : kNoCard; break;  // Format, Unformat
    case 0x12: {  // GetEntSpace: free entries in a directory
      std::error_code ec;
      result = present(port) ? (fs::is_directory(host_path(str(c, 20, 1024)), ec) ? 0xFE : kNoEntry) : kNoCard;
      break;
    }
    case 0x14: result = kOk; break;  // ChgPrity
    case 0x15: result = 1; break;    // GetSlotMax
    default: {
      static std::set<uint32_t> logged;
      if (logged.insert(c.function).second)
        std::fprintf(stderr, "[mc] function 0x%x not implemented\n", c.function);
      result = -1;
      break;
    }
  }
  if (trace_)
    std::fprintf(stderr, "[mc] fn 0x%02x port %u flags 0x%x name '%s' -> %d\n", c.function, port, u32(c, 8),
                 c.function >= 0x0C && c.function <= 0x12 ? str(c, 20, 64).c_str() : "", result);
  std::vector<uint8_t> r(std::max<size_t>(c.recv_size, 4), 0);
  std::memcpy(r.data(), &result, 4);
  return r;
}



int32_t MemoryCards::get_info(const Call& c, Context& ee) {
  // fd, port, slot, then whether the format, free space and type are
  // wanted, and the end parameter they go to (type at 0, free at 4,
  // formatted at 144).
  const uint32_t port = u32(c, 4), param = u32(c, 28);
  const bool card = present(port);
  if (param) {
    const uint32_t type = card ? 2 : 0, free = card ? free_clusters() : 0, formatted = card ? 1 : 0;
    if (u32(c, 20)) write_ee(ee, param + 0, &type, 4);
    if (u32(c, 16)) write_ee(ee, param + 4, &free, 4);
    if (u32(c, 12)) write_ee(ee, param + 144, &formatted, 4);
  }
  if (!card) return kNoCard;
  if (known_) return kOk;
  known_ = true;
  std::error_code ec;
  fs::create_directories(root_, ec);
  return kNewFormattedCard;
}

int32_t MemoryCards::open(const Call& c) {
  // port, slot, flags, max entries, table, name.
  const uint32_t flags = u32(c, 8);
  const std::string name = str(c, 20, 1024);
  const fs::path path = host_path(name);
  std::error_code ec;
  if (flags == kCreateDir) {
    if (fs::exists(path, ec)) return kNoEntry;
    return fs::create_directory(path, ec) ? kOk : kNoEntry;
  }
  if (!fs::is_directory(path.parent_path(), ec) || fs::is_directory(path, ec)) return kNoEntry;
  const bool exists = fs::exists(path, ec);
  if (!exists && !(flags & kCreate)) return kNoEntry;
  const auto slot = std::find(files_.begin(), files_.end(), nullptr);
  if (slot == files_.end()) return kNoHandle;
  const char* mode = (!exists || (flags & kTruncate)) ? "w+b" : ((flags & kWrite) ? "r+b" : "rb");
  if (exists && !(flags & kTruncate) && !(flags & kWrite)) mode = "rb";
  std::FILE* f = std::fopen(path.c_str(), mode);
  if (!f) return kDenied;
  *slot = f;
  return int32_t(slot - files_.begin());
}

int32_t MemoryCards::close(uint32_t fd) {
  if (fd >= files_.size() || !files_[fd]) return kDenied;
  std::fclose(files_[fd]);
  files_[fd] = nullptr;
  return kOk;
}

int32_t MemoryCards::seek(uint32_t fd, int32_t offset, uint32_t origin) {
  if (fd >= files_.size() || !files_[fd]) return kDenied;
  const int whence = origin == 1 ? SEEK_CUR : origin == 2 ? SEEK_END : SEEK_SET;
  if (std::fseek(files_[fd], offset, whence) != 0) return -1;
  return int32_t(std::ftell(files_[fd]));
}

int32_t MemoryCards::read(const Call& c, Context& ee) {
  // fd, size, the game's buffer and the end parameter, whose two
  // unaligned pieces (size1, size2) are left empty: the data goes
  // straight to the buffer.
  const uint32_t fd = u32(c, 0), size = u32(c, 12), buffer = u32(c, 24), param = u32(c, 28);
  if (param) {
    const uint32_t zero[2] = {0, 0};
    write_ee(ee, param, zero, sizeof zero);
  }
  if (fd >= files_.size() || !files_[fd]) return kDenied;
  std::vector<uint8_t> data(size);
  const size_t n = std::fread(data.data(), 1, size, files_[fd]);
  std::fseek(files_[fd], 0, SEEK_CUR);  // allow a write next
  write_ee(ee, buffer, data.data(), n);
  return int32_t(n);
}

int32_t MemoryCards::write(const Call& c, Context& ee) {
  // fd, size, then the count of leading bytes sent in the call itself
  // (at 32, the part before the buffer's 16-byte alignment) and the buffer.
  const uint32_t fd = u32(c, 0), size = u32(c, 12), head = std::min(u32(c, 20), 16u), buffer = u32(c, 24);
  if (fd >= files_.size() || !files_[fd]) return kDenied;
  std::vector<uint8_t> data(head + size);
  if (head && c.data.size() >= 32 + head) std::memcpy(data.data(), c.data.data() + 32, head);
  read_ee(ee, buffer, data.data() + head, size);
  const size_t n = std::fwrite(data.data(), 1, data.size(), files_[fd]);
  std::fflush(files_[fd]);
  return int32_t(n);
}

int32_t MemoryCards::chdir(const Call& c, Context& ee) {
  const uint32_t table = u32(c, 16);
  if (table) write_ee(ee, table, cwd_.c_str(), cwd_.size() + 1);
  const std::string name = str(c, 20, 1024);
  const std::string path = normalise(!name.empty() && name[0] == '/' ? name : cwd_ + "/" + name);
  std::error_code ec;
  if (!fs::is_directory(host_path(path), ec)) return kNoEntry;
  cwd_ = path;
  return kOk;
}

int32_t MemoryCards::get_dir(const Call& c, Context& ee) {
  // port, slot, flags (0: a new listing, else go on with the last one),
  // the most entries to return, where they go, and the pattern.
  const uint32_t flags = u32(c, 8), max = u32(c, 12), table = u32(c, 16);
  if (flags == 0) {
    listing_.clear();
    listing_pos_ = 0;
    const std::string pattern = str(c, 20, 1024);
    const size_t slash = pattern.rfind('/');
    const std::string dir = slash == std::string::npos ? "" : pattern.substr(0, slash + 1);
    const std::string mask = slash == std::string::npos ? pattern : pattern.substr(slash + 1);
    const fs::path host_dir = host_path(dir.empty() ? "." : dir);
    std::error_code ec;
    if (!fs::is_directory(host_dir, ec)) return kNoEntry;
    auto add = [&](const std::string& name, const fs::path& p, bool is_dir) {
      if (!glob(mask.c_str(), name.c_str())) return;
      Entry e;
      std::strncpy(e.name, name.c_str(), sizeof e.name - 1);
      e.attr = is_dir ? kAttrDir : kAttrFile;
      std::error_code ec2;
      if (is_dir) {
        uint32_t n = 2;  // "." and ".."
        for (auto it = fs::directory_iterator(p, ec2); !ec2 && it != fs::directory_iterator(); it.increment(ec2)) ++n;
        e.size = n;
      } else {
        e.size = uint32_t(fs::file_size(p, ec2));
      }
      const auto when = fs::last_write_time(p, ec2);
      if (!ec2) {
        const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(when);
        const std::time_t t = std::chrono::system_clock::to_time_t(sys);
        std::tm tm{};
        localtime_r(&t, &tm);
        const uint16_t year = uint16_t(tm.tm_year + 1900);
        const uint8_t stamp[8] = {0, uint8_t(tm.tm_sec), uint8_t(tm.tm_min), uint8_t(tm.tm_hour),
                                  uint8_t(tm.tm_mday), uint8_t(tm.tm_mon + 1), uint8_t(year & 0xFF), uint8_t(year >> 8)};
        std::memcpy(e.created, stamp, 8);
        std::memcpy(e.modified, stamp, 8);
      }
      static_assert(sizeof(Entry) == 64);
      std::vector<uint8_t> bytes(sizeof e);
      std::memcpy(bytes.data(), &e, sizeof e);
      listing_.push_back(std::move(bytes));
    };
    if (host_dir != root_) {
      add(".", host_dir, true);
      add("..", host_dir.parent_path(), true);
    }
    std::vector<fs::directory_entry> entries;
    for (auto it = fs::directory_iterator(host_dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec))
      entries.push_back(*it);
    std::sort(entries.begin(), entries.end());
    for (const auto& de : entries) add(de.path().filename().string(), de.path(), de.is_directory(ec));
  }
  uint32_t n = 0;
  while (n < max && listing_pos_ < listing_.size()) {
    if (table) write_ee(ee, table + n * 64, listing_[listing_pos_].data(), 64);
    ++n;
    ++listing_pos_;
  }
  return int32_t(n);
}

int32_t MemoryCards::set_info(const Call& c, Context& ee) {
  // Only the file name (flag 0x10) changes anything here: dates and
  // attributes stay what the host gives.
  const uint32_t flags = u32(c, 8), table = u32(c, 16);
  const fs::path from = host_path(str(c, 20, 1024));
  std::error_code ec;
  if (!fs::exists(from, ec)) return kNoEntry;
  if ((flags & 0x10) && table) {
    Entry e;
    read_ee(ee, table, &e, sizeof e);
    e.name[sizeof e.name - 1] = 0;
    const std::string name = e.name;
    if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos) return kDenied;
    const fs::path to = from.parent_path() / name;
    if (to != from) {
      if (fs::exists(to, ec)) return kDenied;
      fs::rename(from, to, ec);
      if (ec) return kDenied;
    }
  }
  return kOk;
}

int32_t MemoryCards::remove(const Call& c) {
  const fs::path path = host_path(str(c, 20, 1024));
  std::error_code ec;
  if (path == root_ || !fs::exists(path, ec)) return kNoEntry;
  if (fs::is_directory(path, ec) && !fs::is_empty(path, ec)) return kNotEmpty;
  return fs::remove(path, ec) ? kOk : kDenied;
}

}  // namespace ballas::iop
