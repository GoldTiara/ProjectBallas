// SPDX-License-Identifier: GPL-3.0-or-later
#include "recomp/vu_emitter.h"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
#include <map>
#include <set>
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

// ---------------------------------------------------------------------------
// Static pipeline timing. A compiled program starts with nothing in flight
// (see vu_micro.cpp), so the emitter can run the pipeline model of
// vu_core.h itself: for each pair it knows how long the pair stalls, which
// flag update is visible to it and when Q and P arrive. The generated code
// keeps only the values: flag snapshots in local variables, Q and P in
// flight. Where the same pair is reached in different pipeline states it is
// emitted once per state (a node), and control flow between nodes is goto.
//
// When the run leaves what the program covers (a pair it does not hold, a
// computed jump to an unknown target, too many states), the program writes
// the pipeline state back into RunState and returns false: the interpreter
// continues exactly from there.
// ---------------------------------------------------------------------------

// Upper instructions with a variant that skips clamping inputs known to be
// clean (sem::vu_bin_op, sem::vu_mac_op), by their name in ops.inc.
struct Family {
  bool known = false, mac = false, to_acc = false, sub = false;
  std::string kind;  // VuBin for vu_bin_op
  std::string src;   // v4::Src
};

Family family_of(const std::string& name) {
  Family f;
  if (name.size() < 2 || name[0] != 'V') return f;
  std::string base = name.substr(1);
  f.src = "Vec";
  if (base.size() > 2 && base.compare(base.size() - 2, 2, "bc") == 0) {
    f.src = "Bc";
    base.resize(base.size() - 2);
  } else if (!base.empty() && (base.back() == 'q' || base.back() == 'i')) {
    f.src = base.back() == 'q' ? "Q" : "I";
    base.pop_back();
  }
  static const struct {
    const char* base;
    const char* kind;
    bool mac, to_acc, sub;
  } kFamilies[] = {
      {"ADD", "Add", false, false, false},   {"SUB", "Sub", false, false, false},  {"MUL", "Mul", false, false, false},
      {"MAX", "Max", false, false, false},   {"MINI", "Min", false, false, false}, {"ADDA", "Add", false, true, false},
      {"SUBA", "Sub", false, true, false},   {"MULA", "Mul", false, true, false},  {"MADD", "", true, false, false},
      {"MSUB", "", true, false, true},       {"MADDA", "", true, true, false},     {"MSUBA", "", true, true, true},
  };
  for (const auto& e : kFamilies)
    if (base == e.base) {
      f.known = true, f.kind = e.kind, f.mac = e.mac, f.to_acc = e.to_acc, f.sub = e.sub;
    }
  return f;
}

std::string op_name(uint32_t macro_word) { return kOpIds[size_t(r5900::decode(macro_word, 0).op)]; }

constexpr uint32_t kDyn = 0xFFFFFFFEu;  // pending JR/JALR, target in jt
constexpr size_t kMaxStatesPerPair = 16;

// The pipeline at the start of a pair, relative to its issue time before
// any stall. Flag values live in variables (see StaticProgram::var).
struct Abs {
  struct Event {
    uint8_t rel;
    int16_t var;
  };
  uint8_t rdy[32][4] = {};  // cycles until each VF lane is ready
  Event ev[8] = {};         // flag events in flight, oldest first
  uint8_t nev = 0;
  int16_t vis = 0;  // the variable holding the visible flags
  bool qb = false, pb = false;
  uint8_t qrel = 0, prel = 0;
  uint32_t pend = vu::core::kNoBranch;  // branch taken by the previous pair
  bool end_next = false;

