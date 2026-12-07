// SPDX-License-Identifier: GPL-3.0-or-later
#include "recomp/emitter.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <unordered_map>

#include "r5900/disasm.h"

namespace ballas::recomp {

using r5900::Insn;
using r5900::Op;

namespace {

std::string hex32(uint32_t v) {
  char buf[16];
  std::snprintf(buf, sizeof buf, "0x%08Xu", v);
  return buf;
}

std::string label(uint32_t addr) {
  char buf[16];
  std::snprintf(buf, sizeof buf, "L_%08x", addr);
  return buf;
}

std::string module_tag(const game::Module& m) {
  return m.overlay_id == 0 ? std::string("main") : "ov" + std::to_string(m.overlay_id);
}

struct Known {
  const game::Module* module;
  uint32_t addr;
};

class Generator {
 public:
  Generator(const std::vector<Input>& inputs, Summary& sum, std::string prefix)
      : inputs_(inputs), sum_(sum), prefix_(std::move(prefix)) {
    for (const Input& in : inputs_) {
      auto& set = starts_[in.module];
      auto& index = index_[in.module];
      for (const auto& f : in.result->functions) {
        set.insert(f.start);
        index.emplace(f.start, uint32_t(index.size()));
      }
      if (in.module->overlay_id == 0) main_ = in.module;
    }
  }

  // Name of the entry-hook slot array of module m (see rt::EntryHook).
  std::string hooks_name(const game::Module& m) const { return prefix_ + "_hooks_" + module_tag(m); }

  // C++ statement that calls target as a subroutine from code in module m.
  std::string call_expr(const game::Module& m, uint32_t target) {
    // Same module, or the main executable (always resident).
    for (const game::Module* cand : {&m, main_}) {
      if (!cand) continue;
      auto it = starts_.find(cand);
      if (it != starts_.end() && it->second.count(target) && target >= cand->code_start && target < cand->code_end) {
        ++sum_.direct_calls;
        return function_name(*cand, target) + "(c);";
      }
    }
    ++sum_.dynamic_calls;
    return "rt::call(c, " + hex32(target) + ");";
  }

  std::string function(const game::Module& m, const analysis::Function& f) {
    std::unordered_map<uint32_t, const analysis::JumpTable*> tables;
    for (const auto& jt : f.jump_tables) tables[jt.jr_addr] = &jt;

    auto in_fn = [&](uint32_t a) { return a >= f.start && a < f.end && m.contains(a); };
    auto word = [&](uint32_t a) { return m.contains(a) ? m.word(a) : 0u; };

    // Pass 1: labels.
    std::set<uint32_t> labels;
    for (uint32_t pc = f.start; pc < f.end && m.contains(pc); pc += 4) {
      const Insn in = r5900::decode(word(pc), pc);
      if (in.has_flag(r5900::F_BRANCH) || in.op == Op::J) {
        if (in_fn(in.branch_target())) labels.insert(in.branch_target());
      }
    }
    for (const auto& jt : f.jump_tables)
      for (uint32_t t : jt.targets)
        if (in_fn(t)) labels.insert(t);

    // A label on a delay slot needs one on the instruction after it, so the
    // control-flow block can skip the separately emitted slot.
    for (uint32_t pc = f.start; pc < f.end && m.contains(pc); pc += 4) {
      const Insn in = r5900::decode(word(pc), pc);
      if (in.has_delay_slot() && labels.count(pc + 4)) labels.insert(pc + 8);
    }

    std::string out;
    out += "void " + function_name(m, f.start) + "(Context& c) {\n";
    // The return address on entry: where a computed jump that leaves
    // recompiled code must stop interpreting (see rt::jump).
    out += "  [[maybe_unused]] const uint32_t entry_ra = c.gpr[31].uw[0];\n";
    // Entry hook: a host function may observe or replace this one.
    out += "  if (const auto h = " + hooks_name(m) + "[" + std::to_string(index_.at(&m).at(f.start)) +
           "]) [[unlikely]] {\n    if (h(c, " + hex32(f.start) + ")) return;\n  }\n";
    for (uint32_t pc = f.start; pc < f.end && m.contains(pc);) {
      if (labels.count(pc)) out += label(pc) + ":;\n";
      const uint32_t w = word(pc);
      const Insn in = r5900::decode(w, pc);
      ++sum_.instructions;
      if (!in.has_delay_slot()) {
        out += "  " + plain(in) + "\n";
        pc += 4;
        continue;
      }
      // Control transfer with its delay slot.
      const uint32_t slot_pc = pc + 4;
      const Insn slot = r5900::decode(word(slot_pc), slot_pc);
      std::string s;
      if (slot.has_delay_slot() || slot.op == Op::ERET)
        s = "c.hooks->unimplemented(c, " + hex32(slot_pc) + ", " + hex32(slot.word) + ");";
      else
        s = plain(slot);
      out += control(m, f, in, s, in_fn, tables);
      if (labels.count(slot_pc)) {
        out += "  goto " + label(pc + 8) + ";\n";
        out += label(slot_pc) + ":;\n  " + s + "\n";
      }
      pc += 8;
    }
    // Falling off the end continues in the next function.
    const std::string next = call_expr(m, f.end);
    out += "  " + (next.rfind("rt::call", 0) != 0 ? next : "rt::jump(c, " + hex32(f.end) + ", entry_ra);") + "\n}\n\n";
    return out;
  }

