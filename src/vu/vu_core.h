// SPDX-License-Identifier: GPL-3.0-or-later
//
// The VU micro-mode core shared by the interpreter (vu_micro.cpp) and by
// microprograms compiled ahead of time: instruction helpers, the lower
// instructions, the pipeline timing model and the per-pair step. Compiled
// programs instantiate the step with constant instruction words, so the
// decoding below folds away.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <emmintrin.h>

#include "r5900/disasm.h"
#include "r5900/semantics.h"
#include "vu/vu_micro.h"

#define BALLAS_VU_INLINE [[gnu::always_inline]] inline

namespace ballas::vu::core {

// Macro-mode (COP2) encoding of a micro instruction that shares its layout:
// every upper instruction, and the lower instructions of the 0x40 group.
inline constexpr uint32_t kCop2Co = 0x4A000000u;

inline constexpr uint64_t kMaxPairs = 1u << 24;  // guard against runaway programs

constexpr uint32_t fs_(uint32_t w) { return (w >> 11) & 31; }
constexpr uint32_t ft_(uint32_t w) { return (w >> 16) & 31; }
constexpr uint32_t dest_(uint32_t w) { return (w >> 21) & 15; }
constexpr bool lane(uint32_t dest, int i) { return (dest >> (3 - i)) & 1; }  // x is bit 3
constexpr int32_t imm11(uint32_t w) { return int32_t(w << 21) >> 21; }
constexpr uint32_t imm15(uint32_t w) { return ((w >> 10) & 0x7800) | (w & 0x7FF); }
constexpr uint32_t imm12(uint32_t w) { return ((w >> 10) & 0x800) | (w & 0x7FF); }

inline uint16_t vi(const Context& c, uint32_t r) { return c.vi[r & 15]; }
inline void set_vi(Context& c, uint32_t r, uint32_t v) {
  if (r & 15) c.vi[r & 15] = uint16_t(v);
}

inline uint8_t* qword(const VuUnit& u, uint32_t qaddr) { return u.data + ((qaddr * 16) & (u.data_size - 1)); }

inline void run_macro(Context& c, uint32_t w, uint32_t pc) {
  const uint32_t m = kCop2Co | (w & 0x01FFFFFFu);
  const r5900::Insn in = r5900::decode(m, pc);
  sem::execute(c, in.op, m, pc);
}

// MAC flags (Z in bits 0-3, S in 4-7; x is the highest bit of each group)
// and the matching status bits, from the lanes an instruction wrote.
// Without Mac, only the status: compiled code leaves out MAC flags nothing
// will read (see vu_emitter.cpp).
template <bool Mac = true>
BALLAS_VU_INLINE void update_flags(Context& c, const Reg128& r, uint32_t dest) {
  const __m128i v = _mm_load_si128(reinterpret_cast<const __m128i*>(&r));
  const __m128i mag = _mm_and_si128(v, _mm_set1_epi32(0x7FFFFFFF));
  const uint32_t zero = uint32_t(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(mag, _mm_setzero_si128()))));
  const uint32_t sign = uint32_t(_mm_movemask_ps(_mm_castsi128_ps(v)));
  // Lane i (x = 0) of a movemask is bit i; dest has x in bit 3.
  const uint32_t lanes = ((dest >> 3) & 1) | ((dest >> 1) & 2) | ((dest << 1) & 4) | ((dest << 3) & 8);
  if constexpr (Mac) {
    // MAC flags have x in the highest bit of each group, the order of dest.
    constexpr uint8_t kReverse[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    c.vmac = (kReverse[zero] & dest) | ((kReverse[sign] & dest) << 4);
  }
  uint32_t st = c.vstatus & 0xFF0;  // keep sticky and divide flags
  if (zero & lanes) st |= 0x01 | 0x40;
  if (sign & lanes) st |= 0x02 | 0x80;
  c.vstatus = st;
}

// Upper instruction. Returns the VF register it writes (0 if none).
constexpr uint32_t upper_dest(uint32_t w) {
  const uint32_t funct = w & 0x3F;
  if (funct < 0x3C) return (w >> 6) & 31;  // fd
  const uint32_t op = (w & 3) | ((w >> 4) & 0x7C);
  switch (op) {
    case 0x10: case 0x11: case 0x12: case 0x13:  // ITOF0/4/12/15
    case 0x14: case 0x15: case 0x16: case 0x17:  // FTOI0/4/12/15
    case 0x1D:                                   // ABS
      return ft_(w);
    default:
      return 0;  // ACC, CLIP, NOP
  }
}

