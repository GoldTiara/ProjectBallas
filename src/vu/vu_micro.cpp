// SPDX-License-Identifier: GPL-3.0-or-later
#include "vu/vu_micro.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>
#include <vector>

#include <cstdio>
#include <cstring>
#include <string>

#include "vu/vu_core.h"

namespace ballas::vu {

using namespace core;

void VuRegs::swap(Context& c) {
  for (int k = 0; k < 32; ++k) std::swap(vf[k], c.vf[k]);
  for (int k = 0; k < 16; ++k) std::swap(vi[k], c.vi[k]);
  std::swap(acc, c.vacc);
  std::swap(q, c.vq);
  std::swap(p, c.vp);
  std::swap(i, c.vi_reg);
  std::swap(r, c.vr);
  std::swap(status, c.vstatus);
  std::swap(mac, c.vmac);
  std::swap(clip, c.vclip);
}

uint64_t vu0_run(Context& c, uint32_t start) {
  VuUnit u;
  u.index = 0;
  u.data = c.vu0_mem;
  u.data_size = sizeof c.vu0_mem;
  u.micro = c.vu0_micro;
  u.micro_size = sizeof c.vu0_micro;
  uint32_t end = 0;
  const uint64_t pairs = vu_run(c, u, start, &end);
  c.vu0_tpc = end;
  return pairs;
}

uint64_t vu_run_reference(Context& c, const VuUnit& u, uint32_t start, uint32_t* end_pc) {
  const uint32_t kMicroMask = u.micro_size - 1;
  uint32_t pc = start & kMicroMask & ~7u;
  Branch pending;          // branch taken by the previous pair (delay slot)
  bool end_next = false;   // E bit seen: run one more pair
  uint64_t pairs = 0;
  Pipeline pipe(c);
  for (;;) {
    uint32_t lo_w, up_w;
    std::memcpy(&lo_w, u.micro + pc, 4);
    std::memcpy(&up_w, u.micro + pc + 4, 4);
    ++pairs;

    const bool ibit = up_w & 0x80000000u;
    const bool ebit = up_w & 0x40000000u;
    Hazards h;
    pair_hazards(lo_w, up_w, h);
    pipe.issue(c, h);

    // Upper first, keeping what the lower instruction must see.
    const uint32_t ud = upper_dest(up_w);
    const Reg128 before = c.vf[ud];
    uint32_t scratch = 0;
    if (const uint32_t to_scratch = vf0_retarget(up_w, &scratch)) {
      const Reg128 keep = c.vf[scratch];
      run_macro(c, to_scratch, pc + 4);
      update_flags(c, c.vf[scratch], dest_(up_w));
      c.vf[scratch] = keep;
    } else {
      run_macro(c, up_w, pc + 4);
      if (upper_sets_flags(up_w)) update_flags(c, ud ? c.vf[ud] : c.vacc, dest_(up_w));
    }
    c.vf[0] = Reg128{};
    c.vf[0].f[3] = 1.0f;
    const Reg128 after = c.vf[ud];
    pipe.upper_done(c, h);

    Branch br;
    if (ibit) {
      std::memcpy(&c.vi_reg, &lo_w, 4);  // the lower word is the I immediate
    } else {
      if (ud) c.vf[ud] = before;
      run_lower(c, pipe, h, true, [&] { lower(c, u, lo_w, pc, br); });
      if (ud) c.vf[ud] = after;  // the upper result wins
      c.vi[0] = 0;
    }
    pipe.next();

    if (end_next) break;
    if (ebit) end_next = true;
    if (pending.taken()) {
      pc = pending.target & kMicroMask;
      pending = {};
    } else {
      pc = (pc + 8) & kMicroMask;
    }
    if (br.taken()) pending = br;
    if (pairs >= kMaxPairs) {
      std::fprintf(stderr, "[vu%d] microprogram at %04x did not end after %llu pairs\n", u.index, start,
                   (unsigned long long)pairs);
      break;
    }
  }
  pipe.drain(c);
  if (end_pc) *end_pc = (pc + 8) & kMicroMask;
  return pairs;
}

// ---------------------------------------------------------------------------
// Fast path: the same semantics as vu_run_reference, with every instruction
// pair decoded once. Decoded pairs are cached per micro memory and checked
// against the words in memory on each fetch, so MPG uploads and direct
// writes need no invalidation. Work the reference does for every pair is
// skipped where the decoded pair shows it cannot matter: NOPs, the VF
// save/restore when the lower instruction does not touch VF registers, and
// the flag exchange when it does not touch flags.
// ---------------------------------------------------------------------------

namespace {

using OpFn = void (*)(Context&, uint32_t, uint32_t);

const OpFn kOpFns[] = {
#define X(ID, MN, FMT, FLAGS) &sem::op_##ID,
#include "r5900/ops.inc"
#undef X
};

struct Pair {
  uint32_t lo_w = 0, up_w = 0;
  bool valid = false;
  OpFn up_fn = nullptr;
  PairInfo k;
};

struct Cache {
  const uint8_t* micro = nullptr;
  std::vector<Pair> pairs;
};

Cache& cache_for(const VuUnit& u) {
  static Cache caches[4];
  for (Cache& k : caches)
    if (k.micro == u.micro) return k;
  for (Cache& k : caches)
    if (!k.micro) {
      k.micro = u.micro;
      k.pairs.assign(u.micro_size / 8, Pair{});
      return k;
    }
  caches[0] = Cache{u.micro, std::vector<Pair>(u.micro_size / 8)};
  return caches[0];
}

void decode_pair(Pair& p, uint32_t lo_w, uint32_t up_w) {
  p.valid = true;
  p.lo_w = lo_w;
  p.up_w = up_w;
  p.k = decode_pair_info(lo_w, up_w);
  p.up_fn = kOpFns[size_t(r5900::decode(p.k.up_m, 0).op)];
}

// ---------------------------------------------------------------------------
// Compiled programs. Each one covers the pairs reachable from an entry point
// without computed jumps; it is used when every word it was compiled from is
// still in micro memory. Entry points are the start of a run and the targets
// of JR/JALR that the static walk could not follow.
// ---------------------------------------------------------------------------

struct Registry {
  std::vector<std::vector<const CompiledProgram*>> by_entry[2];  // [unit][pc / 8]
  size_t count = 0;
  CompiledMode mode = CompiledMode::On;
  std::string capture_dir;
  std::vector<uint64_t> captured;
  // Regions already written, per unit and entry, to skip the walk when
  // micro memory still holds one of them.
  struct Region {
    std::vector<uint32_t> pcs, words;
  };
  std::vector<std::vector<Region>> regions[2];
  uint64_t check_runs = 0, check_mismatches = 0;
  uint64_t entries = 0;
  // Last lookup per unit and entry, valid while the micro generation holds.
  struct Lookup {
    const uint8_t* micro = nullptr;
    uint32_t gen = 0;
    const CompiledProgram* prog = nullptr;
  };
  std::vector<Lookup> lookups[2];
};

Registry& registry() {
  static Registry r;
  return r;
}

bool matches(const CompiledProgram& p, const VuUnit& u) {
  for (uint32_t i = 0; i < p.nspans; ++i) {
    const CompiledSpan& sp = p.spans[i];
    if (sp.offset + sp.nwords * 4 > u.micro_size) return false;
    if (std::memcmp(u.micro + sp.offset, sp.words, sp.nwords * 4) != 0) return false;
  }
  return true;
}

const CompiledProgram* find_compiled(const VuUnit& u, uint32_t pc) {
  Registry& r = registry();
  if (u.index < 0 || u.index > 1) return nullptr;
  const auto& by_entry = r.by_entry[u.index];
  if ((pc >> 3) >= by_entry.size()) return nullptr;
  Registry::Lookup* cached = nullptr;
  if (u.micro_gen) {
    auto& lookups = r.lookups[u.index];
    if (lookups.size() < by_entry.size()) lookups.resize(by_entry.size());
    cached = &lookups[pc >> 3];
    if (cached->micro == u.micro && cached->gen == *u.micro_gen) return cached->prog;
  }
  const CompiledProgram* found = nullptr;
  for (const CompiledProgram* p : by_entry[pc >> 3])
    if (matches(*p, u)) {
      found = p;
      break;
    }
  if (cached) *cached = {u.micro, *u.micro_gen, found};
  return found;
}

uint64_t fnv(uint64_t h, uint32_t v) {
  for (int i = 0; i < 4; ++i) h = (h ^ ((v >> (i * 8)) & 0xFF)) * 0x100000001b3ull;
  return h;
}

// Writes the region reachable from an entry point to the capture directory,
// once per distinct contents.
void capture(const VuUnit& u, uint32_t entry) {
  Registry& r = registry();
  if (u.index < 0 || u.index > 1) return;
  auto& regions = r.regions[u.index];
  if ((entry >> 3) >= regions.size()) regions.resize((entry >> 3) + 1);
  for (const Registry::Region& reg : regions[entry >> 3]) {
    bool same = true;
    for (size_t i = 0; i < reg.pcs.size() && same; ++i)
      same = std::memcmp(u.micro + reg.pcs[i], &reg.words[i * 2], 8) == 0;
    if (same) return;
  }
  const std::vector<uint32_t> pcs = static_region(u.micro, u.micro_size, entry);
  Registry::Region region;
  region.pcs = pcs;
  for (uint32_t pc : pcs) {
    uint32_t w[2];
    std::memcpy(w, u.micro + pc, 8);
    region.words.push_back(w[0]);
    region.words.push_back(w[1]);
  }
  regions[entry >> 3].push_back(std::move(region));
  uint64_t h = fnv(0xcbf29ce484222325ull, uint32_t(u.index) << 16 | entry);
  for (uint32_t pc : pcs) {
    uint32_t w[2];
    std::memcpy(w, u.micro + pc, 8);
    h = fnv(fnv(fnv(h, pc), w[0]), w[1]);
  }
  if (std::find(r.captured.begin(), r.captured.end(), h) != r.captured.end()) return;
  r.captured.push_back(h);
  char name[64];
  std::snprintf(name, sizeof name, "/vu%d_%04x_%016llx.txt", u.index, entry, (unsigned long long)h);
  const std::string path = r.capture_dir + name;
  FILE* f = std::fopen(path.c_str(), "w");
  if (!f) {
    std::fprintf(stderr, "[vu%d] cannot write %s\n", u.index, path.c_str());
    return;
  }
  std::fprintf(f, "unit %d\nentry %04x\n", u.index, entry);
  for (uint32_t pc : pcs) {
    uint32_t w[2];
    std::memcpy(w, u.micro + pc, 8);
    std::fprintf(f, "%04x %08x %08x\n", pc, w[0], w[1]);
  }
  std::fclose(f);
}

// The VU registers a run can change, for check mode.
struct Snapshot {
  Reg128 vf[32], acc;
  uint16_t vi[16];
  float q, p, i;
  uint32_t r, status, mac, clip;

