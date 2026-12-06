// SPDX-License-Identifier: GPL-3.0-or-later
//
// VIF0 / VIF1: decode the VIFcode stream sent to a VU (by DMA or the VIF
// FIFO). MPG uploads microcode, UNPACK fills data memory, MSCAL/MSCNT start
// microprograms (run synchronously). VIF1 also double-buffers its data
// memory (BASE/OFFSET/TOP) and forwards DIRECT data to GIF path 2.
#pragma once
#include <cstdint>
#include <functional>
#include <vector>

namespace ballas::vu {

class Vif {
 public:
  struct Config {
    int unit = 0;                 // 0 or 1
    uint8_t* data = nullptr;      // VU data memory
    uint32_t data_size = 0;       // bytes (4 KB on VU0, 16 KB on VU1)
    uint8_t* micro = nullptr;     // VU micro memory
    uint32_t micro_size = 0;
    uint32_t* micro_gen = nullptr;  // bumped when MPG changes micro memory
    std::function<void(uint32_t start)> run;   // run a microprogram (byte address)
    std::function<uint32_t()> resume_pc;       // where MSCNT continues
    std::function<void(const uint32_t* words, size_t n)> direct;  // VIF1 DIRECT/DIRECTHL payload
    std::function<void(bool masked)> mskpath3; // VIF1 MSKPATH3
    std::function<void()> flusha;              // VIF1 FLUSHA (waits for PATH3)
  };

  explicit Vif(Config cfg) : cfg_(std::move(cfg)) {}

  void write_word(uint32_t w) { write(&w, 1); }
  void write(const uint32_t* w, size_t n);

  uint64_t programs_run() const { return programs_run_; }
  uint32_t top() const { return top_; }
  uint32_t itop() const { return itop_; }

 private:
  void start(uint32_t code);
  void finish();  // the current command's payload is complete
  void unpack(uint32_t code, const uint32_t* data, size_t words);
  template <uint32_t VL, uint32_t VN>
  void unpack_as(uint32_t code, const uint8_t* data);
  void run(uint32_t start);

  Config cfg_;
  uint32_t code_ = 0;
  uint32_t remaining_ = 0;  // payload words still expected
  uint32_t direct_ = 0;     // DIRECT words still to forward
  std::vector<uint32_t> payload_;

  uint32_t cl_ = 1, wl_ = 1, mode_ = 0, mask_ = 0, itop_ = 0, mark_ = 0;
  uint32_t base_ = 0, offset_ = 0, tops_ = 0, top_ = 0;
  bool dbf_ = false;
  uint32_t row_[4] = {}, col_[4] = {};
  uint64_t programs_run_ = 0;
};

}  // namespace ballas::vu
