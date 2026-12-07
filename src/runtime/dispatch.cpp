// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/dispatch.h"

#include <algorithm>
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
}  // namespace

bool set_entry_hook(uint32_t overlay_id, uint32_t addr, EntryHook hook) {
  size_t i = 0;
  const ModuleTable* m = find_slot(overlay_id, addr, i);
  if (!m) return false;
  m->hooks[i] = hook;
  return true;
}

void set_all_entry_hooks(EntryHook hook) {
  for (const ModuleTable& m : g_modules)
    for (size_t i = 0; i < m.count; ++i) m.hooks[i] = hook;
}

void call_unhooked(Context& c, uint32_t addr) {
  const uint32_t overlay = (addr & 0x1FFFFFFFu) >= kOverlayBase ? loaded_overlay(c) : 0;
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
