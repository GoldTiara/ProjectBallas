// SPDX-License-Identifier: GPL-3.0-or-later
#include "vu/vif.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace ballas::vu {

namespace {

uint32_t unpack_num(uint32_t code) {
  const uint32_t n = (code >> 16) & 0xFF;
  return n ? n : 256;
}

// Elements an UNPACK reads from the stream (fill mode skips some).
uint32_t unpack_elements(uint32_t code, uint32_t cl, uint32_t wl) {
  const uint32_t num = unpack_num(code);
  if (wl > cl && wl) return cl * (num / wl) + std::min(num % wl, cl);
  return num;
}

uint32_t unpack_bits(uint32_t code) {
  const uint32_t vl = (code >> 24) & 3, vn = (code >> 26) & 3;
  if (vl == 3) return 16;  // V4-5 packs a whole element in 16 bits
  return (32u >> vl) * (vn + 1);
}

}  // namespace

void Vif::write(const uint32_t* w, size_t n) {
  while (n) {
    if (direct_) {
      const size_t k = std::min<size_t>(n, direct_);
      if (cfg_.direct) cfg_.direct(w, k);
      direct_ -= uint32_t(k), w += k, n -= k;
      continue;
    }
    if (remaining_) {
      const size_t k = std::min<size_t>(n, remaining_);
      remaining_ -= uint32_t(k);
      if (remaining_ == 0 && payload_.empty() && (code_ >> 24 & 0x7F) >= 0x60) {
        unpack(code_, w, k);  // the whole payload is here: no copy
      } else {
        payload_.insert(payload_.end(), w, w + k);
        if (remaining_ == 0) finish();
      }
      w += k, n -= k;
      continue;
    }
    start(*w++);
    --n;
  }
}

void Vif::run(uint32_t start) {
  if (cfg_.unit == 1) {
    top_ = tops_;
    tops_ = dbf_ ? base_ : base_ + offset_;
    dbf_ = !dbf_;
  }
  if (cfg_.run) cfg_.run(start);
  ++programs_run_;
}

void Vif::start(uint32_t code) {
  code_ = code;
  payload_.clear();
  const uint32_t cmd = (code >> 24) & 0x7F, imm = code & 0xFFFF;
  switch (cmd) {
    case 0x00: return;                                               // NOP
    case 0x01: cl_ = imm & 0xFF; wl_ = (imm >> 8) & 0xFF; return;    // STCYCL
    case 0x02:                                                       // OFFSET (VIF1)
      offset_ = imm & 0x3FF;
      dbf_ = false;
      tops_ = base_;
      return;
    case 0x03: base_ = imm & 0x3FF; return;                          // BASE (VIF1)
    case 0x04: itop_ = imm & 0x3FF; return;                          // ITOP
    case 0x05: mode_ = imm & 3; return;                              // STMOD
    case 0x06:                                                       // MSKPATH3 (VIF1)
      if (cfg_.mskpath3) cfg_.mskpath3((imm & 0x8000) != 0);
      return;
    case 0x07: mark_ = imm; return;                                  // MARK
    case 0x10: case 0x11: return;                                    // FLUSHE/FLUSH
    case 0x13:                                                       // FLUSHA
      if (cfg_.flusha) cfg_.flusha();
      return;
    case 0x14: case 0x15: run(imm * 8); return;                      // MSCAL/MSCALF
    case 0x17: run(cfg_.resume_pc ? cfg_.resume_pc() : 0); return;   // MSCNT
    case 0x20: remaining_ = 1; return;                               // STMASK
    case 0x30: case 0x31: remaining_ = 4; return;                    // STROW/STCOL
    case 0x4A: remaining_ = unpack_num(code) * 2; return;            // MPG
    case 0x50: case 0x51:                                            // DIRECT/DIRECTHL
      direct_ = (imm ? imm : 0x10000) * 4;
      return;
    default:
      if (cmd >= 0x60) {
        const uint64_t bits = uint64_t(unpack_elements(code, cl_, wl_)) * unpack_bits(code);
        remaining_ = uint32_t((bits + 31) / 32);
        if (!remaining_) unpack(code, nullptr, 0);
        return;
      }
      std::fprintf(stderr, "[vif%d] unknown VIFcode %08x\n", cfg_.unit, code);
      return;
  }
}

void Vif::finish() {
  const uint32_t cmd = (code_ >> 24) & 0x7F;
  switch (cmd) {
    case 0x20: mask_ = payload_[0]; break;
    case 0x30: std::copy_n(payload_.begin(), 4, row_); break;
    case 0x31: std::copy_n(payload_.begin(), 4, col_); break;
    case 0x4A: {
      const uint32_t addr = (code_ & 0xFFFF) * 8;
      bool changed = false;
      for (size_t i = 0; i < payload_.size(); ++i) {
        uint8_t* p = cfg_.micro + ((addr + i * 4) & (cfg_.micro_size - 1));
        if (std::memcmp(p, &payload_[i], 4) == 0) continue;
        std::memcpy(p, &payload_[i], 4);
        changed = true;
      }
      if (changed && cfg_.micro_gen) ++*cfg_.micro_gen;
      break;
    }
    default:
      if (cmd >= 0x60) unpack(code_, payload_.data(), payload_.size());
      break;
  }
  payload_.clear();
}