 private:
  static std::string plain(const Insn& in) {
    if (in.op == Op::ERET) return "c.hooks->unimplemented(c, " + hex32(in.pc) + ", " + hex32(in.word) + "); return;";
    return std::string("op_") + r5900::op_name(in.op) + "(c, " + hex32(in.word) + ", " + hex32(in.pc) + ");";
  }

  template <typename InFn>
  std::string control(const game::Module& m, const analysis::Function& f, const Insn& in, const std::string& slot,
                      InFn in_fn, const std::unordered_map<uint32_t, const analysis::JumpTable*>& tables) {
    (void)f;
    const uint32_t pc = in.pc;
    auto jump = [&](uint32_t target) -> std::string {
      // Backward branches poll, so loops without syscalls still see time pass.
      if (in_fn(target)) return std::string(target <= pc ? "rt::backedge(c); " : "") + "goto " + label(target) + ";";
      // Tail call to a known function; anything else continues some other
      // code as part of this function (see rt::jump).
      const std::string direct = call_expr(m, target);
      if (direct.rfind("rt::call", 0) != 0) return direct + " return;";
      return "rt::jump(c, " + hex32(target) + ", entry_ra); return;";
    };
    std::string o = "  {\n";
    if (in.has_flag(r5900::F_BRANCH)) {
      o += "    const bool t = branch_taken(c, r5900::Op::" + std::string(r5900::op_name(in.op)) + ", " +
           hex32(in.word) + ");\n";
      if (in.has_flag(r5900::F_LINK)) o += "    set32(c, 31, " + hex32(pc + 8) + ");\n";
      if (in.has_flag(r5900::F_LIKELY)) {
        o += "    if (t) { " + slot + " " + jump(in.branch_target()) + " }\n";
      } else {
        o += "    " + slot + "\n";
        o += "    if (t) { " + jump(in.branch_target()) + " }\n";
      }
    } else if (in.op == Op::J) {
      o += "    " + slot + "\n    " + jump(in.branch_target()) + "\n";
    } else if (in.op == Op::JAL) {
      o += "    set32(c, 31, " + hex32(pc + 8) + ");\n";
      o += "    " + slot + "\n    " + call_expr(m, in.branch_target()) + "\n";
    } else if (in.op == Op::JR) {
      auto it = tables.find(pc);
      if (it != tables.end()) {
        ++sum_.switch_jumps;
        o += "    const uint32_t tgt = c.gpr[" + std::to_string(in.rs()) + "].uw[0];\n";
        o += "    " + slot + "\n    switch (tgt) {\n";
        std::set<uint32_t> seen;
        for (uint32_t t : it->second->targets) {
          if (!seen.insert(t).second) continue;
          o += "      case " + hex32(t) + ": " + jump(t) + "\n";
        }
        o += "      default: rt::jump(c, tgt, entry_ra); return;\n    }\n";
      } else if (in.rs() == 31) {
        o += "    " + slot + "\n    return;\n";
      } else {
        ++sum_.dynamic_calls;
        o += "    const uint32_t tgt = c.gpr[" + std::to_string(in.rs()) + "].uw[0];\n";
        o += "    " + slot + "\n    rt::jump(c, tgt, entry_ra);\n    return;\n";
      }
    } else if (in.op == Op::JALR) {
      ++sum_.dynamic_calls;
      o += "    const uint32_t tgt = c.gpr[" + std::to_string(in.rs()) + "].uw[0];\n";
      o += "    set32(c, " + std::to_string(in.rd()) + ", " + hex32(pc + 8) + ");\n";
      o += "    " + slot + "\n    rt::call(c, tgt);\n";
    }
    o += "  }\n";
    return o;
  }