constexpr bool upper_sets_flags(uint32_t w) {
  const uint32_t funct = w & 0x3F;
  if (funct < 0x3C) {
    const bool minmax = (funct >= 0x10 && funct <= 0x17) || funct == 0x1D || funct == 0x1F || funct == 0x2B ||
                        funct == 0x2F;
    return !minmax;
  }
  const uint32_t op = (w & 3) | ((w >> 4) & 0x7C);
  // ACC forms of ADD/SUB/MADD/MSUB/MUL and OPMULA.
  return op < 0x10 || (op >= 0x18 && op <= 0x1C) || (op >= 0x20 && op <= 0x2E && op != 0x1D);
}

// An arithmetic upper instruction aimed at vf0 stores nothing but still sets
// the flags, which games use to test a sign (backface culling, for one).
// Returns the instruction retargeted at a scratch register that is not one of
// its sources, with *scratch set, or 0 when the instruction is not that case.
constexpr uint32_t vf0_retarget(uint32_t w, uint32_t* scratch) {
  if ((w & 0x3F) >= 0x3C || ((w >> 6) & 31) != 0 || !upper_sets_flags(w)) return 0;
  uint32_t r = 1;
  while (r == fs_(w) || r == ft_(w)) ++r;
  *scratch = r;
  return w | (r << 6);
}

// A branch taken by a lower instruction. One word, so the loop reading it
// back does not stall on a partial store.
inline constexpr uint32_t kNoBranch = 0xFFFFFFFFu;
struct Branch {
  uint32_t target = kNoBranch;
  bool taken() const { return target != kNoBranch; }
};

