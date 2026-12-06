// SPDX-License-Identifier: GPL-3.0-or-later
//
// GIF: unpacks GIF packets (a GIFtag followed by PACKED, REGLIST or IMAGE
// data) into GS register writes. Each path (1: VU1 XGKICK, 2: VIF1 DIRECT,
// 3: GIF DMA) keeps its own packet state.
#pragma once
#include <cstddef>
#include <cstdint>

#include "gs/gs.h"

namespace ballas::gs {

class Gif {
 public:
  explicit Gif(Gs& gs) : gs_(gs) {}

  void write_qword(int path, const uint32_t q[4]);
  // 32-bit stream (VIF1 DIRECT, GIF DMA); words are grouped into quadwords.
  // With to_eop, stops after a quadword that completes a packet whose tag
  // had EOP. Returns the words taken.
  void write_word(int path, uint32_t w) { write(path, &w, 1); }
  size_t write(int path, const uint32_t* w, size_t n, bool to_eop = false);

  // XGKICK: sends the GIF packet(s) at byte address addr of VU memory to the
  // path until a tag with EOP has completed.
  void kick(int path, const uint8_t* mem, uint32_t size, uint32_t addr);

  // True between packets (no tag in progress) on the given path.
  bool idle(int path) const { return paths_[path & 3].nloop == 0; }
  // True once a packet whose tag had EOP has completed on the path.
  bool at_eop(int path) const { return paths_[path & 3].nloop == 0 && paths_[path & 3].eop; }

 private:
  struct Path {
    uint32_t nloop = 0;  // loops left in the current tag
    uint32_t nreg = 0, reg = 0, flg = 0;
    uint64_t regs = 0;
    bool eop = false;
    uint32_t word_buf[4] = {};
    int words = 0;
  };

  void tag(Path& p, const uint32_t q[4]);
  void packed(Path& p, const uint32_t q[4]);
  void advance(Path& p);

  Gs& gs_;
  Path paths_[4];
};

}  // namespace ballas::gs
