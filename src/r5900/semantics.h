// SPDX-License-Identifier: GPL-3.0-or-later
//
// Semantics of every non-control EE instruction, defined once.
//
// Each op_<ID>(Context&, word, pc) implements one Op from ops.inc. The
// interpreter calls them through execute(); the recompiler emits direct calls
// with the instruction word as a constant, so field extraction folds away.
// Control flow (branches, jumps, delay slots) is handled by the callers; this
// file only provides the branch conditions (br_<ID>).
//
// R5900 rules applied throughout:
//   - 64-bit and 32-bit ops write only the low 64 bits of a GPR; the upper 64
//     bits are preserved. 32-bit results are sign-extended to 64 bits.
//   - Writes to r0 are discarded.
//   - The FPU and VU are not IEEE 754: no infinities, NaNs or denormals.
//     Results that overflow saturate to +/-FLT_MAX, denormals become zero.
#pragma once
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

#include "r5900/disasm.h"
#include "runtime/context.h"
#include "runtime/memory.h"

namespace ballas::sem {

// ---------------------------------------------------------------------------
// Field access and helpers
// ---------------------------------------------------------------------------
#define BALLAS_OP(name) inline void op_##name([[maybe_unused]] Context& c, [[maybe_unused]] uint32_t w, \
                                              [[maybe_unused]] uint32_t pc)

constexpr uint32_t RS(uint32_t w) { return (w >> 21) & 31; }
constexpr uint32_t RT(uint32_t w) { return (w >> 16) & 31; }
constexpr uint32_t RD(uint32_t w) { return (w >> 11) & 31; }
constexpr uint32_t SA(uint32_t w) { return (w >> 6) & 31; }
constexpr int32_t SIMM(uint32_t w) { return int16_t(w & 0xFFFF); }
constexpr uint32_t UIMM(uint32_t w) { return w & 0xFFFF; }
constexpr uint32_t FT(uint32_t w) { return RT(w); }
constexpr uint32_t FS(uint32_t w) { return RD(w); }
constexpr uint32_t FD(uint32_t w) { return SA(w); }

constexpr int64_t sext32(uint32_t v) { return int64_t(int32_t(v)); }

inline void set64(Context& c, uint32_t r, uint64_t v) {
  if (r) c.gpr[r].ud[0] = v;
}
inline void set32(Context& c, uint32_t r, uint32_t v) {
  if (r) c.gpr[r].sd[0] = sext32(v);
}
inline uint32_t rs32(const Context& c, uint32_t w) { return c.gpr[RS(w)].uw[0]; }
inline uint32_t rt32(const Context& c, uint32_t w) { return c.gpr[RT(w)].uw[0]; }
inline uint64_t rs64(const Context& c, uint32_t w) { return c.gpr[RS(w)].ud[0]; }
inline uint64_t rt64(const Context& c, uint32_t w) { return c.gpr[RT(w)].ud[0]; }
inline uint32_t ea(const Context& c, uint32_t w) { return rs32(c, w) + uint32_t(SIMM(w)); }

inline void unimpl(Context& c, uint32_t w, uint32_t pc) { c.hooks->unimplemented(c, pc, w); }

// ---------------------------------------------------------------------------
// Branch conditions
// ---------------------------------------------------------------------------
inline bool br_BEQ(const Context& c, uint32_t w) { return rs64(c, w) == rt64(c, w); }
inline bool br_BNE(const Context& c, uint32_t w) { return rs64(c, w) != rt64(c, w); }
inline bool br_BLEZ(const Context& c, uint32_t w) { return int64_t(rs64(c, w)) <= 0; }
inline bool br_BGTZ(const Context& c, uint32_t w) { return int64_t(rs64(c, w)) > 0; }
inline bool br_BLTZ(const Context& c, uint32_t w) { return int64_t(rs64(c, w)) < 0; }
inline bool br_BGEZ(const Context& c, uint32_t w) { return int64_t(rs64(c, w)) >= 0; }
inline bool br_BC1F(const Context& c, uint32_t) { return !(c.fcr31 & (1u << 23)); }
inline bool br_BC1T(const Context& c, uint32_t) { return (c.fcr31 & (1u << 23)) != 0; }
inline bool br_BC2F(const Context&, uint32_t) { return true; }   // VU0 never busy: microprograms run synchronously
inline bool br_BC2T(const Context&, uint32_t) { return false; }
inline bool br_BC0F(Context& c, uint32_t) { return !c.hooks->cop0_condition(c); }
inline bool br_BC0T(Context& c, uint32_t) { return c.hooks->cop0_condition(c); }

// ---------------------------------------------------------------------------
// Integer ALU
// ---------------------------------------------------------------------------
BALLAS_OP(ADDI) { set32(c, RT(w), rs32(c, w) + uint32_t(SIMM(w))); }   // overflow trap not modeled
BALLAS_OP(ADDIU) { set32(c, RT(w), rs32(c, w) + uint32_t(SIMM(w))); }
BALLAS_OP(SLTI) { set64(c, RT(w), int64_t(rs64(c, w)) < int64_t(SIMM(w)) ? 1 : 0); }
BALLAS_OP(SLTIU) { set64(c, RT(w), rs64(c, w) < uint64_t(int64_t(SIMM(w))) ? 1 : 0); }
BALLAS_OP(ANDI) { set64(c, RT(w), rs64(c, w) & UIMM(w)); }
BALLAS_OP(ORI) { set64(c, RT(w), rs64(c, w) | UIMM(w)); }
BALLAS_OP(XORI) { set64(c, RT(w), rs64(c, w) ^ UIMM(w)); }
BALLAS_OP(LUI) { set64(c, RT(w), uint64_t(sext32(UIMM(w) << 16))); }
BALLAS_OP(DADDI) { set64(c, RT(w), rs64(c, w) + uint64_t(int64_t(SIMM(w)))); }
BALLAS_OP(DADDIU) { set64(c, RT(w), rs64(c, w) + uint64_t(int64_t(SIMM(w)))); }

BALLAS_OP(SLL) { set32(c, RD(w), rt32(c, w) << SA(w)); }
BALLAS_OP(SRL) { set32(c, RD(w), rt32(c, w) >> SA(w)); }
BALLAS_OP(SRA) { set32(c, RD(w), uint32_t(int32_t(rt32(c, w)) >> SA(w))); }
BALLAS_OP(SLLV) { set32(c, RD(w), rt32(c, w) << (rs32(c, w) & 31)); }
BALLAS_OP(SRLV) { set32(c, RD(w), rt32(c, w) >> (rs32(c, w) & 31)); }
BALLAS_OP(SRAV) { set32(c, RD(w), uint32_t(int32_t(rt32(c, w)) >> (rs32(c, w) & 31))); }
BALLAS_OP(MOVZ) { if (rt64(c, w) == 0) set64(c, RD(w), rs64(c, w)); }
BALLAS_OP(MOVN) { if (rt64(c, w) != 0) set64(c, RD(w), rs64(c, w)); }
BALLAS_OP(SYSCALL) { c.hooks->syscall(c, pc); }
BALLAS_OP(BREAK) { c.hooks->breakpoint(c, pc, (w >> 6) & 0xFFFFF); }
BALLAS_OP(SYNC) {}
BALLAS_OP(MFHI) { set64(c, RD(w), c.hi.ud[0]); }
BALLAS_OP(MTHI) { c.hi.ud[0] = rs64(c, w); }
BALLAS_OP(MFLO) { set64(c, RD(w), c.lo.ud[0]); }
BALLAS_OP(MTLO) { c.lo.ud[0] = rs64(c, w); }
BALLAS_OP(DSLLV) { set64(c, RD(w), rt64(c, w) << (rs32(c, w) & 63)); }
BALLAS_OP(DSRLV) { set64(c, RD(w), rt64(c, w) >> (rs32(c, w) & 63)); }
BALLAS_OP(DSRAV) { set64(c, RD(w), uint64_t(int64_t(rt64(c, w)) >> (rs32(c, w) & 63))); }