  explicit Snapshot(const Context& c) {
    std::memcpy(vf, c.vf, sizeof vf);
    std::memcpy(vi, c.vi, sizeof vi);
    acc = c.vacc, q = c.vq, p = c.vp, i = c.vi_reg, r = c.vr;
    status = c.vstatus, mac = c.vmac, clip = c.vclip;
  }
  void restore(Context& c) const {
    std::memcpy(c.vf, vf, sizeof vf);
    std::memcpy(c.vi, vi, sizeof vi);
    c.vacc = acc, c.vq = q, c.vp = p, c.vi_reg = i, c.vr = r;
    c.vstatus = status, c.vmac = mac, c.vclip = clip;
  }
  bool operator==(const Snapshot& o) const {
    return !std::memcmp(vf, o.vf, sizeof vf) && !std::memcmp(vi, o.vi, sizeof vi) && !std::memcmp(&acc, &o.acc, 16) &&
           !std::memcmp(&q, &o.q, 4) && !std::memcmp(&p, &o.p, 4) && !std::memcmp(&i, &o.i, 4) && r == o.r &&
           status == o.status && mac == o.mac && clip == o.clip;
  }
};

uint64_t run(Context& c, const VuUnit& u, uint32_t start, uint32_t* end_pc, bool use_compiled);

// Runs with compiled programs, then again with the interpreter alone from the
// same state (without GIF output), and reports any difference. The compiled
// results are kept.
uint64_t run_checked(Context& c, const VuUnit& u, uint32_t start, uint32_t* end_pc) {
  Registry& r = registry();
  const Snapshot s0(c);
  std::vector<uint8_t> d0(u.data, u.data + u.data_size);
  // XGKICKs are compared too: where each one points and what is there.
  std::vector<std::pair<uint32_t, uint64_t>> kicks_a, kicks_b;
  auto kick_of = [](const uint8_t* data, uint32_t size, uint32_t addr) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < 512; ++i) h = (h ^ data[(addr + i) & (size - 1)]) * 0x100000001b3ull;
    return std::pair<uint32_t, uint64_t>{addr, h};
  };
  VuUnit a = u;
  a.xgkick = [&](uint32_t addr) {
    kicks_a.push_back(kick_of(u.data, u.data_size, addr));
    if (u.xgkick) u.xgkick(addr);
  };
  uint32_t end_a = 0;
  const uint64_t pairs_a = run(c, a, start, &end_a, true);
  const Snapshot s1(c);
  std::vector<uint8_t> d1(u.data, u.data + u.data_size);

