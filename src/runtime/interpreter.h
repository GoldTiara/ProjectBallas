// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reference EE interpreter. It is the ground truth for differential tests of
// the generated code, and the fallback for code the recompiler did not cover.
#pragma once
#include <cstdint>

#include "runtime/context.h"

namespace ballas {

// Return address used by call(): when execution jumps here, the call is over.
// It lies outside RDRAM, so real code can never run at this address.
constexpr uint32_t kReturnSentinel = 0x0FFFFFF0u;

enum class StopReason { Returned, StepLimit };

struct RunResult {
  StopReason reason;
  uint64_t steps;  // instructions executed, delay slots included
};

// Executes the instruction at c.pc (with its delay slot, for control flow)
// and leaves c.pc at the next instruction to run. Returns instructions run.
int interpret_step(Context& c);

// Runs from c.pc until c.pc == stop_pc or max_steps instructions have run.
RunResult interpret(Context& c, uint32_t stop_pc, uint64_t max_steps = UINT64_MAX);

// Calls the function at addr like jal would, and runs until it returns.
RunResult interpret_call(Context& c, uint32_t addr, uint64_t max_steps = UINT64_MAX);

// When on (the default), calls made by interpreted code run the callee's
// recompiled code if it has some. Off keeps the interpreter a pure
// reference (the differential test compares the two).
void set_interpreter_native_calls(bool on);

}  // namespace ballas
