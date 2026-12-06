// SPDX-License-Identifier: GPL-3.0-or-later
//
// Address -> recompiled function lookup, shared by generated code.
//
// Generated code calls known targets directly. Everything else (jalr, jr to
// unresolved targets, calls into overlay space, calls into the middle of a
// function) goes through call(), which looks the address up in the tables
// registered by the generated code and falls back to the interpreter.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>

#include "runtime/context.h"

namespace ballas::rt {

using RecompFn = void (*)(Context&);

struct FuncEntry {
  uint32_t addr;
  RecompFn fn;
};

// Functions of one module, sorted by address. overlay_id 0 is the main
// executable; others are MWo3 overlays that share one load address.
struct ModuleTable {
  uint32_t overlay_id;
  uint32_t code_start, code_end;
  const FuncEntry* funcs;
  size_t count;
};

constexpr uint32_t kOverlayBase = 0x0088E400u;

// Registers the generated tables (called once at startup).
void register_modules(const ModuleTable* modules, size_t count);

// The overlay currently loaded at kOverlayBase, read from its MWo3 header.
uint32_t loaded_overlay(Context& c);

// Recompiled function starting exactly at addr, or nullptr.
RecompFn lookup(Context& c, uint32_t addr);

// Calls the code at addr as a subroutine (ra must already hold the return
// address). Uses the recompiled function when there is one, the interpreter
// otherwise.
void call(Context& c, uint32_t addr);
// Prints the last dynamic calls and jumps (for crash reports).
void dump_recent_calls();

// A computed jump (jr) from recompiled code to an address it has no label
// for. A jump to return_to is a return; a function start is a tail call. Anywhere else, the rest of the
// current function runs in the interpreter until it returns to return_to
// (the ra the function was entered with).
void jump(Context& c, uint32_t addr, uint32_t return_to);

// Native replacements for game functions (high-level emulation of a whole
// function, or a skip). An override wins over recompiled code and over the
// interpreter. It runs with the caller's registers and returns through ra.
// overlay_id 0 means the main executable.
using Override = std::function<void(Context&)>;
void add_override(uint32_t overlay_id, uint32_t addr, Override fn);
const Override* find_override(Context& c, uint32_t addr);
bool has_overrides();

// Called by generated code on backward branches: every few thousand of them
// it gives the host a chance to deliver interrupts and switch threads.
constexpr uint32_t kPollInterval = 8192;
inline void backedge(Context& c) {
  if (--c.poll_countdown == 0) {
    c.poll_countdown = kPollInterval;
    c.hooks->poll(c);
  }
}

// Statistics for diagnostics.
struct Stats {
  uint64_t direct = 0;       // call() resolved to recompiled code
  uint64_t interpreted = 0;  // call() fell back to the interpreter
};
Stats& stats();

}  // namespace ballas::rt