BALLAS_VU_INLINE void lower(Context& c, const VuUnit& u, uint32_t w, uint32_t pc, Branch& br) {
  const uint32_t op = w >> 25;
  const uint32_t is = fs_(w), it = ft_(w);
  switch (op) {
    case 0x00: {  // LQ
      if (!it) return;
      Reg128 m;
      std::memcpy(&m, qword(u, uint32_t(vi(c, is) + imm11(w))), 16);
      for (int i = 0; i < 4; ++i)
        if (lane(dest_(w), i)) c.vf[it].uw[i] = m.uw[i];
      return;
    }
    case 0x01: {  // SQ vf[fs] -> (vi[it] + imm)
      uint8_t* p = qword(u, uint32_t(vi(c, it) + imm11(w)));
      Reg128 m;
      std::memcpy(&m, p, 16);
      for (int i = 0; i < 4; ++i)
        if (lane(dest_(w), i)) m.uw[i] = c.vf[is].uw[i];
      std::memcpy(p, &m, 16);
      return;
    }
    case 0x04: {  // ILW
      const uint8_t* p = qword(u, uint32_t(vi(c, is) + imm11(w)));
      for (int i = 0; i < 4; ++i)
        if (lane(dest_(w), i)) {
          uint16_t v;
          std::memcpy(&v, p + i * 4, 2);
          set_vi(c, it, v);
          break;
        }
      return;
    }
    case 0x05: {  // ISW
      uint8_t* p = qword(u, uint32_t(vi(c, is) + imm11(w)));
      const uint32_t v = vi(c, it);
      for (int i = 0; i < 4; ++i)
        if (lane(dest_(w), i)) std::memcpy(p + i * 4, &v, 4);
      return;
    }
    case 0x08: set_vi(c, it, vi(c, is) + imm15(w)); return;  // IADDIU
    case 0x09: set_vi(c, it, vi(c, is) - imm15(w)); return;  // ISUBIU
    case 0x10: set_vi(c, 1, (c.vclip & 0xFFFFFF) == (w & 0xFFFFFF)); return;  // FCEQ
    case 0x11: c.vclip = w & 0xFFFFFF; return;                                // FCSET
    case 0x12: set_vi(c, 1, (c.vclip & w & 0xFFFFFF) != 0); return;           // FCAND
    case 0x13: set_vi(c, 1, ((c.vclip | w) & 0xFFFFFF) == 0xFFFFFF); return;  // FCOR
    case 0x14: set_vi(c, it, (c.vstatus & 0xFFF) == imm12(w)); return;        // FSEQ
    case 0x15: c.vstatus = (c.vstatus & 0x3F) | (imm12(w) & 0xFC0); return;   // FSSET
    case 0x16: set_vi(c, it, c.vstatus & imm12(w)); return;                   // FSAND
    case 0x17: set_vi(c, it, (c.vstatus | imm12(w)) & 0xFFF); return;         // FSOR
    case 0x18: set_vi(c, it, (c.vmac & 0xFFFF) == vi(c, is)); return;         // FMEQ
    case 0x1A: set_vi(c, it, c.vmac & vi(c, is)); return;                     // FMAND
    case 0x1B: set_vi(c, it, (c.vmac | vi(c, is)) & 0xFFFF); return;          // FMOR
    case 0x1C: set_vi(c, it, c.vclip & 0xFFF); return;                        // FCGET
    case 0x20:  // B
      br.target = pc + 8 + uint32_t(imm11(w) * 8);
      return;
    case 0x21:  // BAL
      set_vi(c, it, (pc + 16) / 8);
      br.target = pc + 8 + uint32_t(imm11(w) * 8);
      return;
    case 0x24: br.target = vi(c, is) * 8u; return;  // JR
    case 0x25: {                                     // JALR
      const uint32_t target = vi(c, is) * 8u;
      set_vi(c, it, (pc + 16) / 8);
      br.target = target;
      return;
    }
    case 0x28: case 0x29: case 0x2C: case 0x2D: case 0x2E: case 0x2F: {
      const int16_t a = int16_t(vi(c, is)), b = int16_t(vi(c, it));
      bool t = false;
      switch (op) {
        case 0x28: t = a == b; break;  // IBEQ (it, is)
        case 0x29: t = a != b; break;  // IBNE
        case 0x2C: t = a < 0; break;   // IBLTZ
        case 0x2D: t = a > 0; break;   // IBGTZ
        case 0x2E: t = a <= 0; break;  // IBLEZ
        case 0x2F: t = a >= 0; break;  // IBGEZ
      }
      if (t) br.target = pc + 8 + uint32_t(imm11(w) * 8);
      return;
    }
    case 0x40: {
      const uint32_t funct = w & 0x3F;
      if (funct >= 0x3C) {
        const uint32_t ext = (w & 3) | ((w >> 4) & 0x7C);
        switch (ext) {
          case 0x68: set_vi(c, it, u.index ? u.top : 0); return;   // XTOP
          case 0x69: set_vi(c, it, u.index ? u.itop : 0); return;  // XITOP
          case 0x6C:                                               // XGKICK
            if (u.xgkick) u.xgkick((vi(c, is) * 16u) & (u.data_size - 1));
            return;
          case 0x7B: return;  // WAITP
          case 0x34: case 0x35: case 0x36: case 0x37: {  // LQI / SQI / LQD / SQD
            const bool load = !(ext & 1);
            const uint32_t areg = load ? is : it;
            if (ext >= 0x36) set_vi(c, areg, vi(c, areg) - 1);  // pre-decrement
            uint8_t* p = qword(u, vi(c, areg));
            Reg128 m;
            std::memcpy(&m, p, 16);
            for (int i = 0; i < 4; ++i) {
              if (!lane(dest_(w), i)) continue;
              if (load) {
                if (it) c.vf[it].uw[i] = m.uw[i];
              } else {
                m.uw[i] = c.vf[is].uw[i];
              }
            }
            if (!load) std::memcpy(p, &m, 16);
            if (ext < 0x36) set_vi(c, areg, vi(c, areg) + 1);  // post-increment
            return;
          }
          case 0x3E: {  // ILWR
            const uint8_t* p = qword(u, vi(c, is));
            for (int i = 0; i < 4; ++i)
              if (lane(dest_(w), i)) {
                uint16_t v;
                std::memcpy(&v, p + i * 4, 2);
                set_vi(c, it, v);
                break;
              }
            return;
          }
          case 0x3F: {  // ISWR
            uint8_t* p = qword(u, vi(c, is));
            const uint32_t v = vi(c, it);
            for (int i = 0; i < 4; ++i)
              if (lane(dest_(w), i)) std::memcpy(p + i * 4, &v, 4);
            return;
          }
          case 0x64:  // MFP
            for (int i = 0; i < 4; ++i)
              if (it && lane(dest_(w), i)) c.vf[it].f[i] = c.vp;
            return;
          case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76:
          case 0x78: case 0x79: case 0x7A: case 0x7C: case 0x7D: case 0x7E: {
            // EFU: results go to P.
            const Reg128& v = c.vf[is];
            const float x = v.f[0], y = v.f[1], z = v.f[2], fsf = v.f[(w >> 21) & 3];
            const float sq = x * x + y * y + z * z;
            float r = 0;
            switch (ext) {
              case 0x70: r = sq; break;                               // ESADD
              case 0x71: r = sq != 0 ? 1.0f / sq : 0; break;          // ERSADD
              case 0x72: r = std::sqrt(sq); break;                    // ELENG
              case 0x73: r = sq != 0 ? 1.0f / std::sqrt(sq) : 0; break;  // ERLENG
              case 0x74: r = std::atan2(y, x); break;                 // EATANxy
              case 0x75: r = std::atan2(z, x); break;                 // EATANxz
              case 0x76: r = x + y + z + v.f[3]; break;               // ESUM
              case 0x78: r = std::sqrt(std::fabs(fsf)); break;        // ESQRT
              case 0x79: r = fsf != 0 ? 1.0f / std::sqrt(std::fabs(fsf)) : 0; break;  // ERSQRT
              case 0x7A: r = fsf != 0 ? 1.0f / fsf : 0; break;        // ERCPR
              case 0x7C: r = std::sin(fsf); break;                    // ESIN
              case 0x7D: r = std::atan(fsf); break;                   // EATAN
              default: r = std::exp(-fsf); break;                     // EEXP
            }
            if (u.index) c.vp = r;
            return;
          }
          default: break;
        }
      }
      run_macro(c, w, pc);
      return;
    }
    default:
      std::fprintf(stderr, "[vu%d] unknown lower instruction %08x at %04x\n", u.index, w, pc);
      return;
  }
}

