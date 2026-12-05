// SPDX-License-Identifier: GPL-3.0-or-later
//
// VIF0: decodes the VIFcode stream sent to VU0 (by DMA channel 0 or the VIF0
// FIFO) and applies it to VU0 memory: MPG uploads microcode, UNPACK fills
// data memory, MSCAL/MSCNT start microprograms (run synchronously).
#pragma once
#include <cstdint>
#include <vector>

#include "runtime/context.h"

namespace ballas::vu {

class Vif0 {
 public:
  explicit Vif0(Context& c) : c_(c) {}

  void write_word(uint32_t w);

  uint64_t programs_run() const { return programs_run_; }

 private:
  void start(uint32_t code);
  void finish();  // the current command's payload is complete
  void unpack(uint32_t code, const std::vector<uint32_t>& data);

  Context& c_;
  uint32_t code_ = 0;
  uint32_t remaining_ = 0;  // payload words still expected
  std::vector<uint32_t> payload_;

  uint32_t cl_ = 1, wl_ = 1, mode_ = 0, mask_ = 0, itop_ = 0, mark_ = 0;
  uint32_t row_[4] = {}, col_[4] = {};
  uint64_t programs_run_ = 0;
};

}  // namespace ballas::vu
