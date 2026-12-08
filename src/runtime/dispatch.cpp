// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/dispatch.h"

#include <algorithm>
#include <memory>
#include <vector>

#include "r5900/disasm.h"
#include "runtime/interpreter.h"
#include "runtime/memory.h"

namespace ballas::rt {

namespace {
std::vector<ModuleTable> g_modules;
struct OverrideEntry {
  uint32_t overlay_id, addr;
  Override fn;
};
std::vector<OverrideEntry> g_overrides;
Stats g_stats;

RecompFn find_in(const ModuleTable& m, uint32_t addr) {
  const FuncEntry* end = m.funcs + m.count;
  const FuncEntry* it =
      std::lower_bound(m.funcs, end, addr, [](const FuncEntry& e, uint32_t a) { return e.addr < a; });
  return it != end && it->addr == addr ? it->fn : nullptr;
}
}  // namespace

void register_modules(const ModuleTable* modules, size_t count) {
  g_modules.assign(modules, modules + count);
}

uint32_t loaded_overlay(Context& c) {
  if (mem::read<uint32_t>(c, kOverlayBase) != 0x336F574Du) return 0;  // "MWo3"
  return mem::read<uint32_t>(c, kOverlayBase + 4);
}

RecompFn lookup(Context& c, uint32_t addr) {
  addr &= 0x1FFFFFFFu;  // kseg0/kseg1 aliases
  uint32_t overlay = UINT32_MAX;
  for (const ModuleTable& m : g_modules) {
    if (addr < m.code_start || addr >= m.code_end) continue;
    if (m.overlay_id != 0) {
      if (overlay == UINT32_MAX) overlay = loaded_overlay(c);
      if (m.overlay_id != overlay) continue;
    }
    return find_in(m, addr);
  }
  return nullptr;
}

namespace {
// The module and index of the function starting at addr in module overlay_id.
const ModuleTable* find_slot(uint32_t overlay_id, uint32_t addr, size_t& index) {
  addr &= 0x1FFFFFFFu;
  for (const ModuleTable& m : g_modules) {
    if (m.overlay_id != overlay_id || addr < m.code_start || addr >= m.code_end) continue;
    const FuncEntry* end = m.funcs + m.count;
    const FuncEntry* it =
        std::lower_bound(m.funcs, end, addr, [](const FuncEntry& e, uint32_t a) { return e.addr < a; });
    if (it == end || it->addr != addr) return nullptr;
    index = size_t(it - m.funcs);
    return &m;
  }
  return nullptr;
}

// Functions with more than one hook: their slot holds chain_hook, which runs
// the chain. A chain of one is put in the slot directly.
struct Chain {
  uint32_t overlay_id, addr;
  std::vector<EntryHook> hooks;
};
std::vector<std::unique_ptr<Chain>> g_chains;
// The chain hooks running now (innermost last), each with the index of the
// hook after it, so call_unhooked from one goes on to the next.
struct ActiveHook {
  const Chain* chain;
  size_t next;
};
thread_local std::vector<ActiveHook> t_active;

uint32_t overlay_of(Context& c, uint32_t addr) {
  return (addr & 0x1FFFFFFFu) >= kOverlayBase ? loaded_overlay(c) : 0;
}

Chain* find_chain(uint32_t overlay_id, uint32_t addr) {
  addr &= 0x1FFFFFFFu;
  for (auto& ch : g_chains)
    if (ch->overlay_id == overlay_id && ch->addr == addr) return ch.get();
  return nullptr;
}

bool run_chain(Context& c, uint32_t addr, const Chain& ch, size_t from) {
  for (size_t i = from; i < ch.hooks.size(); ++i) {
    t_active.push_back({&ch, i + 1});
    const bool done = ch.hooks[i](c, addr);
    t_active.pop_back();
    if (done) return true;
  }
  return false;
}

bool chain_hook(Context& c, uint32_t addr) {
  const Chain* ch = find_chain(overlay_of(c, addr), addr);
  return ch && run_chain(c, addr, *ch, 0);
}

void update_slot(const ModuleTable& m, size_t i, const Chain& ch) {
  m.hooks[i] = ch.hooks.empty() ? nullptr : ch.hooks.size() == 1 ? ch.hooks[0] : chain_hook;
}
}  // namespace

bool set_entry_hook(uint32_t overlay_id, uint32_t addr, EntryHook hook) {
  size_t i = 0;
  const ModuleTable* m = find_slot(overlay_id, addr, i);
  if (!m) return false;
  std::erase_if(g_chains, [&](const auto& ch) { return ch->overlay_id == overlay_id && ch->addr == (addr & 0x1FFFFFFFu); });
  m->hooks[i] = hook;
  return true;
}

bool add_entry_hook(uint32_t overlay_id, uint32_t addr, EntryHook hook, bool first) {
  size_t i = 0;
  const ModuleTable* m = find_slot(overlay_id, addr, i);
  if (!m) return false;
  Chain* ch = find_chain(overlay_id, addr);
  if (!ch) {
    g_chains.push_back(std::make_unique<Chain>(Chain{overlay_id, addr & 0x1FFFFFFFu, {}}));
    ch = g_chains.back().get();
    // A hook set before with set_entry_hook stays, after this one.
    if (m->hooks[i] && m->hooks[i] != chain_hook) ch->hooks.push_back(m->hooks[i]);
  }
  if (std::find(ch->hooks.begin(), ch->hooks.end(), hook) == ch->hooks.end())
    ch->hooks.insert(first ? ch->hooks.begin() : ch->hooks.end(), hook);
  update_slot(*m, i, *ch);
  return true;
}

void remove_entry_hook(uint32_t overlay_id, uint32_t addr, EntryHook hook) {
  size_t i = 0;
  const ModuleTable* m = find_slot(overlay_id, addr, i);
  Chain* ch = find_chain(overlay_id, addr);
  if (!m || !ch) return;
  std::erase(ch->hooks, hook);
  update_slot(*m, i, *ch);
}

void set_all_entry_hooks(EntryHook hook) {
  for (const ModuleTable& m : g_modules)
    for (size_t i = 0; i < m.count; ++i) m.hooks[i] = hook;
}

void call_unhooked(Context& c, uint32_t addr) {
  const uint32_t overlay = overlay_of(c, addr);
  if (!t_active.empty()) {
    const ActiveHook a = t_active.back();
    if (a.chain->overlay_id == overlay && a.chain->addr == (addr & 0x1FFFFFFFu) && run_chain(c, addr, *a.chain, a.next))
      return;
  }
  size_t i = 0;
  const ModuleTable* m = find_slot(overlay, addr, i);
  if (!m) {
    call(c, addr);
    return;
  }
  const EntryHook saved = m->hooks[i];
  m->hooks[i] = nullptr;
  m->funcs[i].fn(c);
  m->hooks[i] = saved;
}

void add_override(uint32_t overlay_id, uint32_t addr, Override fn) {
  g_overrides.push_back({overlay_id, addr & 0x1FFFFFFFu, std::move(fn)});
}

bool has_overrides() { return !g_overrides.empty(); }

const Override* find_override(Context& c, uint32_t addr) {
  addr &= 0x1FFFFFFFu;
  for (const OverrideEntry& o : g_overrides) {
    if (o.addr != addr) continue;
    if (o.overlay_id != 0 && o.overlay_id != loaded_overlay(c)) continue;
    return &o.fn;
  }
  return nullptr;
}

namespace {
// The last dynamic calls and jumps (target, ra), for crash reports.
struct Recent {
  uint32_t addr, ra;
  char kind;
};
Recent g_recent[64];
unsigned g_recent_pos = 0;
inline void note(char kind, uint32_t addr, uint32_t ra) { g_recent[g_recent_pos++ & 63] = {addr, ra, kind}; }
}  // namespace

void dump_recent_calls() {
  std::fprintf(stderr, "[rt] recent calls (oldest first):");
  for (unsigned i = 0; i < 64; ++i) {
    const Recent& r = g_recent[(g_recent_pos + i) & 63];
    if (r.kind) std::fprintf(stderr, " %c%08x(ra %08x)", r.kind, r.addr, r.ra);
  }
  std::fprintf(stderr, "\n");
}

void call(Context& c, uint32_t addr) {
  note('c', addr, c.gpr[31].uw[0]);
  if (!g_overrides.empty()) {
    if (const Override* o = find_override(c, addr)) {
      (*o)(c);
      return;
    }
  }
  if (RecompFn fn = lookup(c, addr)) {
    ++g_stats.direct;
    fn(c);
    return;
  }
  ++g_stats.interpreted;
  const Reg128 ra = c.gpr[31];
  interpret_call(c, addr);
  c.gpr[31] = ra;  // the caller's ra, as a real return would leave it
}

void jump(Context& c, uint32_t addr, uint32_t return_to) {
  // Returns: to our caller through another register, to the code that
  // entered recompiled code from the interpreter, or to an outer frame
  // (the jump lands right after a call; the native call chain unwinds).
  const uint32_t a = addr & 0x1FFFFFFFu;
  if (a == (return_to & 0x1FFFFFFFu) || a == kReturnSentinel) return;
  note('j', addr, return_to);
  {
    const r5900::Insn before = r5900::decode(mem::read<uint32_t>(c, addr - 8), addr - 8);
    if (before.has_flag(r5900::F_LINK)) return;
  }
  if (lookup(c, addr) || (has_overrides() && find_override(c, addr))) {
    // A tail call returns where we would. When addr starts code that the
    // analysis split off the middle of a function (an undetected switch
    // case, say), ra still holds the last call's return address, and that
    // code would take it for its own return point and stop there, leaving
    // the real function's frame on the stack. Compiled code reloads ra
    // before it reads it, so handing over return_to in ra is safe.
    c.gpr[31].sd[0] = int32_t(return_to);
    call(c, addr);
    return;
  }
  ++g_stats.interpreted;
  c.pc = addr;
  interpret(c, return_to);
}

Stats& stats() { return g_stats; }

}  // namespace ballas::rt