// ---------------------------------------------------------------------------
// Pipeline timing. Values are computed when an instruction issues, but what
// other instructions see of the flags, Q and P depends on time: FMAC results
// (and the MAC, status and clip flags they set) are ready 4 cycles after
// issue, DIV/SQRT/RSQRT produce Q and the EFU produces P after their own
// latencies. An instruction that reads a VF register still in flight stalls
// until it is ready, which changes which flags a later FC/FS/FM instruction
// sees. Clipping code depends on this.
// ---------------------------------------------------------------------------

constexpr uint8_t lanes_of(uint32_t dest) {  // dest has x in bit 3; lanes have x in bit 0
  return uint8_t(((dest >> 3) & 1) | ((dest >> 1) & 2) | ((dest << 1) & 4) | ((dest << 3) & 8));
}

struct Hazards {
  struct Read {
    uint8_t reg = 0, lanes = 0;
  };
  Read reads[4] = {};
  uint8_t nreads = 0;
  bool fmac = false;                // the upper instruction goes through the FMAC pipeline
  uint8_t wreg = 0, wlanes = 0;     // its VF result
  uint8_t lower_wreg = 0;           // VF written by the lower instruction (no latency)
  uint8_t q_lat = 0, p_lat = 0;     // DIV/SQRT/RSQRT, EFU
  bool waitq = false, waitp = false;

  constexpr void read(uint32_t reg, uint8_t lanes) {
    if (reg && lanes && nreads < 4) reads[nreads++] = {uint8_t(reg), lanes};
  }
};

constexpr void upper_hazards(uint32_t w, Hazards& h) {
  const uint32_t fs = fs_(w), ft = ft_(w);
  const uint8_t d = lanes_of(dest_(w)), bc = uint8_t(1u << (w & 3));
  const uint32_t funct = w & 0x3F;
  if (funct < 0x3C) {
    if (funct < 0x1C) {  // bc forms
      h.read(fs, d);
      h.read(ft, bc);
    } else if (funct < 0x28) {  // q and i forms
      h.read(fs, d);
    } else if (funct == 0x2E) {  // OPMSUB
      h.read(fs, 7);
      h.read(ft, 7);
    } else {
      h.read(fs, d);
      h.read(ft, d);
    }
  } else {
    const uint32_t op = (w & 3) | ((w >> 4) & 0x7C);
    if (op == 0x2F) return;  // NOP
    if (op < 0x10 || (op >= 0x18 && op <= 0x1B)) {  // ACC bc forms
      h.read(fs, d);
      h.read(ft, bc);
    } else if (op == 0x1F) {  // CLIP
      h.read(fs, 7);
      h.read(ft, 8);
    } else if (op == 0x2E) {  // OPMULA
      h.read(fs, 7);
      h.read(ft, 7);
    } else if (op >= 0x28) {
      h.read(fs, d);
      h.read(ft, d);
    } else {  // ITOF, FTOI, ABS, q and i forms
      h.read(fs, d);
    }
  }
  h.fmac = true;
  h.wreg = uint8_t(upper_dest(w));
  h.wlanes = d;
}

constexpr uint8_t efu_latency(uint32_t ext) {
  switch (ext) {
    case 0x70: return 11;  // ESADD
    case 0x71: return 18;  // ERSADD
    case 0x72: return 18;  // ELENG
    case 0x73: return 24;  // ERLENG
    case 0x76: return 12;  // ESUM
    case 0x78: return 12;  // ESQRT
    case 0x79: return 18;  // ERSQRT
    case 0x7A: return 12;  // ERCPR
    case 0x7C: return 29;  // ESIN
    case 0x7E: return 44;  // EEXP
    default: return 54;    // EATAN, EATANxy, EATANxz
  }
}

