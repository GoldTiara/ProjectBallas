// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>

namespace ballas {

// Minimal SHA-1, used only to identify the version of the user's executable.
class Sha1 {
 public:
  Sha1();
  void update(std::span<const uint8_t> data);
  std::array<uint8_t, 20> finish();

  static std::string hex(const std::array<uint8_t, 20>& d);
  static std::string of(std::span<const uint8_t> data);

 private:
  void block(const uint8_t* p);
  uint32_t h_[5];
  uint8_t buf_[64];
  size_t buf_len_ = 0;
  uint64_t total_ = 0;
};

}  // namespace ballas
