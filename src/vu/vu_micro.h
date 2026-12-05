// SPDX-License-Identifier: GPL-3.0-or-later
//
// VU micro mode: runs a microprogram from VU micro memory until its E bit.
// VU0 uses the EE's COP2 registers and the memories in Context; VU1 has its
// own register file (swapped into Context while it runs), 16 KB memories,
// the EFU (P register) and XGKICK to GIF path 1.
//
// The interpreter is functional, not cycle-accurate. Each 64-bit instruction
// pair runs upper then lower; when both write the same VF register, the upper
// result wins, and the lower instruction reads registers as they were before
// the pair. Q, P and flags are updated immediately (no pipeline latency).
// Microprograms run synchronously, so the EE never sees VU0 busy.
#pragma once
#include <cstdint>
#include <functional>

#include "runtime/context.h"

namespace ballas::vu {

struct VuUnit {
  int index = 0;
  uint8_t* data = nullptr;
  uint32_t data_size = 0;  // bytes, a power of two
  const uint8_t* micro = nullptr;
  uint32_t micro_size = 0;
  std::function<void(uint32_t byte_addr)> xgkick;  // VU1: send a GIF packet
  uint32_t top = 0, itop = 0;                       // VIF TOP/ITOP (XTOP/XITOP)
};

// Runs the microprogram starting at byte address start (a multiple of 8).
// Returns the number of instruction pairs executed; *end_pc gets the pair
// after the one that ended it (where MSCNT continues).
uint64_t vu_run(Context& c, const VuUnit& u, uint32_t start, uint32_t* end_pc = nullptr);

// The plain interpreter vu_run is checked against (same results).
uint64_t vu_run_reference(Context& c, const VuUnit& u, uint32_t start, uint32_t* end_pc = nullptr);

// VU0, with the memories held in Context.
uint64_t vu0_run(Context& c, uint32_t start);

// A VU register file outside Context (VU1's).
struct VuRegs {
  Reg128 vf[32] = {};
  uint16_t vi[16] = {};
  Reg128 acc = {};
  float q = 0, p = 0, i = 0;
  uint32_t r = 0, status = 0, mac = 0, clip = 0;

  VuRegs() { vf[0].f[3] = 1.0f; }
  // Exchanges these registers with the COP2 registers in c.
  void swap(Context& c);
};

}  // namespace ballas::vu