  s0.restore(c);
  VuUnit v = u;
  v.data = d0.data();
  v.xgkick = [&](uint32_t addr) { kicks_b.push_back(kick_of(d0.data(), u.data_size, addr)); };
  uint32_t end_b = 0;
  const uint64_t pairs_b = run(c, v, start, &end_b, false);
  const Snapshot s2(c);
  ++r.check_runs;
  if (!(s1 == s2) || d0 != d1 || pairs_a != pairs_b || end_a != end_b || kicks_a != kicks_b) {
    if (r.check_mismatches++ < 20) {
      std::fprintf(stderr, "[vu%d] compiled run at %04x differs: pairs %llu/%llu end %04x/%04x", u.index, start,
                   (unsigned long long)pairs_a, (unsigned long long)pairs_b, end_a, end_b);
      for (int k = 0; k < 32; ++k)
        if (std::memcmp(&s1.vf[k], &s2.vf[k], 16)) std::fprintf(stderr, " vf%d", k);
      for (int k = 0; k < 16; ++k)
        if (s1.vi[k] != s2.vi[k]) std::fprintf(stderr, " vi%d(%04x/%04x)", k, s1.vi[k], s2.vi[k]);
      if (s1.mac != s2.mac || s1.status != s2.status || s1.clip != s2.clip) std::fprintf(stderr, " flags");
      if (std::memcmp(&s1.q, &s2.q, 4) || std::memcmp(&s1.p, &s2.p, 4)) std::fprintf(stderr, " q/p");
      if (d0 != d1) std::fprintf(stderr, " data");
      if (kicks_a != kicks_b) std::fprintf(stderr, " xgkick(%zu/%zu)", kicks_a.size(), kicks_b.size());
      std::fprintf(stderr, "\n");
    }
  }
  s1.restore(c);
  std::memcpy(u.data, d1.data(), u.data_size);
  if (end_pc) *end_pc = end_a;
  return pairs_a;
}

