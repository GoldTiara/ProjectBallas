// SPDX-License-Identifier: GPL-3.0-or-later
//
// Emotion Engine (MIPS R5900) decoder and disassembler:
// MIPS III + R5900-specific instructions (128-bit MMI, mult/div pipeline 1,
// LQ/SQ), COP0, COP1 (FPU) and COP2 (VU0 macro mode).
//
// The decoder is the base of the phase 1 recompiler: decode() returns an Op
// from the enum generated from ops.inc, with fields ready to extract.
#pragma once
#include <cstdint>
#include <string>

namespace ballas::r5900 {

// Operand formats (printing only; semantics live in the Op).
enum class Fmt : uint8_t {
  NONE, TARGET, RS_RT_OFF, RS_OFF, OFF,
  RT_RS_SIMM, RT_RS_UIMM, RT_UIMM, RS_SIMM,
  RT_MEM, FT_MEM, VFT_MEM, CACHE_MEM,
  RD_RT_SA, RD_RT_RS, RD_RS_RT, RD_RS, RD_RT, RS_RT, RS, RD,
  CODE20, SYNC_STYPE,
  RT_C0REG, RT_FS, RT_FCR, FD_FS_FT, FD_FS, FD_FT, FS_FT,
  RT_VF, RT_VI,
  VU_FD_FS_FT, VU_FD_FS_FTBC, VU_FD_FS_Q, VU_FD_FS_I,
  VU_ACC_FS_FT, VU_ACC_FS_FTBC, VU_ACC_FS_Q, VU_ACC_FS_I,
  VU_FT_FS, VU_ID_IS_IT, VU_IT_IS_IMM5, VU_CALLMS, VU_CALLMSR, VU_CLIP,
  VU_LQI, VU_SQI, VU_LQD, VU_SQD, VU_DIV, VU_SQRT, VU_MTIR, VU_MFIR,
  VU_ILWR, VU_RNEXT, VU_RINIT,
};

enum Flags : uint32_t {
  F_INVALID   = 1u << 0,
  F_BRANCH    = 1u << 1,   // conditional relative branch (has a delay slot)
  F_JUMP      = 1u << 2,   // j / jal (absolute target within the 256 MB region)
  F_JUMP_REG  = 1u << 3,   // jr / jalr
  F_LIKELY    = 1u << 4,   // delay slot nullified when the branch is not taken
  F_LINK      = 1u << 5,   // writes a return address
  F_LOAD      = 1u << 6,
  F_STORE     = 1u << 7,
  F_EXCEPTION = 1u << 8,   // syscall, break, traps, eret
  F_PRIV      = 1u << 9,   // COP0
  F_VU0       = 1u << 10,  // COP2 / VU0 macro
  F_VU0_MICRO = 1u << 11,  // starts a VU0 microprogram
};

enum class Op : uint16_t {
#define X(id, mn, fmt, fl) id,
#include "r5900/ops.inc"
#undef X
  COUNT
};

struct OpInfo {
  const char* mnemonic;
  Fmt fmt;
  uint32_t flags;
};

const OpInfo& info(Op op);
const char* op_name(Op op);  // enum name, e.g. "ADDIU"

struct Insn {
  uint32_t word = 0;
  uint32_t pc = 0;
  Op op = Op::INVALID;

  uint8_t rs() const { return (word >> 21) & 31; }
  uint8_t rt() const { return (word >> 16) & 31; }
  uint8_t rd() const { return (word >> 11) & 31; }
  uint8_t sa() const { return (word >> 6) & 31; }
  uint8_t funct() const { return word & 63; }
  int32_t simm() const { return int16_t(word & 0xFFFF); }
  uint32_t uimm() const { return word & 0xFFFF; }

  // COP1 / VU fields.
  uint8_t ft() const { return rt(); }
  uint8_t fs() const { return rd(); }
  uint8_t fd() const { return sa(); }
  uint8_t vu_dest() const { return (word >> 21) & 15; }  // xyzw mask
  uint8_t vu_bc() const { return word & 3; }
  uint8_t vu_fsf() const { return (word >> 21) & 3; }
  uint8_t vu_ftf() const { return (word >> 23) & 3; }

  const OpInfo& meta() const { return info(op); }
  bool has_flag(uint32_t f) const { return (meta().flags & f) != 0; }
  bool has_delay_slot() const { return has_flag(F_BRANCH | F_JUMP | F_JUMP_REG); }

  // Target of relative branches and j/jal. Undefined for other ops.
  uint32_t branch_target() const;
};

Insn decode(uint32_t word, uint32_t pc);

struct FormatOptions {
  bool pseudo = true;   // nop, move, b, beqz, bnez, li
  bool abi_names = true;
};

// Instruction text, e.g. "addiu   sp, sp, -0x40".
std::string format(const Insn& in, const FormatOptions& opt = {});

const char* gpr_name(unsigned r, bool abi = true);
const char* cop0_name(unsigned r);
const char* vu0_ctrl_name(unsigned r);

}  // namespace ballas::r5900