inline void mult_to(Context& c, uint32_t w, int lane, bool is_signed) {
  const int64_t p = is_signed ? int64_t(int32_t(rs32(c, w))) * int64_t(int32_t(rt32(c, w)))
                              : int64_t(uint64_t(rs32(c, w)) * uint64_t(rt32(c, w)));
  c.lo.sd[lane] = sext32(uint32_t(p));
  c.hi.sd[lane] = sext32(uint32_t(uint64_t(p) >> 32));
  set64(c, RD(w), c.lo.ud[lane]);
}
inline void madd_to(Context& c, uint32_t w, int lane, bool is_signed) {
  const uint64_t acc = (uint64_t(c.hi.uw[lane * 2]) << 32) | c.lo.uw[lane * 2];
  const uint64_t p = is_signed ? uint64_t(int64_t(int32_t(rs32(c, w))) * int64_t(int32_t(rt32(c, w))))
                               : uint64_t(rs32(c, w)) * uint64_t(rt32(c, w));
  const uint64_t r = acc + p;
  c.lo.sd[lane] = sext32(uint32_t(r));
  c.hi.sd[lane] = sext32(uint32_t(r >> 32));
  set64(c, RD(w), c.lo.ud[lane]);
}
inline void div_to(Context& c, uint32_t w, int lane) {
  const int32_t a = int32_t(rs32(c, w)), b = int32_t(rt32(c, w));
  if (b == 0) {
    c.lo.sd[lane] = a >= 0 ? -1 : 1;
    c.hi.sd[lane] = a;
  } else if (a == INT32_MIN && b == -1) {
    c.lo.sd[lane] = INT32_MIN;
    c.hi.sd[lane] = 0;
  } else {
    c.lo.sd[lane] = a / b;
    c.hi.sd[lane] = a % b;
  }
}
inline void divu_to(Context& c, uint32_t w, int lane) {
  const uint32_t a = rs32(c, w), b = rt32(c, w);
  if (b == 0) {
    c.lo.sd[lane] = -1;
    c.hi.sd[lane] = sext32(a);
  } else {
    c.lo.sd[lane] = sext32(a / b);
    c.hi.sd[lane] = sext32(a % b);
  }
}

BALLAS_OP(MULT) { mult_to(c, w, 0, true); }
BALLAS_OP(MULTU) { mult_to(c, w, 0, false); }
BALLAS_OP(DIV) { div_to(c, w, 0); }
BALLAS_OP(DIVU) { divu_to(c, w, 0); }
BALLAS_OP(ADD) { set32(c, RD(w), rs32(c, w) + rt32(c, w)); }
BALLAS_OP(ADDU) { set32(c, RD(w), rs32(c, w) + rt32(c, w)); }
BALLAS_OP(SUB) { set32(c, RD(w), rs32(c, w) - rt32(c, w)); }
BALLAS_OP(SUBU) { set32(c, RD(w), rs32(c, w) - rt32(c, w)); }
BALLAS_OP(AND) { set64(c, RD(w), rs64(c, w) & rt64(c, w)); }
BALLAS_OP(OR) { set64(c, RD(w), rs64(c, w) | rt64(c, w)); }
BALLAS_OP(XOR) { set64(c, RD(w), rs64(c, w) ^ rt64(c, w)); }
BALLAS_OP(NOR) { set64(c, RD(w), ~(rs64(c, w) | rt64(c, w))); }
BALLAS_OP(MFSA) { set64(c, RD(w), c.sa); }
BALLAS_OP(MTSA) { c.sa = rs32(c, w); }
BALLAS_OP(SLT) { set64(c, RD(w), int64_t(rs64(c, w)) < int64_t(rt64(c, w)) ? 1 : 0); }
BALLAS_OP(SLTU) { set64(c, RD(w), rs64(c, w) < rt64(c, w) ? 1 : 0); }
BALLAS_OP(DADD) { set64(c, RD(w), rs64(c, w) + rt64(c, w)); }
BALLAS_OP(DADDU) { set64(c, RD(w), rs64(c, w) + rt64(c, w)); }
BALLAS_OP(DSUB) { set64(c, RD(w), rs64(c, w) - rt64(c, w)); }
BALLAS_OP(DSUBU) { set64(c, RD(w), rs64(c, w) - rt64(c, w)); }
BALLAS_OP(DSLL) { set64(c, RD(w), rt64(c, w) << SA(w)); }
BALLAS_OP(DSRL) { set64(c, RD(w), rt64(c, w) >> SA(w)); }
BALLAS_OP(DSRA) { set64(c, RD(w), uint64_t(int64_t(rt64(c, w)) >> SA(w))); }
BALLAS_OP(DSLL32) { set64(c, RD(w), rt64(c, w) << (SA(w) + 32)); }
BALLAS_OP(DSRL32) { set64(c, RD(w), rt64(c, w) >> (SA(w) + 32)); }
BALLAS_OP(DSRA32) { set64(c, RD(w), uint64_t(int64_t(rt64(c, w)) >> (SA(w) + 32))); }

// Traps are never taken by shipped game code; they are treated as no-ops.
BALLAS_OP(TGE) {}
BALLAS_OP(TGEU) {}
BALLAS_OP(TLT) {}
BALLAS_OP(TLTU) {}
BALLAS_OP(TEQ) {}
BALLAS_OP(TNE) {}
BALLAS_OP(TGEI) {}
BALLAS_OP(TGEIU) {}
BALLAS_OP(TLTI) {}
BALLAS_OP(TLTIU) {}
BALLAS_OP(TEQI) {}
BALLAS_OP(TNEI) {}
BALLAS_OP(MTSAB) { c.sa = ((rs32(c, w) & 15) ^ (UIMM(w) & 15)) * 8; }
BALLAS_OP(MTSAH) { c.sa = ((rs32(c, w) & 7) ^ (UIMM(w) & 7)) * 16; }

// ---------------------------------------------------------------------------
// Loads and stores
// ---------------------------------------------------------------------------
BALLAS_OP(LB) { set64(c, RT(w), uint64_t(int64_t(mem::read<int8_t>(c, ea(c, w))))); }
BALLAS_OP(LBU) { set64(c, RT(w), mem::read<uint8_t>(c, ea(c, w))); }
BALLAS_OP(LH) { set64(c, RT(w), uint64_t(int64_t(mem::read<int16_t>(c, ea(c, w))))); }
BALLAS_OP(LHU) { set64(c, RT(w), mem::read<uint16_t>(c, ea(c, w))); }
BALLAS_OP(LW) { set32(c, RT(w), mem::read<uint32_t>(c, ea(c, w))); }
BALLAS_OP(LWU) { set64(c, RT(w), mem::read<uint32_t>(c, ea(c, w))); }
BALLAS_OP(LD) { set64(c, RT(w), mem::read<uint64_t>(c, ea(c, w))); }
BALLAS_OP(LQ) {
  if (RT(w)) mem::read128(c, ea(c, w), c.gpr[RT(w)]);
}
BALLAS_OP(SB) { mem::write<uint8_t>(c, ea(c, w), uint8_t(rt32(c, w))); }
BALLAS_OP(SH) { mem::write<uint16_t>(c, ea(c, w), uint16_t(rt32(c, w))); }
BALLAS_OP(SW) { mem::write<uint32_t>(c, ea(c, w), rt32(c, w)); }
BALLAS_OP(SD) { mem::write<uint64_t>(c, ea(c, w), rt64(c, w)); }
BALLAS_OP(SQ) { mem::write128(c, ea(c, w), c.gpr[RT(w)]); }

BALLAS_OP(LWL) {
  static constexpr uint32_t kMask[4] = {0x00FFFFFF, 0x0000FFFF, 0x000000FF, 0x00000000};
  static constexpr uint32_t kShift[4] = {24, 16, 8, 0};
  const uint32_t a = ea(c, w), s = a & 3, m = mem::read<uint32_t>(c, a & ~3u);
  set32(c, RT(w), (rt32(c, w) & kMask[s]) | (m << kShift[s]));
}
BALLAS_OP(LWR) {
  static constexpr uint32_t kMask[4] = {0x00000000, 0xFF000000, 0xFFFF0000, 0xFFFFFF00};
  static constexpr uint32_t kShift[4] = {0, 8, 16, 24};
  const uint32_t a = ea(c, w), s = a & 3, m = mem::read<uint32_t>(c, a & ~3u);
  if (!RT(w)) return;
  if (s == 0) c.gpr[RT(w)].sd[0] = sext32(m);
  else c.gpr[RT(w)].uw[0] = (rt32(c, w) & kMask[s]) | (m >> kShift[s]);
}
BALLAS_OP(SWL) {
  static constexpr uint32_t kMask[4] = {0xFFFFFF00, 0xFFFF0000, 0xFF000000, 0x00000000};
  static constexpr uint32_t kShift[4] = {24, 16, 8, 0};
  const uint32_t a = ea(c, w), s = a & 3, m = mem::read<uint32_t>(c, a & ~3u);
  mem::write<uint32_t>(c, a & ~3u, (rt32(c, w) >> kShift[s]) | (m & kMask[s]));
}
BALLAS_OP(SWR) {
  static constexpr uint32_t kMask[4] = {0x00000000, 0x000000FF, 0x0000FFFF, 0x00FFFFFF};
  static constexpr uint32_t kShift[4] = {0, 8, 16, 24};
  const uint32_t a = ea(c, w), s = a & 3, m = mem::read<uint32_t>(c, a & ~3u);
  mem::write<uint32_t>(c, a & ~3u, (rt32(c, w) << kShift[s]) | (m & kMask[s]));
}
BALLAS_OP(LDL) {
  const uint32_t a = ea(c, w), s = a & 7;
  const uint64_t m = mem::read<uint64_t>(c, a & ~7u);
  const uint64_t mask = 0x00FFFFFFFFFFFFFFull >> (s * 8);
  set64(c, RT(w), (rt64(c, w) & mask) | (m << (56 - s * 8)));
}
BALLAS_OP(LDR) {
  const uint32_t a = ea(c, w), s = a & 7;
  const uint64_t m = mem::read<uint64_t>(c, a & ~7u);
  const uint64_t mask = s == 0 ? 0 : ~0ull << (64 - s * 8);
  set64(c, RT(w), (rt64(c, w) & mask) | (m >> (s * 8)));
}
BALLAS_OP(SDL) {
  const uint32_t a = ea(c, w), s = a & 7;
  const uint64_t m = mem::read<uint64_t>(c, a & ~7u);
  const uint64_t mask = s == 7 ? 0 : ~0ull << ((s + 1) * 8);
  mem::write<uint64_t>(c, a & ~7u, (rt64(c, w) >> (56 - s * 8)) | (m & mask));
}
BALLAS_OP(SDR) {
  const uint32_t a = ea(c, w), s = a & 7;
  const uint64_t m = mem::read<uint64_t>(c, a & ~7u);
  const uint64_t mask = s == 0 ? 0 : ~0ull >> (64 - s * 8);
  mem::write<uint64_t>(c, a & ~7u, (rt64(c, w) << (s * 8)) | (m & mask));
}
BALLAS_OP(CACHE) {}
BALLAS_OP(PREF) {}

