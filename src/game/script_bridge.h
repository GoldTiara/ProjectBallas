// SPDX-License-Identifier: GPL-3.0-or-later
//
// Runs the developer menu's own scripts (scm::Writer bytecode) through the
// game's script engine, so they act through the same code paths as the
// game's missions: models stream in, cars spawn, the clock and the weather
// change exactly as a mission would do it.
//
// At the entry of CTheScripts::Process (once a frame, on the game's thread)
// the bridge copies each queued script into a free slot of a buffer in the
// EE kernel's memory area (never used by the game), calls the game's
// StartNewScript on it and points the script's base address at the slot, so
// the script's local jumps land inside it. The new script is at the head of
// the active list, so it runs in that same Process call. A slot stays taken
// while a script based on it is still active (scripts that wait across
// frames).
#pragma once
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "runtime/context.h"

namespace ballas::game {

class ScriptBridge {
 public:
  static constexpr uint32_t kBufferBase = 0x00080000;  // EE kernel area, below the game's 0x100000
  static constexpr uint32_t kSlotSize = 0x400;
  static constexpr uint32_t kSlots = 32;

  explicit ScriptBridge(Context& c) : c_(c) {}
  ~ScriptBridge();
  ScriptBridge(const ScriptBridge&) = delete;
  ScriptBridge& operator=(const ScriptBridge&) = delete;

  // Hooks CTheScripts::Process. Call once the recompiled code has registered
  // its functions (at the first vblank). Only one bridge can be installed.
  bool install();
  bool installed() const { return installed_; }

  // Queues a script to start at the next CTheScripts::Process. `name` (up to
  // 7 characters) is the script's name in the game. False when it does not
  // fit in a slot.
  bool run(std::string name, std::vector<uint8_t> code);
  size_t queued() const { return queue_.size(); }
  // Scripts started so far, and those dropped because every slot was busy.
  uint64_t started() const { return started_; }
  uint64_t dropped() const { return dropped_; }

  // True when one of the bridge's scripts is still running.
  bool busy() const;
  // True when a bridge script started under `name` is queued or running.
  bool running(const std::string& name) const;

 private:
  struct Job {
    std::string name;
    std::vector<uint8_t> code;
  };
  static bool on_process(Context& c, uint32_t addr);
  void start_queued();
  bool slot_in_use(uint32_t slot_addr) const;

  Context& c_;
  std::deque<Job> queue_;
  bool installed_ = false;
  uint64_t started_ = 0, dropped_ = 0;
};

}  // namespace ballas::game
