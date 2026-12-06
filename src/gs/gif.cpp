// SPDX-License-Identifier: GPL-3.0-or-later
#include "gs/gif.h"

#include <algorithm>
#include <cstring>

namespace ballas::gs {

namespace {

uint64_t lo64(const uint32_t q[4]) { return uint64_t(q[0]) | (uint64_t(q[1]) << 32); }
uint64_t hi64(const uint32_t q[4]) { return uint64_t(q[2]) | (uint64_t(q[3]) << 32); }

}  // namespace

size_t Gif::write(int path, const uint32_t* w, size_t n, bool to_eop) {
  Path& p = paths_[path & 3];
  const size_t total = n;
  auto done = [&] { return to_eop && p.nloop == 0 && p.eop; };
  while (n && p.words) {  // complete a partial quadword first
    p.word_buf[p.words++] = *w++;
    --n;
    if (p.words == 4) {
      p.words = 0;
      const uint32_t q[4] = {p.word_buf[0], p.word_buf[1], p.word_buf[2], p.word_buf[3]};
      write_qword(path, q);
      if (done()) return total - n;
    }
  }
  while (n >= 4) {
    if (p.nloop && p.flg == 2) {  // IMAGE: hand the GS every whole quadword at once
      const size_t k = std::min<size_t>(p.nloop, n / 4);
      gs_.transfer_data(w, int(k * 4));
      p.nloop -= uint32_t(k);
      w += k * 4, n -= k * 4;
    } else {
      write_qword(path, w);
      w += 4, n -= 4;
    }
    if (done()) return total - n;
  }
  for (; n; --n) p.word_buf[p.words++] = *w++;
  return total;
}

void Gif::tag(Path& p, const uint32_t q[4]) {
  const uint64_t t = lo64(q);
  p.nloop = uint32_t(t & 0x7FFF);
  p.eop = (t >> 15) & 1;
  const bool pre = (t >> 46) & 1;
  const uint32_t prim = uint32_t((t >> 47) & 0x7FF);
  p.flg = uint32_t((t >> 58) & 3);
  p.nreg = uint32_t(t >> 60);
  if (p.nreg == 0) p.nreg = 16;
  p.regs = hi64(q);
  p.reg = 0;
  if (pre && p.flg == 0) gs_.write(kPrim, prim);
}

void Gif::advance(Path& p) {
  if (++p.reg == p.nreg) {
    p.reg = 0;
    --p.nloop;
  }
}

void Gif::packed(Path& p, const uint32_t q[4]) {
  const uint32_t desc = uint32_t(p.regs >> (p.reg * 4)) & 15;
  switch (desc) {
    case 0x0: gs_.write(kPrim, q[0] & 0x7FF); break;
    case 0x1: {  // RGBAQ: Q comes from the last ST
      float qf = gs_.packed_q();
      uint32_t qbits;
      std::memcpy(&qbits, &qf, 4);
      const uint64_t v = (q[0] & 0xFF) | ((q[1] & 0xFF) << 8) | ((q[2] & 0xFF) << 16) |
                         (uint64_t(q[3] & 0xFF) << 24) | (uint64_t(qbits) << 32);
      gs_.write(kRgbaq, v);
      break;
    }
    case 0x2: {  // ST (and Q for the next RGBAQ)
      float qf;
      std::memcpy(&qf, &q[2], 4);
      gs_.set_packed_q(qf);
      gs_.write(kSt, lo64(q));
      break;
    }
    case 0x3: gs_.write(kUv, (q[0] & 0x3FFF) | (uint64_t(q[1] & 0x3FFF) << 16)); break;
    case 0x4: case 0xC: {  // XYZF2 / XYZF3
      const bool adc = (q[3] >> 15) & 1;
      const uint64_t v = (q[0] & 0xFFFF) | (uint64_t(q[1] & 0xFFFF) << 16) |
                         (uint64_t((q[2] >> 4) & 0xFFFFFF) << 32) | (uint64_t((q[3] >> 4) & 0xFF) << 56);
      gs_.write(desc == 0xC || adc ? kXyzf3 : kXyzf2, v);
      break;
    }
    case 0x5: case 0xD: {  // XYZ2 / XYZ3
      const bool adc = (q[3] >> 15) & 1;
      const uint64_t v = (q[0] & 0xFFFF) | (uint64_t(q[1] & 0xFFFF) << 16) | (uint64_t(q[2]) << 32);
      gs_.write(desc == 0xD || adc ? kXyz3 : kXyz2, v);
      break;
    }
    case 0x6: case 0x7: case 0x8: case 0x9:  // TEX0_1/2, CLAMP_1/2
      gs_.write(uint8_t(desc), lo64(q));
      break;
    case 0xA: gs_.write(kFog, uint64_t((q[3] >> 4) & 0xFF) << 56); break;
    case 0xE: gs_.write(uint8_t(q[2] & 0xFF), lo64(q)); break;  // A+D
    default: break;  // reserved / NOP
  }
  advance(p);
}

void Gif::kick(int path, const uint8_t* mem, uint32_t size, uint32_t addr) {
  Path& p = paths_[path & 3];
  p.eop = false;
  for (uint32_t n = 0; n < size / 16; ++n) {
    uint32_t q[4];
    std::memcpy(q, mem + (addr & (size - 1) & ~15u), 16);
    addr += 16;
    write_qword(path, q);
    if (p.nloop == 0 && p.eop) return;
  }
}

void Gif::write_qword(int path, const uint32_t q[4]) {
  Path& p = paths_[path & 3];
  if (p.nloop == 0) {
    tag(p, q);
    return;
  }
  switch (p.flg) {
    case 0:
      packed(p, q);
      break;
    case 1: {  // REGLIST: two 64-bit register values per quadword
      for (int half = 0; half < 2 && p.nloop; ++half) {
        const uint32_t desc = uint32_t(p.regs >> (p.reg * 4)) & 15;
        const uint64_t v = half ? hi64(q) : lo64(q);
        if (desc != 0xE && desc != 0xF) gs_.write(uint8_t(desc), v);
        advance(p);
        // An odd number of registers ends the tag on a padded half.
      }
      break;
    }
    default:  // IMAGE
      gs_.transfer_data(q, 4);
      --p.nloop;
      break;
  }
}

}  // namespace ballas::gs
