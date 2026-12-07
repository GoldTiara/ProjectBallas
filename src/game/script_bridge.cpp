// SPDX-License-Identifier: GPL-3.0-or-later
#include "game/script_bridge.h"

#include <cstdio>
#include <cstring>

#include "game/sa_gameplay.h"
#include "runtime/dispatch.h"
#include "runtime/memory.h"

namespace ballas::game {

namespace gp = sa::gameplay;

namespace {
ScriptBridge* g_bridge = nullptr;
}  // namespace

ScriptBridge::~ScriptBridge() {
  if (g_bridge == this) {
    rt::set_entry_hook(0, gp::kScriptsProcess, nullptr);
    g_bridge = nullptr;
  }
}

bool ScriptBridge::install() {
  if (installed_) return true;
  if (g_bridge) return false;
  if (!rt::set_entry_hook(0, gp::kScriptsProcess, on_process)) return false;
  g_bridge = this;
  installed_ = true;
  return true;
}

bool ScriptBridge::run(std::string name, std::vector<uint8_t> code) {
  if (code.empty() || code.size() > kSlotSize) return false;
  queue_.push_back({std::move(name), std::move(code)});
  return true;
}

bool ScriptBridge::on_process(Context& c, uint32_t) {
  if (g_bridge && &g_bridge->c_ == &c && !g_bridge->queue_.empty()) g_bridge->start_queued();
  return false;  // CTheScripts::Process runs as usual, with the new scripts in its list
}

bool ScriptBridge::slot_in_use(uint32_t slot_addr) const {
  uint32_t s = mem::read<uint32_t>(c_, gp::kGp + gp::kActiveScriptsGp);
  for (uint32_t n = 0; s && n < gp::kScriptCount; ++n) {
    if (mem::read<uint32_t>(c_, s + gp::script::kBaseIp) == slot_addr) return true;
    s = mem::read<uint32_t>(c_, s + gp::script::kNext);
  }
  return false;
}

bool ScriptBridge::busy() const {
  for (uint32_t k = 0; k < kSlots; ++k)
    if (slot_in_use(kBufferBase + k * kSlotSize)) return true;
  return false;
}

bool ScriptBridge::running(const std::string& name) const {
  for (const Job& job : queue_)
    if (job.name == name) return true;
  uint32_t s = mem::read<uint32_t>(c_, gp::kGp + gp::kActiveScriptsGp);
  for (uint32_t n = 0; s && n < gp::kScriptCount; ++n) {
    const uint32_t base = mem::read<uint32_t>(c_, s + gp::script::kBaseIp);
    if (base >= kBufferBase && base < kBufferBase + kSlots * kSlotSize) {
      char script_name[9] = {};
      for (int k = 0; k < 8; ++k) script_name[k] = char(mem::read<uint8_t>(c_, s + gp::script::kName + k));
      if (name.compare(0, 7, script_name) == 0) return true;
    }
    s = mem::read<uint32_t>(c_, s + gp::script::kNext);
  }
  return false;
}

void ScriptBridge::start_queued() {
  while (!queue_.empty()) {
    // An idle script to take, and a free slot for the code.
    if (!mem::read<uint32_t>(c_, gp::kGp + gp::kIdleScriptsGp)) return;  // try again next frame
    uint32_t slot = 0;
    for (uint32_t k = 0; k < kSlots && !slot; ++k)
      if (!slot_in_use(kBufferBase + k * kSlotSize)) slot = kBufferBase + k * kSlotSize;
    if (!slot) {
      ++dropped_;
      std::fprintf(stderr, "[dev] every script slot is busy: dropped \"%s\"\n", queue_.front().name.c_str());
      queue_.pop_front();
      continue;
    }
    const Job& job = queue_.front();
    std::memcpy(c_.rdram + slot, job.code.data(), job.code.size());

    // StartNewScript(ip) on the game's own code, with the registers kept.
    Reg128 saved[32];
    uint32_t saved_fpr[32];
    std::memcpy(saved, c_.gpr, sizeof saved);
    std::memcpy(saved_fpr, c_.fpr, sizeof saved_fpr);
    const Reg128 hi = c_.hi, lo = c_.lo;
    c_.gpr[4].sd[0] = int64_t(int32_t(slot));
    rt::call(c_, gp::kStartNewScript);
    const uint32_t script = c_.gpr[2].uw[0];
    std::memcpy(c_.gpr, saved, sizeof saved);
    std::memcpy(c_.fpr, saved_fpr, sizeof saved_fpr);
    c_.hi = hi;
    c_.lo = lo;

    if (script) {
      char name[8] = {};
      std::strncpy(name, job.name.c_str(), 7);
      for (int k = 0; k < 8; ++k) mem::write<uint8_t>(c_, script + gp::script::kName + k, uint8_t(name[k]));
      mem::write<uint32_t>(c_, script + gp::script::kBaseIp, slot);
      ++started_;
    }
    queue_.pop_front();
  }
}

}  // namespace ballas::game
