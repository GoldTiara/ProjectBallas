// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/interpreter.h"

#include "r5900/disasm.h"
#include "r5900/semantics.h"
#include "runtime/dispatch.h"
#include "runtime/memory.h"

namespace ballas {

using r5900::Op;

namespace {
constexpr uint32_t kPollInterval = 8192;  // instructions between Hooks::poll calls
}

int interpret_step(Context& c) {
  const uint32_t pc = c.pc;
  const uint32_t w = mem::read<uint32_t>(c, pc);
  const r5900::Insn in = r5900::decode(w, pc);

  if (in.op == Op::ERET) {
    c.cop0[12] &= ~2u;  // Status.EXL
    c.pc = c.cop0[14];  // EPC
    return 1;
  }
  if (!in.has_delay_slot()) {
    sem::execute(c, in.op, w, pc);
    c.pc = pc + 4;
    return 1;
  }

  // Control transfer. Operands are read before the delay slot runs, and the
  // link register is written before it too (as on hardware).
  uint32_t target;
  bool taken;
  if (in.has_flag(r5900::F_JUMP_REG)) {
    target = c.gpr[in.rs()].uw[0];
    taken = true;
  } else {
    target = in.branch_target();
    taken = sem::branch_taken(c, in.op, w);
  }
  if (in.has_flag(r5900::F_LINK)) {
    const uint32_t link_reg = in.op == Op::JALR ? in.rd() : 31u;
    sem::set32(c, link_reg, pc + 8);
  }
  if (!taken && in.has_flag(r5900::F_LIKELY)) {
    c.pc = pc + 8;  // likely branch not taken: the delay slot is nullified
    return 1;
  }
  const uint32_t slot_pc = pc + 4;
  const uint32_t slot_w = mem::read<uint32_t>(c, slot_pc);
  const r5900::Insn slot = r5900::decode(slot_w, slot_pc);
  if (slot.has_delay_slot() || slot.op == Op::ERET) {
    c.hooks->unimplemented(c, slot_pc, slot_w);  // branch in a delay slot
  } else {
    sem::execute(c, slot.op, slot_w, slot_pc);
  }
  c.pc = taken ? target : pc + 8;
  if (taken && rt::has_overrides()) {
    if (const rt::Override* o = rt::find_override(c, target)) {
      (*o)(c);
      c.pc = c.gpr[31].uw[0];  // returns through ra, like the replaced function
    }
  }
  return 2;
}

RunResult interpret(Context& c, uint32_t stop_pc, uint64_t max_steps) {
  uint64_t steps = 0;
  uint32_t until_poll = kPollInterval;
  while (c.pc != stop_pc) {
    if (steps >= max_steps) return {StopReason::StepLimit, steps};
    steps += uint64_t(interpret_step(c));
    if (--until_poll == 0) {
      until_poll = kPollInterval;
      const uint32_t pc = c.pc;  // pc is not part of the saved thread state
      c.hooks->poll(c);
      c.pc = pc;
    }
  }
  return {StopReason::Returned, steps};
}

RunResult interpret_call(Context& c, uint32_t addr, uint64_t max_steps) {
  c.gpr[31].sd[0] = sem::sext32(kReturnSentinel);
  c.pc = addr;
  RunResult r = interpret(c, kReturnSentinel, max_steps);
  return r;
}

}  // namespace ballas
