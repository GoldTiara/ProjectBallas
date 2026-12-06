// SPDX-License-Identifier: GPL-3.0-or-later
#include "recomp/vu_emitter.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <sstream>
#include <vector>

#include "r5900/disasm.h"
#include "vu/vu_core.h"

namespace ballas::recomp {

namespace {

const char* const kOpIds[] = {
#define X(ID, MN, FMT, FLAGS) #ID,
#include "r5900/ops.inc"
#undef X
};

std::string hex(uint32_t v, int width = 0) {
  char b[16];
  std::snprintf(b, sizeof b, "0x%0*" PRIx32 "u", width, v);
  return b;
}

std::string op_ref(uint32_t macro_word) {
  return std::string("&sem::op_") + kOpIds[size_t(r5900::decode(macro_word, 0).op)];
}

bool same(const VuProgram& a, const VuProgram& b) {
  if (a.unit != b.unit || a.entry != b.entry || a.micro_size != b.micro_size || a.pairs.size() != b.pairs.size())
    return false;
  for (size_t i = 0; i < a.pairs.size(); ++i)
    if (a.pairs[i].pc != b.pairs[i].pc || a.pairs[i].lo != b.pairs[i].lo || a.pairs[i].up != b.pairs[i].up)
      return false;
  return true;
}

std::string program_name(const VuProgram& p, size_t index) {
  char b[48];
  std::snprintf(b, sizeof b, "vu%d_%04x_%zu", p.unit, p.entry, index);
  return b;
}

// What each pair of a program has to handle at run time (vu::core::kStep*).
// A compiled program is only entered with no branch pending, no E bit seen
// and no Q or P in flight (see vu_micro.cpp), so inside it a pending branch
// or an E bit can only come from the pair that ran just before.
std::vector<uint32_t> step_features(const VuProgram& p) {
  namespace core = vu::core;
  const uint32_t mask = p.micro_size - 1;
  std::vector<int> at(p.micro_size / 8, -1);
  for (size_t i = 0; i < p.pairs.size(); ++i) at[(p.pairs[i].pc & mask) >> 3] = int(i);
  uint32_t common = 0;
  std::vector<uint32_t> f(p.pairs.size(), 0);
  auto mark = [&](uint32_t pc, uint32_t bit) {
    if (const int i = at[(pc & mask) >> 3]; i >= 0) f[size_t(i)] |= bit;
  };
  for (const VuPair& q : p.pairs) {
    const core::PairInfo k = core::decode_pair_info(q.lo, q.up);
    if (k.hz.q_lat || k.hz.waitq) common |= core::kStepQ;
    if (k.hz.p_lat || k.hz.waitp) common |= core::kStepP;
    if (k.lower_flags) common |= core::kStepFlags;
    const uint32_t next = (q.pc + 8) & mask;
    if (k.ebit) mark(next, core::kStepEnd);
    if (!core::lower_branches(q.lo, q.up)) continue;
    mark(next, core::kStepPending);
    // The pair after the delay slot: the target when the branch is taken.
    const int d = at[next >> 3];
    if (d < 0) continue;
    const VuPair& slot = p.pairs[size_t(d)];
    const bool slot_end = (slot.up & 0x40000000u) != 0, slot_branch = core::lower_branches(slot.lo, slot.up);
    if (!slot_end && !slot_branch) continue;
    const uint32_t bits = (slot_end ? core::kStepEnd : 0) | (slot_branch ? core::kStepPending : 0);
    const uint32_t op = q.lo >> 25;
    if (op == 0x24 || op == 0x25) {  // JR, JALR: any pair
      common |= bits;
    } else {
      mark((q.pc + 8 + uint32_t(core::imm11(q.lo) * 8)) & mask, bits);
    }
  }
  for (uint32_t& x : f) x |= common;
  return f;
}

// The body of one program: a dispatch on the pc, with each pair falling
// through to the next one in memory when the run continues there.
void emit_program(std::ostringstream& o, const VuProgram& p, const std::string& name) {
  const uint32_t mask = p.micro_size - 1;
  const std::vector<uint32_t> features = step_features(p);
  // Validation data: runs of consecutive pairs.
  o << "const uint32_t " << name << "_words[] = {\n";
  for (const VuPair& q : p.pairs) o << "  " << hex(q.lo, 8) << ", " << hex(q.up, 8) << ",\n";
  o << "};\n";
  o << "const CompiledSpan " << name << "_spans[] = {\n";
  size_t nspans = 0;
  for (size_t i = 0; i < p.pairs.size();) {
    size_t j = i + 1;
    while (j < p.pairs.size() && p.pairs[j].pc == p.pairs[j - 1].pc + 8) ++j;
    o << "  {" << hex(p.pairs[i].pc) << ", " << (j - i) * 2 << ", " << name << "_words + " << i * 2 << "},\n";
    ++nspans;
    i = j;
  }
  o << "};\n";

  o << "bool " << name << "(Context& c, const VuUnit& u, RunState& s) {\n";
  o << "  for (;;) {\n";
  o << "    switch (s.pc) {\n";
  for (size_t i = 0; i < p.pairs.size(); ++i) {
    const VuPair& q = p.pairs[i];
    const vu::core::PairInfo k = vu::core::decode_pair_info(q.lo, q.up);
    const std::string up_fn = k.upper_nop ? "nullptr" : op_ref(k.up_m);
    const std::string lo_fn = (!k.lower_nop && k.lower_macro) ? op_ref(k.lo_m) : "nullptr";
    o << "      case " << hex(q.pc) << ":\n";
    o << "        if (step<" << hex(q.lo, 8) << ", " << hex(q.up, 8) << ", " << hex(q.pc) << ", " << up_fn << ", "
      << lo_fn << ", " << hex(features[i]) << ">(c, u, s, " << hex(mask) << ")) return true;\n";
    const uint32_t next = (q.pc + 8) & mask;
    if (i + 1 < p.pairs.size() && p.pairs[i + 1].pc == next) {
      o << "        if (s.pc != " << hex(next) << ") break;\n";
      o << "        [[fallthrough]];\n";
    } else {
      o << "        break;\n";
    }
  }
  o << "      default:\n";
  o << "        return false;\n";
  o << "    }\n";
  o << "    if (s.pairs >= kMaxPairs) return false;\n";
  o << "  }\n";
  o << "}\n\n";
  (void)nspans;
}

size_t span_count(const VuProgram& p) {
  size_t n = 0;
  for (size_t i = 0; i < p.pairs.size(); ++i)
    if (i == 0 || p.pairs[i].pc != p.pairs[i - 1].pc + 8) ++n;
  return n;
}

}  // namespace

bool parse_vu_capture(const std::string& text, VuProgram& out, std::string* err) {
  std::istringstream in(text);
  std::string line;
  out = VuProgram{};
  bool have_entry = false;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    unsigned a = 0, b = 0, c = 0;
    if (std::sscanf(line.c_str(), "unit %u", &a) == 1) {
      out.unit = int(a);
      out.micro_size = a == 0 ? 4096 : 16384;
    } else if (std::sscanf(line.c_str(), "entry %x", &a) == 1) {
      out.entry = a;
      have_entry = true;
    } else if (std::sscanf(line.c_str(), "%x %x %x", &a, &b, &c) == 3) {
      out.pairs.push_back({a, b, c});
    } else {
      if (err) *err = "bad line: " + line;
      return false;
    }
  }
  if (!have_entry || out.pairs.empty()) {
    if (err) *err = "missing entry or pairs";
    return false;
  }
  std::sort(out.pairs.begin(), out.pairs.end(), [](const VuPair& x, const VuPair& y) { return x.pc < y.pc; });
  return true;
}