constexpr void lower_hazards(uint32_t w, Hazards& h) {
  const uint32_t op = w >> 25, is = fs_(w), it = ft_(w);
  const uint8_t d = lanes_of(dest_(w));
  if (op == 0x00) h.lower_wreg = uint8_t(it);  // LQ
  if (op == 0x01) h.read(is, d);               // SQ
  if (op != 0x40 || (w & 0x3F) < 0x3C) return;
  const uint32_t ext = (w & 3) | ((w >> 4) & 0x7C);
  const uint8_t fsf = uint8_t(1u << ((w >> 21) & 3)), ftf = uint8_t(1u << ((w >> 23) & 3));
  switch (ext) {
    case 0x30: h.read(is, d); h.lower_wreg = uint8_t(it); return;   // MOVE
    case 0x31: h.read(is, 15); h.lower_wreg = uint8_t(it); return;  // MR32
    case 0x34: case 0x36: h.lower_wreg = uint8_t(it); return;      // LQI, LQD
    case 0x35: case 0x37: h.read(is, d); return;                   // SQI, SQD
    case 0x38: h.read(is, fsf); h.read(it, ftf); h.q_lat = 7; return;   // DIV
    case 0x39: h.read(it, ftf); h.q_lat = 7; return;                    // SQRT
    case 0x3A: h.read(is, fsf); h.read(it, ftf); h.q_lat = 13; return;  // RSQRT
    case 0x3B: h.waitq = true; return;                                  // WAITQ
    case 0x3C: case 0x42: case 0x43: h.read(is, fsf); return;           // MTIR, RINIT, RXOR
    case 0x3D: case 0x40: case 0x41: case 0x64: h.lower_wreg = uint8_t(it); return;  // MFIR, RNEXT, RGET, MFP
    case 0x7B: h.waitp = true; return;                                  // WAITP
    default:
      if (ext >= 0x70 && ext <= 0x7E) {  // EFU
        h.read(is, ext >= 0x78 ? fsf : uint8_t(15));
        h.p_lat = efu_latency(ext);
      }
      return;
  }
}

constexpr void pair_hazards(uint32_t lo_w, uint32_t up_w, Hazards& h) {
  h = Hazards{};
  upper_hazards(up_w, h);
  if (!(up_w & 0x80000000u)) lower_hazards(lo_w, h);
}

struct Flags {
  uint32_t mac, status, clip;
};

class Pipeline {
 public:
  explicit Pipeline(const Context& c) : visible_{c.vmac, c.vstatus, c.vclip} {}

  // Issues a pair: stalls for its inputs, then retires what is done by then.
  BALLAS_VU_INLINE void issue(Context& c, const Hazards& h) {
    uint64_t need = t_;
    for (int i = 0; i < h.nreads; ++i) {
      const uint64_t* r = ready_[h.reads[i].reg];
      for (int l = 0; l < 4; ++l)
        if ((h.reads[i].lanes >> l) & 1) need = std::max(need, r[l]);
    }
    if ((h.waitq || h.q_lat) && q_busy_) need = std::max(need, q_at_);
    if ((h.waitp || h.p_lat) && p_busy_) need = std::max(need, p_at_);
    t_ = need;
    if (q_busy_ && t_ >= q_at_) c.vq = q_next_, q_busy_ = false;
    if (p_busy_ && t_ >= p_at_) c.vp = p_next_, p_busy_ = false;
    retire();
  }

  // No Q or P result in flight.
  bool qp_idle() const { return !q_busy_ && !p_busy_; }

  // Nothing in flight: every VF result, flag update, Q and P is visible. A
  // compiled program starts from this state and times itself from there.
  bool quiet() {
    retire();
    return t_ >= quiet_at_ && n_ == 0 && qp_idle();
  }
  uint64_t time() const { return t_; }

  // A compiled program hands its state back (see vu_emitter.cpp): the time,
  // the visible flags, then what it still has in flight.
  void handover(uint64_t t, const Flags& visible) {
    t_ = t;
    visible_ = visible;
    head_ = n_ = 0;
  }
  void handover_ready(uint32_t reg, uint32_t lanes, uint64_t at) {
    for (int l = 0; l < 4; ++l)
      if ((lanes >> l) & 1) ready_[reg][l] = at;
    quiet_at_ = std::max(quiet_at_, at);
  }
  void handover_event(uint64_t at, const Flags& flags) {
    events_[n_++] = {at, flags};
    quiet_at_ = std::max(quiet_at_, at);
  }
  void handover_q(float next, uint64_t at) { q_next_ = next, q_at_ = at, q_busy_ = true; }
  void handover_p(float next, uint64_t at) { p_next_ = next, p_at_ = at, p_busy_ = true; }