uint64_t run(Context& c, const VuUnit& u, uint32_t start, uint32_t* end_pc, bool use_compiled) {
  Registry& reg = registry();
  Cache& cache = cache_for(u);
  const uint32_t mask = u.micro_size - 1;
  RunState s(c, start & mask & ~7u);
  const bool capturing = !reg.capture_dir.empty();
  bool entry = use_compiled || capturing;  // s.pc is an entry point
  bool pending_dyn = false;                // the pending branch is a JR/JALR
  for (;;) {
    if (entry) {
      entry = false;
      // Compiled programs time the pipeline themselves from a known state:
      // no branch pending, no E bit seen, and nothing in flight.
      const bool clean = !s.pending.taken() && !s.end_next && s.pipe.quiet();
      const CompiledProgram* prog = use_compiled && clean ? find_compiled(u, s.pc) : nullptr;
      if (prog) {
        ++reg.entries;
        if (prog->run(c, u, s)) break;
        // It left the pairs and pipeline states it covers: the interpreter
        // continues from the state it handed back.
        entry = true;
        pending_dyn = true;
        if (s.pairs >= kMaxPairs) break;
        continue;
      }
      if (capturing) capture(u, s.pc);
    }

    uint32_t lo_w, up_w;
    std::memcpy(&lo_w, u.micro + s.pc, 4);
    std::memcpy(&up_w, u.micro + s.pc + 4, 4);
    Pair& p = cache.pairs[s.pc >> 3];
    if (!p.valid || p.lo_w != lo_w || p.up_w != up_w) decode_pair(p, lo_w, up_w);
    const PairInfo& k = p.k;
    const uint32_t pc = s.pc;
    ++s.pairs;
    s.pipe.issue(c, k.hz);

    Reg128 before, after;
    if (k.keep_ud) before = c.vf[k.ud];
    if (k.scratch) {
      const Reg128 keep = c.vf[k.scratch];
      p.up_fn(c, k.up_m, pc + 4);
      update_flags(c, c.vf[k.scratch], k.up_dest);
      c.vf[k.scratch] = keep;
    } else if (!k.upper_nop) {
      p.up_fn(c, k.up_m, pc + 4);
      if (k.sets_flags) update_flags(c, k.ud ? c.vf[k.ud] : c.vacc, k.up_dest);
    }
    c.vf[0] = Reg128{};
    c.vf[0].f[3] = 1.0f;
    if (k.keep_ud) after = c.vf[k.ud];
    s.pipe.upper_done(c, k.hz);

    Branch br;
    if (k.ibit) {
      std::memcpy(&c.vi_reg, &lo_w, 4);
    } else if (!k.lower_nop) {
      if (k.keep_ud) c.vf[k.ud] = before;
      run_lower(c, s.pipe, k.hz, k.lower_flags, [&] { lower(c, u, lo_w, pc, br); });
      if (k.keep_ud) c.vf[k.ud] = after;
      c.vi[0] = 0;
    }
    s.pipe.next();

    const bool jumping = s.pending.taken() && pending_dyn;
    if (advance(s, k.ebit, br, mask)) break;
    if (jumping) entry = use_compiled || capturing;
    if (br.taken()) pending_dyn = k.dyn_jump;
    if (s.pairs >= kMaxPairs) {
      std::fprintf(stderr, "[vu%d] microprogram at %04x did not end after %llu pairs\n", u.index, start,
                   (unsigned long long)s.pairs);
      break;
    }
  }
  s.pipe.drain(c);
  if (end_pc) *end_pc = (s.pc + 8) & mask;
  return s.pairs;
}

}  // namespace