// ---------------------------------------------------------------------------
// MMI: pipeline-1 multiply/divide and 128-bit integer SIMD
// ---------------------------------------------------------------------------
BALLAS_OP(MADD) { madd_to(c, w, 0, true); }
BALLAS_OP(MADDU) { madd_to(c, w, 0, false); }
BALLAS_OP(MADD1) { madd_to(c, w, 1, true); }
BALLAS_OP(MADDU1) { madd_to(c, w, 1, false); }
BALLAS_OP(MULT1) { mult_to(c, w, 1, true); }
BALLAS_OP(MULTU1) { mult_to(c, w, 1, false); }
BALLAS_OP(DIV1) { div_to(c, w, 1); }
BALLAS_OP(DIVU1) { divu_to(c, w, 1); }
BALLAS_OP(MFHI1) { set64(c, RD(w), c.hi.ud[1]); }
BALLAS_OP(MTHI1) { c.hi.ud[1] = rs64(c, w); }
BALLAS_OP(MFLO1) { set64(c, RD(w), c.lo.ud[1]); }
BALLAS_OP(MTLO1) { c.lo.ud[1] = rs64(c, w); }
BALLAS_OP(PLZCW) {
  // Leading bits equal to the sign bit, minus one, for each 32-bit half.
  for (int i = 0; i < 2; ++i) {
    uint32_t v = c.gpr[RS(w)].uw[i];
    if (v & 0x80000000u) v = ~v;
    const uint32_t n = v ? uint32_t(std::countl_zero(v)) : 32;
    if (RD(w)) c.gpr[RD(w)].uw[i] = n - 1;
  }
}

// Writes a full 128-bit result to rd.
inline void set128(Context& c, uint32_t r, const Reg128& v) {
  if (r) c.gpr[r] = v;
}

template <typename T, int N, typename F>
inline void lanes(Context& c, uint32_t w, F f) {
  Reg128 out;
  const Reg128 &a = c.gpr[RS(w)], &b = c.gpr[RT(w)];
  T av[N], bv[N], ov[N];
  std::memcpy(av, &a, 16);
  std::memcpy(bv, &b, 16);
  for (int i = 0; i < N; ++i) ov[i] = f(av[i], bv[i]);
  std::memcpy(&out, ov, 16);
  set128(c, RD(w), out);
}

template <typename T, typename W>
constexpr T sat(W v) {
  constexpr W lo = W(std::numeric_limits<T>::min()), hi = W(std::numeric_limits<T>::max());
  return T(v < lo ? lo : v > hi ? hi : v);
}

BALLAS_OP(PADDW) { lanes<uint32_t, 4>(c, w, [](uint32_t a, uint32_t b) { return a + b; }); }
BALLAS_OP(PSUBW) { lanes<uint32_t, 4>(c, w, [](uint32_t a, uint32_t b) { return a - b; }); }
BALLAS_OP(PADDH) { lanes<uint16_t, 8>(c, w, [](uint16_t a, uint16_t b) { return uint16_t(a + b); }); }
BALLAS_OP(PSUBH) { lanes<uint16_t, 8>(c, w, [](uint16_t a, uint16_t b) { return uint16_t(a - b); }); }
BALLAS_OP(PADDB) { lanes<uint8_t, 16>(c, w, [](uint8_t a, uint8_t b) { return uint8_t(a + b); }); }
BALLAS_OP(PSUBB) { lanes<uint8_t, 16>(c, w, [](uint8_t a, uint8_t b) { return uint8_t(a - b); }); }
BALLAS_OP(PCGTW) { lanes<int32_t, 4>(c, w, [](int32_t a, int32_t b) { return a > b ? -1 : 0; }); }
BALLAS_OP(PCGTH) { lanes<int16_t, 8>(c, w, [](int16_t a, int16_t b) { return int16_t(a > b ? -1 : 0); }); }
BALLAS_OP(PCGTB) { lanes<int8_t, 16>(c, w, [](int8_t a, int8_t b) { return int8_t(a > b ? -1 : 0); }); }
BALLAS_OP(PCEQW) { lanes<uint32_t, 4>(c, w, [](uint32_t a, uint32_t b) { return a == b ? ~0u : 0u; }); }
BALLAS_OP(PCEQH) { lanes<uint16_t, 8>(c, w, [](uint16_t a, uint16_t b) { return uint16_t(a == b ? 0xFFFF : 0); }); }
BALLAS_OP(PCEQB) { lanes<uint8_t, 16>(c, w, [](uint8_t a, uint8_t b) { return uint8_t(a == b ? 0xFF : 0); }); }
BALLAS_OP(PMAXW) { lanes<int32_t, 4>(c, w, [](int32_t a, int32_t b) { return a > b ? a : b; }); }
BALLAS_OP(PMAXH) { lanes<int16_t, 8>(c, w, [](int16_t a, int16_t b) { return a > b ? a : b; }); }
BALLAS_OP(PMINW) { lanes<int32_t, 4>(c, w, [](int32_t a, int32_t b) { return a < b ? a : b; }); }
BALLAS_OP(PMINH) { lanes<int16_t, 8>(c, w, [](int16_t a, int16_t b) { return a < b ? a : b; }); }
BALLAS_OP(PADDSW) { lanes<int32_t, 4>(c, w, [](int32_t a, int32_t b) { return sat<int32_t>(int64_t(a) + b); }); }
BALLAS_OP(PSUBSW) { lanes<int32_t, 4>(c, w, [](int32_t a, int32_t b) { return sat<int32_t>(int64_t(a) - b); }); }
BALLAS_OP(PADDSH) { lanes<int16_t, 8>(c, w, [](int16_t a, int16_t b) { return sat<int16_t>(int32_t(a) + b); }); }
BALLAS_OP(PSUBSH) { lanes<int16_t, 8>(c, w, [](int16_t a, int16_t b) { return sat<int16_t>(int32_t(a) - b); }); }
BALLAS_OP(PADDSB) { lanes<int8_t, 16>(c, w, [](int8_t a, int8_t b) { return sat<int8_t>(int32_t(a) + b); }); }
BALLAS_OP(PSUBSB) { lanes<int8_t, 16>(c, w, [](int8_t a, int8_t b) { return sat<int8_t>(int32_t(a) - b); }); }
BALLAS_OP(PADDUW) { lanes<uint32_t, 4>(c, w, [](uint32_t a, uint32_t b) { return sat<uint32_t>(uint64_t(a) + b); }); }
BALLAS_OP(PSUBUW) { lanes<uint32_t, 4>(c, w, [](uint32_t a, uint32_t b) { return a > b ? a - b : 0u; }); }
BALLAS_OP(PADDUH) { lanes<uint16_t, 8>(c, w, [](uint16_t a, uint16_t b) { return sat<uint16_t>(uint32_t(a) + b); }); }
BALLAS_OP(PSUBUH) { lanes<uint16_t, 8>(c, w, [](uint16_t a, uint16_t b) { return uint16_t(a > b ? a - b : 0); }); }
BALLAS_OP(PADDUB) { lanes<uint8_t, 16>(c, w, [](uint8_t a, uint8_t b) { return sat<uint8_t>(uint32_t(a) + b); }); }
BALLAS_OP(PSUBUB) { lanes<uint8_t, 16>(c, w, [](uint8_t a, uint8_t b) { return uint8_t(a > b ? a - b : 0); }); }
BALLAS_OP(PAND) { lanes<uint64_t, 2>(c, w, [](uint64_t a, uint64_t b) { return a & b; }); }
BALLAS_OP(POR) { lanes<uint64_t, 2>(c, w, [](uint64_t a, uint64_t b) { return a | b; }); }
BALLAS_OP(PXOR) { lanes<uint64_t, 2>(c, w, [](uint64_t a, uint64_t b) { return a ^ b; }); }
BALLAS_OP(PNOR) { lanes<uint64_t, 2>(c, w, [](uint64_t a, uint64_t b) { return ~(a | b); }); }
BALLAS_OP(PADSBH) {
  Reg128 o;
  const Reg128 &a = c.gpr[RS(w)], &b = c.gpr[RT(w)];
  for (int i = 0; i < 4; ++i) o.uh[i] = uint16_t(a.uh[i] - b.uh[i]);
  for (int i = 4; i < 8; ++i) o.uh[i] = uint16_t(a.uh[i] + b.uh[i]);
  set128(c, RD(w), o);
}
BALLAS_OP(PABSW) {
  Reg128 o;
  for (int i = 0; i < 4; ++i) {
    const int32_t v = c.gpr[RT(w)].sw[i];
    o.sw[i] = v == INT32_MIN ? INT32_MAX : (v < 0 ? -v : v);
  }
  set128(c, RD(w), o);
}
BALLAS_OP(PABSH) {
  Reg128 o;
  for (int i = 0; i < 8; ++i) {
    const int16_t v = c.gpr[RT(w)].sh[i];
    o.sh[i] = v == INT16_MIN ? INT16_MAX : int16_t(v < 0 ? -v : v);
  }
  set128(c, RD(w), o);
}

