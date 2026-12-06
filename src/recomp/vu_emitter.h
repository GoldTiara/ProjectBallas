// SPDX-License-Identifier: GPL-3.0-or-later
//
// C++ generator for VU microprograms. Input: the regions the runtime captured
// with --vu-capture (one entry point and the instruction pairs it reaches).
// Output: one function per region that runs those pairs through vu::core::pair
// with constant instruction words, with the pipeline timing worked out at
// compile time, and a registration function, void <prefix>_register(), that
// hands them to the runtime.
//
// The captured programs come from the game: the output must never be
// committed or redistributed. ballas-recomp writes it under the build
// directory.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "recomp/emitter.h"

namespace ballas::recomp {

struct VuPair {
  uint32_t pc, lo, up;
};

struct VuProgram {
  int unit = 1;
  uint32_t entry = 0;
  uint32_t micro_size = 16384;
  std::vector<VuPair> pairs;  // sorted by pc
};

// Parses one capture file ("unit N", "entry XXXX", then "pc lo up" lines).
bool parse_vu_capture(const std::string& text, VuProgram& out, std::string* err = nullptr);

// Returns <prefix>_NNN.cpp files with the programs and <prefix>_main.cpp with
// the registration function. Identical programs are emitted once.
std::vector<OutputFile> emit_vu(std::vector<VuProgram> programs, const std::string& prefix,
                                size_t programs_per_file = 6);

}  // namespace ballas::recomp
