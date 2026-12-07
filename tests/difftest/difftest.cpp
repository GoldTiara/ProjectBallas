// SPDX-License-Identifier: GPL-3.0-or-later
//
// Differential test: runs every function of the synthetic program through the
// reference interpreter and through the C++ that ballas-recomp generated for
// it, from identical random states, and requires identical results.
#include <cstdio>
#include <cstring>
#include <set>
#include <vector>

#include "program.h"
#include "runtime/dispatch.h"
#include "runtime/interpreter.h"
#include "runtime/memory.h"

void difftest_register();

using namespace ballas;

namespace {

struct Machine {
  std::vector<uint8_t> ram = std::vector<uint8_t>(kRdramSize);
  std::vector<uint8_t> spr = std::vector<uint8_t>(kScratchSize);
  Context c;
};

// Hooks that never abort, so both sides see the same deterministic behaviour.
struct QuietHooks : Hooks {
  uint64_t mmio_read(Context&, uint32_t, int) override { return 0; }
  void mmio_write(Context&, uint32_t, uint64_t, int) override {}
  void vu0_callms(Context&, uint32_t) override {}
  void unimplemented(Context& c, uint32_t pc, uint32_t word) override {
    std::fprintf(stderr, "unimplemented %08x at %08x\n", word, pc);
    ++failures;
  }
  int failures = 0;
};

void randomize(Context& c, difftest::Rng& rng) {
  auto fill = [&](void* p, size_t n) {
    auto* b = static_cast<uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) b[i] = uint8_t(rng.u32());
  };
  fill(c.gpr, sizeof c.gpr);
  fill(&c.hi, sizeof c.hi);
  fill(&c.lo, sizeof c.lo);
  fill(c.fpr, sizeof c.fpr);
  fill(&c.facc, sizeof c.facc);
  fill(c.vf, sizeof c.vf);
  fill(c.vi, sizeof c.vi);
  fill(&c.vacc, sizeof c.vacc);
  fill(c.vu0_mem, sizeof c.vu0_mem);
  c.vq = float(rng.below(1000)) / 7.0f;
  c.vi_reg = float(rng.below(1000)) / 3.0f;
  c.vr = 0x3F800000u | (rng.u32() & 0x7FFFFF);
  c.sa = rng.below(16) * 8;
  c.fcr31 = rng.u32() & (1u << 23);
  c.gpr[0] = Reg128{};
  c.vf[0] = Reg128{};
  c.vf[0].f[3] = 1.0f;
  c.vi[0] = 0;
  // Bounded arguments for the hand-written control-flow functions.
  c.gpr[difftest::a0].sd[0] = int64_t(rng.below(12)) - 2;
  c.gpr[difftest::a1].sd[0] = rng.below(100);
  c.gpr[difftest::s0].sd[0] = difftest::kBuffer;
  c.gpr[difftest::sp].sd[0] = difftest::kStackTop;
  c.gpr[difftest::ra].sd[0] = int64_t(int32_t(kReturnSentinel));
}

// Compares architectural state; returns a description of the first mismatch.
const char* compare(const Machine& x, const Machine& y) {
  const Context &a = x.c, &b = y.c;
  if (std::memcmp(a.gpr, b.gpr, sizeof a.gpr)) return "gpr";
  if (std::memcmp(&a.hi, &b.hi, 16) || std::memcmp(&a.lo, &b.lo, 16)) return "hi/lo";
  if (a.sa != b.sa) return "sa";
  if (std::memcmp(a.fpr, b.fpr, sizeof a.fpr) || a.facc != b.facc || a.fcr31 != b.fcr31) return "fpu";
  if (std::memcmp(a.vf, b.vf, sizeof a.vf) || std::memcmp(a.vi, b.vi, sizeof a.vi) ||
      std::memcmp(&a.vacc, &b.vacc, 16))
    return "vu0 registers";
  if (std::memcmp(&a.vq, &b.vq, 4) || std::memcmp(&a.vi_reg, &b.vi_reg, 4) || a.vr != b.vr ||
      a.vclip != b.vclip || a.vstatus != b.vstatus || a.vmac != b.vmac ||
      std::memcmp(a.vu0_ctrl, b.vu0_ctrl, sizeof a.vu0_ctrl))
    return "vu0 control";
  if (std::memcmp(a.vu0_mem, b.vu0_mem, sizeof a.vu0_mem)) return "vu0 memory";
  if (std::memcmp(a.cop0, b.cop0, sizeof a.cop0)) return "cop0";
  if (std::memcmp(x.ram.data() + difftest::kBuffer, y.ram.data() + difftest::kBuffer, difftest::kBufferSize))
    return "memory";
  if (std::memcmp(x.spr.data(), y.spr.data(), kScratchSize)) return "scratchpad";
  return nullptr;
}

}  // namespace