  void tick(unsigned n) {
    for (auto& r : rdy)
      for (uint8_t& l : r) l = uint8_t(l > n ? l - n : 0);
    for (int i = 0; i < nev; ++i) ev[i].rel = uint8_t(ev[i].rel > n ? ev[i].rel - n : 0);
    qrel = uint8_t(qrel > n ? qrel - n : 0);
    prel = uint8_t(prel > n ? prel - n : 0);
  }
  void pop_event() {
    vis = ev[0].var;
    for (int i = 1; i < nev; ++i) ev[i - 1] = ev[i];
    --nev;
  }
  bool uses(int16_t v) const {
    if (vis == v) return true;
    for (int i = 0; i < nev; ++i)
      if (ev[i].var == v) return true;
    return false;
  }
  std::string key() const {
    std::string k(reinterpret_cast<const char*>(rdy), sizeof rdy);
    k += char(nev);
    for (int i = 0; i < nev; ++i) {
      k += char(ev[i].rel);
      k.append(reinterpret_cast<const char*>(&ev[i].var), 2);
    }
    k.append(reinterpret_cast<const char*>(&vis), 2);
    k += char(qb), k += char(qrel), k += char(pb), k += char(prel), k += char(end_next);
    k.append(reinterpret_cast<const char*>(&pend), 4);
    return k;
  }
};

class StaticProgram {
 public:
  StaticProgram(const VuProgram& p, std::ostringstream& o) : p_(p), o_(o), mask_(p.micro_size - 1) {
    at_.assign(p.micro_size / 8, -1);
    for (size_t i = 0; i < p.pairs.size(); ++i) at_[(p.pairs[i].pc & mask_) >> 3] = int(i);
    info_.reserve(p.pairs.size());
    for (const VuPair& q : p.pairs) info_.push_back(vu::core::decode_pair_info(q.lo, q.up));
    states_.resize(p.pairs.size());
    join_.assign(p.pairs.size(), false);
    for (const VuPair& q : p.pairs) {
      if (!vu::core::lower_branches(q.lo, q.up)) continue;
      const uint32_t op = q.lo >> 25;
      if (op == 0x21 || op == 0x25) add_return(q.pc);
      if (op == 0x24 || op == 0x25) continue;
      if (const int t = index_of(q.pc + 8 + uint32_t(vu::core::imm11(q.lo) * 8)); t >= 0) join_[size_t(t)] = true;
    }
    find_clean();
  }

  // Writes the function body (after its opening brace). The nodes are
  // emitted twice: the first time records what each one reads and writes
  // of the flags, to find where the MAC flags are dead (see live_mac).
  void emit() {
    std::ostringstream scratch;
    recording_ = true;
    walk(scratch);
    info_by_node_.resize(nodes_.size());
    live_mac();
    recording_ = false;
    nodes_.clear();
    emitted_.clear();
    todo_.clear();
    for (auto& m : states_) m.clear();
    snap_used_.clear();
    xs_ = 0;
    overflows_ = 0;
    std::ostringstream body;
    walk(body);
    o_ << "  uint64_t np = s.pairs, cyc = 0;\n";
    o_ << "  const uint64_t t0 = s.pipe.time();\n";
    o_ << "  Flags v = s.pipe.visible(), fd;\n";
    for (int i : snap_used_) o_ << "  Flags f" << i << ";\n";
    for (int j = 0; j < xs_; ++j) o_ << "  Flags x" << j << ";\n";
    o_ << "  float qn = 0, pn = 0;\n";
    o_ << "  uint32_t jt = 0;\n";
    o_ << "  Branch br;\n";
    o_ << "  (void)fd, (void)qn, (void)pn, (void)jt, (void)br, (void)t0, (void)cyc;\n";
    o_ << body.str();
  }

  void walk(std::ostringstream& body) {
    const int first = node(index_of(p_.entry), Abs{});
    todo_.push_back(first);
    while (!todo_.empty()) {
      int id = todo_.back();
      todo_.pop_back();
      while (id >= 0 && !emitted_[size_t(id)]) {
        emitted_[size_t(id)] = true;
        body << " L" << id << ":\n";
        if (recording_) {
          if (info_by_node_.size() <= size_t(id)) info_by_node_.resize(size_t(id) + 1);
          cur_ = &info_by_node_[size_t(id)];
          *cur_ = {};
        }
        id = emit_node(body, id);
        cur_ = nullptr;
      }
    }
  }