void Vif::unpack(uint32_t code, const uint32_t* data, size_t words) {
  const uint32_t vl = (code >> 24) & 3, vn = (code >> 26) & 3;
  // A short payload reads as zeros past its end.
  const size_t need = (size_t(unpack_elements(code, cl_, wl_)) * unpack_bits(code) + 31) / 32;
  std::vector<uint32_t> padded;
  if (words < need) {
    padded.assign(need, 0);
    if (words) std::copy_n(data, words, padded.begin());
    data = padded.data();
  }
  const uint8_t* bytes = reinterpret_cast<const uint8_t*>(data);
  switch (vl * 4 + vn) {
    case 0: unpack_as<0, 0>(code, bytes); return;
    case 1: unpack_as<0, 1>(code, bytes); return;
    case 2: unpack_as<0, 2>(code, bytes); return;
    case 3: unpack_as<0, 3>(code, bytes); return;
    case 4: unpack_as<1, 0>(code, bytes); return;
    case 5: unpack_as<1, 1>(code, bytes); return;
    case 6: unpack_as<1, 2>(code, bytes); return;
    case 7: unpack_as<1, 3>(code, bytes); return;
    case 8: unpack_as<2, 0>(code, bytes); return;
    case 9: unpack_as<2, 1>(code, bytes); return;
    case 10: unpack_as<2, 2>(code, bytes); return;
    case 11: unpack_as<2, 3>(code, bytes); return;
    default: unpack_as<3, 3>(code, bytes); return;  // V4-5
  }
}

// One UNPACK format. Elements are 8, 16 or 32 bits wide (V4-5: 16), so they
// start on bytes.
template <uint32_t VL, uint32_t VN>
void Vif::unpack_as(uint32_t code, const uint8_t* data) {
  constexpr uint32_t kWidth = VL == 3 ? 16 : 32u >> VL;
  constexpr uint32_t kComps = VL == 3 ? 1 : VN + 1;  // values read per element
  const bool masked = (code >> 28) & 1;
  const bool usn = (code >> 14) & 1;
  uint32_t addr = code & 0x3FF;
  if (((code >> 15) & 1) && cfg_.unit == 1) addr += tops_;  // FLG: relative to TOPS
  const uint32_t num = unpack_num(code);
  const uint32_t data_mask = cfg_.data_size - 1;

  auto read = [&](const uint8_t* p) -> uint32_t {
    if constexpr (kWidth == 32) {
      uint32_t v;
      std::memcpy(&v, p, 4);
      return v;
    } else if constexpr (kWidth == 16) {
      uint16_t v;
      std::memcpy(&v, p, 2);
      return usn || VL == 3 ? uint32_t(v) : uint32_t(int32_t(int16_t(v)));
    } else {
      return usn ? uint32_t(*p) : uint32_t(int32_t(int8_t(*p)));
    }
  };
  auto element = [&](const uint8_t* p, uint32_t in[4]) {
    if constexpr (VL == 3) {  // V4-5
      const uint32_t v = read(p);
      in[0] = (v & 0x1F) << 3;
      in[1] = ((v >> 5) & 0x1F) << 3;
      in[2] = ((v >> 10) & 0x1F) << 3;
      in[3] = ((v >> 15) & 1) << 7;
    } else {
      for (uint32_t i = 0; i < kComps; ++i) in[i] = read(p + i * (kWidth / 8));
      if constexpr (VN == 0) in[1] = in[2] = in[3] = in[0];  // S: broadcast
    }
  };
  constexpr size_t kStride = kComps * kWidth / 8;  // bytes per element

  // The common case: every element written as it is.
  if (!masked && mode_ == 0 && wl_ == cl_ && wl_) {
    for (uint32_t n = 0; n < num; ++n) {
      uint8_t* p = cfg_.data + (((addr + n) * 16) & data_mask);
      if constexpr (VL == 0 && VN == 3) {
        std::memcpy(p, data + size_t(n) * 16, 16);
      } else {
        uint32_t in[4];
        element(data + size_t(n) * kStride, in);
        // Components not produced by the format keep memory (V2/V3 on
        // hardware leave unspecified values; keeping memory is the common
        // emulation).
        constexpr uint32_t kWrite = VL == 3 || VN == 0 ? 4 : VN + 1;
        std::memcpy(p, in, kWrite * 4);
      }
    }
    return;
  }

  size_t pos = 0;
  for (uint32_t n = 0; n < num; ++n) {
    const uint32_t cycle = wl_ ? n % wl_ : 0;
    uint32_t qaddr;
    bool has_data = true;
    if (wl_ <= cl_) {
      qaddr = addr + (wl_ ? (n / wl_) * cl_ : 0) + cycle;
    } else {
      qaddr = addr + n;
      has_data = cycle < cl_;
    }

    uint32_t in[4] = {};
    if (has_data) {
      element(data + pos, in);
      pos += kStride;
    }

    uint8_t* p = cfg_.data + ((qaddr * 16) & data_mask);
    uint32_t out[4];
    std::memcpy(out, p, 16);
    const uint32_t mask_row = std::min(cycle, 3u);
    for (uint32_t i = 0; i < 4; ++i) {
      if (has_data && VL != 3 && VN > 0 && i > VN) continue;  // keeps memory, as above
      uint32_t m = masked ? (mask_ >> (mask_row * 8 + i * 2)) & 3 : 0;
      if (!has_data && m == 0) m = 1;  // fill cycles write the row
      switch (m) {
        case 0: {
          uint32_t v = in[i];
          if (mode_ == 1) v += row_[i];
          else if (mode_ == 2) { v += row_[i]; row_[i] = v; }
          out[i] = v;
          break;
        }
        case 1: out[i] = row_[i]; break;
        case 2: out[i] = col_[std::min(cycle, 3u)]; break;
        default: break;  // write-protected
      }
    }
    std::memcpy(p, out, 16);
  }
}

}  // namespace ballas::vu
