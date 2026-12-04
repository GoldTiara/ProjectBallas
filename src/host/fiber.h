// SPDX-License-Identifier: GPL-3.0-or-later
//
// Cooperative host fibers. Each emulated EE thread runs on its own fiber,
// because recompiled code keeps its call frames on the host stack. Switches
// only happen inside kernel calls, so no locking is needed.
#pragma once
#include <cstddef>
#include <functional>
#include <memory>

namespace ballas::host {

class Fiber {
 public:
  // Wraps the calling OS thread so other fibers can switch back to it.
  static std::unique_ptr<Fiber> from_current_thread();
  // A new fiber that runs fn when first switched to. fn must never return;
  // it has to switch to another fiber when it is done.
  static std::unique_ptr<Fiber> create(std::function<void()> fn, size_t stack_size = 1u << 20);

  ~Fiber();
  Fiber(const Fiber&) = delete;
  Fiber& operator=(const Fiber&) = delete;

  // Suspends the current fiber (`from`) and resumes `to`.
  static void switch_to(Fiber& from, Fiber& to);

  struct Impl;

 private:
  Fiber();
  std::unique_ptr<Impl> impl_;
};

}  // namespace ballas::host