  // What a node does with the flag variables, in order (recorded in the
  // first pass): copies, the MAC flags its upper instruction sets (M), its
  // event (f<i> = M), the variable its lower instruction reads, then each
  // way out with the copies on it.
  using Copies = std::vector<std::pair<int, int>>;  // dst, src
  struct Out {
    int target = -1;  // node, or -1: leaves the program (reads M and uses)
    Copies copies;
    std::vector<int> uses;
  };
  struct NodeFlags {
    Copies pre;
    bool def_m = false;
    int snap = -1;
    int reads = -1;
    std::vector<Out> outs;
  };

  int m_var() const { return int(1 + p_.pairs.size() + 16); }

  void record_out(int target, const Copies& copies, std::vector<int> uses) {
    if (cur_) cur_->outs.push_back({target, copies, std::move(uses)});
  }

  // Backward liveness of the flag variables over the nodes; a node needs to
  // compute MAC flags only where M is live after its upper instruction.
  void live_mac() {
    const size_t n = info_by_node_.size(), nv = size_t(m_var()) + 1, words = (nv + 63) / 64;
    using Set = std::vector<uint64_t>;
    auto has = [](const Set& x, int v) { return (x[size_t(v) >> 6] >> (v & 63)) & 1; };
    auto add = [](Set& x, int v) { x[size_t(v) >> 6] |= 1ull << (v & 63); };
    auto del = [](Set& x, int v) { x[size_t(v) >> 6] &= ~(1ull << (v & 63)); };
    auto copy_back = [&](Set& live, const Copies& copies) {  // parallel copies, backwards
      std::vector<int> srcs;
      for (const auto& [dst, src] : copies)
        if (has(live, dst)) srcs.push_back(src);
      for (const auto& [dst, src] : copies) del(live, dst);
      for (int v : srcs) add(live, v);
    };
    std::vector<Set> in(n, Set(words, 0));
    need_mac_.assign(n, true);
    std::vector<std::vector<int>> preds(n);
    for (size_t i = 0; i < n; ++i)
      for (const Out& o : info_by_node_[i].outs)
        if (o.target >= 0) preds[size_t(o.target)].push_back(int(i));
    std::vector<int> work;
    for (size_t i = 0; i < n; ++i) work.push_back(int(i));
    std::vector<bool> queued(n, true);
    while (!work.empty()) {
      const int i = work.back();
      work.pop_back();
      queued[size_t(i)] = false;
      const NodeFlags& f = info_by_node_[size_t(i)];
      Set live(words, 0);
      for (const Out& o : f.outs) {
        Set x(words, 0);
        if (o.target >= 0) {
          x = in[size_t(o.target)];
        } else {
          add(x, m_var());
          for (int v : o.uses) add(x, v);
        }
        copy_back(x, o.copies);
        for (size_t w = 0; w < words; ++w) live[w] |= x[w];
      }
      if (f.reads >= 0) add(live, f.reads);
      if (f.snap >= 0) {
        const bool used = has(live, f.snap);
        del(live, f.snap);
        if (used) add(live, m_var());
      }
      if (f.def_m) {
        need_mac_[size_t(i)] = has(live, m_var());
        del(live, m_var());
      }
      copy_back(live, f.pre);
      if (live != in[size_t(i)]) {
        in[size_t(i)] = std::move(live);
        for (int p : preds[size_t(i)])
          if (!queued[size_t(p)]) queued[size_t(p)] = true, work.push_back(p);
      }
    }
  }

  size_t nodes() const { return nodes_.size(); }
  size_t mac_skipped() const {
    size_t n = 0;
    for (size_t i = 0; i < info_by_node_.size(); ++i) n += info_by_node_[i].def_m && !need_mac_[i];
    return n;
  }
  size_t mac_set() const {
    size_t n = 0;
    for (const NodeFlags& f : info_by_node_) n += f.def_m;
    return n;
  }
  size_t overflows() const { return overflows_; }