  // After the upper instruction ran: its flags and result arrive later.
  void upper_done(const Context& c, const Hazards& h) {
    if (!h.fmac) return;
    if (n_ == 8) {
      visible_ = events_[head_].flags;
      head_ = (head_ + 1) & 7;
      --n_;
    }
    events_[(head_ + n_) & 7] = {t_ + 4, {c.vmac, c.vstatus, c.vclip}};
    ++n_;
    quiet_at_ = t_ + 4;
    if (h.wreg)
      for (int l = 0; l < 4; ++l)
        if ((h.wlanes >> l) & 1) ready_[h.wreg][l] = t_ + 4;
  }

  const Flags& visible() const { return visible_; }

  // FSSET/FCSET (or the divide flags) changed status or clip directly.
  void overwrite(uint32_t status, uint32_t clip) {
    visible_.status = status, visible_.clip = clip;
    for (int i = 0; i < n_; ++i) {
      Flags& f = events_[(head_ + i) & 7].flags;
      f.status = status, f.clip = clip;
    }
  }

  // Q and P computed by the lower instruction appear after their latency.
  void delay_q(Context& c, float before, uint8_t lat) {
    q_next_ = c.vq, c.vq = before, q_at_ = t_ + lat, q_busy_ = true;
  }
  void delay_p(Context& c, float before, uint8_t lat) {
    p_next_ = c.vp, c.vp = before, p_at_ = t_ + lat, p_busy_ = true;
  }

  void lower_wrote(const Hazards& h) {
    if (h.lower_wreg && h.lower_wreg != h.wreg)
      for (uint64_t& r : ready_[h.lower_wreg]) r = 0;
  }

  void next() { ++t_; }

  // The program ended: everything in flight completes.
  void drain(Context& c) {
    if (q_busy_) c.vq = q_next_;
    if (p_busy_) c.vp = p_next_;
  }

 private:
  void retire() {
    while (n_ && events_[head_].at <= t_) {
      visible_ = events_[head_].flags;
      head_ = (head_ + 1) & 7;
      --n_;
    }
  }

  struct Event {
    uint64_t at;
    Flags flags;
  };
  uint64_t t_ = 0;
  uint64_t quiet_at_ = 0;  // no VF result or flag update in flight after this
  uint64_t ready_[32][4] = {};
  Flags visible_;
  Event events_[8] = {};
  int head_ = 0, n_ = 0;
  float q_next_ = 0, p_next_ = 0;
  uint64_t q_at_ = 0, p_at_ = 0;
  bool q_busy_ = false, p_busy_ = false;
};

// Runs the lower instruction of a pair (run_it) against the visible flags,
// Q and P.
template <typename F>
BALLAS_VU_INLINE void run_lower(Context& c, Pipeline& pipe, const Hazards& h, bool uses_flags, F run_it) {
  const float q_before = c.vq, p_before = c.vp;
  if (uses_flags) {
    const Flags latest{c.vmac, c.vstatus, c.vclip};
    const Flags& visible = pipe.visible();
    c.vmac = visible.mac;
    c.vstatus = visible.status;
    c.vclip = visible.clip;
    run_it();
    const Flags written{c.vmac, c.vstatus, c.vclip};
    c.vmac = latest.mac;
    c.vstatus = written.status != visible.status ? written.status : latest.status;
    c.vclip = written.clip != visible.clip ? written.clip : latest.clip;
    if (c.vstatus != latest.status || c.vclip != latest.clip) pipe.overwrite(c.vstatus, c.vclip);
  } else {
    run_it();
  }
  if (h.q_lat) pipe.delay_q(c, q_before, h.q_lat);
  if (h.p_lat) pipe.delay_p(c, p_before, h.p_lat);
  pipe.lower_wrote(h);
}

// Lower instructions that read or write the flag registers: the FC/FS/FM
// group, and DIV, SQRT and RSQRT (divide flags).
constexpr bool lower_uses_flags(uint32_t w) {
  const uint32_t op = w >> 25;
  if (op >= 0x10 && op <= 0x1C) return true;
  if (op == 0x40 && (w & 0x3F) >= 0x3C) {
    const uint32_t ext = (w & 3) | ((w >> 4) & 0x7C);
    return ext == 0x38 || ext == 0x39 || ext == 0x3A;
  }
  return false;
}

