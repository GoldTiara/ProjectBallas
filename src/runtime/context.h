// SPDX-License-Identifier: GPL-3.0-or-later
//
// Emotion Engine CPU state shared by the interpreter and the generated code.
#pragma once
#include <cstdint>
#include <cstring>

namespace ballas {

union alignas(16) Reg128 {
  uint64_t ud[2];
  int64_t sd[2];
  uint32_t uw[4];
  int32_t sw[4];
  uint16_t uh[8];
  int16_t sh[8];
  uint8_t ub[16];
  int8_t sb[16];
  float f[4];
};
static_assert(sizeof(Reg128) == 16);

struct Context;

// Services the CPU core needs from the rest of the runtime. The default
// implementations (runtime/hooks.cpp) are minimal: memory-mapped I/O reads 0,
// and system events abort with a message.
struct Hooks {
  virtual ~Hooks() = default;
  // Memory outside RDRAM and the scratchpad (hardware registers, BIOS...).
  virtual uint64_t mmio_read(Context& c, uint32_t phys, int bytes);
  virtual void mmio_write(Context& c, uint32_t phys, uint64_t value, int bytes);
  virtual void mmio_read128(Context& c, uint32_t phys, Reg128& out);
  virtual void mmio_write128(Context& c, uint32_t phys, const Reg128& v);
  virtual void syscall(Context& c, uint32_t pc);
  virtual void breakpoint(Context& c, uint32_t pc, uint32_t code);
  virtual void vu0_callms(Context& c, uint32_t addr);  // start a VU0 microprogram
  virtual bool cop0_condition(Context& c);             // BC0F/BC0T (DMA idle)
  virtual uint32_t cop0_count(Context& c);
  virtual void unimplemented(Context& c, uint32_t pc, uint32_t word);
  // Called periodically while guest code runs (the interpreter every few
  // thousand instructions, generated code on backward branches), so time and
  // interrupts advance in loops that make no syscalls. It may switch threads.
  virtual void poll(Context& c);
};

struct Context {
  Reg128 gpr[32];
  Reg128 hi, lo;      // ud[0] = HI/LO, ud[1] = HI1/LO1 (pipeline 1)
  uint32_t sa = 0;    // shift amount register (in bits)

  // FPU (COP1). Values are kept as raw bits; the R5900 FPU is not IEEE.
  uint32_t fpr[32];
  uint32_t facc = 0;
  uint32_t fcr0 = 0x2E30;  // implementation/revision
  uint32_t fcr31 = 0;      // control/status; bit 23 is the condition flag

  // VU0 (COP2) in macro mode.
  Reg128 vf[32];
  uint16_t vi[16];
  Reg128 vacc;
  float vq = 0, vp = 0, vi_reg = 0;  // Q, P, I
  uint32_t vr = 0;                   // R (random)
  uint32_t vstatus = 0, vmac = 0, vclip = 0;
  uint32_t vu0_ctrl[32];  // other control registers (FBRST, VPU-STAT, CMSAR...)
  alignas(16) uint8_t vu0_mem[4096];  // VU0 data memory
  alignas(16) uint8_t vu0_micro[4096];  // VU0 micro (program) memory
  uint32_t vu0_tpc = 0;                  // where an interrupted microprogram resumes

  uint32_t cop0[32];

  uint32_t pc = 0;  // only meaningful at dispatch boundaries
  uint32_t poll_countdown = 8192;  // steps/backward branches until Hooks::poll

  uint8_t* rdram = nullptr;    // 32 MB
  uint8_t* scratch = nullptr;  // 16 KB
  Hooks* hooks = nullptr;

  void reset() {
    std::memset(gpr, 0, sizeof gpr);
    std::memset(&hi, 0, sizeof hi);
    std::memset(&lo, 0, sizeof lo);
    std::memset(fpr, 0, sizeof fpr);
    std::memset(vf, 0, sizeof vf);
    std::memset(vi, 0, sizeof vi);
    std::memset(&vacc, 0, sizeof vacc);
    std::memset(vu0_ctrl, 0, sizeof vu0_ctrl);
    std::memset(cop0, 0, sizeof cop0);
    std::memset(vu0_mem, 0, sizeof vu0_mem);
    std::memset(vu0_micro, 0, sizeof vu0_micro);
    std::memset(&vi, 0, sizeof vi);
    vq = vp = vi_reg = 0;
    vr = vstatus = vmac = vclip = 0;
    vf[0].f[3] = 1.0f;  // vf0 is the constant (0, 0, 0, 1)
    sa = 0;
    facc = 0;
    fcr31 = 0;
  }
};

constexpr uint32_t kRdramSize = 32u << 20;
constexpr uint32_t kScratchSize = 16u << 10;

}  // namespace ballas
