// SPDX-License-Identifier: GPL-3.0-or-later
//
// C++ code generator. Turns the function map produced by the analyzer into
// C++ source that calls the shared instruction semantics (r5900/semantics.h)
// with constant instruction words, so the host compiler folds the decoding.
//
// The output is derived from the game executable: it must never be committed
// or redistributed. ballas-recomp writes it under the build directory.
#pragma once
#include <string>
#include <vector>

#include "analysis/analyzer.h"
#include "game/disc.h"

namespace ballas::recomp {

struct Input {
  const game::Module* module;
  const analysis::ModuleResult* result;
};

struct Options {
  size_t functions_per_file = 400;
  // Name of the generated registration function: void <prefix>_register().
  std::string prefix = "ballas_recomp";
};

struct OutputFile {
  std::string name;  // relative file name
  std::string content;
};

struct Summary {
  size_t functions = 0;
  size_t instructions = 0;
  size_t direct_calls = 0;    // jal/branch to a known function, emitted as a C++ call
  size_t dynamic_calls = 0;   // through rt::call
  size_t switch_jumps = 0;    // jr resolved through a jump table
};

// Returns the generated files: <prefix>_decls.h, <prefix>_table.cpp and
// <prefix>_NNN.cpp with the function bodies.
std::vector<OutputFile> emit(const std::vector<Input>& inputs, const Options& opt, Summary* summary = nullptr);

// C++ name of the function at addr in module m, e.g. f_main_00100008.
std::string function_name(const game::Module& m, uint32_t addr);

}  // namespace ballas::recomp
