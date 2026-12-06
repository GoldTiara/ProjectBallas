// SPDX-License-Identifier: GPL-3.0-or-later
#include "analysis/analyzer.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <unordered_set>

#include "r5900/disasm.h"
#include "r5900/regs.h"

namespace ballas::analysis {

namespace {

using r5900::Insn;
using r5900::Op;

bool is_prologue(uint32_t w) { return (w >> 16) == 0x27BD && (w & 0x8000); }  // addiu sp, sp, -N

// Unconditional control transfer that ends a function: jr, j, b, eret.
bool is_terminator(uint32_t w) {
  Insn in = r5900::decode(w, 0);
  return in.op == Op::JR || in.op == Op::J || in.op == Op::ERET ||
         (in.op == Op::BEQ && in.rs() == 0 && in.rt() == 0);
}

template <typename T>
void sort_unique(std::vector<T>& v) {
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
}

struct TraceOut {
  Function fn;
  bool clean = true;         // no invalid instruction / no exit from the module
  uint32_t suspicious = 0;   // instructions compilers do not emit (traps, daddi)
  std::string fail_reason;   // set when a non-strict trace fails
  std::vector<uint32_t> covered;  // instruction addresses
};

class ModuleAnalyzer {
 public:
  ModuleAnalyzer(const game::Module& m, const Options& opt, bool is_main) : m_(m), opt_(opt), is_main_(is_main) {}

  const game::Module& module() const { return m_; }

  // Runs one discovery round. Returns true if the seed set changed.
  bool round(const std::set<uint32_t>& external_calls);

  // jal targets found in confirmed code that point outside this module.
  std::set<uint32_t> outgoing_calls() const;

  ModuleResult result() const;

 private:
  bool in_code(uint32_t a) const { return (a & 3) == 0 && a >= m_.code_start && a < m_.code_end; }
  Insn at(uint32_t a) const { return r5900::decode(m_.word(a), a); }
  uint32_t limit_after(uint32_t start) const;
  uint32_t strong_limit_after(uint32_t start) const;
  TraceOut trace(uint32_t start, uint32_t limit, bool strict) const;
  bool resolve_jump_table(uint32_t jr_addr, uint32_t start, uint32_t limit, JumpTable& jt) const;
  std::optional<uint32_t> const_value(uint32_t from, int reg, uint32_t start, int depth) const;
  bool inside_function(uint32_t a) const;
  bool looks_like_boundary(uint32_t a) const;
  bool try_weak(uint32_t addr, uint32_t kind, bool need_prologue);
  void fill_gaps();
  void trace_all();
  void initial_seeds();