// Interleave ("extend") the low (L) or upper (U) halves of rs and rt.
template <typename T>
inline void pext(Context& c, uint32_t w, int half) {
  constexpr int N = 16 / sizeof(T);
  T a[N], b[N], o[N];
  std::memcpy(a, &c.gpr[RS(w)], 16);
  std::memcpy(b, &c.gpr[RT(w)], 16);
  const int base = half * N / 2;
  for (int i = 0; i < N / 2; ++i) {
    o[2 * i] = b[base + i];
    o[2 * i + 1] = a[base + i];
  }
  Reg128 r;
  std::memcpy(&r, o, 16);
  set128(c, RD(w), r);
}
BALLAS_OP(PEXTLW) { pext<uint32_t>(c, w, 0); }
BALLAS_OP(PEXTUW) { pext<uint32_t>(c, w, 1); }
BALLAS_OP(PEXTLH) { pext<uint16_t>(c, w, 0); }
BALLAS_OP(PEXTUH) { pext<uint16_t>(c, w, 1); }
BALLAS_OP(PEXTLB) { pext<uint8_t>(c, w, 0); }
BALLAS_OP(PEXTUB) { pext<uint8_t>(c, w, 1); }

// Pack the even elements of rt (low half) and rs (high half).
template <typename T>
inline void ppac(Context& c, uint32_t w) {
  constexpr int N = 16 / sizeof(T);
  T a[N * 2], b[N * 2], o[N];
  std::memcpy(a, &c.gpr[RS(w)], 16);
  std::memcpy(b, &c.gpr[RT(w)], 16);
  for (int i = 0; i < N / 2; ++i) {
    o[i] = b[2 * i];
    o[N / 2 + i] = a[2 * i];
  }
  Reg128 r;
  std::memcpy(&r, o, 16);
  set128(c, RD(w), r);
}
BALLAS_OP(PPACW) { ppac<uint32_t>(c, w); }
BALLAS_OP(PPACH) { ppac<uint16_t>(c, w); }
BALLAS_OP(PPACB) { ppac<uint8_t>(c, w); }

BALLAS_OP(PEXT5) {
  Reg128 o;
  for (int i = 0; i < 4; ++i) {
    const uint32_t v = c.gpr[RT(w)].uw[i];
    o.uw[i] = ((v & 0x1F) << 3) | ((v & 0x3E0) << 6) | ((v & 0x7C00) << 9) | ((v & 0x8000) << 16);
  }
  set128(c, RD(w), o);
}
BALLAS_OP(PPAC5) {
  Reg128 o;
  for (int i = 0; i < 4; ++i) {
    const uint32_t v = c.gpr[RT(w)].uw[i];
    o.uw[i] = ((v >> 3) & 0x1F) | ((v >> 6) & 0x3E0) | ((v >> 9) & 0x7C00) | ((v >> 16) & 0x8000);
  }
  set128(c, RD(w), o);
}

BALLAS_OP(PCPYLD) {
  Reg128 o;
  o.ud[0] = c.gpr[RT(w)].ud[0];
  o.ud[1] = c.gpr[RS(w)].ud[0];
  set128(c, RD(w), o);
}
BALLAS_OP(PCPYUD) {
  Reg128 o;
  o.ud[0] = c.gpr[RS(w)].ud[1];
  o.ud[1] = c.gpr[RT(w)].ud[1];
  set128(c, RD(w), o);
}
BALLAS_OP(PCPYH) {
  Reg128 o;
  const Reg128& t = c.gpr[RT(w)];
  for (int i = 0; i < 4; ++i) o.uh[i] = t.uh[0];
  for (int i = 4; i < 8; ++i) o.uh[i] = t.uh[4];
  set128(c, RD(w), o);
}
BALLAS_OP(PINTH) {
  Reg128 o;
  const Reg128 &a = c.gpr[RS(w)], &b = c.gpr[RT(w)];
  for (int i = 0; i < 4; ++i) {
    o.uh[2 * i] = b.uh[i];
    o.uh[2 * i + 1] = a.uh[4 + i];
  }
  set128(c, RD(w), o);
}
BALLAS_OP(PINTEH) {
  Reg128 o;
  const Reg128 &a = c.gpr[RS(w)], &b = c.gpr[RT(w)];
  for (int i = 0; i < 4; ++i) {
    o.uh[2 * i] = b.uh[2 * i];
    o.uh[2 * i + 1] = a.uh[2 * i];
  }
  set128(c, RD(w), o);
}
BALLAS_OP(PEXEH) {
  Reg128 o, t = c.gpr[RT(w)];
  o = t;
  o.uh[0] = t.uh[2]; o.uh[2] = t.uh[0];
  o.uh[4] = t.uh[6]; o.uh[6] = t.uh[4];
  set128(c, RD(w), o);
}
BALLAS_OP(PREVH) {
  Reg128 o, t = c.gpr[RT(w)];
  o.uh[0] = t.uh[3]; o.uh[1] = t.uh[2]; o.uh[2] = t.uh[1]; o.uh[3] = t.uh[0];
  o.uh[4] = t.uh[7]; o.uh[5] = t.uh[6]; o.uh[6] = t.uh[5]; o.uh[7] = t.uh[4];
  set128(c, RD(w), o);
}
BALLAS_OP(PEXCH) {
  Reg128 o, t = c.gpr[RT(w)];
  o = t;
  o.uh[1] = t.uh[2]; o.uh[2] = t.uh[1];
  o.uh[5] = t.uh[6]; o.uh[6] = t.uh[5];
  set128(c, RD(w), o);
}
BALLAS_OP(PEXEW) {
  Reg128 t = c.gpr[RT(w)], o = t;
  o.uw[0] = t.uw[2];
  o.uw[2] = t.uw[0];
  set128(c, RD(w), o);
}
BALLAS_OP(PEXCW) {
  Reg128 t = c.gpr[RT(w)], o = t;
  o.uw[1] = t.uw[2];
  o.uw[2] = t.uw[1];
  set128(c, RD(w), o);
}
BALLAS_OP(PROT3W) {
  Reg128 t = c.gpr[RT(w)], o = t;
  o.uw[0] = t.uw[1];
  o.uw[1] = t.uw[2];
  o.uw[2] = t.uw[0];
  set128(c, RD(w), o);
}