int main() {
  const difftest::Program prog = difftest::build_program();
  difftest_register();

  QuietHooks hooks;
  Machine ref, gen;
  for (Machine* m : {&ref, &gen}) {
    m->c.reset();
    m->c.rdram = m->ram.data();
    m->c.scratch = m->spr.data();
    m->c.hooks = &hooks;
    std::memcpy(m->ram.data() + difftest::kBase, prog.words.data(), prog.words.size() * 4);
  }

  set_interpreter_native_calls(false);  // the interpreter is the reference
  int failed = 0, passed = 0, missing = 0;
  difftest::Rng rng(12345);
  for (size_t i = 0; i < prog.functions.size(); ++i) {
    const uint32_t addr = prog.functions[i];
    const rt::RecompFn fn = rt::lookup(gen.c, addr);
    if (!fn) {
      std::printf("MISSING %s (0x%08x): no recompiled function\n", prog.names[i].c_str(), addr);
      ++missing;
      continue;
    }
    for (int trial = 0; trial < 24; ++trial) {
      randomize(ref.c, rng);
      if (prog.names[i] == "fib") ref.c.gpr[difftest::a0].sd[0] = rng.below(12);  // fib needs a0 >= 0
      for (uint32_t b = 0; b < difftest::kBufferSize; ++b) ref.ram[difftest::kBuffer + b] = uint8_t(rng.u32());
      gen.c = ref.c;
      gen.c.rdram = gen.ram.data();
      gen.c.scratch = gen.spr.data();
      std::memcpy(gen.ram.data() + difftest::kBuffer, ref.ram.data() + difftest::kBuffer, difftest::kBufferSize);
      std::memcpy(gen.spr.data(), ref.spr.data(), kScratchSize);

      const RunResult r = interpret_call(ref.c, addr, 1'000'000);
      gen.c.gpr[31].sd[0] = int32_t(kReturnSentinel);  // as interpret_call sets it
      fn(gen.c);
      const char* diff = r.reason != StopReason::Returned ? "interpreter did not return" : compare(ref, gen);
      if (diff) {
        std::printf("FAILED %s (0x%08x) trial %d: %s differs\n", prog.names[i].c_str(), addr, trial, diff);
        ++failed;
        break;
      }
      ++passed;
    }
  }
  // Entry hooks: one that observes sees the call and lets the function run;
  // one that returns true replaces it (gpr v0 stays as the hook left it).
  {
    static uint32_t seen = 0;
    const uint32_t addr = prog.functions.front();
    const rt::RecompFn fn = rt::lookup(gen.c, addr);
    rt::set_all_entry_hooks([](Context&, uint32_t a) { seen = a; return false; });
    gen.c.gpr[31].sd[0] = int32_t(kReturnSentinel);
    if (fn) fn(gen.c);
    if (seen != addr) { std::printf("FAILED entry hook: saw 0x%08x, expected 0x%08x\n", seen, addr); ++failed; }
    rt::set_all_entry_hooks(nullptr);
    rt::set_entry_hook(0, addr, [](Context& c, uint32_t) { c.gpr[2].sd[0] = 0x1234; return true; });
    gen.c.gpr[2].sd[0] = 0;
    if (fn) fn(gen.c);
    if (gen.c.gpr[2].sd[0] != 0x1234) { std::printf("FAILED entry hook did not replace the function\n"); ++failed; }
    rt::set_entry_hook(0, addr, nullptr);
  }
  std::printf("%zu functions, %zu ops covered: %d runs passed, %d failed, %d missing, %d unimplemented\n",
              prog.functions.size(), prog.covered_ops.size(), passed, failed, missing, hooks.failures);
  return failed || missing || hooks.failures ? 1 : 0;
}
