// SPDX-License-Identifier: GPL-3.0-or-later
//
// Scripted controller input, for headless runs and tests. A script is a
// comma-separated list of steps "<first>-<last>:<inputs>", where first and
// last are vblank numbers (inclusive) and inputs are names joined by '+':
//   buttons  cross circle square triangle l1 r1 l2 r2 l3 r3 start select
//            up down left right (d-pad)
//   sticks   lup ldown lleft lright rup rdown rleft rright (pushed fully)
// Example: "2400-2405:start,3000-3600:lup+cross".
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "common/pad_input.h"

namespace ballas {

class PadScript {
 public:
  // Parses `text`; on error returns false and fills *error.
  bool parse(const std::string& text, std::string* error);
  // The scripted state at `vblank` (neutral outside every step).
  PadInput at(uint64_t vblank) const;
  bool empty() const { return steps_.empty(); }

 private:
  struct Step {
    uint64_t first = 0, last = 0;
    PadInput input;
  };
  std::vector<Step> steps_;
};

// Combines two controller states: buttons of either, and for each stick axis
// the one pushed off centre (a wins when both are).
PadInput merge(const PadInput& a, const PadInput& b);

}  // namespace ballas