namespace {
uint64_t g_pairs_run[2] = {};
uint64_t g_run_ns[2] = {};
}

uint64_t vu_run(Context& c, const VuUnit& u, uint32_t start, uint32_t* end_pc) {
  const Registry& r = registry();
  const auto t0 = std::chrono::steady_clock::now();
  uint64_t pairs;
  if (r.count == 0 || r.mode == CompiledMode::Off)
    pairs = run(c, u, start, end_pc, false);
  else if (r.mode == CompiledMode::Check)
    pairs = run_checked(c, u, start, end_pc);
  else
    pairs = run(c, u, start, end_pc, true);
  g_pairs_run[u.index & 1] += pairs;
  g_run_ns[u.index & 1] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
  return pairs;
}

uint64_t pairs_run(int unit) { return g_pairs_run[unit & 1]; }
uint64_t run_ns(int unit) { return g_run_ns[unit & 1]; }

void register_compiled(int unit, const CompiledProgram* programs, size_t count) {
  Registry& r = registry();
  if (unit < 0 || unit > 1) return;
  auto& by_entry = r.by_entry[unit];
  for (size_t i = 0; i < count; ++i) {
    const uint32_t slot = programs[i].entry >> 3;
    if (slot >= by_entry.size()) by_entry.resize(slot + 1);
    by_entry[slot].push_back(&programs[i]);
  }
  r.count += count;
}

