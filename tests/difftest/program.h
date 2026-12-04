// SPDX-License-Identifier: GPL-3.0-or-later
//
// Synthetic EE program for differential tests (interpreter vs generated C++).
// Built deterministically, so the generator (which writes the binary that
// ballas-recomp compiles) and the test (which loads it into RAM) agree.
// No game code is involved.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "r5900/disasm.h"

namespace difftest {

using ballas::r5900::Op;

constexpr uint32_t kBase = 0x00100000;
constexpr uint32_t kBuffer = 0x00200000;  // s0 points here; random memory ops stay in [kBuffer, kBuffer + 4K)
constexpr uint32_t kBufferSize = 0x2000;  // includes the stack at the top
constexpr uint32_t kStackTop = kBuffer + kBufferSize - 0x100;

// Deterministic PRNG (xorshift64*), independent of the standard library.
struct Rng {
  uint64_t s;
  explicit Rng(uint64_t seed) : s(seed ? seed : 1) {}
  uint64_t next() {
    s ^= s >> 12; s ^= s << 25; s ^= s >> 27;
    return s * 0x2545F4914F6CDD1Dull;
  }
  uint32_t u32() { return uint32_t(next() >> 32); }
  uint32_t below(uint32_t n) { return uint32_t((next() >> 33) % n); }
};

// Minimal assembler with label fixups.
class Asm {
 public:
  explicit Asm(uint32_t base) : base_(base) {}
  uint32_t here() const { return base_ + uint32_t(words_.size() * 4); }
  void label(const std::string& name) { labels_[name] = here(); }
  void emit(uint32_t w) { words_.push_back(w); }
  // Relative branch whose 16-bit offset points at a label.
  void branch(uint32_t w_without_offset, const std::string& target) {
    fixups_.push_back({words_.size(), target, Fix::Branch});
    emit(w_without_offset);
  }
  void jump(uint32_t opcode, const std::string& target) {  // j / jal
    fixups_.push_back({words_.size(), target, Fix::Jump});
    emit(opcode << 26);
  }
  void hi(uint32_t rt, const std::string& target) {  // lui rt, %hi(target) (no carry adjust: lo is ori)
    fixups_.push_back({words_.size(), target, Fix::Hi});
    emit((0x0Fu << 26) | (rt << 16));
  }
  void lo(uint32_t rt, const std::string& target) {  // ori rt, rt, %lo(target)
    fixups_.push_back({words_.size(), target, Fix::Lo});
    emit((0x0Du << 26) | (rt << 21) | (rt << 16));
  }
  void word_of(const std::string& target) {
    fixups_.push_back({words_.size(), target, Fix::Word});
    emit(0);
  }
  uint32_t addr(const std::string& name) const { return labels_.at(name); }
  std::vector<uint32_t> finish() {
    for (const auto& f : fixups_) {
      const uint32_t t = labels_.at(f.target);
      uint32_t& w = words_[f.index];
      const uint32_t pc = base_ + uint32_t(f.index * 4);
      switch (f.kind) {
        case Fix::Branch: w |= ((t - (pc + 4)) >> 2) & 0xFFFF; break;
        case Fix::Jump: w |= (t >> 2) & 0x03FFFFFF; break;
        case Fix::Hi: w |= t >> 16; break;
        case Fix::Lo: w |= t & 0xFFFF; break;
        case Fix::Word: w = t; break;
      }
    }
    return words_;
  }

