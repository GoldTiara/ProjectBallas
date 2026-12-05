// SPDX-License-Identifier: GPL-3.0-or-later
#include "vu/vu_micro.h"

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

#include <cstdio>
#include <cstring>

#include "r5900/disasm.h"
#include "r5900/semantics.h"

namespace ballas::vu {

namespace {

// Macro-mode (COP2) encoding of a micro instruction that shares its layout:
// every upper instruction, and the lower instructions of the 0x40 group.
constexpr uint32_t kCop2Co = 0x4A000000u;

constexpr uint64_t kMaxPairs = 1u << 24;  // guard against runaway programs

uint32_t fs_(uint32_t w) { return (w >> 11) & 31; }
uint32_t ft_(uint32_t w) { return (w >> 16) & 31; }
uint32_t dest_(uint32_t w) { return (w >> 21) & 15; }
bool lane(uint32_t dest, int i) { return (dest >> (3 - i)) & 1; }  // x is bit 3
int32_t imm11(uint32_t w) { return int32_t(w << 21) >> 21; }
uint32_t imm15(uint32_t w) { return ((w >> 10) & 0x7800) | (w & 0x7FF); }
uint32_t imm12(uint32_t w) { return ((w >> 10) & 0x800) | (w & 0x7FF); }

uint16_t vi(const Context& c, uint32_t r) { return c.vi[r & 15]; }
void set_vi(Context& c, uint32_t r, uint32_t v) {
  if (r & 15) c.vi[r & 15] = uint16_t(v);
}

uint8_t* qword(const VuUnit& u, uint32_t qaddr) { return u.data + ((qaddr * 16) & (u.data_size - 1)); }

void run_macro(Context& c, uint32_t w, uint32_t pc) {
  const uint32_t m = kCop2Co | (w & 0x01FFFFFFu);
  const r5900::Insn in = r5900::decode(m, pc);
  sem::execute(c, in.op, m, pc);
}

// MAC flags (Z in bits 0-3, S in 4-7; x is the highest bit of each group)
// and the matching status bits, from the lanes an instruction wrote.
void update_flags(Context& c, const Reg128& r, uint32_t dest) {
  uint32_t mac = 0;
  for (int i = 0; i < 4; ++i) {
    if (!lane(dest, i)) continue;
    const uint32_t bit = 3 - i;
    if ((r.uw[i] & 0x7FFFFFFF) == 0) mac |= 1u << bit;
    if (r.uw[i] & 0x80000000u) mac |= 1u << (bit + 4);
  }
  c.vmac = mac;
  uint32_t st = c.vstatus & 0xFF0;  // keep sticky and divide flags
  if (mac & 0x0F) st |= 0x01 | 0x40;
  if (mac & 0xF0) st |= 0x02 | 0x80;
  c.vstatus = st;
}

// Upper instruction. Returns the VF register it writes (0 if none).
uint32_t upper_dest(uint32_t w) {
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

bool upper_sets_flags(uint32_t w) {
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
uint32_t vf0_retarget(uint32_t w, uint32_t* scratch) {
  if ((w & 0x3F) >= 0x3C || ((w >> 6) & 31) != 0 || !upper_sets_flags(w)) return 0;
  uint32_t r = 1;
  while (r == fs_(w) || r == ft_(w)) ++r;
  *scratch = r;
  return w | (r << 6);
}

// A branch taken by a lower instruction. One word, so the loop reading it
// back does not stall on a partial store.
constexpr uint32_t kNoBranch = 0xFFFFFFFFu;
struct Branch {
  uint32_t target = kNoBranch;
  bool taken() const { return target != kNoBranch; }
};

void lower(Context& c, const VuUnit& u, uint32_t w, uint32_t pc, Branch& br) {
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

}  // namespace

void VuRegs::swap(Context& c) {
  for (int k = 0; k < 32; ++k) std::swap(vf[k], c.vf[k]);
  for (int k = 0; k < 16; ++k) std::swap(vi[k], c.vi[k]);
  std::swap(acc, c.vacc);
  std::swap(q, c.vq);
  std::swap(p, c.vp);
  std::swap(i, c.vi_reg);
  std::swap(r, c.vr);
  std::swap(status, c.vstatus);
  std::swap(mac, c.vmac);
  std::swap(clip, c.vclip);
}

uint64_t vu0_run(Context& c, uint32_t start) {
  VuUnit u;
  u.index = 0;
  u.data = c.vu0_mem;
  u.data_size = sizeof c.vu0_mem;
  u.micro = c.vu0_micro;
  u.micro_size = sizeof c.vu0_micro;
  uint32_t end = 0;
  const uint64_t pairs = vu_run(c, u, start, &end);
  c.vu0_tpc = end;
  return pairs;
}

namespace {

// ---------------------------------------------------------------------------
// Pipeline timing. Values are computed when an instruction issues, but what
// other instructions see of the flags, Q and P depends on time: FMAC results
// (and the MAC, status and clip flags they set) are ready 4 cycles after
// issue, DIV/SQRT/RSQRT produce Q and the EFU produces P after their own
// latencies. An instruction that reads a VF register still in flight stalls
// until it is ready, which changes which flags a later FC/FS/FM instruction
// sees. Clipping code depends on this.
// ---------------------------------------------------------------------------

uint8_t lanes_of(uint32_t dest) {  // dest has x in bit 3; lanes have x in bit 0
  return uint8_t(((dest >> 3) & 1) | ((dest >> 1) & 2) | ((dest << 1) & 4) | ((dest << 3) & 8));
}

struct Hazards {
  struct Read {
    uint8_t reg, lanes;
  };
  Read reads[4];
  uint8_t nreads = 0;
  bool fmac = false;                // the upper instruction goes through the FMAC pipeline
  uint8_t wreg = 0, wlanes = 0;     // its VF result
  uint8_t lower_wreg = 0;           // VF written by the lower instruction (no latency)
  uint8_t q_lat = 0, p_lat = 0;     // DIV/SQRT/RSQRT, EFU
  bool waitq = false, waitp = false;

  void read(uint32_t reg, uint8_t lanes) {
    if (reg && lanes && nreads < 4) reads[nreads++] = {uint8_t(reg), lanes};
  }
};

void upper_hazards(uint32_t w, Hazards& h) {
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

uint8_t efu_latency(uint32_t ext) {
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

void lower_hazards(uint32_t w, Hazards& h) {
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

void pair_hazards(uint32_t lo_w, uint32_t up_w, Hazards& h) {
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
  void issue(Context& c, const Hazards& h) {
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
    while (n_ && events_[head_].at <= t_) {
      visible_ = events_[head_].flags;
      head_ = (head_ + 1) & 7;
      --n_;
    }
  }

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
  struct Event {
    uint64_t at;
    Flags flags;
  };
  uint64_t t_ = 0;
  uint64_t ready_[32][4] = {};
  Flags visible_;
  Event events_[8] = {};
  int head_ = 0, n_ = 0;
  float q_next_ = 0, p_next_ = 0;
  uint64_t q_at_ = 0, p_at_ = 0;
  bool q_busy_ = false, p_busy_ = false;
};

// Runs the lower instruction of a pair against the visible flags, Q and P.
// `latest` holds the flags as the upper instruction left them.
void run_lower(Context& c, const VuUnit& u, uint32_t lo_w, uint32_t pc, Branch& br, Pipeline& pipe,
               const Hazards& h, bool uses_flags) {
  const float q_before = c.vq, p_before = c.vp;
  if (uses_flags) {
    const Flags latest{c.vmac, c.vstatus, c.vclip};
    const Flags& visible = pipe.visible();
    c.vmac = visible.mac;
    c.vstatus = visible.status;
    c.vclip = visible.clip;
    lower(c, u, lo_w, pc, br);
    const Flags written{c.vmac, c.vstatus, c.vclip};
    c.vmac = latest.mac;
    c.vstatus = written.status != visible.status ? written.status : latest.status;
    c.vclip = written.clip != visible.clip ? written.clip : latest.clip;
    if (c.vstatus != latest.status || c.vclip != latest.clip) pipe.overwrite(c.vstatus, c.vclip);
  } else {
    lower(c, u, lo_w, pc, br);
  }
  if (h.q_lat) pipe.delay_q(c, q_before, h.q_lat);
  if (h.p_lat) pipe.delay_p(c, p_before, h.p_lat);
  pipe.lower_wrote(h);
}

}  // namespace

uint64_t vu_run_reference(Context& c, const VuUnit& u, uint32_t start, uint32_t* end_pc) {
  const uint32_t kMicroMask = u.micro_size - 1;
  uint32_t pc = start & kMicroMask & ~7u;
  Branch pending;          // branch taken by the previous pair (delay slot)
  bool end_next = false;   // E bit seen: run one more pair
  uint64_t pairs = 0;
  Pipeline pipe(c);
  for (;;) {
    uint32_t lo_w, up_w;
    std::memcpy(&lo_w, u.micro + pc, 4);
    std::memcpy(&up_w, u.micro + pc + 4, 4);
    ++pairs;

    const bool ibit = up_w & 0x80000000u;
    const bool ebit = up_w & 0x40000000u;
    Hazards h;
    pair_hazards(lo_w, up_w, h);
    pipe.issue(c, h);

    // Upper first, keeping what the lower instruction must see.
    const uint32_t ud = upper_dest(up_w);
    const Reg128 before = c.vf[ud];
    uint32_t scratch = 0;
    if (const uint32_t to_scratch = vf0_retarget(up_w, &scratch)) {
      const Reg128 keep = c.vf[scratch];
      run_macro(c, to_scratch, pc + 4);
      update_flags(c, c.vf[scratch], dest_(up_w));
      c.vf[scratch] = keep;
    } else {
      run_macro(c, up_w, pc + 4);
      if (upper_sets_flags(up_w)) update_flags(c, ud ? c.vf[ud] : c.vacc, dest_(up_w));
    }
    c.vf[0] = Reg128{};
    c.vf[0].f[3] = 1.0f;
    const Reg128 after = c.vf[ud];
    pipe.upper_done(c, h);

    Branch br;
    if (ibit) {
      std::memcpy(&c.vi_reg, &lo_w, 4);  // the lower word is the I immediate
    } else {
      if (ud) c.vf[ud] = before;
      run_lower(c, u, lo_w, pc, br, pipe, h, true);
      if (ud) c.vf[ud] = after;  // the upper result wins
      c.vi[0] = 0;
    }
    pipe.next();

    if (end_next) break;
    if (ebit) end_next = true;
    if (pending.taken()) {
      pc = pending.target & kMicroMask;
      pending = {};
    } else {
      pc = (pc + 8) & kMicroMask;
    }
    if (br.taken()) pending = br;
    if (pairs >= kMaxPairs) {
      std::fprintf(stderr, "[vu%d] microprogram at %04x did not end after %llu pairs\n", u.index, start,
                   (unsigned long long)pairs);
      break;
    }
  }
  pipe.drain(c);
  if (end_pc) *end_pc = (pc + 8) & kMicroMask;
  return pairs;
}

// ---------------------------------------------------------------------------
// Fast path: the same semantics as vu_run_reference, with every instruction
// pair decoded once. Decoded pairs are cached per micro memory and checked
// against the words in memory on each fetch, so MPG uploads and direct
// writes need no invalidation. Work the reference does for every pair is
// skipped where the decoded pair shows it cannot matter: NOPs, the VF
// save/restore when the lower instruction does not touch VF registers, and
// the flag exchange when it does not touch flags.
// ---------------------------------------------------------------------------

namespace {

using OpFn = void (*)(Context&, uint32_t, uint32_t);

const OpFn kOpFns[] = {
#define X(ID, MN, FMT, FLAGS) &sem::op_##ID,
#include "r5900/ops.inc"
#undef X
};

enum class LowerKind : uint8_t { Nop, Plain, Flags };

struct Pair {
  uint32_t lo_w = 0, up_w = 0;
  bool valid = false;
  bool ibit = false, ebit = false;
  bool upper_nop = false, sets_flags = false;
  uint8_t ud = 0, up_dest = 0;
  uint8_t scratch = 0;   // vf0-targeted upper: the register it runs into
  bool keep_ud = false;  // the lower instruction may read or write VF[ud]
  LowerKind lower = LowerKind::Nop;
  OpFn up_fn = nullptr;
  uint32_t up_m = 0;  // macro encoding of the upper instruction
  Hazards hz;
};

struct Cache {
  const uint8_t* micro = nullptr;
  std::vector<Pair> pairs;
};

Cache& cache_for(const VuUnit& u) {
  static Cache caches[4];
  for (Cache& k : caches)
    if (k.micro == u.micro) return k;
  for (Cache& k : caches)
    if (!k.micro) {
      k.micro = u.micro;
      k.pairs.assign(u.micro_size / 8, Pair{});
      return k;
    }
  caches[0] = Cache{u.micro, std::vector<Pair>(u.micro_size / 8)};
  return caches[0];
}

// Lower instructions that read or write the flag registers: the FC/FS/FM
// group, and DIV, SQRT and RSQRT (divide flags).
bool lower_uses_flags(uint32_t w) {
  const uint32_t op = w >> 25;
  if (op >= 0x10 && op <= 0x1C) return true;
  if (op == 0x40 && (w & 0x3F) >= 0x3C) {
    const uint32_t ext = (w & 3) | ((w >> 4) & 0x7C);
    return ext == 0x38 || ext == 0x39 || ext == 0x3A;
  }
  return false;
}

// Lower instructions that only use VI registers, flags or control flow.
bool lower_vi_only(uint32_t w) {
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

constexpr uint32_t kLowerNop = 0x8000033Cu;
constexpr uint32_t kUpperNopMask = 0x07FFFFFFu;  // ignore the I/E/M/D/T bits
constexpr uint32_t kUpperNop = 0x000002FFu;

void decode_pair(Pair& p, uint32_t lo_w, uint32_t up_w) {
  p = Pair{};
  p.valid = true;
  p.lo_w = lo_w;
  p.up_w = up_w;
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
  p.up_fn = kOpFns[size_t(r5900::decode(p.up_m, 0).op)];
  pair_hazards(lo_w, up_w, p.hz);
  if (p.ibit || lo_w == kLowerNop) {
    p.lower = LowerKind::Nop;
  } else {
    p.lower = lower_uses_flags(lo_w) ? LowerKind::Flags : LowerKind::Plain;
    p.keep_ud = p.ud != 0 && !lower_vi_only(lo_w);
  }
}

}  // namespace

uint64_t vu_run(Context& c, const VuUnit& u, uint32_t start, uint32_t* end_pc) {
  Cache& cache = cache_for(u);
  const uint32_t kMicroMask = u.micro_size - 1;
  uint32_t pc = start & kMicroMask & ~7u;
  Branch pending;
  bool end_next = false;
  uint64_t pairs = 0;
  Pipeline pipe(c);
  for (;;) {
    uint32_t lo_w, up_w;
    std::memcpy(&lo_w, u.micro + pc, 4);
    std::memcpy(&up_w, u.micro + pc + 4, 4);
    Pair& p = cache.pairs[pc >> 3];
    if (!p.valid || p.lo_w != lo_w || p.up_w != up_w) decode_pair(p, lo_w, up_w);
    ++pairs;
    pipe.issue(c, p.hz);

    Reg128 before, after;
    if (p.keep_ud) before = c.vf[p.ud];
    if (p.scratch) {
      const Reg128 keep = c.vf[p.scratch];
      p.up_fn(c, p.up_m, pc + 4);
      update_flags(c, c.vf[p.scratch], p.up_dest);
      c.vf[p.scratch] = keep;
    } else if (!p.upper_nop) {
      p.up_fn(c, p.up_m, pc + 4);
      if (p.sets_flags) update_flags(c, p.ud ? c.vf[p.ud] : c.vacc, p.up_dest);
    }
    c.vf[0] = Reg128{};
    c.vf[0].f[3] = 1.0f;
    if (p.keep_ud) after = c.vf[p.ud];
    pipe.upper_done(c, p.hz);

    Branch br;
    if (p.ibit) {
      std::memcpy(&c.vi_reg, &lo_w, 4);
    } else if (p.lower != LowerKind::Nop) {
      if (p.keep_ud) c.vf[p.ud] = before;
      run_lower(c, u, lo_w, pc, br, pipe, p.hz, p.lower == LowerKind::Flags);
      if (p.keep_ud) c.vf[p.ud] = after;
      c.vi[0] = 0;
    }
    pipe.next();

    if (end_next) break;
    if (p.ebit) end_next = true;
    if (pending.taken()) {
      pc = pending.target & kMicroMask;
      pending = {};
    } else {
      pc = (pc + 8) & kMicroMask;
    }
    if (br.taken()) pending = br;
    if (pairs >= kMaxPairs) {
      std::fprintf(stderr, "[vu%d] microprogram at %04x did not end after %llu pairs\n", u.index, start,
                   (unsigned long long)pairs);
      break;
    }
  }
  pipe.drain(c);
  if (end_pc) *end_pc = (pc + 8) & kMicroMask;
  return pairs;
}

}  // namespace ballas::vu