 private:
  struct Node {
    int pair;
    Abs s;
  };

  int index_of(uint32_t pc) const { return at_[(pc & mask_) >> 3]; }

  void add_return(uint32_t pc) {
    const int r = index_of(pc + 16);
    if (r < 0) return;
    join_[size_t(r)] = true;
    if (std::find(returns_.begin(), returns_.end(), r) == returns_.end()) returns_.push_back(r);
  }

  // Clean VF lanes (clamp() would leave them as they are) at the start of
  // each pair, on every path: results of the arithmetic upper instructions
  // are clean, anything loaded or moved is not. Register 32 is ACC.
  using Lanes = std::array<uint8_t, 33>;

  std::vector<int> targets(size_t i) const {
    const VuPair& q = p_.pairs[i];
    std::vector<int> t;
    if (!vu::core::lower_branches(q.lo, q.up)) return t;
    const uint32_t op = q.lo >> 25;
    if (op == 0x24 || op == 0x25) return returns_;
    if (const int x = index_of(q.pc + 8 + uint32_t(vu::core::imm11(q.lo) * 8)); x >= 0) t.push_back(x);
    return t;
  }

  void find_clean() {
    namespace core = vu::core;
    const size_t n = p_.pairs.size();
    std::vector<std::vector<int>> succ(n);
    for (size_t i = 0; i < n; ++i) {
      const uint32_t pc = p_.pairs[i].pc;
      if (const int x = index_of(pc + 8); x >= 0) succ[i].push_back(x);
      const int prev = index_of(pc - 8);
      if (prev < 0) continue;
      const std::vector<int> prev_targets = targets(size_t(prev));
      for (int t : prev_targets) succ[i].push_back(t);  // i is a delay slot
      // A branch in a delay slot takes effect after the first target.
      for (int t : prev_targets)
        for (int u : targets(i)) succ[size_t(t)].push_back(u);
    }
    Lanes all;
    all.fill(0xF);
    clean_.assign(n, all);
    std::vector<bool> reached(n, false);
    const int entry = index_of(p_.entry);
    Lanes start{};
    start[0] = 0xF;
    clean_[size_t(entry)] = start;
    reached[size_t(entry)] = true;
    std::vector<int> work{entry};
    while (!work.empty()) {
      const int i = work.back();
      work.pop_back();
      const Lanes out = transfer(size_t(i), clean_[size_t(i)]);
      for (int x : succ[size_t(i)]) {
        Lanes m = clean_[size_t(x)];
        if (reached[size_t(x)])
          for (size_t r = 0; r < m.size(); ++r) m[r] &= out[r];
        else
          m = out;
        if (!reached[size_t(x)] || m != clean_[size_t(x)]) {
          reached[size_t(x)] = true;
          clean_[size_t(x)] = m;
          work.push_back(x);
        }
      }
    }
  }

  Lanes transfer(size_t i, Lanes c) const {
    namespace core = vu::core;
    const core::PairInfo& k = info_[i];
    const uint32_t up = p_.pairs[i].up;
    if (k.hz.lower_wreg) c[k.hz.lower_wreg] = 0;
    if (!k.upper_nop) {
      const std::string name = op_name(k.up_m);
      const uint8_t d = core::lanes_of(core::dest_(up));
      const Family f = family_of(name);
      // Results through out()/fout(): the arithmetic families, OPMULA,
      // OPMSUB, ITOF. FTOI and ABS store bit patterns.
      // MAX and MINI pass their inputs through unclamped (see sem::vu_minmax4).
      const bool clean_result = (f.known && f.kind != "Max" && f.kind != "Min") || name == "VOPMULA" || name == "VOPMSUB" || name.rfind("VITOF", 0) == 0;
      if (f.known && f.to_acc) c[32] = uint8_t((c[32] & ~d) | d);
      if (name == "VOPMULA") c[32] = uint8_t(c[32] | 7);
      if (k.ud) {
        const uint8_t lanes = name == "VOPMSUB" ? 7 : d;
        c[k.ud] = clean_result ? uint8_t(c[k.ud] | lanes) : uint8_t(c[k.ud] & ~lanes);
      }
    }
    c[0] = 0xF;
    return c;
  }