template <typename T, int N, typename F>
inline void lanes_rt(Context& c, uint32_t w, F f) {
  T v[N];
  std::memcpy(v, &c.gpr[RT(w)], 16);
  for (int i = 0; i < N; ++i) v[i] = f(v[i]);
  Reg128 o;
  std::memcpy(&o, v, 16);
  set128(c, RD(w), o);
}
BALLAS_OP(PSLLH) { const uint32_t s = SA(w) & 15; lanes_rt<uint16_t, 8>(c, w, [s](uint16_t v) { return uint16_t(v << s); }); }
BALLAS_OP(PSRLH) { const uint32_t s = SA(w) & 15; lanes_rt<uint16_t, 8>(c, w, [s](uint16_t v) { return uint16_t(v >> s); }); }
BALLAS_OP(PSRAH) { const uint32_t s = SA(w) & 15; lanes_rt<int16_t, 8>(c, w, [s](int16_t v) { return int16_t(v >> s); }); }
BALLAS_OP(PSLLW) { const uint32_t s = SA(w); lanes_rt<uint32_t, 4>(c, w, [s](uint32_t v) { return v << s; }); }
BALLAS_OP(PSRLW) { const uint32_t s = SA(w); lanes_rt<uint32_t, 4>(c, w, [s](uint32_t v) { return v >> s; }); }
BALLAS_OP(PSRAW) { const uint32_t s = SA(w); lanes_rt<int32_t, 4>(c, w, [s](int32_t v) { return v >> s; }); }
BALLAS_OP(PSLLVW) {
  Reg128 o;
  for (int i = 0; i < 2; ++i)
    o.sd[i] = sext32(c.gpr[RT(w)].uw[i * 2] << (c.gpr[RS(w)].uw[i * 2] & 31));
  set128(c, RD(w), o);
}
BALLAS_OP(PSRLVW) {
  Reg128 o;
  for (int i = 0; i < 2; ++i)
    o.sd[i] = sext32(c.gpr[RT(w)].uw[i * 2] >> (c.gpr[RS(w)].uw[i * 2] & 31));
  set128(c, RD(w), o);
}
BALLAS_OP(PSRAVW) {
  Reg128 o;
  for (int i = 0; i < 2; ++i)
    o.sd[i] = int64_t(c.gpr[RT(w)].sw[i * 2] >> (c.gpr[RS(w)].uw[i * 2] & 31));
  set128(c, RD(w), o);
}
BALLAS_OP(PMFHI) { set128(c, RD(w), c.hi); }
BALLAS_OP(PMFLO) { set128(c, RD(w), c.lo); }
BALLAS_OP(PMTHI) { c.hi = c.gpr[RS(w)]; }
BALLAS_OP(PMTLO) { c.lo = c.gpr[RS(w)]; }
BALLAS_OP(PMFHL_LW) {
  Reg128 o;
  o.uw[0] = c.lo.uw[0]; o.uw[1] = c.hi.uw[0];
  o.uw[2] = c.lo.uw[2]; o.uw[3] = c.hi.uw[2];
  set128(c, RD(w), o);
}
BALLAS_OP(PMFHL_UW) {
  Reg128 o;
  o.uw[0] = c.lo.uw[1]; o.uw[1] = c.hi.uw[1];
  o.uw[2] = c.lo.uw[3]; o.uw[3] = c.hi.uw[3];
  set128(c, RD(w), o);
}
BALLAS_OP(PMTHL_LW) {
  const Reg128& s = c.gpr[RS(w)];
  c.lo.uw[0] = s.uw[0]; c.hi.uw[0] = s.uw[1];
  c.lo.uw[2] = s.uw[2]; c.hi.uw[2] = s.uw[3];
}
BALLAS_OP(QFSRV) {
  // rd = low 128 bits of ({rs, rt} >> SA), SA in bits (0..127, multiple of 8 or 16).
  const Reg128 &hi = c.gpr[RS(w)], &lo = c.gpr[RT(w)];
  uint8_t buf[32];
  std::memcpy(buf, &lo, 16);
  std::memcpy(buf + 16, &hi, 16);
  Reg128 o;
  std::memcpy(&o, buf + ((c.sa >> 3) & 15), 16);
  set128(c, RD(w), o);
}
BALLAS_OP(PMULTW) {
  for (int i = 0; i < 2; ++i) {
    const int64_t p = int64_t(c.gpr[RS(w)].sw[i * 2]) * c.gpr[RT(w)].sw[i * 2];
    c.lo.sd[i] = sext32(uint32_t(p));
    c.hi.sd[i] = sext32(uint32_t(uint64_t(p) >> 32));
    if (RD(w)) c.gpr[RD(w)].sd[i] = p;
  }
}
BALLAS_OP(PMULTUW) {
  for (int i = 0; i < 2; ++i) {
    const uint64_t p = uint64_t(c.gpr[RS(w)].uw[i * 2]) * c.gpr[RT(w)].uw[i * 2];
    c.lo.sd[i] = sext32(uint32_t(p));
    c.hi.sd[i] = sext32(uint32_t(p >> 32));
    if (RD(w)) c.gpr[RD(w)].ud[i] = p;
  }
}

// ---------------------------------------------------------------------------
// COP0
// ---------------------------------------------------------------------------
BALLAS_OP(MFC0) {
  const uint32_t r = RD(w);
  set32(c, RT(w), r == 9 ? c.hooks->cop0_count(c) : c.cop0[r]);
}
BALLAS_OP(MTC0) { c.cop0[RD(w)] = rt32(c, w); }
BALLAS_OP(EI) { c.cop0[12] |= 1u << 16; }   // Status.EIE
BALLAS_OP(DI) { c.cop0[12] &= ~(1u << 16); }
BALLAS_OP(TLBR) {}
BALLAS_OP(TLBWI) {}
BALLAS_OP(TLBWR) {}
BALLAS_OP(TLBP) {}

// ---------------------------------------------------------------------------
// COP1: FPU
// ---------------------------------------------------------------------------
constexpr uint32_t kFltMaxBits = 0x7F7FFFFFu;

// Interprets raw FPU bits as a host float with PS2 rules (denormal -> 0,
// exponent 255 -> +/-FLT_MAX).
inline float fin(uint32_t u) {
  const uint32_t e = u & 0x7F800000u;
  if (e == 0) u &= 0x80000000u;
  else if (e == 0x7F800000u) u = (u & 0x80000000u) | kFltMaxBits;
  return std::bit_cast<float>(u);
}
// Converts a host result back to PS2 bits (overflow/NaN -> +/-FLT_MAX, denormal -> 0).
inline uint32_t fout(float f) {
  uint32_t u = std::bit_cast<uint32_t>(f);
  const uint32_t e = u & 0x7F800000u;
  if (e == 0x7F800000u) return (u & 0x80000000u) | kFltMaxBits;
  if (e == 0) return u & 0x80000000u;
  return u;
}

inline uint32_t fdiv(uint32_t a, uint32_t b) {
  const float fb = fin(b);
  if (fb == 0.0f) return ((a ^ b) & 0x80000000u) | kFltMaxBits;
  return fout(fin(a) / fb);
}

