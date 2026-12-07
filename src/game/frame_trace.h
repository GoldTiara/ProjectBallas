// SPDX-License-Identifier: GPL-3.0-or-later
//
// One-frame capture for mapping the game's renderer (--trace-frame).
//
// Between two vblanks it records every recompiled function the game enters
// (address, return address, stack pointer, a0-a3) and every DMA transfer it
// starts to VIF1 or the GIF, with the DMA tags of its chain and the call it
// happened in. At the end it writes RDRAM and the scratchpad. The output is
// derived from the game: keep it under build/ or a scratch directory and
// never commit or share it.
#pragma once
#include <cstdint>
#include <string>

#include "runtime/context.h"

namespace ballas::game {

class FrameTrace {
 public:
  // Captures from vblank `first` (inclusive) to `first + count` into `dir`.
  FrameTrace(std::string dir, uint64_t first, uint64_t count);

  // Call at the start of every vblank.
  void vblank(Context& c, uint64_t vblank);
  // Call when the game starts a DMA transfer on channel `ch` (CHCR written
  // with STR set): madr, qwc and tadr as the channel holds them.
  void dma_start(Context& c, int ch, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr);

  bool active() const { return active_; }

 private:
  void start();
  void finish(Context& c);

  std::string dir_;
  uint64_t first_, count_;
  bool active_ = false, done_ = false;
};

}  // namespace ballas::game
