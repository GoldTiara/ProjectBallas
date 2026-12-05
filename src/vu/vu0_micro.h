// SPDX-License-Identifier: GPL-3.0-or-later
//
// VU0 micro mode: runs a microprogram from VU0 micro memory until its E bit.
//
// The interpreter is functional, not cycle-accurate. Each 64-bit instruction
// pair runs upper then lower; when both write the same VF register, the upper
// result wins, and the lower instruction reads registers as they were before
// the pair. Q, P and flags are updated immediately (no pipeline latency).
// Microprograms run synchronously, so the EE never sees VU0 busy.
#pragma once
#include <cstdint>

#include "runtime/context.h"

namespace ballas::vu {

// Runs the microprogram starting at byte address start (a multiple of 8).
// Returns the number of instruction pairs executed.
uint64_t vu0_run(Context& c, uint32_t start);

}  // namespace ballas::vu