 private:
  enum class Fix { Branch, Jump, Hi, Lo, Word };
  struct Fixup {
    size_t index;
    std::string target;
    Fix kind;
  };
  uint32_t base_;
  std::vector<uint32_t> words_;
  std::map<std::string, uint32_t> labels_;
  std::vector<Fixup> fixups_;
};

// Encoders.
constexpr uint32_t I(uint32_t op, uint32_t rs, uint32_t rt, uint32_t imm) {
  return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF);
}
constexpr uint32_t R(uint32_t rs, uint32_t rt, uint32_t rd, uint32_t sa, uint32_t fn) {
  return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | fn;
}
constexpr uint32_t ADDIU(uint32_t rt, uint32_t rs, int imm) { return I(0x09, rs, rt, uint32_t(imm)); }
constexpr uint32_t ADDU(uint32_t rd, uint32_t rs, uint32_t rt) { return R(rs, rt, rd, 0, 0x21); }
constexpr uint32_t SLL(uint32_t rd, uint32_t rt, uint32_t sa) { return R(0, rt, rd, sa, 0x00); }
constexpr uint32_t SLTIU(uint32_t rt, uint32_t rs, int imm) { return I(0x0B, rs, rt, uint32_t(imm)); }
constexpr uint32_t LW(uint32_t rt, uint32_t rs, int off) { return I(0x23, rs, rt, uint32_t(off)); }
constexpr uint32_t SW(uint32_t rt, uint32_t rs, int off) { return I(0x2B, rs, rt, uint32_t(off)); }
constexpr uint32_t SD(uint32_t rt, uint32_t rs, int off) { return I(0x3F, rs, rt, uint32_t(off)); }
constexpr uint32_t LD(uint32_t rt, uint32_t rs, int off) { return I(0x37, rs, rt, uint32_t(off)); }
constexpr uint32_t JR(uint32_t rs) { return R(rs, 0, 0, 0, 0x08); }
constexpr uint32_t JALR(uint32_t rd, uint32_t rs) { return R(rs, 0, rd, 0, 0x09); }
constexpr uint32_t BEQ(uint32_t rs, uint32_t rt) { return I(0x04, rs, rt, 0); }
constexpr uint32_t BNE(uint32_t rs, uint32_t rt) { return I(0x05, rs, rt, 0); }
constexpr uint32_t BEQL(uint32_t rs, uint32_t rt) { return I(0x14, rs, rt, 0); }
constexpr uint32_t BNEL(uint32_t rs, uint32_t rt) { return I(0x15, rs, rt, 0); }
constexpr uint32_t BLEZ(uint32_t rs) { return I(0x06, rs, 0, 0); }
constexpr uint32_t BLTZAL(uint32_t rs) { return I(0x01, rs, 0x10, 0); }
constexpr uint32_t BGEZAL(uint32_t rs) { return I(0x01, rs, 0x11, 0); }
constexpr uint32_t NOP = 0;

enum : uint32_t { zero = 0, at = 1, v0 = 2, v1 = 3, a0 = 4, a1 = 5, t0 = 8, t1 = 9, t2 = 10, s0 = 16, s1 = 17,
                  t9 = 25, sp = 29, ra = 31 };

inline bool fuzzable(Op op) {
  using namespace ballas::r5900;
  const uint32_t fl = info(op).flags;
  if (fl & (F_INVALID | F_BRANCH | F_JUMP | F_JUMP_REG | F_EXCEPTION | F_VU0_MICRO)) return false;
  switch (op) {
    case Op::ERET: case Op::SYSCALL: case Op::BREAK: case Op::VCALLMS: case Op::VCALLMSR:
    case Op::PDIVBW: case Op::PDIVUW: case Op::PDIVW: case Op::PHMADH: case Op::PHMSBH: case Op::PMADDH:
    case Op::PMADDUW: case Op::PMADDW: case Op::PMFHL_LH: case Op::PMFHL_SH: case Op::PMFHL_SLW:
    case Op::PMSUBH: case Op::PMSUBW: case Op::PMULTH:
      return false;
    default:
      return true;
  }
}

// Samples random instruction words for every fuzzable op.
inline std::map<Op, std::vector<uint32_t>> sample_ops(Rng& rng) {
  using namespace ballas::r5900;
  std::map<Op, std::vector<uint32_t>> pool;
  for (int i = 0; i < 4'000'000; ++i) {
    uint32_t w = rng.u32();
    // Bias towards the sparse opcode spaces (SPECIAL, REGIMM, COP0-2, MMI).
    switch (i % 6) {
      case 0: w &= 0x03FFFFFF; break;
      case 1: w = (w & 0x03FFFFFF) | (0x1Cu << 26); break;
      case 2: w = (w & 0x03FFFFFF) | (0x11u << 26); break;
      case 3: w = (w & 0x03FFFFFF) | (0x12u << 26); break;
      case 4: w = (w & 0x01FFFFFF) | (0x12u << 26) | (1u << 25); break;  // VU0 macro ops
      default: break;
    }
    const Insn in = decode(w, 0);
    if (!fuzzable(in.op)) continue;
    auto& v = pool[in.op];
    if (v.size() < 64) v.push_back(w);
  }
  return pool;
}