size_t compiled_count() { return registry().count; }

uint64_t compiled_entries() { return registry().entries; }

void set_compiled_mode(CompiledMode mode) { registry().mode = mode; }

void set_capture_dir(const std::string& dir) { registry().capture_dir = dir; }

void compiled_check_stats(uint64_t* runs, uint64_t* mismatches) {
  if (runs) *runs = registry().check_runs;
  if (mismatches) *mismatches = registry().check_mismatches;
}

// The pairs a run entering at `entry` can reach without a computed jump.
// Follows the delay slot of each branch, both ways of a conditional branch,
// the pair after the E bit, and the return point of BAL/JALR (where the
// subroutine's JR comes back).
std::vector<uint32_t> static_region(const uint8_t* micro, uint32_t micro_size, uint32_t entry) {
  const uint32_t mask = micro_size - 1;
  enum Kind : uint8_t { kNormal, kLast, kJump, kCond };
  struct Item {
    uint32_t pc;
    Kind kind;
    uint32_t target;
  };
  std::vector<uint8_t> seen_normal(micro_size / 8, 0);
  std::vector<uint8_t> in_region(micro_size / 8, 0);
  std::vector<Item> work{{entry & mask & ~7u, kNormal, 0}};
  std::vector<std::pair<uint64_t, uint32_t>> seen_other;  // (pc, kind, target) visited once
  while (!work.empty()) {
    const Item it = work.back();
    work.pop_back();
    const uint32_t pc = it.pc & mask;
    if (it.kind == kNormal) {
      if (seen_normal[pc >> 3]) continue;
      seen_normal[pc >> 3] = 1;
    } else {
      const std::pair<uint64_t, uint32_t> key{(uint64_t(pc) << 8) | it.kind, it.target};
      if (std::find(seen_other.begin(), seen_other.end(), key) != seen_other.end()) continue;
      seen_other.push_back(key);
    }
    in_region[pc >> 3] = 1;
    uint32_t lo_w, up_w;
    std::memcpy(&lo_w, micro + pc, 4);
    std::memcpy(&up_w, micro + pc + 4, 4);
    const bool ebit = up_w & 0x40000000u;
    const uint32_t next = (pc + 8) & mask;
    switch (it.kind) {
      case kLast:
        break;
      case kJump:
        work.push_back({it.target & mask, ebit ? kLast : kNormal, 0});
        break;
      case kCond:
        work.push_back({it.target & mask, ebit ? kLast : kNormal, 0});
        work.push_back({next, ebit ? kLast : kNormal, 0});
        break;
      case kNormal: {
        if (ebit) {
          work.push_back({next, kLast, 0});
          break;
        }
        const uint32_t op = lo_w >> 25;
        const bool branch = !(up_w & 0x80000000u) &&
                            (op == 0x20 || op == 0x21 || op == 0x24 || op == 0x25 || op == 0x28 || op == 0x29 ||
                             (op >= 0x2C && op <= 0x2F));
        if (!branch) {
          work.push_back({next, kNormal, 0});
          break;
        }
        const uint32_t target = pc + 8 + uint32_t(imm11(lo_w) * 8);
        if (op == 0x21 || op == 0x25) work.push_back({(pc + 16) & mask, kNormal, 0});  // return point
        if (op == 0x24 || op == 0x25) work.push_back({next, kLast, 0});
        else if (op == 0x20 || op == 0x21) work.push_back({next, kJump, target});
        else work.push_back({next, kCond, target});
        break;
      }
    }
  }
  std::vector<uint32_t> pcs;
  for (uint32_t i = 0; i < in_region.size(); ++i)
    if (in_region[i]) pcs.push_back(i * 8);
  return pcs;
}

}  // namespace ballas::vu
