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

void Vif::write_word(uint32_t w) {
  if (direct_) {
    --direct_;
    if (cfg_.direct) cfg_.direct(w);
    return;
  }
  if (remaining_) {
    payload_.push_back(w);
    if (--remaining_ == 0) finish();
    return;
  }
  start(w);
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
        if (!remaining_) unpack(code, payload_);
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
      if (cmd >= 0x60) unpack(code_, payload_);
      break;
  }
  payload_.clear();
}

void Vif::unpack(uint32_t code, const std::vector<uint32_t>& data) {
  const uint32_t vl = (code >> 24) & 3, vn = (code >> 26) & 3;
  const bool masked = (code >> 28) & 1;
  const bool usn = (code >> 14) & 1;
  uint32_t addr = code & 0x3FF;
  if (((code >> 15) & 1) && cfg_.unit == 1) addr += tops_;  // FLG: relative to TOPS
  const uint32_t num = unpack_num(code);

  size_t bitpos = 0;
  auto take = [&](uint32_t n) -> uint32_t {
    uint32_t v = 0;
    for (uint32_t i = 0; i < n;) {
      const size_t word = bitpos / 32, off = bitpos % 32;
      const uint32_t chunk = std::min<uint32_t>(n - i, 32 - uint32_t(off));
      const uint32_t src = word < data.size() ? data[word] : 0;
      const uint32_t part = chunk == 32 ? src : (src >> off) & ((1u << chunk) - 1);
      v |= part << i;
      i += chunk;
      bitpos += chunk;
    }
    return v;
  };
  auto extend = [&](uint32_t v, uint32_t width) -> uint32_t {
    if (usn || width == 32) return v;
    const uint32_t sign = 1u << (width - 1);
    return (v ^ sign) - sign;
  };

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
      if (vl == 3) {  // V4-5
        const uint32_t v = take(16);
        in[0] = (v & 0x1F) << 3;
        in[1] = ((v >> 5) & 0x1F) << 3;
        in[2] = ((v >> 10) & 0x1F) << 3;
        in[3] = ((v >> 15) & 1) << 7;
      } else {
        const uint32_t width = 32u >> vl;
        for (uint32_t i = 0; i <= vn; ++i) in[i] = extend(take(width), width);
        if (vn == 0) in[1] = in[2] = in[3] = in[0];  // S: broadcast
      }
    }

    uint8_t* p = cfg_.data + ((qaddr * 16) & (cfg_.data_size - 1));
    uint32_t out[4];
    std::memcpy(out, p, 16);
    const uint32_t mask_row = std::min(cycle, 3u);
    for (int i = 0; i < 4; ++i) {
      // Components not produced by the format keep memory (V2/V3 on hardware
      // leave unspecified values; keeping memory is the common emulation).
      if (has_data && vl != 3 && vn > 0 && uint32_t(i) > vn) continue;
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