  // The upper instruction's semantics: a variant that skips the clamps of
  // clean inputs where there is one.
  std::string upper_fn(size_t i) const {
    namespace core = vu::core;
    const core::PairInfo& k = info_[i];
    if (k.upper_nop) return "nullptr";
    const std::string name = op_name(k.up_m);
    const Family f = family_of(name);
    if (!f.known || k.scratch) return op_ref(k.up_m);
    const uint32_t up = p_.pairs[i].up;
    const Lanes& c = clean_[i];
    const uint8_t d = core::lanes_of(core::dest_(up));
    const uint32_t fs = core::fs_(up), ft = core::ft_(up);
    unsigned mask = 0;
    if ((c[fs] & d) == d) mask |= 1;
    if (f.src == "Vec" && (c[ft] & d) == d) mask |= 2;
    if (f.src == "Bc" && (c[ft] >> (up & 3)) & 1) mask |= 2;
    if (f.mac && (c[32] & d) == d) mask |= 4;
    if (!mask) return op_ref(k.up_m);
    if (f.mac)
      return std::string("&sem::vu_mac_op<") + (f.sub ? "true" : "false") + ", sem::v4::Src::" + f.src + ", " +
             (f.to_acc ? "true" : "false") + ", " + std::to_string(mask) + "u>";
    return "&sem::vu_bin_op<sem::VuBin::" + f.kind + ", sem::v4::Src::" + f.src + ", " +
           (f.to_acc ? "true" : "false") + ", " + std::to_string(mask) + "u>";
  }

  // The node for a pair in a state; -1 when the pair has too many.
  int node(int pair, const Abs& s) {
    auto& m = states_[size_t(pair)];
    const std::string k = s.key();
    if (auto it = m.find(k); it != m.end()) return it->second;
    if (m.size() >= kMaxStatesPerPair) {
      ++overflows_;
      return -1;
    }
    const int id = int(nodes_.size());
    nodes_.push_back({pair, s});
    emitted_.push_back(false);
    m.emplace(k, id);
    return id;
  }

  // Flag variables: v (the visible flags at entry, and wherever paths
  // join), f<i> (the event of pair i), x<j> (events copied aside).
  std::string var(int v) const {
    if (v == 0) return "v";
    if (v <= int(p_.pairs.size())) return "f" + std::to_string(v - 1);
    return "x" + std::to_string(v - 1 - int(p_.pairs.size()));
  }
  int16_t xvar(int j) {
    xs_ = std::max(xs_, j + 1);
    return int16_t(1 + p_.pairs.size() + size_t(j));
  }

  // Moves the flag values into the canonical variables (v, then x0, x1...
  // for the events in order), so that paths joining here agree.
  Copies canonicalize(std::ostringstream& o, Abs& s) {
    Copies copies;
    std::string load, store;
    int n = 0;
    if (s.vis != 0) {
      load += "const Flags t" + std::to_string(n) + " = " + var(s.vis) + "; ";
      store += "v = t" + std::to_string(n) + "; ";
      ++n;
      copies.push_back({0, s.vis});
      s.vis = 0;
    }
    for (int i = 0; i < s.nev; ++i) {
      const int16_t want = xvar(i);
      if (s.ev[i].var == want) continue;
      load += "const Flags t" + std::to_string(n) + " = " + var(s.ev[i].var) + "; ";
      store += var(want) + " = t" + std::to_string(n) + "; ";
      ++n;
      copies.push_back({want, s.ev[i].var});
      s.ev[i].var = want;
    }
    if (n) o << "  { " << load << store << "}\n";
    return copies;
  }