BALLAS_OP(MFC1) { set32(c, RT(w), c.fpr[FS(w)]); }
BALLAS_OP(MTC1) { c.fpr[FS(w)] = rt32(c, w); }
BALLAS_OP(CFC1) { set32(c, RT(w), FS(w) == 31 ? c.fcr31 : FS(w) == 0 ? c.fcr0 : 0); }
BALLAS_OP(CTC1) { if (FS(w) == 31) c.fcr31 = rt32(c, w); }
BALLAS_OP(LWC1) { c.fpr[FT(w)] = mem::read<uint32_t>(c, ea(c, w)); }
BALLAS_OP(SWC1) { mem::write<uint32_t>(c, ea(c, w), c.fpr[FT(w)]); }
BALLAS_OP(ADD_S) { c.fpr[FD(w)] = fout(fin(c.fpr[FS(w)]) + fin(c.fpr[FT(w)])); }
BALLAS_OP(SUB_S) { c.fpr[FD(w)] = fout(fin(c.fpr[FS(w)]) - fin(c.fpr[FT(w)])); }
BALLAS_OP(MUL_S) { c.fpr[FD(w)] = fout(fin(c.fpr[FS(w)]) * fin(c.fpr[FT(w)])); }
BALLAS_OP(DIV_S) { c.fpr[FD(w)] = fdiv(c.fpr[FS(w)], c.fpr[FT(w)]); }
BALLAS_OP(SQRT_S) { c.fpr[FD(w)] = fout(std::sqrt(std::fabs(fin(c.fpr[FT(w)])))); }
BALLAS_OP(RSQRT_S) {
  const float d = std::sqrt(std::fabs(fin(c.fpr[FT(w)])));
  c.fpr[FD(w)] = d == 0.0f ? ((c.fpr[FS(w)] & 0x80000000u) | kFltMaxBits) : fout(fin(c.fpr[FS(w)]) / d);
}
BALLAS_OP(ABS_S) { c.fpr[FD(w)] = c.fpr[FS(w)] & 0x7FFFFFFFu; }
BALLAS_OP(MOV_S) { c.fpr[FD(w)] = c.fpr[FS(w)]; }
BALLAS_OP(NEG_S) { c.fpr[FD(w)] = c.fpr[FS(w)] ^ 0x80000000u; }
BALLAS_OP(ADDA_S) { c.facc = fout(fin(c.fpr[FS(w)]) + fin(c.fpr[FT(w)])); }
BALLAS_OP(SUBA_S) { c.facc = fout(fin(c.fpr[FS(w)]) - fin(c.fpr[FT(w)])); }
BALLAS_OP(MULA_S) { c.facc = fout(fin(c.fpr[FS(w)]) * fin(c.fpr[FT(w)])); }
BALLAS_OP(MADD_S) { c.fpr[FD(w)] = fout(fin(c.facc) + fin(fout(fin(c.fpr[FS(w)]) * fin(c.fpr[FT(w)])))); }
BALLAS_OP(MSUB_S) { c.fpr[FD(w)] = fout(fin(c.facc) - fin(fout(fin(c.fpr[FS(w)]) * fin(c.fpr[FT(w)])))); }
BALLAS_OP(MADDA_S) { c.facc = fout(fin(c.facc) + fin(fout(fin(c.fpr[FS(w)]) * fin(c.fpr[FT(w)])))); }
BALLAS_OP(MSUBA_S) { c.facc = fout(fin(c.facc) - fin(fout(fin(c.fpr[FS(w)]) * fin(c.fpr[FT(w)])))); }
BALLAS_OP(MAX_S) {
  const float a = fin(c.fpr[FS(w)]), b = fin(c.fpr[FT(w)]);
  c.fpr[FD(w)] = a >= b ? c.fpr[FS(w)] : c.fpr[FT(w)];
}
BALLAS_OP(MIN_S) {
  const float a = fin(c.fpr[FS(w)]), b = fin(c.fpr[FT(w)]);
  c.fpr[FD(w)] = a <= b ? c.fpr[FS(w)] : c.fpr[FT(w)];
}
inline void fcond(Context& c, bool v) {
  if (v) c.fcr31 |= 1u << 23;
  else c.fcr31 &= ~(1u << 23);
}
BALLAS_OP(C_F_S) { fcond(c, false); }
BALLAS_OP(C_EQ_S) { fcond(c, fin(c.fpr[FS(w)]) == fin(c.fpr[FT(w)])); }
BALLAS_OP(C_LT_S) { fcond(c, fin(c.fpr[FS(w)]) < fin(c.fpr[FT(w)])); }
BALLAS_OP(C_LE_S) { fcond(c, fin(c.fpr[FS(w)]) <= fin(c.fpr[FT(w)])); }
inline uint32_t f2i_sat(float f) {
  if (f >= 2147483648.0f) return 0x7FFFFFFFu;
  if (f < -2147483648.0f) return 0x80000000u;
  return uint32_t(int32_t(f));  // truncates toward zero
}
BALLAS_OP(CVT_W_S) { c.fpr[FD(w)] = f2i_sat(fin(c.fpr[FS(w)])); }
BALLAS_OP(CVT_S_W) { c.fpr[FD(w)] = fout(float(int32_t(c.fpr[FS(w)]))); }

// ---------------------------------------------------------------------------
// COP2: VU0 macro mode
// ---------------------------------------------------------------------------
constexpr uint32_t DEST(uint32_t w) { return (w >> 21) & 15; }  // bit 3 = x ... bit 0 = w
constexpr uint32_t BC(uint32_t w) { return w & 3; }
constexpr uint32_t FSF(uint32_t w) { return (w >> 21) & 3; }
constexpr uint32_t FTF(uint32_t w) { return (w >> 23) & 3; }
constexpr bool lane_on(uint32_t dest, int i) { return (dest >> (3 - i)) & 1; }

inline float vin(const Reg128& r, int i) { return fin(r.uw[i]); }

// out[i] = f(fs[i], b(i)) for enabled lanes; written to vf[fd] (or ACC).
template <typename B, typename F>
[[gnu::always_inline]] inline void vu_bin(Context& c, uint32_t w, Reg128& dst, bool to_vf0_ok, B b, F f) {
  if (!to_vf0_ok) return;
  const Reg128 s = c.vf[FS(w)];
  Reg128 o = dst;
  for (int i = 0; i < 4; ++i)
    if (lane_on(DEST(w), i)) o.uw[i] = fout(f(vin(s, i), b(i)));
  dst = o;
}
inline Reg128& vfd(Context& c, uint32_t w) { return c.vf[FD(w)]; }

#define BALLAS_VU_FAMILY(NAME, EXPR)                                                                       \
  BALLAS_OP(V##NAME) {                                                                                     \
    const Reg128 t = c.vf[FT(w)];                                                                          \
    vu_bin(c, w, vfd(c, w), FD(w) != 0, [&](int i) { return vin(t, i); },                                \
           [&](float a, float b) { (void)a; (void)b; return EXPR; });                                      \
  }                                                                                                        \
  BALLAS_OP(V##NAME##bc) {                                                                                 \
    const float tb = vin(c.vf[FT(w)], int(BC(w)));                                                         \
    vu_bin(c, w, vfd(c, w), FD(w) != 0, [&](int) { return tb; },                                         \
           [&](float a, float b) { (void)a; (void)b; return EXPR; });                                      \
  }                                                                                                        \
  BALLAS_OP(V##NAME##q) {                                                                                  \
    const float q = c.vq;                                                                                  \
    vu_bin(c, w, vfd(c, w), FD(w) != 0, [&](int) { return q; },                                          \
           [&](float a, float b) { (void)a; (void)b; return EXPR; });                                      \
  }                                                                                                        \
  BALLAS_OP(V##NAME##i) {                                                                                  \
    const float iv = c.vi_reg;                                                                             \
    vu_bin(c, w, vfd(c, w), FD(w) != 0, [&](int) { return iv; },                                         \
           [&](float a, float b) { (void)a; (void)b; return EXPR; });                                      \
  }

#define BALLAS_VU_ACC_FAMILY(NAME, EXPR)                                                                   \
  BALLAS_OP(V##NAME) {                                                                                     \
    const Reg128 t = c.vf[FT(w)];                                                                          \
    vu_bin(c, w, c.vacc, true, [&](int i) { return vin(t, i); },                                         \
           [&](float a, float b) { (void)a; (void)b; return EXPR; });                                      \
  }                                                                                                        \
  BALLAS_OP(V##NAME##bc) {                                                                                 \
    const float tb = vin(c.vf[FT(w)], int(BC(w)));                                                         \
    vu_bin(c, w, c.vacc, true, [&](int) { return tb; },                                                  \
           [&](float a, float b) { (void)a; (void)b; return EXPR; });                                      \
  }                                                                                                        \
  BALLAS_OP(V##NAME##q) {                                                                                  \
    const float q = c.vq;                                                                                  \
    vu_bin(c, w, c.vacc, true, [&](int) { return q; },                                                   \
           [&](float a, float b) { (void)a; (void)b; return EXPR; });                                      \
  }                                                                                                        \
  BALLAS_OP(V##NAME##i) {                                                                                  \
    const float iv = c.vi_reg;                                                                             \
    vu_bin(c, w, c.vacc, true, [&](int) { return iv; },                                                  \
           [&](float a, float b) { (void)a; (void)b; return EXPR; });                                      \
  }

// The accumulator is read lane by lane before it is overwritten, so the
// multiply-accumulate forms capture it first.
#define ACC_LANE(i) fin(acc0.uw[i])

BALLAS_VU_FAMILY(ADD, a + b)
BALLAS_VU_FAMILY(SUB, a - b)
BALLAS_VU_FAMILY(MUL, fin(fout(a * b)))
BALLAS_VU_FAMILY(MAX, a > b ? a : b)
BALLAS_VU_FAMILY(MINI, a < b ? a : b)
BALLAS_VU_ACC_FAMILY(ADDA, a + b)
BALLAS_VU_ACC_FAMILY(SUBA, a - b)
BALLAS_VU_ACC_FAMILY(MULA, fin(fout(a * b)))
#undef BALLAS_VU_FAMILY
#undef BALLAS_VU_ACC_FAMILY

