// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/interpreter.h"

#include "r5900/disasm.h"
#include "r5900/semantics.h"
#include "runtime/dispatch.h"
#include "runtime/memory.h"

namespace ballas {

namespace {
bool g_native_calls = true;
}  // namespace

void set_interpreter_native_calls(bool on) { g_native_calls = on; }

using r5900::Op;

int interpret_step(Context& c) {
  const uint32_t pc = c.pc;
  const uint32_t w = mem::read<uint32_t>(c, pc);
  const r5900::Insn in = r5900::decode(w, pc);

  if (in.op == Op::ERET) {
    if (c.cop0[12] & 4u) {  // Status.ERL: return through ErrorEPC
      c.cop0[12] &= ~4u;
      c.pc = c.cop0[30];
    } else {                // Status.EXL: return through EPC
      c.cop0[12] &= ~2u;
      c.pc = c.cop0[14];
    }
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
      return 2;
    }
  }
  // Calls, and tail jumps with j, into functions that have recompiled code
  // leave the interpreter, so one interpreted caller does not drag its whole
  // call tree with it, and entry hooks see the callee (a stub like
  // "j AtomicDefaultRenderCallBack" that the analysis merged into the
  // function before it is only ever interpreted). jr is left alone: its
  // target can be a return address that happens to start a function.
  if (taken && g_native_calls && (in.has_flag(r5900::F_LINK) || in.op == Op::J)) {
    if (const rt::RecompFn fn = rt::lookup(c, target)) {
      fn(c);
      // A call returns behind its delay slot; a tail jump returns to our caller.
      c.pc = in.has_flag(r5900::F_LINK) ? pc + 8 : c.gpr[31].uw[0];
    }
  }
  return 2;
}

RunResult interpret(Context& c, uint32_t stop_pc, uint64_t max_steps) {
  uint64_t steps = 0;
  while ((c.pc ^ stop_pc) & 0x1FFFFFFFu) {  // kseg0/kseg1 aliases of stop_pc count
    if (steps >= max_steps) return {StopReason::StepLimit, steps};
    steps += uint64_t(interpret_step(c));
    if (--c.poll_countdown == 0) {
      c.poll_countdown = rt::kPollInterval;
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
