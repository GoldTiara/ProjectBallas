// SPDX-License-Identifier: GPL-3.0-or-later
//
// Controller state for the PADMAN replacement. libpad on the EE reads pad
// data from buffers it registers with PADMAN; the real IOP module refreshes
// them every frame by DMA. Here the buffers are remembered when the game
// opens a port and rewritten at every vblank with the host's input.
#pragma once
#include <cstdint>
#include <vector>

#include "common/pad_input.h"
#include "runtime/context.h"

namespace ballas::iop {

class Pads {
 public:
  // Fills a buffer the game registered for (port, slot) and remembers it.
  void open(Context& ee, uint32_t port, uint32_t slot, uint32_t buf);
  // Writes the current state of port 0 into every open buffer of that port.
  void update(Context& ee, const PadInput& in);

 private:
  struct Buffer {
    uint32_t port = 0, addr = 0;
    bool ex = false;          // newer libpad layout (one frame, data at +0)
    uint32_t frame_size = 0;  // older layout: two frames of this size
  };
  std::vector<Buffer> buffers_;
  PadInput last_;
};

// The process-wide pads, shared by the HLE server and the host loop.
Pads& pads();

}  // namespace ballas::iop