  const game::Module& m_;
  const Options& opt_;
  bool is_main_;
  std::map<uint32_t, uint32_t> seeds_;          // start -> SeedKind bits
  std::map<uint32_t, uint32_t> weak_accepted_;  // persists across rounds
  std::map<uint32_t, TraceOut> traced_;         // start -> trace
  std::vector<uint8_t> covered_;                // per word, 1 if covered by a clean function
  uint32_t strong_lo_ = 0, strong_hi_ = 0;      // span of functions seeded by entry/jal
  bool initialized_ = false;
};

uint32_t ModuleAnalyzer::strong_limit_after(uint32_t start) const {
  for (auto it = seeds_.upper_bound(start); it != seeds_.end() && it->first < m_.code_end; ++it)
    if (it->second & (kSeedEntry | kSeedJal | kSeedExternalJal)) return it->first;
  return m_.code_end;
}

uint32_t ModuleAnalyzer::limit_after(uint32_t start) const {
  auto it = seeds_.upper_bound(start);
  return it == seeds_.end() ? m_.code_end : std::min(it->first, m_.code_end);
}

bool ModuleAnalyzer::inside_function(uint32_t a) const {
  auto it = traced_.upper_bound(a);
  if (it == traced_.begin()) return false;
  --it;
  return a > it->first && a < it->second.fn.end;
}

std::optional<uint32_t> ModuleAnalyzer::const_value(uint32_t from, int reg, uint32_t start, int depth) const {
  if (depth > 4 || reg == 0) return reg == 0 ? std::optional<uint32_t>(0) : std::nullopt;
  for (uint32_t p = from, n = 0; p >= start && p >= m_.base && n < 24; p -= 4, ++n) {
    Insn i = at(p);
    if (r5900::gpr_dest(i) != reg) continue;
    switch (i.op) {
      case Op::LUI: return i.uimm() << 16;
      case Op::ADDIU:
      case Op::DADDIU:
        if (auto b = const_value(p - 4, i.rs(), start, depth + 1)) return *b + uint32_t(i.simm());
        return std::nullopt;
      case Op::ORI:
        if (auto b = const_value(p - 4, i.rs(), start, depth + 1)) return *b | i.uimm();
        return std::nullopt;
      default: return std::nullopt;
    }
  }
  return std::nullopt;
}

// Resolves the CodeWarrior switch pattern:
//   sltiu at, idx, N ; beqz at, default ; sll t, idx, 2 ; lui b, hi ; addiu b, b, lo
//   addu t, t, b ; lw t, off(t) ; jr t
bool ModuleAnalyzer::resolve_jump_table(uint32_t jr_addr, uint32_t start, uint32_t limit, JumpTable& jt) const {
  const int target_reg = at(jr_addr).rs();
  uint32_t p = jr_addr - 4;
  int base_reg = -1;
  int32_t off = 0;
  for (int n = 0; n < 12 && p >= start; ++n, p -= 4) {
    Insn i = at(p);
    if (i.op == Op::LW && i.rt() == target_reg) { base_reg = i.rs(); off = i.simm(); break; }
    if (r5900::gpr_dest(i) == target_reg) return false;
  }
  if (base_reg < 0) return false;
  std::optional<uint32_t> table;
  uint32_t addu_at = 0;
  for (uint32_t q = p - 4, n = 0; q >= start && n < 12; q -= 4, ++n) {
    Insn i = at(q);
    if ((i.op == Op::ADDU || i.op == Op::DADDU) && i.rd() == base_reg) {
      table = const_value(q - 4, i.rs(), start, 0);
      if (!table) table = const_value(q - 4, i.rt(), start, 0);
      addu_at = q;
      break;
    }
    if (r5900::gpr_dest(i) == base_reg) return false;
  }
  if (!table) return false;
  const uint32_t tbl = *table + uint32_t(off);

  // Bound from "sltiu rX, idx, N" shortly before.
  uint32_t count = 0;
  for (uint32_t q = addu_at - 4, n = 0; q >= start && n < 24; q -= 4, ++n) {
    Insn i = at(q);
    if (i.op == Op::SLTIU) { count = i.uimm(); break; }
  }
  const uint32_t cap = count ? count : 1024;
  for (uint32_t k = 0; k < cap; ++k) {
    const uint32_t ea = tbl + 4 * k;
    if (!m_.contains(ea) || ea + 4 > m_.end()) return !jt.targets.empty() && count == 0;
    const uint32_t t = m_.word(ea);
    if ((t & 3) || t < start || t >= limit) {
      if (count) return false;
      break;
    }
    jt.targets.push_back(t);
  }
  jt.jr_addr = jr_addr;
  jt.table_addr = tbl;
  return !jt.targets.empty();
}

TraceOut ModuleAnalyzer::trace(uint32_t start, uint32_t limit, bool strict) const {
  TraceOut out;
  Function& f = out.fn;
  f.start = start;
  std::unordered_set<uint32_t> seen;
  std::vector<uint32_t> work{start};
  uint32_t maxa = start;
  auto fail = [&](const char* why) {
    out.clean = false;
    if (out.fail_reason.empty()) out.fail_reason = why;
  };
  auto internal = [&](uint32_t t) { return t >= start && t < limit; };

  while (!work.empty()) {
    uint32_t a = work.back();
    work.pop_back();
    while (true) {
      if (seen.count(a)) break;
      if (a >= limit && a != start) {
        f.falls_through = true;
        break;
      }
      if (!in_code(a)) { fail("left the code region"); break; }
      Insn in = at(a);
      if (in.op == Op::INVALID) { fail("invalid instruction"); break; }
      seen.insert(a);
      maxa = std::max(maxa, a);
      if ((in.has_flag(r5900::F_EXCEPTION) && in.op != Op::SYSCALL && in.op != Op::BREAK) || in.op == Op::DADDI)
        ++out.suspicious;
      if (!in.has_delay_slot()) {
        if (in.op == Op::ERET) break;
        a += 4;
        continue;
      }
      const uint32_t ds = a + 4;
      if (!in_code(ds) || at(ds).op == Op::INVALID) { fail("invalid delay slot"); break; }
      seen.insert(ds);
      maxa = std::max(maxa, ds);

      if (in.has_flag(r5900::F_BRANCH)) {
        const uint32_t t = in.branch_target();
        const bool always = (in.op == Op::BEQ && in.rs() == 0 && in.rt() == 0) ||
                            ((in.op == Op::BGEZ || in.op == Op::BGEZAL) && in.rs() == 0);
        if (in.has_flag(r5900::F_LINK)) {  // bal / bltzal / bgezal: a call
          f.calls.push_back(t);
          a = ds + 4;
          continue;
        }
        if (internal(t)) work.push_back(t);
        else f.tail_calls.push_back(t);
        if (always) break;
        a = ds + 4;
        continue;
      }
      if (in.op == Op::J) {
        const uint32_t t = in.branch_target();
        if (internal(t) && !seeds_.count(t)) work.push_back(t);
        else f.tail_calls.push_back(t);
        break;
      }
      if (in.op == Op::JAL) {
        f.calls.push_back(in.branch_target());
        a = ds + 4;
        continue;
      }
      if (in.op == Op::JALR) {
        f.jalr_sites.push_back(a);
        a = ds + 4;
        continue;
      }
      if (in.op == Op::JR) {
        if (in.rs() != 31) {
          JumpTable jt;
          bool ok = resolve_jump_table(a, start, limit, jt);
          if (!ok) {
            // A case label can look like an entry point (switch tables are
            // runs of code pointers, like vtables); only calls bound the
            // function here.
            const uint32_t strong = strong_limit_after(start);
            if (strong > limit) {
              jt = JumpTable{};
              ok = resolve_jump_table(a, start, strong, jt);
              if (ok) limit = strong;
            }
          }
          if (ok) {
            for (uint32_t t : jt.targets) work.push_back(t);
            f.jump_tables.push_back(std::move(jt));
          } else {
            f.unresolved_jr.push_back(a);
          }
        }
        break;
      }
      break;  // other delay-slot instructions do not exist
    }
    if (!strict && !out.clean) break;
  }
  f.end = maxa + 4;
  f.insn_count = uint32_t(seen.size());
  sort_unique(f.calls);
  sort_unique(f.tail_calls);
  out.covered.assign(seen.begin(), seen.end());
  return out;
}

void ModuleAnalyzer::initial_seeds() {
  if (is_main_ && in_code(opt_.entry)) seeds_[opt_.entry] |= kSeedEntry;
  // Linear sweep for jal targets; refined in later rounds from confirmed code only.
  for (uint32_t a = m_.code_start; a + 4 <= m_.code_end; a += 4) {
    Insn in = at(a);
    if (in.op == Op::JAL) {
      const uint32_t t = in.branch_target();
      if (in_code(t)) seeds_[t] |= kSeedJal;
    }
  }
}

void ModuleAnalyzer::trace_all() {
  traced_.clear();
  covered_.assign(m_.bytes.size() / 4, 0);
  for (auto it = seeds_.begin(); it != seeds_.end();) {
    if (!in_code(it->first) || at(it->first).op == Op::INVALID) {
      it = seeds_.erase(it);
      continue;
    }
    TraceOut t = trace(it->first, limit_after(it->first), /*strict=*/true);
    t.fn.seeds = it->second;
    if (t.clean)
      for (uint32_t a : t.covered) covered_[(a - m_.base) / 4] = 1;
    traced_[it->first] = std::move(t);
    ++it;
  }
  strong_lo_ = UINT32_MAX;
  strong_hi_ = 0;
  for (auto& [start, t] : traced_)
    if (t.clean && (t.fn.seeds & (kSeedEntry | kSeedJal))) {
      strong_lo_ = std::min(strong_lo_, start);
      strong_hi_ = std::max(strong_hi_, t.fn.end);
    }
}

// True if the code just before `a` ends a function: optional zero padding,
// preceded by a terminator and its delay slot.
bool ModuleAnalyzer::looks_like_boundary(uint32_t a) const {
  if (a <= m_.code_start) return true;
  uint32_t p = a - 4;
  for (int n = 0; n < 32 && p >= m_.code_start && m_.word(p) == 0; ++n) p -= 4;
  if (p < m_.code_start) return true;
  if (is_terminator(m_.word(p))) return true;  // its delay slot was a nop we skipped
  return p >= m_.code_start + 4 && is_terminator(m_.word(p - 4));
}

bool ModuleAnalyzer::try_weak(uint32_t addr, uint32_t kind, bool need_prologue) {
  if (!in_code(addr)) return false;
  if (auto it = seeds_.find(addr); it != seeds_.end()) {
    it->second |= kind;
    weak_accepted_[addr] |= kind;
    return false;
  }
  if (inside_function(addr)) return false;
  if (need_prologue && !is_prologue(m_.word(addr))) return false;
  const bool prologue = is_prologue(m_.word(addr));
  if (!prologue && !looks_like_boundary(addr)) return false;
  // Outside the span of called code (i.e. inside data), demand a prologue.
  const bool outside = addr < strong_lo_ || addr >= strong_hi_;
  if (outside && !prologue) return false;
  TraceOut t = trace(addr, limit_after(addr), /*strict=*/false);
  if (!t.clean || t.fn.insn_count < 2 || t.suspicious) return false;
  seeds_[addr] |= kind;
  weak_accepted_[addr] |= kind;
  t.fn.seeds = seeds_[addr];
  traced_[addr] = std::move(t);
  return true;
}

bool ModuleAnalyzer::round(const std::set<uint32_t>& external_calls) {
  if (!initialized_) {
    initial_seeds();
    initialized_ = true;
  }
  const auto before = seeds_;
  trace_all();

  // Rebuild seeds from confirmed (clean) code only.
  std::map<uint32_t, uint32_t> next;
  if (is_main_ && in_code(opt_.entry)) next[opt_.entry] |= kSeedEntry;
  for (auto& [start, t] : traced_) {
    if (!t.clean) continue;
    for (uint32_t c : t.fn.calls)
      if (in_code(c)) next[c] |= kSeedJal;
    for (uint32_t c : t.fn.tail_calls)
      if (in_code(c) && seeds_.count(c)) next[c] |= kSeedJal;
  }
  for (auto& [a, k] : weak_accepted_) next[a] |= k;
  seeds_ = next;
  trace_all();

  // Weak candidates: code pointers in data, lui/addiu constants, prologue scan.
  // Switch jump tables hold case labels inside their function, not entry
  // points: taking them for functions would cut the switch's function short.
  std::unordered_set<uint32_t> table_words;
  for (auto& [start, t] : traced_)
    for (const JumpTable& jt : t.fn.jump_tables)
      for (size_t k = 0; k < jt.targets.size(); ++k) table_words.insert(jt.table_addr + uint32_t(k) * 4);
  std::vector<std::pair<uint32_t, uint32_t>> cands;  // (addr, kind)
  for (uint32_t a = m_.base; a + 4 <= m_.end(); a += 4) {
    if (a < m_.code_end && covered_[(a - m_.base) / 4]) continue;
    if (table_words.count(a)) continue;
    const uint32_t v = m_.word(a);
    if (!in_code(v)) continue;
    // Accept data pointers to a prologue, or runs of code pointers (vtables).
    bool run = false;
    for (int d : {-4, 4}) {
      const uint32_t n = a + d;
      if (m_.contains(n) && n + 4 <= m_.end() && in_code(m_.word(n))) run = true;
    }
    cands.emplace_back(v, run ? kSeedDataPtr : (kSeedDataPtr | 0x80000000u));
  }
  for (auto& [start, t] : traced_) {
    if (!t.clean) continue;
    for (uint32_t a : t.covered) {
      Insn in = at(a);
      if (in.op != Op::LUI) continue;
      for (uint32_t b = a + 4; b < a + 20 && in_code(b); b += 4) {
        Insn j = at(b);
        if ((j.op == Op::ADDIU || j.op == Op::ORI) && j.rs() == in.rt()) {
          const uint32_t v = j.op == Op::ADDIU ? (in.uimm() << 16) + uint32_t(j.simm()) : (in.uimm() << 16) | j.uimm();
          cands.emplace_back(v, kSeedCodeConst);
          break;
        }
        if (r5900::gpr_dest(j) == in.rt()) break;
      }
    }
  }
  // Calls from other modules are validated like any other weak candidate: a
  // call into overlay space from the main executable only targets one overlay.
  for (uint32_t c : external_calls) cands.emplace_back(c, kSeedExternalJal);
  std::sort(cands.begin(), cands.end());
  for (auto& [addr, kind] : cands) {
    const bool need_prologue = (kind & 0x80000000u) != 0;
    try_weak(addr, kind & 0x7FFFFFFFu, need_prologue);
  }

  if (opt_.prologue_scan) {
    // Prologues in uncovered space between the first and last function.
    if (!traced_.empty()) {
      const uint32_t lo = traced_.begin()->first;
      const uint32_t hi = std::prev(traced_.end())->second.fn.end;
      for (uint32_t a = lo; a < hi && a < m_.code_end; a += 4) {
        if (inside_function(a) || traced_.count(a)) continue;
        if (is_prologue(m_.word(a))) try_weak(a, kSeedPrologueScan, true);
      }
    }
  }
  fill_gaps();
  return seeds_ != before;
}

// Code that nothing references directly (dead code, or reached through
// pointers built at run time): accept clean functions that start right after
// a function boundary inside the code span. Only for modules whose code
// region is known exactly, or within the span of confirmed code.
void ModuleAnalyzer::fill_gaps() {
  if (traced_.empty()) return;
  uint32_t lo = UINT32_MAX, hi = 0;
  for (auto& [start, t] : traced_)
    if (t.fn.seeds & (kSeedEntry | kSeedJal)) {
      lo = std::min(lo, start);
      hi = std::max(hi, t.fn.end);
    }
  if (lo >= hi) return;
  for (uint32_t a = lo; a < hi && a < m_.code_end; a += 4) {
    if (traced_.count(a)) {
      a = std::max(a, traced_[a].fn.end - 4);
      continue;
    }
    if (inside_function(a) || m_.word(a) == 0) continue;
    if (try_weak(a, kSeedGapFill, false)) a = std::max(a, traced_[a].fn.end - 4);
  }
}

std::set<uint32_t> ModuleAnalyzer::outgoing_calls() const {
  std::set<uint32_t> out;
  for (auto& [start, t] : traced_) {
    if (!t.clean) continue;
    for (uint32_t c : t.fn.calls)
      if (!(c >= m_.base && c < m_.end())) out.insert(c);
  }
  return out;
}

ModuleResult ModuleAnalyzer::result() const {
  ModuleResult r;
  r.module_name = m_.name;
  r.overlay_id = m_.overlay_id;
  uint32_t not_clean = 0, fallthrough = 0, unresolved = 0;
  for (auto& [start, t] : traced_) {
    r.functions.push_back(t.fn);
    r.covered_bytes += uint64_t(t.fn.insn_count) * 4;
    if (!t.clean) ++not_clean;
    if (t.fn.falls_through) ++fallthrough;
    unresolved += uint32_t(t.fn.unresolved_jr.size());
  }
  if (!r.functions.empty()) {
    r.code_span_start = r.functions.front().start;
    r.code_span_end = 0;
    for (auto& f : r.functions) r.code_span_end = std::max(r.code_span_end, f.end);
  }
  // Gaps: uncovered words with non-zero content inside the code span.
  std::vector<uint8_t> cov(m_.bytes.size() / 4, 0);
  for (auto& [start, t] : traced_)
    for (uint32_t a : t.covered) cov[(a - m_.base) / 4] = 1;
  Gap g{};
  bool open = false;
  for (uint32_t a = r.code_span_start; a < r.code_span_end; a += 4) {
    const bool hole = !cov[(a - m_.base) / 4];
    const uint32_t w = m_.word(a);
    if (hole && w != 0) {
      if (!open) { g = Gap{a, a + 4, 0}; open = true; }
      g.end = a + 4;
      ++g.nonzero_words;
    } else if (!hole && open) {
      r.gaps.push_back(g);
      open = false;
    }
  }
  if (open) r.gaps.push_back(g);

  char buf[160];
  if (not_clean) {
    std::snprintf(buf, sizeof buf, "%u functions hit an invalid instruction or left the code region", not_clean);
    r.warnings.push_back(buf);
  }
  if (fallthrough) {
    std::snprintf(buf, sizeof buf, "%u functions fall through into the next function", fallthrough);
    r.warnings.push_back(buf);
  }
  if (unresolved) {
    std::snprintf(buf, sizeof buf, "%u indirect jumps (jr rX) are not resolved switches", unresolved);
    r.warnings.push_back(buf);
  }
  return r;
}

}  // namespace

std::vector<ModuleResult> analyze_all(const std::vector<const game::Module*>& modules, const Options& opt) {
  std::vector<ModuleAnalyzer> an;
  an.reserve(modules.size());
  for (const auto* m : modules) an.emplace_back(*m, opt, m->overlay_id == 0);

  std::vector<std::set<uint32_t>> external(modules.size());
  for (int iter = 0; iter < 8; ++iter) {
    bool changed = false;
    for (size_t i = 0; i < an.size(); ++i) changed |= an[i].round(external[i]);
    // Route calls that leave a module to every module that holds the target.
    std::vector<std::set<uint32_t>> next(modules.size());
    for (size_t i = 0; i < an.size(); ++i)
      for (uint32_t c : an[i].outgoing_calls())
        for (size_t j = 0; j < an.size(); ++j)
          if (j != i && c >= modules[j]->base && c < modules[j]->code_end) next[j].insert(c);
    if (next != external) changed = true;
    external = std::move(next);
    if (!changed) break;
  }
  std::vector<ModuleResult> out;
  for (auto& a : an) out.push_back(a.result());
  return out;
}

}  // namespace ballas::analysis
