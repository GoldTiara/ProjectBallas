// SPDX-License-Identifier: GPL-3.0-or-later
//
// Register def/use helpers for analysis passes.
#pragma once
#include "r5900/disasm.h"

namespace ballas::r5900 {

// GPR written by the instruction, or -1. Writes to r0 are reported as -1.
// HI/LO, FPU, VU and COP0 destinations are not GPRs and return -1.
inline int gpr_dest(const Insn& in) {
  int r = -1;
  if (in.has_flag(F_STORE) || in.has_flag(F_BRANCH)) return -1;
  switch (in.meta().fmt) {
    case Fmt::RT_RS_SIMM: case Fmt::RT_RS_UIMM: case Fmt::RT_UIMM: case Fmt::RT_MEM:
      r = in.rt();
      break;
    case Fmt::RD_RT_SA: case Fmt::RD_RT_RS: case Fmt::RD_RS_RT: case Fmt::RD_RS: case Fmt::RD_RT: case Fmt::RD:
      r = in.rd();
      break;
    case Fmt::RT_C0REG: case Fmt::RT_FS: case Fmt::RT_FCR: case Fmt::RT_VF: case Fmt::RT_VI:
      // mfc0/mfc1/cfc1/qmfc2/cfc2 write rt; the mt* forms do not.
      if (in.op == Op::MFC0 || in.op == Op::MFC1 || in.op == Op::CFC1 || in.op == Op::QMFC2 ||
          in.op == Op::CFC2)
        r = in.rt();
      break;
    default:
      break;
  }
  if (in.op == Op::JAL || in.op == Op::BLTZAL || in.op == Op::BGEZAL || in.op == Op::BLTZALL ||
      in.op == Op::BGEZALL)
    r = 31;
  if (in.op == Op::JALR) r = in.rd();
  if (in.op == Op::MULT || in.op == Op::MULTU || in.op == Op::MULT1 || in.op == Op::MULTU1 ||
      in.op == Op::MADD || in.op == Op::MADDU || in.op == Op::MADD1 || in.op == Op::MADDU1)
    r = in.rd();
  return r == 0 ? -1 : r;
}

}  // namespace ballas::r5900