// Lower instructions that only use VI registers, flags or control flow.
constexpr bool lower_vi_only(uint32_t w) {
  const uint32_t op = w >> 25;
  switch (op) {
    case 0x04: case 0x05: case 0x08: case 0x09:
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17:
    case 0x18: case 0x1A: case 0x1B: case 0x1C:
    case 0x20: case 0x21: case 0x24: case 0x25:
    case 0x28: case 0x29: case 0x2C: case 0x2D: case 0x2E: case 0x2F:
      return true;
    case 0x40:
      if ((w & 0x3F) >= 0x3C) {  // XTOP, XITOP, WAITP, ILWR, ISWR, MTIR... not MFIR (writes VF)
        const uint32_t ext = (w & 3) | ((w >> 4) & 0x7C);
        return ext == 0x68 || ext == 0x69 || ext == 0x7B || ext == 0x3E || ext == 0x3F;
      }
      return true;  // IADD, ISUB, IADDI, IAND, IOR
    default:
      return false;
  }
}

inline constexpr uint32_t kLowerNop = 0x8000033Cu;
inline constexpr uint32_t kUpperNopMask = 0x07FFFFFFu;  // ignore the I/E/M/D/T bits
inline constexpr uint32_t kUpperNop = 0x000002FFu;

// Lower instructions of the 0x40 group that lower() hands to the COP2 macro
// semantics (IADD, MOVE, DIV, MTIR and the rest).
constexpr bool lower_is_macro(uint32_t w) {
  if ((w >> 25) != 0x40) return false;
  if ((w & 0x3F) < 0x3C) return true;
  const uint32_t ext = (w & 3) | ((w >> 4) & 0x7C);
  switch (ext) {
    case 0x68: case 0x69: case 0x6C: case 0x7B: case 0x34: case 0x35: case 0x36: case 0x37:
    case 0x3E: case 0x3F: case 0x64:
      return false;
    default:
      return !((ext >= 0x70 && ext <= 0x76) || (ext >= 0x78 && ext <= 0x7A) || (ext >= 0x7C && ext <= 0x7E));
  }
}

// Everything the step needs to know about an instruction pair, decoded once
// (at run time for the interpreter, at compile time for compiled programs).
struct PairInfo {
  bool ibit = false, ebit = false;
  bool upper_nop = false, sets_flags = false;
  uint8_t ud = 0, up_dest = 0;
  uint8_t scratch = 0;       // vf0-targeted upper: the register it runs into
  bool keep_ud = false;      // the lower instruction may read or write VF[ud]
  bool lower_nop = true;     // I bit set, or a lower NOP
  bool lower_flags = false;  // the lower instruction reads or writes flags
  bool lower_macro = false;  // lower() would run it through the COP2 semantics
  bool dyn_jump = false;     // JR or JALR: the target comes from a register
  uint32_t up_m = 0;         // macro encoding of the upper instruction
  uint32_t lo_m = 0;         // macro encoding of the lower instruction
  Hazards hz;
};

constexpr PairInfo decode_pair_info(uint32_t lo_w, uint32_t up_w) {
  PairInfo p;
  p.ibit = up_w & 0x80000000u;
  p.ebit = up_w & 0x40000000u;
  p.upper_nop = (up_w & kUpperNopMask) == kUpperNop;
  p.ud = uint8_t(upper_dest(up_w));
  p.up_dest = uint8_t(dest_(up_w));
  p.sets_flags = !p.upper_nop && upper_sets_flags(up_w);
  p.up_m = kCop2Co | (up_w & 0x01FFFFFFu);
  if (p.sets_flags) {
    uint32_t scratch = 0;
    if (const uint32_t to_scratch = vf0_retarget(up_w, &scratch)) {
      p.scratch = uint8_t(scratch);
      p.up_m = kCop2Co | (to_scratch & 0x01FFFFFFu);
    }
  }
  pair_hazards(lo_w, up_w, p.hz);
  if (!p.ibit && lo_w != kLowerNop) {
    p.lower_nop = false;
    p.lower_flags = lower_uses_flags(lo_w);
    p.keep_ud = p.ud != 0 && !lower_vi_only(lo_w);
    p.lower_macro = lower_is_macro(lo_w);
    p.lo_m = kCop2Co | (lo_w & 0x01FFFFFFu);
    p.dyn_jump = (lo_w >> 25) == 0x24 || (lo_w >> 25) == 0x25;
  }
  return p;
}

// The state of a running microprogram between pairs. The interpreter and
// compiled programs hand it to each other, so either can continue a run the
// other started.
struct RunState {
  RunState(const Context& c, uint32_t start) : pc(start), pipe(c) {}
  uint32_t pc;             // the pair to run next
  Branch pending;          // branch taken by the previous pair (delay slot)
  bool end_next = false;   // E bit seen: run one more pair
  uint64_t pairs = 0;
  Pipeline pipe;
};