std::vector<OutputFile> emit_vu(std::vector<VuProgram> programs, const std::string& prefix, size_t per_file) {
  std::sort(programs.begin(), programs.end(), [](const VuProgram& a, const VuProgram& b) {
    if (a.unit != b.unit) return a.unit < b.unit;
    if (a.entry != b.entry) return a.entry < b.entry;
    if (a.pairs.size() != b.pairs.size()) return a.pairs.size() < b.pairs.size();
    for (size_t i = 0; i < a.pairs.size(); ++i) {
      const VuPair &x = a.pairs[i], &y = b.pairs[i];
      if (x.pc != y.pc) return x.pc < y.pc;
      if (x.lo != y.lo) return x.lo < y.lo;
      if (x.up != y.up) return x.up < y.up;
    }
    return false;
  });
  programs.erase(std::unique(programs.begin(), programs.end(), same), programs.end());
  if (per_file == 0) per_file = 1;

  std::vector<OutputFile> files;
  std::vector<std::string> file_fns;
  for (size_t first = 0; first < programs.size(); first += per_file) {
    const size_t last = std::min(programs.size(), first + per_file);
    char fname[64];
    std::snprintf(fname, sizeof fname, "%s_%03zu", prefix.c_str(), files.size());
    std::ostringstream o;
    o << "// Generated by ballas-recomp --vu1 from captured VU microprograms. Do not commit.\n";
    o << "#include \"vu/vu_core.h\"\n\n";
    o << "namespace {\n";
    o << "using namespace ballas;\n";
    o << "using namespace ballas::vu;\n";
    o << "using namespace ballas::vu::core;\n\n";
    for (size_t i = first; i < last; ++i) emit_program(o, programs[i], program_name(programs[i], i));
    o << "const CompiledProgram kPrograms[] = {\n";
    for (size_t i = first; i < last; ++i) {
      const std::string n = program_name(programs[i], i);
      o << "  {" << hex(programs[i].entry) << ", " << n << "_spans, " << span_count(programs[i]) << ", &" << n
        << "},\n";
    }
    o << "};\n";
    o << "const int kUnits[] = {";
    for (size_t i = first; i < last; ++i) o << programs[i].unit << ", ";
    o << "};\n";
    o << "}  // namespace\n\n";
    o << "void " << fname << "_register() {\n";
    o << "  for (size_t i = 0; i < " << (last - first) << "; ++i) ballas::vu::register_compiled(kUnits[i], &kPrograms[i], 1);\n";
    o << "}\n";
    files.push_back({std::string(fname) + ".cpp", o.str()});
    file_fns.push_back(fname);
  }

  std::ostringstream m;
  m << "// Generated by ballas-recomp --vu1. Do not commit.\n";
  m << "#include <cstddef>\n\n";
  for (const auto& f : file_fns) m << "void " << f << "_register();\n";
  m << "\nvoid " << prefix << "_register() {\n";
  for (const auto& f : file_fns) m << "  " << f << "_register();\n";
  m << "}\n\n";
  m << "std::size_t " << prefix << "_program_count() { return " << programs.size() << "; }\n";
  files.push_back({prefix + "_main.cpp", m.str()});
  return files;
}

}  // namespace ballas::recomp
