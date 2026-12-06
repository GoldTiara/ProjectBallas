// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <cstdlib>

#include "r5900/disasm.h"
#include "runtime/context.h"
#include "runtime/dispatch.h"

namespace ballas {

uint64_t Hooks::mmio_read(Context&, uint32_t phys, int bytes) {
  std::fprintf(stderr, "[mmio] unhandled %d-byte read at 0x%08x\n", bytes, phys);
  return 0;
}

void Hooks::mmio_write(Context&, uint32_t phys, uint64_t value, int bytes) {
  std::fprintf(stderr, "[mmio] unhandled %d-byte write 0x%llx at 0x%08x\n", bytes,
               static_cast<unsigned long long>(value), phys);
}

void Hooks::mmio_read128(Context& c, uint32_t phys, Reg128& out) {
  out.ud[0] = mmio_read(c, phys, 8);
  out.ud[1] = mmio_read(c, phys + 8, 8);
}

void Hooks::mmio_write128(Context& c, uint32_t phys, const Reg128& v) {
  mmio_write(c, phys, v.ud[0], 8);
  mmio_write(c, phys + 8, v.ud[1], 8);
}

void Hooks::syscall(Context& c, uint32_t pc) {
  std::fprintf(stderr, "[ee] unhandled syscall %d (v1) at 0x%08x\n", c.gpr[3].sw[0], pc);
  std::abort();
}

void Hooks::breakpoint(Context&, uint32_t pc, uint32_t code) {
  std::fprintf(stderr, "[ee] break 0x%x at 0x%08x\n", code, pc);
  std::abort();
}

void Hooks::vu0_callms(Context&, uint32_t addr) {
  std::fprintf(stderr, "[vu0] microprogram call at 0x%x not implemented\n", addr);
}

void Hooks::poll(Context&) {}

bool Hooks::cop0_condition(Context&) { return true; }

uint32_t Hooks::cop0_count(Context& c) { return c.cop0[9] += 1000; }

void Hooks::unimplemented(Context& c, uint32_t pc, uint32_t word) {
  auto in = r5900::decode(word, pc);
  std::fprintf(stderr, "[ee] unimplemented instruction %s (%08x) at 0x%08x\n", r5900::format(in).c_str(), word, pc);
  for (int r = 0; r < 32; r += 8) {
    std::fprintf(stderr, "[ee]");
    for (int k = r; k < r + 8; ++k) std::fprintf(stderr, " r%d=%08x", k, c.gpr[k].uw[0]);
    std::fprintf(stderr, "\n");
  }
  rt::dump_recent_calls();
  std::abort();
}

}  // namespace ballas