// Moves to the next pair. Returns true when the pair just run ended the
// program (s.pc then still names it).
BALLAS_VU_INLINE bool advance(RunState& s, bool ebit, Branch br, uint32_t mask) {
  if (s.end_next) return true;
  if (ebit) s.end_next = true;
  if (s.pending.taken()) {
    s.pc = s.pending.target & mask;
    s.pending = {};
  } else {
    s.pc = (s.pc + 8) & mask;
  }
  if (br.taken()) s.pending = br;
  return false;
}

// Lower instructions that branch or jump.
constexpr bool lower_branches(uint32_t lo_w, uint32_t up_w) {
  if (up_w & 0x80000000u) return false;  // I bit: the lower word is an immediate
  switch (lo_w >> 25) {
    case 0x20: case 0x21: case 0x24: case 0x25:
    case 0x28: case 0x29: case 0x2C: case 0x2D: case 0x2E: case 0x2F:
      return true;
    default:
      return false;
  }
}

// One instruction pair with constant words, for compiled programs, which
// time the pipeline themselves (see vu_emitter.cpp): what the program knows
// statically stays out of here. UpFn and LoFn are the COP2 semantics of the
// upper instruction and of a macro-group lower instruction (nullptr where
// unused). Mirrors the interpreter's step in vu_micro.cpp.
//   snap: receives the flags of an FMAC upper instruction (its event)
//   vis: the flags a flag-reading lower instruction sees
//   qn, pn: receive Q or P computed by the lower instruction, which appear
//     later; c.vq and c.vp keep their old values until then
//   Mac: whether anything can read the MAC flags this pair sets
//   overwrite(status, clip): FSSET, FCSET or a divide changed the flags; vis
//     is already updated, overwrite updates the flag events still in flight
// Flattened: everything it calls is inlined, so the constant words fold
// through all of it.
struct NoOverwrite {
  void operator()(uint32_t, uint32_t) const {}
};

template <uint32_t LO, uint32_t UP, uint32_t PC, auto UpFn, auto LoFn, bool Mac, typename Overwrite>
[[gnu::flatten]] BALLAS_VU_INLINE void pair(Context& c, const VuUnit& u, Branch& br, Flags& snap, Flags& vis,
                                            float& qn, float& pn, Overwrite overwrite) {
  static constexpr PairInfo k = decode_pair_info(LO, UP);
  Reg128 before{}, after{};
  if constexpr (k.keep_ud) before = c.vf[k.ud];
  if constexpr (k.scratch != 0) {
    const Reg128 keep = c.vf[k.scratch];
    UpFn(c, k.up_m, PC + 4);
    update_flags<Mac>(c, c.vf[k.scratch], k.up_dest);
    c.vf[k.scratch] = keep;
  } else if constexpr (!k.upper_nop) {
    UpFn(c, k.up_m, PC + 4);
    if constexpr (k.sets_flags) update_flags<Mac>(c, k.ud ? c.vf[k.ud] : c.vacc, k.up_dest);
  }
  c.vf[0] = Reg128{};
  c.vf[0].f[3] = 1.0f;
  if constexpr (k.hz.fmac) snap = {c.vmac, c.vstatus, c.vclip};
  if constexpr (k.keep_ud) after = c.vf[k.ud];

  if constexpr (k.ibit) {
    const uint32_t imm = LO;
    std::memcpy(&c.vi_reg, &imm, 4);
  } else if constexpr (!k.lower_nop) {
    if constexpr (k.keep_ud) c.vf[k.ud] = before;
    const float q_before = c.vq, p_before = c.vp;
    auto run_it = [&] {
      if constexpr (k.lower_macro)
        LoFn(c, k.lo_m, PC);
      else
        lower(c, u, LO, PC, br);
    };
    if constexpr (k.lower_flags) {
      const Flags latest{c.vmac, c.vstatus, c.vclip};
      c.vmac = vis.mac;
      c.vstatus = vis.status;
      c.vclip = vis.clip;
      run_it();
      const Flags written{c.vmac, c.vstatus, c.vclip};
      c.vmac = latest.mac;
      c.vstatus = written.status != vis.status ? written.status : latest.status;
      c.vclip = written.clip != vis.clip ? written.clip : latest.clip;
      if (c.vstatus != latest.status || c.vclip != latest.clip) {
        vis.status = c.vstatus, vis.clip = c.vclip;
        overwrite(c.vstatus, c.vclip);
      }
    } else {
      run_it();
    }
    if constexpr (k.hz.q_lat != 0) qn = c.vq, c.vq = q_before;
    if constexpr (k.hz.p_lat != 0) pn = c.vp, c.vp = p_before;
    if constexpr (k.keep_ud) c.vf[k.ud] = after;
    c.vi[0] = 0;
  }
}
}  // namespace ballas::vu::core
