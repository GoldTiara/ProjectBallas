// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/dispatch.h"

#include <algorithm>
#include <vector>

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

void call(Context& c, uint32_t addr) {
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

Stats& stats() { return g_stats; }

}  // namespace ballas::rt