// Makes a sampled word safe to run: memory accesses use s0 as base with a
// small aligned offset, and nothing writes s0 or ra.
inline bool sanitize(uint32_t& w, Rng& rng) {
  using namespace ballas::r5900;
  Insn in = decode(w, 0);
  const uint32_t rt = in.rt(), rd = in.rd();
  if (in.has_flag(F_LOAD) || in.has_flag(F_STORE) || in.op == Op::CACHE || in.op == Op::PREF) {
    uint32_t off = rng.below(0xF00);
    switch (in.op) {
      case Op::LH: case Op::LHU: case Op::SH: off &= ~1u; break;
      case Op::LW: case Op::LWU: case Op::SW: case Op::LWC1: case Op::SWC1: off &= ~3u; break;
      case Op::LD: case Op::SD: off &= ~7u; break;
      default: break;
    }
    w = (w & 0xFC1F0000u) | (s0 << 21) | off;
    in = decode(w, 0);
    if (!in.has_flag(F_STORE) && (in.rt() == s0 || in.rt() == ra)) return false;
    return true;
  }
  if (rt == s0 || rt == ra || rd == s0 || rd == ra) return false;
  return true;
}

struct Program {
  std::vector<uint32_t> words;        // loaded at kBase
  std::vector<uint32_t> functions;    // entry points to test
  std::vector<std::string> names;
  std::vector<Op> covered_ops;        // ops present in the random functions
};

