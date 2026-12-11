// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ranges of one block of memory, handed out first fit with an alignment and
// merged with their free neighbours when given back. The high-level
// renderer places its geometry, textures and staging buffers in a few large
// Vulkan allocations with these: one vkAllocateMemory per model or texture
// cost up to tens of milliseconds a frame when a new area streamed in.
#pragma once
#include <cstdint>
#include <iterator>
#include <map>

namespace ballas::hlr {

class RangeAllocator {
 public:
  explicit RangeAllocator(uint64_t size = 0) : size_(size) {
    if (size) free_[0] = size;
  }

  // The offset of `size` bytes aligned to `align` (a power of two), or
  // false when no free range holds them.
  bool allocate(uint64_t size, uint64_t align, uint64_t& offset) {
    if (!size) size = 1;
    if (!align) align = 1;
    for (auto it = free_.begin(); it != free_.end(); ++it) {
      const uint64_t start = it->first, end = it->first + it->second;
      const uint64_t at = (start + align - 1) & ~(align - 1);
      if (at + size > end) continue;
      free_.erase(it);
      if (at > start) free_[start] = at - start;
      if (at + size < end) free_[at + size] = end - (at + size);
      used_[at] = size;
      offset = at;
      return true;
    }
    return false;
  }

  // Gives back the range allocate() returned at `offset`.
  void release(uint64_t offset) {
    const auto u = used_.find(offset);
    if (u == used_.end()) return;
    uint64_t start = offset, end = offset + u->second;
    used_.erase(u);
    auto next = free_.lower_bound(start);
    if (next != free_.end() && next->first == end) {
      end += next->second;
      next = free_.erase(next);
    }
    if (next != free_.begin()) {
      auto prev = std::prev(next);
      if (prev->first + prev->second == start) {
        start = prev->first;
        free_.erase(prev);
      }
    }
    free_[start] = end - start;
  }

  bool empty() const { return used_.empty(); }
  uint64_t size() const { return size_; }
  size_t free_ranges() const { return free_.size(); }

 private:
  uint64_t size_ = 0;
  std::map<uint64_t, uint64_t> free_;  // offset -> size
  std::map<uint64_t, uint64_t> used_;  // offset -> size
};

}  // namespace ballas::hlr
