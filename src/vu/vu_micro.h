// SPDX-License-Identifier: GPL-3.0-or-later
//
// VU micro mode: runs a microprogram from VU micro memory until its E bit.
// VU0 uses the EE's COP2 registers and the memories in Context; VU1 has its
// own register file (swapped into Context while it runs), 16 KB memories,
// the EFU (P register) and XGKICK to GIF path 1.
//
// Each 64-bit instruction pair runs upper then lower; when both write the
// same VF register, the upper result wins, and the lower instruction reads
// registers as they were before the pair. Flags, Q and P follow a pipeline
// timing model (vu_core.h). Microprograms run synchronously, so the EE never
// sees VU0 busy.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "runtime/context.h"

namespace ballas::vu {

struct VuUnit {
  int index = 0;
  uint8_t* data = nullptr;
  uint32_t data_size = 0;  // bytes, a power of two
  const uint8_t* micro = nullptr;
  uint32_t micro_size = 0;
  // Optional: a counter that changes whenever micro memory does, so the
  // check that a compiled program still matches can be cached.
  const uint32_t* micro_gen = nullptr;
  std::function<void(uint32_t byte_addr)> xgkick;  // VU1: send a GIF packet
  uint32_t top = 0, itop = 0;                       // VIF TOP/ITOP (XTOP/XITOP)
};

// Runs the microprogram starting at byte address start (a multiple of 8).
// Returns the number of instruction pairs executed; *end_pc gets the pair
// after the one that ended it (where MSCNT continues).
uint64_t vu_run(Context& c, const VuUnit& u, uint32_t start, uint32_t* end_pc = nullptr);

// Instruction pairs vu_run has executed on a unit, in total.
uint64_t pairs_run(int unit);
// Host time spent in vu_run on a unit, in nanoseconds.
uint64_t run_ns(int unit);

// The plain interpreter vu_run is checked against (same results).
uint64_t vu_run_reference(Context& c, const VuUnit& u, uint32_t start, uint32_t* end_pc = nullptr);

// ---------------------------------------------------------------------------
// Microprograms compiled ahead of time (ballas-recomp --vu1). A compiled
// program covers the pairs reachable from one entry point without computed
// jumps, and is used only while micro memory holds the words it was compiled
// from. It returns true when the microprogram ended, false when it reached a
// pair it does not cover (the run continues in the interpreter).
// ---------------------------------------------------------------------------

namespace core {
struct RunState;
}

struct CompiledSpan {
  uint32_t offset;  // byte offset in micro memory
  uint32_t nwords;
  const uint32_t* words;
};

struct CompiledProgram {
  uint32_t entry;
  const CompiledSpan* spans;
  uint32_t nspans;
  bool (*run)(Context& c, const VuUnit& u, core::RunState& s);
};

void register_compiled(int unit, const CompiledProgram* programs, size_t count);
size_t compiled_count();
// Times a run entered a compiled program.
uint64_t compiled_entries();

// On: use compiled programs. Check: run each microprogram both ways and
// report differences on stderr (slow). Off: interpreter only.
enum class CompiledMode { Off, On, Check };
void set_compiled_mode(CompiledMode mode);
void compiled_check_stats(uint64_t* runs, uint64_t* mismatches);

// Writes each entry point's reachable pairs, as the interpreter meets them,
// to text files in dir (input for ballas-recomp --vu1). Empty: off.
void set_capture_dir(const std::string& dir);

// The pairs a run entering at `entry` reaches without a computed jump.
std::vector<uint32_t> static_region(const uint8_t* micro, uint32_t micro_size, uint32_t entry);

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
