// SPDX-License-Identifier: GPL-3.0-or-later
#include "r5900/disasm.h"

#include <array>
#include <cstdio>

namespace ballas::r5900 {

namespace {

constexpr OpInfo kInfo[] = {
#define X(id, mn, fmt, fl) {mn, Fmt::fmt, static_cast<uint32_t>(fl)},
#include "r5900/ops.inc"
#undef X
};

constexpr const char* kOpNames[] = {
#define X(id, mn, fmt, fl) #id,
#include "r5900/ops.inc"
#undef X
};

static_assert(sizeof(kInfo) / sizeof(kInfo[0]) == size_t(Op::COUNT));

template <size_t N>
using Table = std::array<Op, N>;

template <size_t N>
constexpr Table<N> blank() {
  Table<N> t{};
  for (auto& e : t) e = Op::INVALID;
  return t;
}

constexpr Table<64> make_primary() {
  auto t = blank<64>();
  t[0x02] = Op::J;     t[0x03] = Op::JAL;   t[0x04] = Op::BEQ;    t[0x05] = Op::BNE;
  t[0x06] = Op::BLEZ;  t[0x07] = Op::BGTZ;  t[0x08] = Op::ADDI;   t[0x09] = Op::ADDIU;
  t[0x0A] = Op::SLTI;  t[0x0B] = Op::SLTIU; t[0x0C] = Op::ANDI;   t[0x0D] = Op::ORI;
  t[0x0E] = Op::XORI;  t[0x0F] = Op::LUI;
  t[0x14] = Op::BEQL;  t[0x15] = Op::BNEL;  t[0x16] = Op::BLEZL;  t[0x17] = Op::BGTZL;
  t[0x18] = Op::DADDI; t[0x19] = Op::DADDIU;t[0x1A] = Op::LDL;    t[0x1B] = Op::LDR;
  t[0x1E] = Op::LQ;    t[0x1F] = Op::SQ;
  t[0x20] = Op::LB;    t[0x21] = Op::LH;    t[0x22] = Op::LWL;    t[0x23] = Op::LW;
  t[0x24] = Op::LBU;   t[0x25] = Op::LHU;   t[0x26] = Op::LWR;    t[0x27] = Op::LWU;
  t[0x28] = Op::SB;    t[0x29] = Op::SH;    t[0x2A] = Op::SWL;    t[0x2B] = Op::SW;
  t[0x2C] = Op::SDL;   t[0x2D] = Op::SDR;   t[0x2E] = Op::SWR;    t[0x2F] = Op::CACHE;
  t[0x31] = Op::LWC1;  t[0x33] = Op::PREF;  t[0x36] = Op::LQC2;   t[0x37] = Op::LD;
  t[0x39] = Op::SWC1;  t[0x3E] = Op::SQC2;  t[0x3F] = Op::SD;
  return t;
}

constexpr Table<64> make_special() {
  auto t = blank<64>();
  t[0x00] = Op::SLL;   t[0x02] = Op::SRL;   t[0x03] = Op::SRA;   t[0x04] = Op::SLLV;
  t[0x06] = Op::SRLV;  t[0x07] = Op::SRAV;  t[0x08] = Op::JR;    t[0x09] = Op::JALR;
  t[0x0A] = Op::MOVZ;  t[0x0B] = Op::MOVN;  t[0x0C] = Op::SYSCALL; t[0x0D] = Op::BREAK;
  t[0x0F] = Op::SYNC;
  t[0x10] = Op::MFHI;  t[0x11] = Op::MTHI;  t[0x12] = Op::MFLO;  t[0x13] = Op::MTLO;
  t[0x14] = Op::DSLLV; t[0x16] = Op::DSRLV; t[0x17] = Op::DSRAV;
  t[0x18] = Op::MULT;  t[0x19] = Op::MULTU; t[0x1A] = Op::DIV;   t[0x1B] = Op::DIVU;
  t[0x20] = Op::ADD;   t[0x21] = Op::ADDU;  t[0x22] = Op::SUB;   t[0x23] = Op::SUBU;
  t[0x24] = Op::AND;   t[0x25] = Op::OR;    t[0x26] = Op::XOR;   t[0x27] = Op::NOR;
  t[0x28] = Op::MFSA;  t[0x29] = Op::MTSA;  t[0x2A] = Op::SLT;   t[0x2B] = Op::SLTU;
  t[0x2C] = Op::DADD;  t[0x2D] = Op::DADDU; t[0x2E] = Op::DSUB;  t[0x2F] = Op::DSUBU;
  t[0x30] = Op::TGE;   t[0x31] = Op::TGEU;  t[0x32] = Op::TLT;   t[0x33] = Op::TLTU;
  t[0x34] = Op::TEQ;   t[0x36] = Op::TNE;
  t[0x38] = Op::DSLL;  t[0x3A] = Op::DSRL;  t[0x3B] = Op::DSRA;
  t[0x3C] = Op::DSLL32; t[0x3E] = Op::DSRL32; t[0x3F] = Op::DSRA32;
  return t;
}

constexpr Table<32> make_regimm() {
  auto t = blank<32>();
  t[0x00] = Op::BLTZ;   t[0x01] = Op::BGEZ;   t[0x02] = Op::BLTZL;   t[0x03] = Op::BGEZL;
  t[0x08] = Op::TGEI;   t[0x09] = Op::TGEIU;  t[0x0A] = Op::TLTI;    t[0x0B] = Op::TLTIU;
  t[0x0C] = Op::TEQI;   t[0x0E] = Op::TNEI;
  t[0x10] = Op::BLTZAL; t[0x11] = Op::BGEZAL; t[0x12] = Op::BLTZALL; t[0x13] = Op::BGEZALL;
  t[0x18] = Op::MTSAB;  t[0x19] = Op::MTSAH;
  return t;
}

constexpr Table<64> make_mmi() {
  auto t = blank<64>();
  t[0x00] = Op::MADD;   t[0x01] = Op::MADDU;  t[0x04] = Op::PLZCW;
  t[0x10] = Op::MFHI1;  t[0x11] = Op::MTHI1;  t[0x12] = Op::MFLO1;  t[0x13] = Op::MTLO1;
  t[0x18] = Op::MULT1;  t[0x19] = Op::MULTU1; t[0x1A] = Op::DIV1;   t[0x1B] = Op::DIVU1;
  t[0x20] = Op::MADD1;  t[0x21] = Op::MADDU1;
  t[0x34] = Op::PSLLH;  t[0x36] = Op::PSRLH;  t[0x37] = Op::PSRAH;
  t[0x3C] = Op::PSLLW;  t[0x3E] = Op::PSRLW;  t[0x3F] = Op::PSRAW;
  return t;
}

constexpr Table<32> make_mmi0() {
  auto t = blank<32>();
  t[0x00] = Op::PADDW;  t[0x01] = Op::PSUBW;  t[0x02] = Op::PCGTW;  t[0x03] = Op::PMAXW;
  t[0x04] = Op::PADDH;  t[0x05] = Op::PSUBH;  t[0x06] = Op::PCGTH;  t[0x07] = Op::PMAXH;
  t[0x08] = Op::PADDB;  t[0x09] = Op::PSUBB;  t[0x0A] = Op::PCGTB;
  t[0x10] = Op::PADDSW; t[0x11] = Op::PSUBSW; t[0x12] = Op::PEXTLW; t[0x13] = Op::PPACW;
  t[0x14] = Op::PADDSH; t[0x15] = Op::PSUBSH; t[0x16] = Op::PEXTLH; t[0x17] = Op::PPACH;
  t[0x18] = Op::PADDSB; t[0x19] = Op::PSUBSB; t[0x1A] = Op::PEXTLB; t[0x1B] = Op::PPACB;
  t[0x1E] = Op::PEXT5;  t[0x1F] = Op::PPAC5;
  return t;
}

constexpr Table<32> make_mmi1() {
  auto t = blank<32>();
  t[0x01] = Op::PABSW;  t[0x02] = Op::PCEQW;  t[0x03] = Op::PMINW;
  t[0x04] = Op::PADSBH; t[0x05] = Op::PABSH;  t[0x06] = Op::PCEQH;  t[0x07] = Op::PMINH;
  t[0x0A] = Op::PCEQB;
  t[0x10] = Op::PADDUW; t[0x11] = Op::PSUBUW; t[0x12] = Op::PEXTUW;
  t[0x14] = Op::PADDUH; t[0x15] = Op::PSUBUH; t[0x16] = Op::PEXTUH;
  t[0x18] = Op::PADDUB; t[0x19] = Op::PSUBUB; t[0x1A] = Op::PEXTUB; t[0x1B] = Op::QFSRV;
  return t;
}

constexpr Table<32> make_mmi2() {
  auto t = blank<32>();
  t[0x00] = Op::PMADDW; t[0x02] = Op::PSLLVW; t[0x03] = Op::PSRLVW; t[0x04] = Op::PMSUBW;
  t[0x08] = Op::PMFHI;  t[0x09] = Op::PMFLO;  t[0x0A] = Op::PINTH;
  t[0x0C] = Op::PMULTW; t[0x0D] = Op::PDIVW;  t[0x0E] = Op::PCPYLD;
  t[0x10] = Op::PMADDH; t[0x11] = Op::PHMADH; t[0x12] = Op::PAND;   t[0x13] = Op::PXOR;
  t[0x14] = Op::PMSUBH; t[0x15] = Op::PHMSBH; t[0x1A] = Op::PEXEH;  t[0x1B] = Op::PREVH;
  t[0x1C] = Op::PMULTH; t[0x1D] = Op::PDIVBW; t[0x1E] = Op::PEXEW;  t[0x1F] = Op::PROT3W;
  return t;
}

constexpr Table<32> make_mmi3() {
  auto t = blank<32>();
  t[0x00] = Op::PMADDUW; t[0x03] = Op::PSRAVW;
  t[0x08] = Op::PMTHI;   t[0x09] = Op::PMTLO;  t[0x0A] = Op::PINTEH;
  t[0x0C] = Op::PMULTUW; t[0x0D] = Op::PDIVUW; t[0x0E] = Op::PCPYUD;
  t[0x12] = Op::POR;     t[0x13] = Op::PNOR;
  t[0x1A] = Op::PEXCH;   t[0x1B] = Op::PCPYH;  t[0x1E] = Op::PEXCW;
  return t;
}

constexpr Table<64> make_fpu_s() {
  auto t = blank<64>();
  t[0x00] = Op::ADD_S;   t[0x01] = Op::SUB_S;   t[0x02] = Op::MUL_S;   t[0x03] = Op::DIV_S;
  t[0x04] = Op::SQRT_S;  t[0x05] = Op::ABS_S;   t[0x06] = Op::MOV_S;   t[0x07] = Op::NEG_S;
  t[0x16] = Op::RSQRT_S;
  t[0x18] = Op::ADDA_S;  t[0x19] = Op::SUBA_S;  t[0x1A] = Op::MULA_S;
  t[0x1C] = Op::MADD_S;  t[0x1D] = Op::MSUB_S;  t[0x1E] = Op::MADDA_S; t[0x1F] = Op::MSUBA_S;
  t[0x24] = Op::CVT_W_S; t[0x28] = Op::MAX_S;   t[0x29] = Op::MIN_S;
  t[0x30] = Op::C_F_S;   t[0x32] = Op::C_EQ_S;  t[0x34] = Op::C_LT_S;  t[0x36] = Op::C_LE_S;
  return t;
}

constexpr Table<64> make_vu_special1() {
  auto t = blank<64>();
  for (int i = 0; i < 4; ++i) {
    t[0x00 + i] = Op::VADDbc;  t[0x04 + i] = Op::VSUBbc;  t[0x08 + i] = Op::VMADDbc;
    t[0x0C + i] = Op::VMSUBbc; t[0x10 + i] = Op::VMAXbc;  t[0x14 + i] = Op::VMINIbc;
    t[0x18 + i] = Op::VMULbc;
  }
  t[0x1C] = Op::VMULq;  t[0x1D] = Op::VMAXi;  t[0x1E] = Op::VMULi;  t[0x1F] = Op::VMINIi;
  t[0x20] = Op::VADDq;  t[0x21] = Op::VMADDq; t[0x22] = Op::VADDi;  t[0x23] = Op::VMADDi;
  t[0x24] = Op::VSUBq;  t[0x25] = Op::VMSUBq; t[0x26] = Op::VSUBi;  t[0x27] = Op::VMSUBi;
  t[0x28] = Op::VADD;   t[0x29] = Op::VMADD;  t[0x2A] = Op::VMUL;   t[0x2B] = Op::VMAX;
  t[0x2C] = Op::VSUB;   t[0x2D] = Op::VMSUB;  t[0x2E] = Op::VOPMSUB; t[0x2F] = Op::VMINI;
  t[0x30] = Op::VIADD;  t[0x31] = Op::VISUB;  t[0x32] = Op::VIADDI;
  t[0x34] = Op::VIAND;  t[0x35] = Op::VIOR;
  t[0x38] = Op::VCALLMS; t[0x39] = Op::VCALLMSR;
  return t;
}

constexpr Table<128> make_vu_special2() {
  auto t = blank<128>();
  for (int i = 0; i < 4; ++i) {
    t[0x00 + i] = Op::VADDAbc; t[0x04 + i] = Op::VSUBAbc; t[0x08 + i] = Op::VMADDAbc;
    t[0x0C + i] = Op::VMSUBAbc; t[0x18 + i] = Op::VMULAbc;
  }
  t[0x10] = Op::VITOF0; t[0x11] = Op::VITOF4; t[0x12] = Op::VITOF12; t[0x13] = Op::VITOF15;
  t[0x14] = Op::VFTOI0; t[0x15] = Op::VFTOI4; t[0x16] = Op::VFTOI12; t[0x17] = Op::VFTOI15;
  t[0x1C] = Op::VMULAq; t[0x1D] = Op::VABS;   t[0x1E] = Op::VMULAi;  t[0x1F] = Op::VCLIPw;
  t[0x20] = Op::VADDAq; t[0x21] = Op::VMADDAq; t[0x22] = Op::VADDAi; t[0x23] = Op::VMADDAi;
  t[0x24] = Op::VSUBAq; t[0x25] = Op::VMSUBAq; t[0x26] = Op::VSUBAi; t[0x27] = Op::VMSUBAi;
  t[0x28] = Op::VADDA;  t[0x29] = Op::VMADDA; t[0x2A] = Op::VMULA;
  t[0x2C] = Op::VSUBA;  t[0x2D] = Op::VMSUBA; t[0x2E] = Op::VOPMULA; t[0x2F] = Op::VNOP;
  t[0x30] = Op::VMOVE;  t[0x31] = Op::VMR32;
  t[0x34] = Op::VLQI;   t[0x35] = Op::VSQI;   t[0x36] = Op::VLQD;   t[0x37] = Op::VSQD;
  t[0x38] = Op::VDIV;   t[0x39] = Op::VSQRT;  t[0x3A] = Op::VRSQRT; t[0x3B] = Op::VWAITQ;
  t[0x3C] = Op::VMTIR;  t[0x3D] = Op::VMFIR;  t[0x3E] = Op::VILWR;  t[0x3F] = Op::VISWR;
  t[0x40] = Op::VRNEXT; t[0x41] = Op::VRGET;  t[0x42] = Op::VRINIT; t[0x43] = Op::VRXOR;
  return t;
}

constexpr auto kPrimary = make_primary();
constexpr auto kSpecial = make_special();
constexpr auto kRegimm = make_regimm();
constexpr auto kMmi = make_mmi();
constexpr auto kMmi0 = make_mmi0();
constexpr auto kMmi1 = make_mmi1();
constexpr auto kMmi2 = make_mmi2();
constexpr auto kMmi3 = make_mmi3();
constexpr auto kFpuS = make_fpu_s();
constexpr auto kVu1 = make_vu_special1();
constexpr auto kVu2 = make_vu_special2();

Op decode_mmi(uint32_t w) {
  const uint32_t funct = w & 63, sa = (w >> 6) & 31;
  switch (funct) {
    case 0x08: return kMmi0[sa];
    case 0x09: return kMmi2[sa];
    case 0x28: return kMmi1[sa];
    case 0x29: return kMmi3[sa];
    case 0x30:
      switch (sa) {
        case 0: return Op::PMFHL_LW;
        case 1: return Op::PMFHL_UW;
        case 2: return Op::PMFHL_SLW;
        case 3: return Op::PMFHL_LH;
        case 4: return Op::PMFHL_SH;
        default: return Op::INVALID;
      }
    case 0x31: return sa == 0 ? Op::PMTHL_LW : Op::INVALID;
    default: return kMmi[funct];
  }
}

Op decode_cop0(uint32_t w) {
  const uint32_t rs = (w >> 21) & 31;
  switch (rs) {
    case 0x00: return Op::MFC0;
    case 0x04: return Op::MTC0;
    case 0x08:
      switch ((w >> 16) & 31) {
        case 0: return Op::BC0F;
        case 1: return Op::BC0T;
        case 2: return Op::BC0FL;
        case 3: return Op::BC0TL;
        default: return Op::INVALID;
      }
    case 0x10:
      switch (w & 63) {
        case 0x01: return Op::TLBR;
        case 0x02: return Op::TLBWI;
        case 0x06: return Op::TLBWR;
        case 0x08: return Op::TLBP;
        case 0x18: return Op::ERET;
        case 0x38: return Op::EI;
        case 0x39: return Op::DI;
        default: return Op::INVALID;
      }
    default: return Op::INVALID;
  }
}

Op decode_cop1(uint32_t w) {
  const uint32_t rs = (w >> 21) & 31;
  switch (rs) {
    case 0x00: return Op::MFC1;
    case 0x02: return Op::CFC1;
    case 0x04: return Op::MTC1;
    case 0x06: return Op::CTC1;
    case 0x08:
      switch ((w >> 16) & 31) {
        case 0: return Op::BC1F;
        case 1: return Op::BC1T;
        case 2: return Op::BC1FL;
        case 3: return Op::BC1TL;
        default: return Op::INVALID;
      }
    case 0x10: return kFpuS[w & 63];
    case 0x14: return (w & 63) == 0x20 ? Op::CVT_S_W : Op::INVALID;
    default: return Op::INVALID;
  }
}

Op decode_cop2(uint32_t w) {
  const uint32_t rs = (w >> 21) & 31;
  if (rs >= 0x10) {  // CO bit: VU0 macro-mode instruction
    const uint32_t funct = w & 63;
    if (funct >= 0x3C) return kVu2[((w >> 6) & 31) << 2 | (funct & 3)];
    return kVu1[funct];
  }
  switch (rs) {
    case 0x01: return Op::QMFC2;
    case 0x02: return Op::CFC2;
    case 0x05: return Op::QMTC2;
    case 0x06: return Op::CTC2;
    case 0x08:
      switch ((w >> 16) & 31) {
        case 0: return Op::BC2F;
        case 1: return Op::BC2T;
        case 2: return Op::BC2FL;
        case 3: return Op::BC2TL;
        default: return Op::INVALID;
      }
    default: return Op::INVALID;
  }
}

constexpr const char* kGprAbi[32] = {
    "zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
    "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};
constexpr const char* kGprNum[32] = {
    "r0",  "r1",  "r2",  "r3",  "r4",  "r5",  "r6",  "r7",  "r8",  "r9",  "r10",
    "r11", "r12", "r13", "r14", "r15", "r16", "r17", "r18", "r19", "r20", "r21",
    "r22", "r23", "r24", "r25", "r26", "r27", "r28", "r29", "r30", "r31"};
constexpr const char* kCop0[32] = {
    "Index",  "Random", "EntryLo0", "EntryLo1", "Context", "PageMask", "Wired",   "$7",
    "BadVAddr", "Count", "EntryHi", "Compare", "Status",  "Cause",    "EPC",     "PRId",
    "Config", "$17",    "$18",      "$19",      "$20",     "$21",      "$22",     "BadPAddr",
    "Debug",  "Perf",   "$26",      "$27",      "TagLo",   "TagHi",    "ErrorEPC", "$31"};
constexpr const char* kVu0Ctrl[32] = {
    "vi00", "vi01", "vi02", "vi03", "vi04", "vi05", "vi06", "vi07",
    "vi08", "vi09", "vi10", "vi11", "vi12", "vi13", "vi14", "vi15",
    "Status", "MAC", "Clipping", "$19", "R", "I", "Q", "$23",
    "$24", "$25", "TPC", "CMSAR0", "FBRST", "VPU-STAT", "$30", "CMSAR1"};

std::string hex(int64_t v) {
  char b[32];
  if (v < 0) std::snprintf(b, sizeof b, "-0x%llx", static_cast<unsigned long long>(-v));
  else std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
  return b;
}

std::string uhex(uint32_t v) {
  char b[16];
  std::snprintf(b, sizeof b, "0x%08x", v);
  return b;
}

std::string dest_str(uint8_t d) {
  std::string s;
  if (d & 8) s += 'x';
  if (d & 4) s += 'y';
  if (d & 2) s += 'z';
  if (d & 1) s += 'w';
  return s;
}

std::string vf(unsigned r) { char b[8]; std::snprintf(b, sizeof b, "vf%02u", r); return b; }
std::string vi(unsigned r) { char b[8]; std::snprintf(b, sizeof b, "vi%02u", r); return b; }
std::string fpr(unsigned r) { return "$f" + std::to_string(r); }
const char* comp(unsigned c) {
  static constexpr const char* kComp[4] = {"x", "y", "z", "w"};
  return kComp[c & 3];
}

}  // namespace

const OpInfo& info(Op op) { return kInfo[static_cast<size_t>(op)]; }
const char* op_name(Op op) { return kOpNames[static_cast<size_t>(op)]; }
const char* gpr_name(unsigned r, bool abi) { return (abi ? kGprAbi : kGprNum)[r & 31]; }
const char* cop0_name(unsigned r) { return kCop0[r & 31]; }
const char* vu0_ctrl_name(unsigned r) { return kVu0Ctrl[r & 31]; }

uint32_t Insn::branch_target() const {
  if (has_flag(F_JUMP)) return ((pc + 4) & 0xF0000000u) | ((word & 0x03FFFFFFu) << 2);
  return pc + 4 + (uint32_t(simm()) << 2);
}

Insn decode(uint32_t w, uint32_t pc) {
  Insn in;
  in.word = w;
  in.pc = pc;
  switch (w >> 26) {
    case 0x00: in.op = kSpecial[w & 63]; break;
    case 0x01: in.op = kRegimm[(w >> 16) & 31]; break;
    case 0x10: in.op = decode_cop0(w); break;
    case 0x11: in.op = decode_cop1(w); break;
    case 0x12: in.op = decode_cop2(w); break;
    case 0x1C: in.op = decode_mmi(w); break;
    default: in.op = kPrimary[w >> 26]; break;
  }
  return in;
}

std::string format(const Insn& in, const FormatOptions& opt) {
  const OpInfo& m = in.meta();
  auto R = [&](unsigned r) { return std::string(gpr_name(r, opt.abi_names)); };
  std::string mn = m.mnemonic;
  std::string ops;

  // Common pseudo-instructions, for readability.
  if (opt.pseudo) {
    if (in.word == 0) return "nop";
    if ((in.op == Op::ADDU || in.op == Op::OR || in.op == Op::DADDU) && in.rt() == 0)
      return "move    " + R(in.rd()) + ", " + R(in.rs());
    if (in.op == Op::BEQ && in.rs() == 0 && in.rt() == 0) return "b       " + uhex(in.branch_target());
    if (in.op == Op::BEQ && in.rt() == 0)
      return "beqz    " + R(in.rs()) + ", " + uhex(in.branch_target());
    if (in.op == Op::BNE && in.rt() == 0)
      return "bnez    " + R(in.rs()) + ", " + uhex(in.branch_target());
    if (in.op == Op::ADDIU && in.rs() == 0) return "li      " + R(in.rt()) + ", " + hex(in.simm());
  }

  switch (m.fmt) {
    case Fmt::NONE: break;
    case Fmt::TARGET: ops = uhex(in.branch_target()); break;
    case Fmt::RS_RT_OFF: ops = R(in.rs()) + ", " + R(in.rt()) + ", " + uhex(in.branch_target()); break;
    case Fmt::RS_OFF: ops = R(in.rs()) + ", " + uhex(in.branch_target()); break;
    case Fmt::OFF: ops = uhex(in.branch_target()); break;
    case Fmt::RT_RS_SIMM: ops = R(in.rt()) + ", " + R(in.rs()) + ", " + hex(in.simm()); break;
    case Fmt::RT_RS_UIMM: ops = R(in.rt()) + ", " + R(in.rs()) + ", " + hex(in.uimm()); break;
    case Fmt::RT_UIMM: ops = R(in.rt()) + ", " + hex(in.uimm()); break;
    case Fmt::RS_SIMM: ops = R(in.rs()) + ", " + hex(in.simm()); break;
    case Fmt::RT_MEM: ops = R(in.rt()) + ", " + hex(in.simm()) + "(" + R(in.rs()) + ")"; break;
    case Fmt::FT_MEM: ops = fpr(in.rt()) + ", " + hex(in.simm()) + "(" + R(in.rs()) + ")"; break;
    case Fmt::VFT_MEM: ops = vf(in.rt()) + ", " + hex(in.simm()) + "(" + R(in.rs()) + ")"; break;
    case Fmt::CACHE_MEM: ops = hex(in.rt()) + ", " + hex(in.simm()) + "(" + R(in.rs()) + ")"; break;
    case Fmt::RD_RT_SA: ops = R(in.rd()) + ", " + R(in.rt()) + ", " + std::to_string(in.sa()); break;
    case Fmt::RD_RT_RS: ops = R(in.rd()) + ", " + R(in.rt()) + ", " + R(in.rs()); break;
    case Fmt::RD_RS_RT: ops = R(in.rd()) + ", " + R(in.rs()) + ", " + R(in.rt()); break;
    case Fmt::RD_RS: ops = R(in.rd()) + ", " + R(in.rs()); break;
    case Fmt::RD_RT: ops = R(in.rd()) + ", " + R(in.rt()); break;
    case Fmt::RS_RT: ops = R(in.rs()) + ", " + R(in.rt()); break;
    case Fmt::RS: ops = R(in.rs()); break;
    case Fmt::RD: ops = R(in.rd()); break;
    case Fmt::CODE20: if (uint32_t c = (in.word >> 6) & 0xFFFFF) ops = hex(c); break;
    case Fmt::SYNC_STYPE: if (in.sa() == 0x10) mn = "sync.p"; break;
    case Fmt::RT_C0REG: ops = R(in.rt()) + ", " + cop0_name(in.rd()); break;
    case Fmt::RT_FS: ops = R(in.rt()) + ", " + fpr(in.fs()); break;
    case Fmt::RT_FCR: ops = R(in.rt()) + ", $fcr" + std::to_string(in.fs()); break;
    case Fmt::FD_FS_FT: ops = fpr(in.fd()) + ", " + fpr(in.fs()) + ", " + fpr(in.ft()); break;
    case Fmt::FD_FS: ops = fpr(in.fd()) + ", " + fpr(in.fs()); break;
    case Fmt::FD_FT: ops = fpr(in.fd()) + ", " + fpr(in.ft()); break;
    case Fmt::FS_FT: ops = fpr(in.fs()) + ", " + fpr(in.ft()); break;
    case Fmt::RT_VF:
      if (in.word & 1) mn += ".i";  // interlock
      ops = R(in.rt()) + ", " + vf(in.rd());
      break;
    case Fmt::RT_VI:
      if (in.word & 1) mn += ".i";
      ops = R(in.rt()) + ", " + vu0_ctrl_name(in.rd());
      break;
    case Fmt::VU_FD_FS_FT:
      mn += "." + dest_str(in.vu_dest());
      ops = vf(in.fd()) + ", " + vf(in.fs()) + ", " + vf(in.ft());
      break;
    case Fmt::VU_FD_FS_FTBC:
      mn += comp(in.vu_bc()); mn += "." + dest_str(in.vu_dest());
      ops = vf(in.fd()) + ", " + vf(in.fs()) + ", " + vf(in.ft()) + comp(in.vu_bc());
      break;
    case Fmt::VU_FD_FS_Q:
      mn += "." + dest_str(in.vu_dest());
      ops = vf(in.fd()) + ", " + vf(in.fs()) + ", Q";
      break;
    case Fmt::VU_FD_FS_I:
      mn += "." + dest_str(in.vu_dest());
      ops = vf(in.fd()) + ", " + vf(in.fs()) + ", I";
      break;
    case Fmt::VU_ACC_FS_FT:
      mn += "." + dest_str(in.vu_dest());
      ops = "ACC, " + vf(in.fs()) + ", " + vf(in.ft());
      break;
    case Fmt::VU_ACC_FS_FTBC:
      mn += comp(in.vu_bc()); mn += "." + dest_str(in.vu_dest());
      ops = "ACC, " + vf(in.fs()) + ", " + vf(in.ft()) + comp(in.vu_bc());
      break;
    case Fmt::VU_ACC_FS_Q:
      mn += "." + dest_str(in.vu_dest());
      ops = "ACC, " + vf(in.fs()) + ", Q";
      break;
    case Fmt::VU_ACC_FS_I:
      mn += "." + dest_str(in.vu_dest());
      ops = "ACC, " + vf(in.fs()) + ", I";
      break;
    case Fmt::VU_FT_FS:
      mn += "." + dest_str(in.vu_dest());
      ops = vf(in.ft()) + ", " + vf(in.fs());
      break;
    case Fmt::VU_ID_IS_IT: ops = vi(in.fd()) + ", " + vi(in.fs()) + ", " + vi(in.ft()); break;
    case Fmt::VU_IT_IS_IMM5: {
      int32_t imm = (in.word >> 6) & 31;
      if (imm & 16) imm -= 32;
      ops = vi(in.ft()) + ", " + vi(in.fs()) + ", " + hex(imm);
      break;
    }
    case Fmt::VU_CALLMS: ops = hex(((in.word >> 6) & 0x7FFF) * 8); break;
    case Fmt::VU_CALLMSR: ops = "vi27"; break;
    case Fmt::VU_CLIP:
      mn += ".xyz";
      ops = vf(in.fs()) + ", " + vf(in.ft()) + "w";
      break;
    case Fmt::VU_LQI:
      mn += "." + dest_str(in.vu_dest());
      ops = vf(in.ft()) + ", (" + vi(in.fs()) + "++)";
      break;
    case Fmt::VU_SQI:
      mn += "." + dest_str(in.vu_dest());
      ops = vf(in.fs()) + ", (" + vi(in.ft()) + "++)";
      break;
    case Fmt::VU_LQD:
      mn += "." + dest_str(in.vu_dest());
      ops = vf(in.ft()) + ", (--" + vi(in.fs()) + ")";
      break;
    case Fmt::VU_SQD:
      mn += "." + dest_str(in.vu_dest());
      ops = vf(in.fs()) + ", (--" + vi(in.ft()) + ")";
      break;
    case Fmt::VU_DIV:
      ops = "Q, " + vf(in.fs()) + comp(in.vu_fsf()) + ", " + vf(in.ft()) + comp(in.vu_ftf());
      break;
    case Fmt::VU_SQRT: ops = "Q, " + vf(in.ft()) + comp(in.vu_ftf()); break;
    case Fmt::VU_MTIR: ops = vi(in.ft()) + ", " + vf(in.fs()) + comp(in.vu_fsf()); break;
    case Fmt::VU_MFIR:
      mn += "." + dest_str(in.vu_dest());
      ops = vf(in.ft()) + ", " + vi(in.fs());
      break;
    case Fmt::VU_ILWR:
      mn += "." + dest_str(in.vu_dest());
      ops = vi(in.ft()) + ", (" + vi(in.fs()) + ")";
      break;
    case Fmt::VU_RNEXT:
      mn += "." + dest_str(in.vu_dest());
      ops = vf(in.ft()) + ", R";
      break;
    case Fmt::VU_RINIT: ops = "R, " + vf(in.fs()) + comp(in.vu_fsf()); break;
  }

  if (in.op == Op::INVALID) {
    char b[32];
    std::snprintf(b, sizeof b, ".word   0x%08x", in.word);
    return b;
  }
  if (ops.empty()) return mn;
  if (mn.size() < 8) mn.resize(8, ' ');
  else mn += ' ';
  return mn + ops;
}

}  // namespace ballas::r5900