inline Program build_program() {
  Rng rng(0xBA11A5);
  Asm a(kBase);
  Program p;
  std::vector<std::string> fn_labels;

  // Entry: calls every test function once so the analyzer finds them as jal targets.
  a.label("entry");
  const int kRandomFunctions = 160;
  std::vector<std::string> hand = {"loop_sum", "likely", "nested_call", "indirect_call", "switch4",
                                   "tail_jump", "link_branches", "tail_branch", "fib"};
  for (const auto& h : hand) fn_labels.push_back(h);
  for (int i = 0; i < kRandomFunctions; ++i) fn_labels.push_back("rand" + std::to_string(i));
  for (const auto& l : fn_labels) { a.jump(0x03, l); a.emit(NOP); }
  a.emit(JR(ra)); a.emit(NOP);

  // v0 = a0 + (a0-1) + ... + 1
  a.label("loop_sum");
  a.emit(ADDIU(v0, zero, 0));
  a.branch(BLEZ(a0), "loop_sum_end");
  a.emit(NOP);
  a.label("loop_sum_top");
  a.emit(ADDU(v0, v0, a0));
  a.emit(ADDIU(a0, a0, -1));
  a.branch(BNE(a0, zero), "loop_sum_top");
  a.emit(NOP);
  a.label("loop_sum_end");
  a.emit(JR(ra)); a.emit(NOP);

  // Likely branches: delay slot runs only when taken.
  a.label("likely");
  a.emit(ADDIU(v0, zero, 0));
  a.branch(BEQL(a0, zero), "likely_1");
  a.emit(ADDIU(v0, v0, 1));
  a.emit(ADDIU(v0, v0, 0x10));
  a.label("likely_1");
  a.branch(BNEL(a0, zero), "likely_2");
  a.emit(ADDIU(v0, v0, 0x100));
  a.emit(ADDIU(v0, v0, 0x1000));
  a.label("likely_2");
  a.emit(JR(ra)); a.emit(NOP);

  // Leaf used by the call tests.
  a.label("leaf");
  a.emit(ADDU(v0, a0, a1));
  a.emit(JR(ra));
  a.emit(ADDIU(v0, v0, 7));  // runs in the delay slot of the return

  // Saves ra on the stack, calls leaf twice.
  a.label("nested_call");
  a.emit(ADDIU(sp, sp, -32));
  a.emit(SD(ra, sp, 0));
  a.jump(0x03, "leaf");
  a.emit(ADDIU(a1, zero, 3));
  a.emit(ADDU(a0, v0, zero));
  a.jump(0x03, "leaf");
  a.emit(NOP);
  a.emit(LD(ra, sp, 0));
  a.emit(JR(ra));
  a.emit(ADDIU(sp, sp, 32));

  // jalr through a register.
  a.label("indirect_call");
  a.emit(ADDIU(sp, sp, -32));
  a.emit(SD(ra, sp, 0));
  a.hi(t9, "leaf");
  a.lo(t9, "leaf");
  a.emit(JALR(ra, t9));
  a.emit(ADDIU(a1, zero, 5));
  a.emit(LD(ra, sp, 0));
  a.emit(JR(ra));
  a.emit(ADDIU(sp, sp, 32));

  // CodeWarrior-style switch through a jump table.
  a.label("switch4");
  a.emit(SLTIU(at, a0, 4));
  a.branch(BEQ(at, zero), "switch4_default");
  a.emit(SLL(t0, a0, 2));
  a.hi(t1, "switch4_table");
  a.lo(t1, "switch4_table");
  a.emit(ADDU(t0, t0, t1));
  a.emit(LW(t0, t0, 0));
  a.emit(JR(t0));
  a.emit(NOP);
  for (int i = 0; i < 4; ++i) {
    a.label("switch4_case" + std::to_string(i));
    a.emit(JR(ra));
    a.emit(ADDIU(v0, zero, 10 * (i + 1)));
  }
  a.label("switch4_default");
  a.emit(JR(ra));
  a.emit(ADDIU(v0, zero, -1));

  // j to another function (tail call), with work in the delay slot.
  a.label("tail_jump");
  a.jump(0x02, "leaf");
  a.emit(ADDIU(a1, a1, 100));

  // bltzal/bgezal link even when not taken.
  a.label("link_branches");
  a.emit(ADDU(t2, ra, zero));
  a.emit(ADDIU(v0, zero, 0));
  a.branch(BLTZAL(a0), "link_target");
  a.emit(ADDIU(v0, v0, 1));
  a.emit(ADDU(v1, ra, zero));  // ra = address after the slot when not taken
  a.branch(BGEZAL(a0), "link_target");
  a.emit(ADDIU(v0, v0, 2));
  a.emit(JR(t2));
  a.emit(NOP);
  a.label("link_target");
  a.emit(JR(t2));
  a.emit(ADDIU(v0, v0, 0x40));

  // Conditional branch to another function (tail branch).
  a.label("tail_branch");
  a.branch(BEQ(a0, zero), "loop_sum");
  a.emit(ADDIU(v1, zero, 9));
  a.emit(JR(ra));
  a.emit(ADDIU(v0, zero, 0x55));

  // Recursive fib(a0) with a stack frame.
  a.label("fib");
  a.emit(SLTIU(at, a0, 2));
  a.branch(BEQ(at, zero), "fib_rec");
  a.emit(NOP);
  a.emit(JR(ra));
  a.emit(ADDU(v0, a0, zero));
  a.label("fib_rec");
  a.emit(ADDIU(sp, sp, -32));
  a.emit(SD(ra, sp, 0));
  a.emit(SD(a0, sp, 8));
  a.jump(0x03, "fib");
  a.emit(ADDIU(a0, a0, -1));
  a.emit(SD(v0, sp, 16));
  a.emit(LD(a0, sp, 8));
  a.jump(0x03, "fib");
  a.emit(ADDIU(a0, a0, -2));
  a.emit(LD(t0, sp, 16));
  a.emit(ADDU(v0, v0, t0));
  a.emit(LD(ra, sp, 0));
  a.emit(JR(ra));
  a.emit(ADDIU(sp, sp, 32));

  // Random straight-line functions covering every fuzzable op.
  auto pool = sample_ops(rng);
  std::vector<Op> ops;
  for (const auto& [op, v] : pool) ops.push_back(op);
  p.covered_ops = ops;
  size_t op_cursor = 0;
  for (int i = 0; i < kRandomFunctions; ++i) {
    a.label("rand" + std::to_string(i));
    for (int n = 0; n < 48; ++n) {
      for (;;) {
        // Walk all ops in order first so each one appears, then pick randomly.
        const Op op = op_cursor < ops.size() ? ops[op_cursor] : ops[rng.below(uint32_t(ops.size()))];
        const auto& v = pool[op];
        uint32_t w = v[rng.below(uint32_t(v.size()))];
        if (!sanitize(w, rng)) {
          w = v[rng.below(uint32_t(v.size()))];
          if (!sanitize(w, rng)) { if (op_cursor < ops.size()) ++op_cursor; continue; }
        }
        if (op_cursor < ops.size()) ++op_cursor;
        a.emit(w);
        break;
      }
    }
    a.emit(JR(ra));
    a.emit(NOP);
  }

  // Data after the code.
  a.label("switch4_table");
  for (int i = 0; i < 4; ++i) a.word_of("switch4_case" + std::to_string(i));

  for (const auto& l : fn_labels) {
    p.functions.push_back(a.addr(l));
    p.names.push_back(l);
  }
  p.words = a.finish();
  return p;
}

}  // namespace difftest