  // Leaves the program: the interpreter continues from this state.
  void exit(std::ostringstream& o, const std::string& pc, const std::string& pend, const Abs& s,
            const Copies& copies = {}) {
    std::vector<int> uses{s.vis};
    for (int i = 0; i < s.nev; ++i) uses.push_back(s.ev[i].var);
    record_out(-1, copies, uses);
    o << "  {\n";
    o << "    s.pc = " << pc << ";\n";
    o << "    s.pending.target = " << pend << ";\n";
    o << "    s.end_next = " << (s.end_next ? "true" : "false") << ";\n";
    o << "    s.pairs = np;\n";
    o << "    const uint64_t t = t0 + cyc;\n";
    o << "    s.pipe.handover(t, " << var(s.vis) << ");\n";
    for (int r = 1; r < 32; ++r)
      for (int rel = 1; rel <= 4; ++rel) {
        uint32_t lanes = 0;
        for (int l = 0; l < 4; ++l)
          if (s.rdy[r][l] == rel) lanes |= 1u << l;
        if (lanes) o << "    s.pipe.handover_ready(" << r << ", " << lanes << ", t + " << rel << ");\n";
      }
    for (int i = 0; i < s.nev; ++i)
      o << "    s.pipe.handover_event(t + " << int(s.ev[i].rel) << ", " << var(s.ev[i].var) << ");\n";
    if (s.qb) o << "    s.pipe.handover_q(qn, t + " << int(s.qrel) << ");\n";
    if (s.pb) o << "    s.pipe.handover_p(pn, t + " << int(s.prel) << ");\n";
    o << "    return false;\n";
    o << "  }\n";
  }

  std::string pend_expr(uint32_t pend) const {
    if (pend == vu::core::kNoBranch) return "kNoBranch";
    if (pend == kDyn) return "jt";
    return hex(pend);
  }

  // Goes to pair pc in state s. Returns the node to emit next in place of a
  // goto, or -1.
  int edge(std::ostringstream& o, uint32_t pc, Abs s, uint32_t from_pc, bool may_fall) {
    pc &= mask_;
    const int pair = index_of(pc);
    if (pair < 0) {
      exit(o, hex(pc), pend_expr(s.pend), s);
      return -1;
    }
    Copies copies;
    if (join_[size_t(pair)]) copies = canonicalize(o, s);
    const int id = node(pair, s);
    if (id < 0) {
      exit(o, hex(pc), pend_expr(s.pend), s, copies);
      return -1;
    }
    if (pc <= from_pc) {
      o << "  if (np >= kMaxPairs)\n";
      exit(o, hex(pc), pend_expr(s.pend), s, copies);
    }
    record_out(id, copies, {});
    if (may_fall && !emitted_[size_t(id)]) return id;
    o << "  goto L" << id << ";\n";
    if (!emitted_[size_t(id)]) todo_.push_back(id);
    return -1;
  }

  // Goes to the target of a JR/JALR (in jt): the return points of the
  // program's BAL and JALR, or out.
  void dyn_edge(std::ostringstream& o, const Abs& s, uint32_t from_pc) {
    if (!returns_.empty()) {
      o << "  switch (jt & " << hex(mask_) << ") {\n";
      for (int r : returns_) {
        o << "  case " << hex(p_.pairs[size_t(r)].pc) << ": {\n";
        edge(o, p_.pairs[size_t(r)].pc, s, from_pc, false);
        o << "  }\n";
      }
      o << "  default: break;\n";
      o << "  }\n";
    }
    exit(o, "jt & " + hex(mask_), pend_expr(s.pend), s);
  }