// fd = ACC +/- fs * x, per lane.
template <typename B>
[[gnu::always_inline]] inline void vu_mac(Context& c, uint32_t w, Reg128& dst, bool enabled, float sign, B b) {
  if (!enabled) return;
  const Reg128 s = c.vf[FS(w)], acc = c.vacc;
  Reg128 o = dst;
  for (int i = 0; i < 4; ++i)
    if (lane_on(DEST(w), i))
      o.uw[i] = fout(fin(acc.uw[i]) + sign * fin(fout(vin(s, i) * b(i))));
  dst = o;
}
#define BALLAS_VU_MAC(NAME, DST, ENABLED, SIGN)                                                       \
  BALLAS_OP(V##NAME) {                                                                                \
    const Reg128 t = c.vf[FT(w)];                                                                     \
    vu_mac(c, w, DST, ENABLED, SIGN, [&](int i) { return vin(t, i); });                             \
  }                                                                                                   \
  BALLAS_OP(V##NAME##bc) {                                                                            \
    const float tb = vin(c.vf[FT(w)], int(BC(w)));                                                    \
    vu_mac(c, w, DST, ENABLED, SIGN, [&](int) { return tb; });                                      \
  }                                                                                                   \
  BALLAS_OP(V##NAME##q) {                                                                             \
    const float q = c.vq;                                                                             \
    vu_mac(c, w, DST, ENABLED, SIGN, [&](int) { return q; });                                       \
  }                                                                                                   \
  BALLAS_OP(V##NAME##i) {                                                                             \
    const float iv = c.vi_reg;                                                                        \
    vu_mac(c, w, DST, ENABLED, SIGN, [&](int) { return iv; });                                      \
  }
BALLAS_VU_MAC(MADD, c.vf[FD(w)], FD(w) != 0, 1.0f)
BALLAS_VU_MAC(MSUB, c.vf[FD(w)], FD(w) != 0, -1.0f)
BALLAS_VU_MAC(MADDA, c.vacc, true, 1.0f)
BALLAS_VU_MAC(MSUBA, c.vacc, true, -1.0f)
#undef BALLAS_VU_MAC
#undef ACC_LANE

BALLAS_OP(VOPMULA) {
  const Reg128 s = c.vf[FS(w)], t = c.vf[FT(w)];
  c.vacc.uw[0] = fout(vin(s, 1) * vin(t, 2));
  c.vacc.uw[1] = fout(vin(s, 2) * vin(t, 0));
  c.vacc.uw[2] = fout(vin(s, 0) * vin(t, 1));
}
BALLAS_OP(VOPMSUB) {
  const Reg128 s = c.vf[FS(w)], t = c.vf[FT(w)], acc = c.vacc;
  if (!FD(w)) return;
  Reg128& d = c.vf[FD(w)];
  auto mul = [](float a, float b) { return fin(fout(a * b)); };
  d.uw[0] = fout(fin(acc.uw[0]) - mul(vin(s, 1), vin(t, 2)));
  d.uw[1] = fout(fin(acc.uw[1]) - mul(vin(s, 2), vin(t, 0)));
  d.uw[2] = fout(fin(acc.uw[2]) - mul(vin(s, 0), vin(t, 1)));
}

