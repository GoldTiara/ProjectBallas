// SPDX-License-Identifier: GPL-3.0-or-later
// POSIX ucontext implementation of host fibers (Linux). Windows will use the
// native Fiber API behind the same interface.
#include <ucontext.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "host/fiber.h"

namespace ballas::host {

struct Fiber::Impl {
  ucontext_t ctx{};
  std::vector<unsigned char> stack;
  std::function<void()> fn;
};

namespace {
void trampoline(unsigned int hi, unsigned int lo) {
  auto* impl = reinterpret_cast<Fiber::Impl*>((uintptr_t(hi) << 32) | uintptr_t(lo));
  impl->fn();
  std::fprintf(stderr, "[fiber] entry function returned\n");
  std::abort();
}
}  // namespace

Fiber::Fiber() : impl_(std::make_unique<Impl>()) {}
Fiber::~Fiber() = default;

std::unique_ptr<Fiber> Fiber::from_current_thread() {
  std::unique_ptr<Fiber> f(new Fiber());
  getcontext(&f->impl_->ctx);
  return f;
}

std::unique_ptr<Fiber> Fiber::create(std::function<void()> fn, size_t stack_size) {
  std::unique_ptr<Fiber> f(new Fiber());
  Impl& im = *f->impl_;
  im.fn = std::move(fn);
  im.stack.resize(stack_size);
  getcontext(&im.ctx);
  im.ctx.uc_stack.ss_sp = im.stack.data();
  im.ctx.uc_stack.ss_size = im.stack.size();
  im.ctx.uc_link = nullptr;
  const uintptr_t p = reinterpret_cast<uintptr_t>(&im);
  makecontext(&im.ctx, reinterpret_cast<void (*)()>(&trampoline), 2, unsigned(p >> 32), unsigned(p & 0xFFFFFFFFu));
  return f;
}

void Fiber::switch_to(Fiber& from, Fiber& to) { swapcontext(&from.impl_->ctx, &to.impl_->ctx); }

}  // namespace ballas::host