  // Emits one node; returns the node that follows in place of a goto.
  int emit_node(std::ostringstream& o, int id) {
    namespace core = vu::core;
    const Node n = nodes_[size_t(id)];
    const VuPair& q = p_.pairs[size_t(n.pair)];
    const core::PairInfo& k = info_[size_t(n.pair)];
    const core::Hazards& h = k.hz;
    Abs s = n.s;

    // Issue: stall for the inputs, then retire what is done (Pipeline::issue).
    unsigned need = 0;
    for (int i = 0; i < h.nreads; ++i)
      for (int l = 0; l < 4; ++l)
        if ((h.reads[i].lanes >> l) & 1) need = std::max<unsigned>(need, s.rdy[h.reads[i].reg][l]);
    if ((h.waitq || h.q_lat) && s.qb) need = std::max<unsigned>(need, s.qrel);
    if ((h.waitp || h.p_lat) && s.pb) need = std::max<unsigned>(need, s.prel);
    s.tick(need);
    if (s.qb && s.qrel == 0) o << "  c.vq = qn;\n", s.qb = false;
    if (s.pb && s.prel == 0) o << "  c.vp = pn;\n", s.pb = false;
    while (s.nev && s.ev[0].rel == 0) s.pop_event();

    // The upper instruction's flag event (Pipeline::upper_done), in the
    // pair's own variable. An older event of the same pair still in use
    // moves aside first.
    std::string snap = "fd";
    if (h.fmac) {
      if (s.nev == 8) s.pop_event();
      const int16_t mine = int16_t(1 + n.pair);
      if (s.vis == mine) {
        o << "  v = " << var(mine) << ";\n";
        if (cur_) cur_->pre.push_back({0, mine});
        s.vis = 0;
      }
      for (int i = 0; i < s.nev; ++i)
        if (s.ev[i].var == mine) {
          int j = 0;
          while (s.uses(xvar(j))) ++j;
          o << "  " << var(xvar(j)) << " = " << var(mine) << ";\n";
          if (cur_) cur_->pre.push_back({xvar(j), mine});
          s.ev[i].var = xvar(j);
        }
      snap = var(mine);
      if (cur_) cur_->snap = mine;
      snap_used_.insert(n.pair);
      s.ev[s.nev++] = {4, mine};
      if (h.wreg)
        for (int l = 0; l < 4; ++l)
          if ((h.wlanes >> l) & 1) s.rdy[h.wreg][l] = 4;
    }

    const bool branches = core::lower_branches(q.lo, q.up);
    if (branches) o << "  br = {};\n";
    std::string overwrite = "NoOverwrite{}";
    if (k.lower_flags && s.nev) {
      overwrite = "[&](uint32_t st, uint32_t cl) {";
      for (int i = 0; i < s.nev; ++i) {
        const std::string e = var(s.ev[i].var);
        overwrite += " " + e + ".status = st, " + e + ".clip = cl;";
      }
      overwrite += " }";
    }
    if (cur_) {
      cur_->def_m = k.sets_flags || k.scratch;
      // FMEQ, FMAND, FMOR: the lower instructions that read MAC flags.
      const uint32_t lop = q.lo >> 25;
      if (!k.lower_nop && (lop == 0x18 || lop == 0x1A || lop == 0x1B)) cur_->reads = s.vis;
    }
    const bool mac = recording_ || need_mac_[size_t(id)];
    const std::string up_fn = upper_fn(size_t(n.pair));
    const std::string lo_fn = (!k.lower_nop && k.lower_macro) ? op_ref(k.lo_m) : "nullptr";
    o << "  pair<" << hex(q.lo, 8) << ", " << hex(q.up, 8) << ", " << hex(q.pc) << ", " << up_fn << ", " << lo_fn << ", "
      << (mac ? "true" : "false") << ">(c, u, br, " << snap << ", " << var(s.vis) << ", qn, pn, " << overwrite << ");\n";
    if (h.q_lat) s.qb = true, s.qrel = h.q_lat;
    if (h.p_lat) s.pb = true, s.prel = h.p_lat;
    if (h.lower_wreg && h.lower_wreg != h.wreg)
      for (uint8_t& l : s.rdy[h.lower_wreg]) l = 0;
    o << "  ++np, cyc += " << need + 1 << ";\n";
    s.tick(1);

    // Control flow, as advance() in vu_core.h.
    if (n.s.end_next) {
      if (s.qb) o << "  c.vq = qn;\n";
      if (s.pb) o << "  c.vp = pn;\n";
      o << "  s.pc = " << hex(q.pc) << ";\n";
      o << "  s.pairs = np;\n";
      o << "  return true;\n";
      record_out(-1, {}, {});
      return -1;
    }
    if (k.ebit) s.end_next = true;
    const uint32_t base = n.s.pend;
    s.pend = core::kNoBranch;
    const uint32_t op = q.lo >> 25;
    const bool dyn = branches && (op == 0x24 || op == 0x25);
    const uint32_t target = (q.pc + 8 + uint32_t(core::imm11(q.lo) * 8)) & mask_;
    auto go = [&](const Abs& st, bool may_fall) -> int {
      if (base == kDyn) {
        dyn_edge(o, st, q.pc);
        return -1;
      }
      return edge(o, base == core::kNoBranch ? q.pc + 8 : base, st, q.pc, may_fall);
    };
    if (!branches) return go(s, true);
    if (dyn) {
      if (base == kDyn) {  // a jump in the delay slot of a jump
        exit(o, "jt & " + hex(mask_), "br.target", s);
        return -1;
      }
      o << "  jt = br.target;\n";
      s.pend = kDyn;
      return go(s, true);
    }
    Abs taken = s;
    taken.pend = target;
    if (op == 0x20 || op == 0x21) return go(taken, true);
    o << "  if (br.taken()) {\n";
    go(taken, false);
    o << "  }\n";
    return go(s, true);
  }