  const std::vector<Input>& inputs_;
  Summary& sum_;
  std::map<const game::Module*, std::set<uint32_t>> starts_;
  const game::Module* main_ = nullptr;
  std::string prefix_;
  std::unordered_map<const game::Module*, std::unordered_map<uint32_t, uint32_t>> index_;
};

constexpr const char* kHeader =
    "// Generated by ballas-recomp. Derived from the game executable:\n"
    "// do not commit or redistribute.\n";

}  // namespace

std::string function_name(const game::Module& m, uint32_t addr) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "_%08x", addr);
  return "f_" + module_tag(m) + buf;
}

std::vector<OutputFile> emit(const std::vector<Input>& inputs, const Options& opt, Summary* summary) {
  Summary local;
  Summary& sum = summary ? *summary : local;
  Generator gen(inputs, sum, opt.prefix);
  std::vector<OutputFile> files;
  const std::string decls_name = opt.prefix + "_decls.h";

  // Declarations.
  std::string decls = kHeader;
  decls += "#pragma once\n#include \"runtime/context.h\"\n#include \"runtime/dispatch.h\"\n\n";
  for (const Input& in : inputs) {
    decls += "extern ballas::rt::EntryHook " + gen.hooks_name(*in.module) + "[];\n";
    for (const auto& f : in.result->functions)
      decls += "void " + function_name(*in.module, f.start) + "(ballas::Context&);\n";
  }
  files.push_back({decls_name, std::move(decls)});

  // Bodies.
  const std::string prologue = std::string(kHeader) +
                               "#include \"" + decls_name + "\"\n"
                               "#include \"r5900/semantics.h\"\n"
                               "#include \"runtime/dispatch.h\"\n\n"
                               "using namespace ballas;\nusing namespace ballas::sem;\n\n"
                               "#pragma GCC diagnostic ignored \"-Wunused-label\"\n\n";
  std::string body;
  size_t in_file = 0, file_index = 0;
  auto flush = [&] {
    if (in_file == 0) return;
    char name[64];
    std::snprintf(name, sizeof name, "_%03zu.cpp", file_index++);
    files.push_back({opt.prefix + name, prologue + body});
    body.clear();
    in_file = 0;
  };
  for (const Input& in : inputs) {
    for (const auto& f : in.result->functions) {
      body += gen.function(*in.module, f);
      ++sum.functions;
      if (++in_file >= opt.functions_per_file) flush();
    }
  }
  flush();

  // Address tables.
  std::string table = std::string(kHeader) + "#include \"" + decls_name + "\"\n#include \"runtime/dispatch.h\"\n\n";
  std::string modules = "static const ballas::rt::ModuleTable kModules[] = {\n";
  for (const Input& in : inputs) {
    const std::string tag = module_tag(*in.module);
    table += "static const ballas::rt::FuncEntry kFuncs_" + tag + "[] = {\n";
    for (const auto& f : in.result->functions)
      table += "  {" + hex32(f.start) + ", " + function_name(*in.module, f.start) + "},\n";
    if (in.result->functions.empty()) table += "  {0, nullptr},\n";
    table += "};\n";
    table += "ballas::rt::EntryHook " + gen.hooks_name(*in.module) + "[" +
             std::to_string(std::max<size_t>(1, in.result->functions.size())) + "] = {};\n\n";
    modules += "  {" + std::to_string(in.module->overlay_id) + ", " + hex32(in.module->code_start) + ", " +
               hex32(in.module->code_end) + ", kFuncs_" + tag + ", " +
               std::to_string(in.result->functions.size()) + ", " + gen.hooks_name(*in.module) + "},\n";
  }
  modules += "};\n\n";
  table += modules;
  table += "void " + opt.prefix + "_register() {\n  ballas::rt::register_modules(kModules, " +
           std::to_string(inputs.size()) + ");\n}\n";
  files.push_back({opt.prefix + "_table.cpp", std::move(table)});
  return files;
}

}  // namespace ballas::recomp
