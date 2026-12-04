// SPDX-License-Identifier: GPL-3.0-or-later
//
// Function discovery for stripped R5900 code (CodeWarrior output).
//
// Seeds:
//   - the ELF entry point;
//   - jal targets (from code this pass has confirmed, iterated to a fixed point);
//   - code pointers in data (vtables, callback tables, static constructors);
//   - addresses built with lui/addiu pairs in code (callbacks, thread entries);
//   - jal targets coming from other modules (main <-> overlays);
//   - a prologue scan ("addiu sp, sp, -N") over gaps left by the above;
//   - gap filling: clean code right after a function boundary.
//
// Each function is traced by recursive descent, following branches, resolving
// switch jump tables and stopping at jr ra / tail calls. The function's extent
// is the span of instructions reached.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "game/disc.h"

namespace ballas::analysis {

enum SeedKind : uint32_t {
  kSeedEntry = 1u << 0,
  kSeedJal = 1u << 1,
  kSeedDataPtr = 1u << 2,
  kSeedCodeConst = 1u << 3,
  kSeedExternalJal = 1u << 4,
  kSeedPrologueScan = 1u << 5,
  kSeedHint = 1u << 6,
  kSeedGapFill = 1u << 7,
};

struct JumpTable {
  uint32_t jr_addr = 0;
  uint32_t table_addr = 0;
  std::vector<uint32_t> targets;
};

struct Function {
  uint32_t start = 0;
  uint32_t end = 0;  // exclusive
  uint32_t seeds = 0;
  uint32_t insn_count = 0;
  std::vector<uint32_t> calls;         // jal targets
  std::vector<uint32_t> tail_calls;    // j targets outside the function
  std::vector<JumpTable> jump_tables;
  std::vector<uint32_t> unresolved_jr; // jr rX that is not a resolved switch
  std::vector<uint32_t> jalr_sites;
  bool falls_through = false;          // a path ran into the next function
};

struct Gap {
  uint32_t start = 0, end = 0;
  uint32_t nonzero_words = 0;
};

struct ModuleResult {
  std::string module_name;
  uint32_t overlay_id = 0;
  std::vector<Function> functions;  // sorted by start
  std::vector<Gap> gaps;            // uncovered non-zero regions inside the code span
  std::vector<std::string> warnings;
  uint64_t covered_bytes = 0;
  uint32_t code_span_start = 0, code_span_end = 0;
};

struct Options {
  uint32_t entry = 0;  // ELF entry; only used for the main module
  uint32_t overlay_base = 0x0088E400;
  bool prologue_scan = true;
};

// Analyzes all modules together so cross-module calls seed each other.
std::vector<ModuleResult> analyze_all(const std::vector<const game::Module*>& modules, const Options& opt);

}  // namespace ballas::analysis