  const VuProgram& p_;
  std::ostringstream& o_;
  const uint32_t mask_;
  std::vector<int> at_;
  std::vector<vu::core::PairInfo> info_;
  std::vector<std::map<std::string, int>> states_;
  std::vector<bool> join_;
  std::vector<int> returns_;
  std::vector<Node> nodes_;
  std::vector<bool> emitted_;
  std::vector<int> todo_;
  std::set<int> snap_used_;
  std::vector<Lanes> clean_;
  bool recording_ = false;
  std::vector<NodeFlags> info_by_node_;
  NodeFlags* cur_ = nullptr;
  std::vector<bool> need_mac_;
  int xs_ = 0;
  size_t overflows_ = 0;
};

struct ProgramStats {
  size_t pairs = 0, nodes = 0, overflows = 0, mac_set = 0, mac_skipped = 0;
};

// One program: its words (to check that micro memory still holds them) and
// a function that runs it from its entry point.
void emit_program(std::ostringstream& o, const VuProgram& p, const std::string& name, ProgramStats& stats) {
  o << "const uint32_t " << name << "_words[] = {\n";
  for (const VuPair& q : p.pairs) o << "  " << hex(q.lo, 8) << ", " << hex(q.up, 8) << ",\n";
  o << "};\n";
  o << "const CompiledSpan " << name << "_spans[] = {\n";
  for (size_t i = 0; i < p.pairs.size();) {
    size_t j = i + 1;
    while (j < p.pairs.size() && p.pairs[j].pc == p.pairs[j - 1].pc + 8) ++j;
    o << "  {" << hex(p.pairs[i].pc) << ", " << (j - i) * 2 << ", " << name << "_words + " << i * 2 << "},\n";
    i = j;
  }
  o << "};\n";

  o << "bool " << name << "(Context& c, const VuUnit& u, RunState& s) {\n";
  StaticProgram sp(p, o);
  sp.emit();
  o << "}\n\n";
  stats.pairs += p.pairs.size();
  stats.nodes += sp.nodes();
  stats.overflows += sp.overflows();
  stats.mac_set += sp.mac_set();
  stats.mac_skipped += sp.mac_skipped();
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
  ProgramStats stats;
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
    for (size_t i = first; i < last; ++i) emit_program(o, programs[i], program_name(programs[i], i), stats);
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

  std::fprintf(stderr, "vu: %zu pairs as %zu nodes, %zu states over the limit, MAC flags needed by %zu of %zu\n",
               stats.pairs, stats.nodes, stats.overflows, stats.mac_set - stats.mac_skipped, stats.mac_set);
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