inline void vu_unary(Context& c, uint32_t w, uint32_t (*f)(uint32_t)) {
  if (!FT(w)) return;
  const Reg128 s = c.vf[FS(w)];
  for (int i = 0; i < 4; ++i)
    if (lane_on(DEST(w), i)) c.vf[FT(w)].uw[i] = f(s.uw[i]);
}
BALLAS_OP(VABS) { vu_unary(c, w, [](uint32_t u) { return u & 0x7FFFFFFFu; }); }
BALLAS_OP(VMOVE) { vu_unary(c, w, [](uint32_t u) { return u; }); }
BALLAS_OP(VMR32) {
  if (!FT(w)) return;
  const Reg128 s = c.vf[FS(w)];
  const uint32_t rot[4] = {s.uw[1], s.uw[2], s.uw[3], s.uw[0]};
  for (int i = 0; i < 4; ++i)
    if (lane_on(DEST(w), i)) c.vf[FT(w)].uw[i] = rot[i];
}
#define BALLAS_VU_ITOF(N)                                                                                  \
  BALLAS_OP(VITOF##N) {                                                                                    \
    vu_unary(c, w, [](uint32_t u) { return fout(float(int32_t(u)) * (1.0f / float(1u << N))); });       \
  }                                                                                                        \
  BALLAS_OP(VFTOI##N) { vu_unary(c, w, [](uint32_t u) { return f2i_sat(fin(u) * float(1u << N)); }); }
BALLAS_VU_ITOF(0)
BALLAS_VU_ITOF(4)
BALLAS_VU_ITOF(12)
BALLAS_VU_ITOF(15)
#undef BALLAS_VU_ITOF

BALLAS_OP(VCLIPw) {
  const Reg128 s = c.vf[FS(w)];
  const float lim = std::fabs(vin(c.vf[FT(w)], 3));
  uint32_t f = 0;
  for (int i = 0; i < 3; ++i) {
    const float v = vin(s, i);
    if (v > lim) f |= 1u << (i * 2);
    if (v < -lim) f |= 1u << (i * 2 + 1);
  }
  c.vclip = ((c.vclip << 6) | f) & 0xFFFFFF;
}
BALLAS_OP(VDIV) {
  const float t = vin(c.vf[FT(w)], int(FTF(w)));
  const float s = vin(c.vf[FS(w)], int(FSF(w)));
  c.vq = t == 0.0f ? fin(((c.vf[FS(w)].uw[FSF(w)] ^ c.vf[FT(w)].uw[FTF(w)]) & 0x80000000u) | kFltMaxBits)
                   : fin(fout(s / t));
}
BALLAS_OP(VSQRT) { c.vq = fin(fout(std::sqrt(std::fabs(vin(c.vf[FT(w)], int(FTF(w))))))); }
BALLAS_OP(VRSQRT) {
  const float d = std::sqrt(std::fabs(vin(c.vf[FT(w)], int(FTF(w)))));
  const uint32_t s = c.vf[FS(w)].uw[FSF(w)];
  c.vq = d == 0.0f ? fin((s & 0x80000000u) | kFltMaxBits) : fin(fout(fin(s) / d));
}
BALLAS_OP(VWAITQ) {}
BALLAS_OP(VNOP) {}

inline void vi_set(Context& c, uint32_t r, uint32_t v) {
  if (r & 15) c.vi[r & 15] = uint16_t(v);
}
BALLAS_OP(VIADD) { vi_set(c, FD(w), uint32_t(c.vi[FS(w) & 15]) + c.vi[FT(w) & 15]); }
BALLAS_OP(VISUB) { vi_set(c, FD(w), uint32_t(c.vi[FS(w) & 15]) - c.vi[FT(w) & 15]); }
BALLAS_OP(VIADDI) {
  int32_t imm = int32_t((w >> 6) & 31);
  if (imm & 16) imm -= 32;
  vi_set(c, FT(w), uint32_t(c.vi[FS(w) & 15] + imm));
}
BALLAS_OP(VIAND) { vi_set(c, FD(w), c.vi[FS(w) & 15] & c.vi[FT(w) & 15]); }
BALLAS_OP(VIOR) { vi_set(c, FD(w), c.vi[FS(w) & 15] | c.vi[FT(w) & 15]); }
BALLAS_OP(VMTIR) { vi_set(c, FT(w), c.vf[FS(w)].uw[FSF(w)]); }
BALLAS_OP(VMFIR) {
  if (!FT(w)) return;
  const uint32_t v = uint32_t(int32_t(int16_t(c.vi[FS(w) & 15])));
  for (int i = 0; i < 4; ++i)
    if (lane_on(DEST(w), i)) c.vf[FT(w)].uw[i] = v;
}

// VU0 data memory (4 KB) is addressed in quadwords by VI registers.
inline uint8_t* vu0_qword(Context& c, uint32_t qaddr) {
  return c.vu0_mem + ((qaddr * 16) & 0xFFF);
}
inline void vu_load(Context& c, uint32_t w, uint32_t reg, uint32_t qaddr) {
  if (!reg) return;
  Reg128 m;
  std::memcpy(&m, vu0_qword(c, qaddr), 16);
  for (int i = 0; i < 4; ++i)
    if (lane_on(DEST(w), i)) c.vf[reg].uw[i] = m.uw[i];
}
inline void vu_store(Context& c, uint32_t w, uint32_t reg, uint32_t qaddr) {
  Reg128 m;
  uint8_t* p = vu0_qword(c, qaddr);
  std::memcpy(&m, p, 16);
  for (int i = 0; i < 4; ++i)
    if (lane_on(DEST(w), i)) m.uw[i] = c.vf[reg].uw[i];
  std::memcpy(p, &m, 16);
}
BALLAS_OP(VLQI) { vu_load(c, w, FT(w), c.vi[FS(w) & 15]); vi_set(c, FS(w), c.vi[FS(w) & 15] + 1u); }
BALLAS_OP(VSQI) { vu_store(c, w, FS(w), c.vi[FT(w) & 15]); vi_set(c, FT(w), c.vi[FT(w) & 15] + 1u); }
BALLAS_OP(VLQD) { vi_set(c, FS(w), c.vi[FS(w) & 15] - 1u); vu_load(c, w, FT(w), c.vi[FS(w) & 15]); }
BALLAS_OP(VSQD) { vi_set(c, FT(w), c.vi[FT(w) & 15] - 1u); vu_store(c, w, FS(w), c.vi[FT(w) & 15]); }
BALLAS_OP(VILWR) {
  const uint8_t* p = vu0_qword(c, c.vi[FS(w) & 15]);
  for (int i = 0; i < 4; ++i)
    if (lane_on(DEST(w), i)) {
      uint16_t v;
      std::memcpy(&v, p + i * 4, 2);
      vi_set(c, FT(w), v);
      break;
    }
}
BALLAS_OP(VISWR) {
  uint8_t* p = vu0_qword(c, c.vi[FS(w) & 15]);
  const uint32_t v = c.vi[FT(w) & 15];
  for (int i = 0; i < 4; ++i)
    if (lane_on(DEST(w), i)) std::memcpy(p + i * 4, &v, 4);
}

inline void vr_advance(Context& c) {
  const uint32_t x = (c.vr >> 4) & 1, y = (c.vr >> 22) & 1;
  c.vr = (c.vr << 1) ^ x ^ y;
  c.vr = (c.vr & 0x7FFFFF) | 0x3F800000;
}
BALLAS_OP(VRINIT) { c.vr = 0x3F800000u | (c.vf[FS(w)].uw[FSF(w)] & 0x007FFFFFu); }
BALLAS_OP(VRXOR) { c.vr = 0x3F800000u | ((c.vr ^ c.vf[FS(w)].uw[FSF(w)]) & 0x007FFFFFu); }
BALLAS_OP(VRGET) {
  if (!FT(w)) return;
  for (int i = 0; i < 4; ++i)
    if (lane_on(DEST(w), i)) c.vf[FT(w)].uw[i] = c.vr;
}
BALLAS_OP(VRNEXT) {
  vr_advance(c);
  op_VRGET(c, w, pc);
}

BALLAS_OP(VCALLMS) { c.hooks->vu0_callms(c, ((w >> 6) & 0x7FFF) * 8); }
BALLAS_OP(VCALLMSR) { c.hooks->vu0_callms(c, c.vu0_ctrl[27] * 8); }

BALLAS_OP(QMFC2) { set128(c, RT(w), c.vf[RD(w)]); }
BALLAS_OP(QMTC2) { if (RD(w)) c.vf[RD(w)] = c.gpr[RT(w)]; }
inline uint32_t vu_ctrl_read(const Context& c, uint32_t r) {
  if (r < 16) return c.vi[r];
  switch (r) {
    case 16: return c.vstatus;
    case 17: return c.vmac;
    case 18: return c.vclip;
    case 20: return c.vr;
    case 21: return std::bit_cast<uint32_t>(c.vi_reg);
    case 22: return std::bit_cast<uint32_t>(c.vq);
    default: return c.vu0_ctrl[r];
  }
}
inline void vu_ctrl_write(Context& c, uint32_t r, uint32_t v) {
  if (r < 16) { vi_set(c, r, v); return; }
  switch (r) {
    case 16: c.vstatus = v; break;
    case 17: c.vmac = v; break;
    case 18: c.vclip = v & 0xFFFFFF; break;
    case 20: c.vr = v; break;
    case 21: c.vi_reg = std::bit_cast<float>(v); break;
    case 22: c.vq = std::bit_cast<float>(v); break;
    default: c.vu0_ctrl[r] = v; break;
  }
}
BALLAS_OP(CFC2) { set32(c, RT(w), vu_ctrl_read(c, RD(w))); }
BALLAS_OP(CTC2) { vu_ctrl_write(c, RD(w), rt32(c, w)); }
BALLAS_OP(LQC2) { if (FT(w)) mem::read128(c, ea(c, w), c.vf[FT(w)]); }
BALLAS_OP(SQC2) { mem::write128(c, ea(c, w), c.vf[FT(w)]); }

// ---------------------------------------------------------------------------
// Not implemented yet (not used by the supported game). They report through
// Hooks::unimplemented so a missing op is never silently ignored.
// ---------------------------------------------------------------------------
#define BALLAS_UNIMPL(name) BALLAS_OP(name) { unimpl(c, w, pc); }
BALLAS_UNIMPL(PDIVBW)
BALLAS_UNIMPL(PDIVUW)
BALLAS_UNIMPL(PDIVW)
BALLAS_UNIMPL(PHMADH)
BALLAS_UNIMPL(PHMSBH)
BALLAS_UNIMPL(PMADDH)
BALLAS_UNIMPL(PMADDUW)
BALLAS_UNIMPL(PMADDW)
BALLAS_UNIMPL(PMFHL_LH)
BALLAS_UNIMPL(PMFHL_SH)
BALLAS_UNIMPL(PMFHL_SLW)
BALLAS_UNIMPL(PMSUBH)
BALLAS_UNIMPL(PMSUBW)
BALLAS_UNIMPL(PMULTH)
BALLAS_UNIMPL(INVALID)

// Control-flow ops are executed by the caller (interpreter or generated code),
// never through op_*; reaching one of these means a caller bug.
BALLAS_UNIMPL(J) BALLAS_UNIMPL(JAL) BALLAS_UNIMPL(JR) BALLAS_UNIMPL(JALR) BALLAS_UNIMPL(ERET)
BALLAS_UNIMPL(BEQ) BALLAS_UNIMPL(BEQL) BALLAS_UNIMPL(BNE) BALLAS_UNIMPL(BNEL)
BALLAS_UNIMPL(BLEZ) BALLAS_UNIMPL(BLEZL) BALLAS_UNIMPL(BGTZ) BALLAS_UNIMPL(BGTZL)
BALLAS_UNIMPL(BLTZ) BALLAS_UNIMPL(BLTZL) BALLAS_UNIMPL(BLTZAL) BALLAS_UNIMPL(BLTZALL)
BALLAS_UNIMPL(BGEZ) BALLAS_UNIMPL(BGEZL) BALLAS_UNIMPL(BGEZAL) BALLAS_UNIMPL(BGEZALL)
BALLAS_UNIMPL(BC0F) BALLAS_UNIMPL(BC0FL) BALLAS_UNIMPL(BC0T) BALLAS_UNIMPL(BC0TL)
BALLAS_UNIMPL(BC1F) BALLAS_UNIMPL(BC1FL) BALLAS_UNIMPL(BC1T) BALLAS_UNIMPL(BC1TL)
BALLAS_UNIMPL(BC2F) BALLAS_UNIMPL(BC2FL) BALLAS_UNIMPL(BC2T) BALLAS_UNIMPL(BC2TL)
#undef BALLAS_UNIMPL

// Condition of a conditional branch; true for anything else.
inline bool branch_taken(Context& c, r5900::Op op, uint32_t w) {
  using r5900::Op;
  switch (op) {
    case Op::BEQ: case Op::BEQL: return br_BEQ(c, w);
    case Op::BNE: case Op::BNEL: return br_BNE(c, w);
    case Op::BLEZ: case Op::BLEZL: return br_BLEZ(c, w);
    case Op::BGTZ: case Op::BGTZL: return br_BGTZ(c, w);
    case Op::BLTZ: case Op::BLTZL: case Op::BLTZAL: case Op::BLTZALL: return br_BLTZ(c, w);
    case Op::BGEZ: case Op::BGEZL: case Op::BGEZAL: case Op::BGEZALL: return br_BGEZ(c, w);
    case Op::BC0F: case Op::BC0FL: return br_BC0F(c, w);
    case Op::BC0T: case Op::BC0TL: return br_BC0T(c, w);
    case Op::BC1F: case Op::BC1FL: return br_BC1F(c, w);
    case Op::BC1T: case Op::BC1TL: return br_BC1T(c, w);
    case Op::BC2F: case Op::BC2FL: return br_BC2F(c, w);
    case Op::BC2T: case Op::BC2TL: return br_BC2T(c, w);
    default: return true;
  }
}

// Executes one non-control instruction.
inline void execute(Context& c, r5900::Op op, uint32_t w, uint32_t pc) {
  switch (op) {
#define X(ID, MN, FMT, FLAGS) \
    case r5900::Op::ID: op_##ID(c, w, pc); return;
#include "r5900/ops.inc"
#undef X
    default: unimpl(c, w, pc); return;
  }
}

#undef BALLAS_OP

}  // namespace ballas::sem
