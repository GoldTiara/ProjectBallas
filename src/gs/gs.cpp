// SPDX-License-Identifier: GPL-3.0-or-later
#include "gs/gs.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace ballas::gs {

namespace {

constexpr uint32_t bits(uint64_t v, int lo, int n) { return uint32_t((v >> lo) & ((1ull << n) - 1)); }

float as_float(uint32_t w) {
  float f;
  std::memcpy(&f, &w, 4);
  return f;
}

int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

bool is_indexed(uint32_t psm) { return psm_indexed(psm); }

}  // namespace

Gs::Gs() = default;

void Gs::sync() {
  if (!backend_) return;
  flush_upload();
  backend_->sync(mem_);
}

bool Gs::take_finish() {
  const bool f = finish_;
  finish_ = false;
  return f;
}

bool Gs::take_signal() {
  const bool s = signal_;
  signal_ = false;
  return s;
}

Gs::Prim Gs::current_prim() const {
  const uint64_t src = bits(prmodecont_, 0, 1) ? prim_ : prmode_;
  Prim p;
  p.type = bits(prim_, 0, 3);
  p.iip = bits(src, 3, 1);
  p.tme = bits(src, 4, 1);
  p.fge = bits(src, 5, 1);
  p.abe = bits(src, 6, 1);
  p.fst = bits(src, 8, 1);
  p.ctxt = int(bits(src, 9, 1));
  return p;
}

void Gs::write(uint8_t reg, uint64_t data) {
  switch (reg) {
    case kPrim: prim_ = data; queued_ = 0; strip_ = 0; return;
    case kRgbaq: rgbaq_ = data; return;
    case kSt: st_ = data; return;
    case kUv: uv_ = data; return;
    case kXyzf2: vertex_kick(data, true, true); return;
    case kXyz2: vertex_kick(data, false, true); return;
    case kXyzf3: vertex_kick(data, true, false); return;
    case kXyz3: vertex_kick(data, false, false); return;
    case kFog: fog_ = data; return;
    case kTex0_1: case kTex0_2: {
      Context& c = ctx_[reg - kTex0_1];
      c.tex0 = data;
      load_clut(data);
      return;
    }
    case kTex2_1: case kTex2_2: {
      // TEX2 updates only the palette fields of TEX0.
      Context& c = ctx_[reg - kTex2_1];
      constexpr uint64_t kMask = (0x3Full << 20) | (~0ull << 37);
      c.tex0 = (c.tex0 & ~kMask) | (data & kMask);
      load_clut(c.tex0);
      return;
    }
    case kClamp_1: case kClamp_2: ctx_[reg - kClamp_1].clamp = data; return;
    case kTex1_1: case kTex1_2: ctx_[reg - kTex1_1].tex1 = data; return;
    case kMiptbp1_1: case kMiptbp1_2: ctx_[reg - kMiptbp1_1].miptbp1 = data; return;
    case kMiptbp2_1: case kMiptbp2_2: ctx_[reg - kMiptbp2_1].miptbp2 = data; return;
    case kXyoffset_1: case kXyoffset_2: ctx_[reg - kXyoffset_1].xyoffset = data; return;
    case kPrmodecont: prmodecont_ = data; return;
    case kPrmode: prmode_ = data; return;
    case kTexclut: texclut_ = data; return;
    case kTexa: texa_ = data; return;
    case kFogcol: fogcol_ = data; return;
    case kScissor_1: case kScissor_2: ctx_[reg - kScissor_1].scissor = data; return;
    case kAlpha_1: case kAlpha_2: ctx_[reg - kAlpha_1].alpha = data; return;
    case kTest_1: case kTest_2: ctx_[reg - kTest_1].test = data; return;
    case kFba_1: case kFba_2: ctx_[reg - kFba_1].fba = data; return;
    case kFrame_1: case kFrame_2: ctx_[reg - kFrame_1].frame = data; return;
    case kZbuf_1: case kZbuf_2: ctx_[reg - kZbuf_1].zbuf = data; return;
    case kDimx: dimx_ = data; return;
    case kDthe: dthe_ = data; return;
    case kColclamp: colclamp_ = data; return;
    case kPabe: pabe_ = data; return;
    case kBitbltbuf: flush_upload(); bitbltbuf_ = data; return;
    case kTrxpos: flush_upload(); trxpos_ = data; return;
    case kTrxreg: flush_upload(); trxreg_ = data; return;
    case kTrxdir:
      switch (bits(data, 0, 2)) {
        case 0: start_transfer(); break;
        case 2: local_to_local(); break;
        case 1: std::fprintf(stderr, "[gs] local->host transfer not supported\n"); break;
        default: xfer_active_ = false; break;
      }
      return;
    case kHwreg: {
      const uint32_t w[2] = {uint32_t(data), uint32_t(data >> 32)};
      transfer_data(w, 2);
      return;
    }
    case kSignal: {
      const uint32_t mask = uint32_t(data >> 32);
      siglblid_ = (siglblid_ & ~uint64_t(mask)) | (data & mask);
      signal_ = true;
      return;
    }
    case kFinish: finish_ = true; return;
    case kLabel: {
      const uint64_t mask = uint64_t(uint32_t(data >> 32)) << 32;
      siglblid_ = (siglblid_ & ~mask) | ((data << 32) & mask);
      return;
    }
    default: return;  // TEXFLUSH, SCANMSK, MIPTBP*: no effect here
  }
}

// ---------------------------------------------------------------------------
// Transfers
// ---------------------------------------------------------------------------

void Gs::flush_upload() {
  if (!backend_ || xfer_pixels_.empty()) return;
  backend_->upload(bitbltbuf_, trxpos_, trxreg_, xfer_first_, xfer_pixels_);
  xfer_first_ += uint32_t(xfer_pixels_.size());
  xfer_pixels_.clear();
}

void Gs::start_transfer() {
  flush_upload();
  xfer_first_ = 0;
  xfer_active_ = true;
  xfer_x_ = 0;
  xfer_y_ = 0;
  xfer_bits_ = 0;
  xfer_nbits_ = 0;
  ++stats_.transfers;
}

void Gs::transfer_data(const uint32_t* words, int n) {
  if (!xfer_active_) return;
  const uint32_t dbp = bits(bitbltbuf_, 32, 14), dbw = bits(bitbltbuf_, 48, 6);
  const uint32_t dpsm = bits(bitbltbuf_, 56, 6);
  const uint32_t dsax = bits(trxpos_, 32, 11), dsay = bits(trxpos_, 48, 11);
  const uint32_t rrw = bits(trxreg_, 0, 12), rrh = bits(trxreg_, 32, 12);
  if (!rrw || !rrh) {
    xfer_active_ = false;
    return;
  }
  int bpp = psm_bits(dpsm);
  if (dpsm == kPsmCt24 || dpsm == kPsmZ24) bpp = 24;
  else if (dpsm == kPsmT8H) bpp = 8;
  else if (dpsm == kPsmT4HL || dpsm == kPsmT4HH) bpp = 4;
  const uint64_t mask = bpp == 32 ? 0xFFFFFFFFull : (1ull << bpp) - 1;

  if (backend_) xfer_pixels_.reserve(xfer_pixels_.size() + size_t(n) * 32 / size_t(bpp));
  if (backend_ && xfer_nbits_ == 0 && 32 % bpp == 0) {
    // The backend takes the pixels in order: only the end of the rectangle
    // matters, and whole words split into whole pixels.
    const uint64_t total = uint64_t(rrw) * rrh;
    uint64_t done = uint64_t(xfer_y_) * rrw + xfer_x_;
    const int per = 32 / bpp;
    for (int i = 0; i < n && done < total; ++i) {
      uint32_t v = words[i];
      if (bpp == 32) {
        xfer_pixels_.push_back(v);
        ++done;
        continue;
      }
      for (int k = 0; k < per && done < total; ++k, ++done) {
        xfer_pixels_.push_back(v & uint32_t(mask));
        v >>= bpp;
      }
    }
    xfer_x_ = uint32_t(done % rrw);
    xfer_y_ = uint32_t(done / rrw);
    if (done == total) {
      xfer_active_ = false;
      flush_upload();
    }
    return;
  }
  for (int i = 0; i < n && xfer_active_; ++i) {
    xfer_bits_ |= uint64_t(words[i]) << xfer_nbits_;
    xfer_nbits_ += 32;
    while (xfer_nbits_ >= bpp && xfer_active_) {
      const uint32_t v = uint32_t(xfer_bits_ & mask);
      xfer_bits_ >>= bpp;
      xfer_nbits_ -= bpp;
      if (backend_) xfer_pixels_.push_back(v);
      else {
        mem_.write(dpsm, dbp, dbw, (dsax + xfer_x_) & 2047, (dsay + xfer_y_) & 2047, v);
        ++mem_gen_;
      }
      if (++xfer_x_ == rrw) {
        xfer_x_ = 0;
        if (++xfer_y_ == rrh) xfer_active_ = false;
      }
    }
  }
  if (!xfer_active_) flush_upload();
}

void Gs::inject(int ctx, const Layer& layer) {
  const Context& c = ctx_[ctx & 1];
  // Scissor bounds are inclusive; the layer covers the frame from (0, 0).
  const uint32_t w = bits(c.scissor, 16, 11) + 1, h = bits(c.scissor, 48, 11) + 1;
  if (!layer.width || !layer.height) return;
  if (backend_) {
    flush_upload();
    backend_->inject(c.frame, c.zbuf, w, h, layer);
    return;
  }
  if (!layer.rgba || !layer.depth) return;  // a device buffer needs a GPU backend
  const uint32_t fbp = bits(c.frame, 0, 9) * 32, fbw = bits(c.frame, 16, 6), fpsm = bits(c.frame, 24, 6);
  const uint32_t zbp = bits(c.zbuf, 0, 9) * 32, zpsm = bits(c.zbuf, 24, 4) | 0x30;
  const bool f32 = fpsm == kPsmCt32 || fpsm == kPsmCt24, z32 = zpsm == kPsmZ32 || zpsm == kPsmZ24;
  if (!f32 || !z32) return;
  const uint32_t zmax = zpsm == kPsmZ24 ? 0xFFFFFFu : 0xFFFFFFFFu;
  Memory& m = mem();
  // One sample per GS pixel: the layer pixel under its centre.
  for (uint32_t y = 0; y < h; ++y) {
    const uint32_t ly = std::min(uint32_t((uint64_t(2 * y + 1) * layer.height) / (2 * h)), layer.height - 1);
    for (uint32_t x = 0; x < w; ++x) {
      const uint32_t lx = std::min(uint32_t((uint64_t(2 * x + 1) * layer.width) / (2 * w)), layer.width - 1);
      const size_t i = size_t(ly) * layer.width + lx;
      const uint32_t z = std::min(layer.depth[i], zmax);
      if (!z || z < m.read(zpsm, zbp, fbw, x, y)) continue;
      m.write(fpsm, fbp, fbw, x, y, (layer.rgba[i] & 0xFFFFFFu) | 0x80000000u);
      m.write(zpsm, zbp, fbw, x, y, z);
    }
  }
}

void Gs::local_to_local() {
  const uint32_t sbp = bits(bitbltbuf_, 0, 14), sbw = bits(bitbltbuf_, 16, 6);
  const uint32_t spsm = bits(bitbltbuf_, 24, 6);
  const uint32_t dbp = bits(bitbltbuf_, 32, 14), dbw = bits(bitbltbuf_, 48, 6);
  const uint32_t dpsm = bits(bitbltbuf_, 56, 6);
  const uint32_t ssax = bits(trxpos_, 0, 11), ssay = bits(trxpos_, 16, 11);
  const uint32_t dsax = bits(trxpos_, 32, 11), dsay = bits(trxpos_, 48, 11);
  const uint32_t rrw = bits(trxreg_, 0, 12), rrh = bits(trxreg_, 32, 12);
  ++stats_.transfers;
  if (backend_) {
    flush_upload();
    backend_->copy_local(bitbltbuf_, trxpos_, trxreg_);
    return;
  }
  // Copy through a temporary so overlapping rectangles behave.
  std::vector<uint32_t> tmp(size_t(rrw) * rrh);
  for (uint32_t y = 0; y < rrh; ++y)
    for (uint32_t x = 0; x < rrw; ++x)
      tmp[y * rrw + x] = mem_.read(spsm, sbp, sbw, (ssax + x) & 2047, (ssay + y) & 2047);
  for (uint32_t y = 0; y < rrh; ++y)
    for (uint32_t x = 0; x < rrw; ++x)
      mem_.write(dpsm, dbp, dbw, (dsax + x) & 2047, (dsay + y) & 2047, tmp[y * rrw + x]);
  ++mem_gen_;
}

// ---------------------------------------------------------------------------
// CLUT
// ---------------------------------------------------------------------------

void Gs::load_clut(uint64_t tex0) {
  const uint32_t psm = bits(tex0, 20, 6);
  const uint32_t cld = bits(tex0, 61, 3);
  if (!is_indexed(psm) || cld == 0) return;
  const uint32_t cbp = bits(tex0, 37, 14), cpsm = bits(tex0, 51, 4), csm = bits(tex0, 55, 1);
  const uint32_t csa = bits(tex0, 56, 5);
  static uint32_t cbp0 = ~0u, cbp1 = ~0u;
  switch (cld) {
    case 2: cbp0 = cbp; break;
    case 3: cbp1 = cbp; break;
    case 4: if (cbp == cbp0) return; cbp0 = cbp; break;
    case 5: if (cbp == cbp1) return; cbp1 = cbp; break;
    default: break;
  }
  if (backend_) {
    flush_upload();
    backend_->load_clut(tex0, texclut_);
    return;
  }
  const bool t8 = psm == kPsmT8 || psm == kPsmT8H;
  const uint32_t count = t8 ? 256 : 16;
  const bool ct32 = cpsm == kPsmCt32 || cpsm == kPsmCt24;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t x, y, bw = 1;
    if (csm) {  // CSM2: entries in a row of a CT16 buffer
      x = bits(texclut_, 6, 6) * 16 + i;
      y = bits(texclut_, 12, 10);
      bw = bits(texclut_, 0, 6);
    } else {
      clut_csm1_position(t8, i, x, y);
    }
    const uint32_t v = mem_.read(csm ? kPsmCt16 : cpsm, cbp, bw, x, y);
    if (ct32) {
      const uint32_t k = t8 ? i : ((csa & 15) * 16 + i);
      clut_[k & 255] = uint16_t(v);
      clut_[(k & 255) + 256] = uint16_t(v >> 16);
    } else {
      const uint32_t k = t8 ? i : (csa * 16 + i);
      clut_[k & 511] = uint16_t(v);
    }
  }
}

// ---------------------------------------------------------------------------
// Texturing
// ---------------------------------------------------------------------------

// Returns the texel as A8B8G8R8 with alpha already expanded (0x80 = 1.0).
uint32_t Gs::texel(const Context& c, uint32_t tbp, uint32_t tbw, int u, int v) {
  const uint64_t t0 = c.tex0;
  const uint32_t psm = bits(t0, 20, 6);
  const uint32_t cpsm = bits(t0, 51, 4), csa = bits(t0, 56, 5);
  const uint32_t ta0 = bits(texa_, 0, 8), ta1 = bits(texa_, 32, 8);
  const bool aem = bits(texa_, 15, 1);

  auto from16 = [&](uint32_t p) {
    const uint32_t r = (p & 31) << 3, g = ((p >> 5) & 31) << 3, b = ((p >> 10) & 31) << 3;
    uint32_t a;
    if (p & 0x8000) a = ta1;
    else a = (aem && !(p & 0x7FFF)) ? 0 : ta0;
    return r | (g << 8) | (b << 16) | (a << 24);
  };

  const uint32_t raw = tex_mem_->read(psm, tbp, tbw, uint32_t(u), uint32_t(v));
  // Depth formats read as textures hold colours like their CT counterparts
  // (Z32/Z24/Z16/Z16S -> CT32/CT24/CT16/CT16S); only the swizzle differs.
  switch (psm >= kPsmZ32 ? psm & ~0x30u : psm) {
    case kPsmCt32: return raw;
    case kPsmCt24: {
      const uint32_t a = (aem && !(raw & 0xFFFFFF)) ? 0 : ta0;
      return (raw & 0xFFFFFF) | (a << 24);
    }
    case kPsmCt16: case kPsmCt16S: return from16(raw);
    default: break;
  }
  // Indexed formats.
  const bool t8 = psm == kPsmT8 || psm == kPsmT8H;
  if (cpsm == kPsmCt32 || cpsm == kPsmCt24) {
    const uint32_t k = (t8 ? raw : (csa & 15) * 16 + raw) & 255;
    return uint32_t(clut_[k]) | (uint32_t(clut_[k + 256]) << 16);
  }
  const uint32_t k = (t8 ? raw : csa * 16 + raw) & 511;
  return from16(clut_[k]);
}

// Base pointer and width of mip level `level` (0..6), from TEX0 and MIPTBP1/2.
static void mip_base(uint64_t tex0, uint64_t miptbp1, uint64_t miptbp2, int level, uint32_t& tbp, uint32_t& tbw) {
  if (level == 0) {
    tbp = bits(tex0, 0, 14);
    tbw = bits(tex0, 14, 6);
    return;
  }
  const uint64_t m = level <= 3 ? miptbp1 : miptbp2;
  const int k = (level - 1) % 3;
  tbp = bits(m, 20 * k, 14);
  tbw = bits(m, 20 * k + 14, 6);
}

uint32_t Gs::filtered(const Context& c, int level, float uf, float vf, bool linear) {
  const int tw = int(std::min<uint32_t>(bits(c.tex0, 26, 4), 10)), th = int(std::min<uint32_t>(bits(c.tex0, 30, 4), 10));
  const int w = 1 << std::max(tw - level, 0), h = 1 << std::max(th - level, 0);
  uint32_t tbp, tbw;
  mip_base(c.tex0, c.miptbp1, c.miptbp2, level, tbp, tbw);
  const uint32_t wms = bits(c.clamp, 0, 2), wmt = bits(c.clamp, 2, 2);
  uint32_t minu = bits(c.clamp, 4, 10), maxu = bits(c.clamp, 14, 10), minv = bits(c.clamp, 24, 10), maxv = bits(c.clamp, 34, 10);
  if (wms == 2) minu >>= level, maxu >>= level;
  if (wmt == 2) minv >>= level, maxv >>= level;
  auto wrap = [](int x, int size, uint32_t mode, uint32_t mn, uint32_t mx) {
    switch (mode) {
      case 0: return x & (size - 1);
      case 1: return std::clamp(x, 0, size - 1);
      case 2: return std::clamp(x, int(mn), int(mx));
      default: return int((uint32_t(x) & mn) | mx);
    }
  };
  auto fetch = [&](int u, int v) {
    u = wrap(u, w, wms, minu, maxu);
    v = wrap(v, h, wmt, minv, maxv);
    return texel(c, tbp, tbw, u & 2047, v & 2047);
  };
  if (!linear) return fetch(int(std::floor(uf)), int(std::floor(vf)));
  // Bilinear with 4-bit weights, texel centres at +0.5.
  const int ui = int(std::floor(uf * 16.0f)) - 8, vi = int(std::floor(vf * 16.0f)) - 8;
  const int u0 = ui >> 4, v0 = vi >> 4, fu = ui & 15, fv = vi & 15;
  const uint32_t t00 = fetch(u0, v0), t10 = fetch(u0 + 1, v0), t01 = fetch(u0, v0 + 1), t11 = fetch(u0 + 1, v0 + 1);
  uint32_t out = 0;
  for (int sh = 0; sh < 32; sh += 8) {
    const int a0 = int((t00 >> sh) & 0xFF), a1 = int((t10 >> sh) & 0xFF), b0 = int((t01 >> sh) & 0xFF), b1 = int((t11 >> sh) & 0xFF);
    const int top = a0 * (16 - fu) + a1 * fu, bot = b0 * (16 - fu) + b1 * fu;
    out |= uint32_t((top * (16 - fv) + bot * fv) >> 8) << sh;
  }
  return out;
}

void Gs::sample(const Context& c, const Prim& p, const Fragment& f, int& r, int& g, int& b, int& a) {
  const uint32_t tw = std::min<uint32_t>(bits(c.tex0, 26, 4), 10), th = std::min<uint32_t>(bits(c.tex0, 30, 4), 10);
  const int w = 1 << tw, h = 1 << th;
  float uf, vf;
  if (p.fst) {
    uf = f.u;
    vf = f.v;
  } else {
    const float q = f.q != 0 ? f.q : 1e-30f;
    uf = f.s / q * float(w);
    vf = f.t / q * float(h);
  }
  // Level of detail (TEX1): LOD = K, or (log2(1/|Q|) << L) + K.
  const uint64_t t1 = c.tex1;
  const int mxl = int(std::min<uint32_t>(bits(t1, 2, 3), 6));
  const float k = float(int32_t(uint32_t(bits(t1, 32, 12)) << 20) >> 20) / 16.0f;
  float lod = k;
  if (!bits(t1, 0, 1)) {
    const float q = p.fst ? 1.0f : std::fabs(f.q);
    lod = (q > 0 ? -std::log2(q) : 64.0f) * float(1 << bits(t1, 19, 2)) + k;
  }
  // Magnification (LOD < 0) uses MMAG; minification uses MMIN: 0/1 nearest or
  // linear on level 0, 2-5 mipmapped (nearest or linear within a level,
  // nearest level or a blend of two).
  const uint32_t mmin = bits(t1, 6, 3);
  uint32_t t;
  if (lod < 0) {
    t = filtered(c, 0, uf, vf, bits(t1, 5, 1));
  } else if (mmin < 2 || mmin > 5) {
    t = filtered(c, 0, uf, vf, mmin == 1);
  } else {
    const bool lin = mmin >= 4;
    lod = std::min(lod, float(mxl));
    if (mmin == 2 || mmin == 4) {
      const int l = std::min(int(std::floor(lod + 0.5f)), mxl);
      t = filtered(c, l, std::ldexp(uf, -l), std::ldexp(vf, -l), lin);
    } else {
      const int l = int(std::floor(lod));
      const int fl = int((lod - float(l)) * 16.0f);
      const uint32_t c0 = filtered(c, l, std::ldexp(uf, -l), std::ldexp(vf, -l), lin);
      const uint32_t c1 = l < mxl ? filtered(c, l + 1, std::ldexp(uf, -l - 1), std::ldexp(vf, -l - 1), lin) : c0;
      t = 0;
      for (int sh = 0; sh < 32; sh += 8)
        t |= uint32_t((int((c0 >> sh) & 0xFF) * (16 - fl) + int((c1 >> sh) & 0xFF) * fl) >> 4) << sh;
    }
  }
  const int tr = t & 0xFF, tg = (t >> 8) & 0xFF, tb = (t >> 16) & 0xFF, ta = t >> 24;
  const bool tcc = bits(c.tex0, 34, 1);
  switch (bits(c.tex0, 35, 2)) {
    case 0:  // MODULATE
      r = clamp255((tr * r) >> 7);
      g = clamp255((tg * g) >> 7);
      b = clamp255((tb * b) >> 7);
      if (tcc) a = clamp255((ta * a) >> 7);
      break;
    case 1:  // DECAL
      r = tr; g = tg; b = tb;
      if (tcc) a = ta;
      break;
    case 2:  // HIGHLIGHT
      r = clamp255(((tr * r) >> 7) + a);
      g = clamp255(((tg * g) >> 7) + a);
      b = clamp255(((tb * b) >> 7) + a);
      if (tcc) a = clamp255(ta + a);
      break;
    default:  // HIGHLIGHT2
      r = clamp255(((tr * r) >> 7) + a);
      g = clamp255(((tg * g) >> 7) + a);
      b = clamp255(((tb * b) >> 7) + a);
      if (tcc) a = ta;
      break;
  }
}

// ---------------------------------------------------------------------------
// Pixel pipeline
// ---------------------------------------------------------------------------

void Gs::shade(const Prim& p, const Context& c, Fragment& f) {
  // Scissor.
  if (f.x < int(bits(c.scissor, 0, 11)) || f.x > int(bits(c.scissor, 16, 11)) ||
      f.y < int(bits(c.scissor, 32, 11)) || f.y > int(bits(c.scissor, 48, 11)))
    return;
  if (f.x < 0 || f.y < 0 || f.x >= 2048 || f.y >= 2048) return;

  int r = f.r, g = f.g, b = f.b, a = f.a;
  if (p.tme) sample(c, p, f, r, g, b, a);
  if (p.fge) {
    const int fc = f.fog;
    r = (fc * r + (255 - fc) * int(bits(fogcol_, 0, 8))) >> 8;
    g = (fc * g + (255 - fc) * int(bits(fogcol_, 8, 8))) >> 8;
    b = (fc * b + (255 - fc) * int(bits(fogcol_, 16, 8))) >> 8;
  }

  const uint32_t fbp = bits(c.frame, 0, 9) * 32, fbw = bits(c.frame, 16, 6);
  const uint32_t fpsm = bits(c.frame, 24, 6);
  const uint32_t fcls = fpsm >= kPsmZ32 ? fpsm & ~0x30u : fpsm;  // a depth format holds colour like CT
  uint32_t fbmsk = uint32_t(c.frame >> 32);
  const uint32_t zbp = bits(c.zbuf, 0, 9) * 32, zpsm = bits(c.zbuf, 24, 4) | 0x30;
  bool zmsk = bits(c.zbuf, 32, 1);
  bool write_fb = true;
  bool alpha_only_rgb = false;

  // Alpha test.
  if (bits(c.test, 0, 1)) {
    const int aref = int(bits(c.test, 4, 8));
    bool pass;
    switch (bits(c.test, 1, 3)) {
      case 0: pass = false; break;
      case 1: pass = true; break;
      case 2: pass = a < aref; break;
      case 3: pass = a <= aref; break;
      case 4: pass = a == aref; break;
      case 5: pass = a >= aref; break;
      case 6: pass = a > aref; break;
      default: pass = a != aref; break;
    }
    if (!pass) {
      switch (bits(c.test, 12, 2)) {
        case 0: return;                                  // KEEP
        case 1: zmsk = true; break;                      // FB_ONLY
        case 2: write_fb = false; break;                 // ZB_ONLY
        default: zmsk = true; alpha_only_rgb = true; break;  // RGB_ONLY
      }
    }
  }

  // Destination colour (needed by DATE and blending).
  const uint32_t dst = mem_.read(fpsm, fbp, fbw, uint32_t(f.x), uint32_t(f.y));
  int dr, dg, db, da;
  if (fcls == kPsmCt16 || fcls == kPsmCt16S) {
    dr = int((dst & 31) << 3);
    dg = int(((dst >> 5) & 31) << 3);
    db = int(((dst >> 10) & 31) << 3);
    da = (dst & 0x8000) ? 0x80 : 0;
  } else {
    dr = int(dst & 0xFF);
    dg = int((dst >> 8) & 0xFF);
    db = int((dst >> 16) & 0xFF);
    da = fcls == kPsmCt24 ? 0x80 : int(dst >> 24);
  }

  // Destination alpha test.
  if (bits(c.test, 14, 1) && fcls != kPsmCt24) {
    const bool msb = da & 0x80;
    if (msb != bool(bits(c.test, 15, 1))) return;
  }

  // Depth test.
  const uint32_t zmax = zpsm == kPsmZ32 ? 0xFFFFFFFFu : zpsm == kPsmZ24 ? 0xFFFFFFu : 0xFFFFu;
  const uint32_t z = std::min(f.z, zmax);
  if (bits(c.test, 16, 1)) {
    const uint32_t zd = mem_.read(zpsm, zbp, fbw, uint32_t(f.x), uint32_t(f.y));
    switch (bits(c.test, 17, 2)) {
      case 0: return;
      case 1: break;
      case 2: if (z < zd) return; break;
      default: if (z <= zd) return; break;
    }
  }

  // Blending.
  if (p.abe && (!bits(pabe_, 0, 1) || (a & 0x80))) {
    const int sel_a = int(bits(c.alpha, 0, 2)), sel_b = int(bits(c.alpha, 2, 2));
    const int sel_c = int(bits(c.alpha, 4, 2)), sel_d = int(bits(c.alpha, 6, 2));
    const int fix = int(bits(c.alpha, 32, 8));
    const int cs[3] = {r, g, b}, cd[3] = {dr, dg, db};
    const int ca = sel_c == 0 ? a : sel_c == 1 ? da : fix;
    int out[3];
    for (int i = 0; i < 3; ++i) {
      const int va = sel_a == 0 ? cs[i] : sel_a == 1 ? cd[i] : 0;
      const int vb = sel_b == 0 ? cs[i] : sel_b == 1 ? cd[i] : 0;
      const int vd = sel_d == 0 ? cs[i] : sel_d == 1 ? cd[i] : 0;
      out[i] = (((va - vb) * ca) >> 7) + vd;
    }
    r = out[0]; g = out[1]; b = out[2];
  }
  if (bits(dthe_, 0, 1) && (fcls == kPsmCt16 || fcls == kPsmCt16S)) {
    // DIMX: a 4x4 matrix of signed 3-bit offsets, row y & 3, column x & 3.
    const int d = int(int32_t(uint32_t(bits(dimx_, (f.y & 3) * 16 + (f.x & 3) * 4, 3)) << 29) >> 29);
    r += d; g += d; b += d;
  }
  if (bits(colclamp_, 0, 1)) {
    r = clamp255(r); g = clamp255(g); b = clamp255(b);
  } else {
    r &= 0xFF; g &= 0xFF; b &= 0xFF;
  }
  if (bits(c.fba, 0, 1)) a |= 0x80;

  if (alpha_only_rgb) fbmsk |= 0xFF000000u;
  if (write_fb) {
    uint32_t out;
    if (fcls == kPsmCt16 || fcls == kPsmCt16S) {
      out = uint32_t((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10) | ((a & 0x80) ? 0x8000 : 0));
      const uint32_t m = ((fbmsk >> 3) & 0x1F) | (((fbmsk >> 11) & 0x1F) << 5) |
                         (((fbmsk >> 19) & 0x1F) << 10) | ((fbmsk >> 31) << 15);
      out = (dst & m) | (out & ~m);
    } else {
      out = uint32_t(r | (g << 8) | (b << 16) | ((a & 0xFF) << 24));
      out = (dst & fbmsk) | (out & ~fbmsk);
    }
    mem_.write(fpsm, fbp, fbw, uint32_t(f.x), uint32_t(f.y), out);
  }
  if (!zmsk) mem_.write(zpsm, zbp, fbw, uint32_t(f.x), uint32_t(f.y), z);
  ++stats_.pixels;
  ++mem_gen_;
}

// ---------------------------------------------------------------------------
// Primitives
// ---------------------------------------------------------------------------

// Whether a primitive reaching row maxy - 1 samples blocks of its own frame
// or depth buffer (the same conservative test as the Vulkan renderer).
bool Gs::reads_own_target(const Context& c, int maxy) const {
  const uint32_t h = uint32_t(std::clamp(maxy, 0, int(bits(c.scissor, 48, 11)) + 1));
  const uint32_t fbw = bits(c.frame, 16, 6);
  BlockRange target = buffer_blocks(bits(c.frame, 0, 9) * 32, fbw, bits(c.frame, 24, 6), 0, h);
  if (bits(c.test, 16, 1) || !bits(c.zbuf, 32, 1))
    target.add(buffer_blocks(bits(c.zbuf, 0, 9) * 32, fbw, bits(c.zbuf, 24, 4) | 0x30, 0, h));
  const BlockRange tex = buffer_blocks(bits(c.tex0, 0, 14), bits(c.tex0, 14, 6), bits(c.tex0, 20, 6),
                                       1u << std::min<uint32_t>(bits(c.tex0, 26, 4), 10),
                                       1u << std::min<uint32_t>(bits(c.tex0, 30, 4), 10));
  return target.overlaps(tex);
}

void Gs::vertex_kick(uint64_t data, bool fog, bool draw) {
  const Prim p = current_prim();
  const Context& c = ctx_[p.ctxt];
  Vertex v;
  v.x = int32_t(bits(data, 0, 16)) - int32_t(bits(c.xyoffset, 0, 16));
  v.y = int32_t(bits(data, 16, 16)) - int32_t(bits(c.xyoffset, 32, 16));
  v.z = fog ? bits(data, 32, 24) : uint32_t(data >> 32);
  v.f = uint8_t(fog ? bits(data, 56, 8) : bits(fog_, 56, 8));
  v.r = uint8_t(bits(rgbaq_, 0, 8));
  v.g = uint8_t(bits(rgbaq_, 8, 8));
  v.b = uint8_t(bits(rgbaq_, 16, 8));
  v.a = uint8_t(bits(rgbaq_, 24, 8));
  v.q = as_float(uint32_t(rgbaq_ >> 32));
  v.s = as_float(uint32_t(st_));
  v.t = as_float(uint32_t(st_ >> 32));
  v.u = bits(uv_, 0, 14);
  v.v = bits(uv_, 16, 14);

  static constexpr int kNeeded[8] = {1, 2, 2, 3, 3, 3, 2, 0};
  const int needed = kNeeded[p.type];
  if (!needed) return;
  queue_[queued_++] = v;
  if (queued_ < needed) return;

  if (draw) {
    ++stats_.prims;
    flush_upload();
    if (!backend_ && p.tme) {
      int maxy = 0;
      for (int i = 0; i < needed; ++i) maxy = std::max(maxy, (queue_[i].y >> 4) + 1);
      if (reads_own_target(c, maxy)) {
        if (!snapshot_) snapshot_ = std::make_unique<Memory>();
        if (snapshot_gen_ != mem_gen_) {
          std::memcpy(snapshot_->data(), mem_.data(), Memory::kSize);
          snapshot_gen_ = mem_gen_;
        }
        tex_mem_ = snapshot_.get();
      }
    }
    switch (p.type) {
      case 0: draw_point(queue_[0]); break;
      case 1: case 2: draw_line(queue_[0], queue_[1]); break;
      case 3: case 4: case 5: draw_triangle(queue_[0], queue_[1], queue_[2]); break;
      case 6: draw_sprite(queue_[0], queue_[1]); break;
      default: break;
    }
    tex_mem_ = &mem_;
  }
  switch (p.type) {
    case 2: queue_[0] = queue_[1]; queued_ = 1; break;                           // line strip
    case 4: queue_[0] = queue_[1]; queue_[1] = queue_[2]; queued_ = 2; break;   // triangle strip
    case 5: queue_[1] = queue_[2]; queued_ = 2; break;                           // triangle fan
    default: queued_ = 0; break;
  }
}

DrawVertex Gs::draw_vertex(const Vertex& v) {
  DrawVertex d;
  d.x = v.x;
  d.y = v.y;
  d.z = v.z;
  d.rgba = uint32_t(v.r) | (uint32_t(v.g) << 8) | (uint32_t(v.b) << 16) | (uint32_t(v.a) << 24);
  d.s = v.s;
  d.t = v.t;
  d.q = v.q;
  d.u = float(v.u) / 16.0f;
  d.v = float(v.v) / 16.0f;
  d.fog = v.f;
  return d;
}

DrawState Gs::draw_state(const Prim& p) const {
  const Context& c = ctx_[p.ctxt];
  DrawState s;
  s.frame = c.frame;
  s.zbuf = c.zbuf;
  s.test = c.test;
  s.alpha = c.alpha;
  s.tex0 = c.tex0;
  s.clamp = c.clamp;
  s.fba = c.fba;
  s.scissor = c.scissor;
  s.texa = texa_;
  s.fogcol = fogcol_;
  s.colclamp = colclamp_;
  s.pabe = pabe_;
  s.tex1 = c.tex1;
  s.miptbp1 = c.miptbp1;
  s.miptbp2 = c.miptbp2;
  s.dimx = dimx_;
  s.flags = (p.iip ? kFlagIip : 0) | (p.tme ? kFlagTme : 0) | (p.fge ? kFlagFge : 0) |
            (p.abe ? kFlagAbe : 0) | (p.fst ? kFlagFst : 0) | (bits(dthe_, 0, 1) ? kFlagDthe : 0);
  return s;
}

void Gs::emit(const Prim& p, DrawPrim& d, bool clip_to_scissor) {
  const Context& c = ctx_[p.ctxt];
  if (clip_to_scissor) {
    d.minx = std::max(d.minx, int(bits(c.scissor, 0, 11)));
    d.maxx = std::min(d.maxx, int(bits(c.scissor, 16, 11)));
    d.miny = std::max(d.miny, int(bits(c.scissor, 32, 11)));
    d.maxy = std::min(d.maxy, int(bits(c.scissor, 48, 11)));
  }
  d.minx = std::max(d.minx, 0);
  d.miny = std::max(d.miny, 0);
  d.maxx = std::min(d.maxx, 2047);
  d.maxy = std::min(d.maxy, 2047);
  if (d.minx > d.maxx || d.miny > d.maxy) return;
  backend_->draw(draw_state(p), d);
}

void Gs::draw_point(const Vertex& v) {
  const Prim p = current_prim();
  if (backend_) {
    DrawPrim d;
    d.type = DrawPrim::kPoint;
    d.v[0] = draw_vertex(v);
    d.minx = d.maxx = (v.x + 8) >> 4;
    d.miny = d.maxy = (v.y + 8) >> 4;
    emit(p, d);
    return;
  }
  Fragment f{(v.x + 8) >> 4, (v.y + 8) >> 4, v.z, v.r, v.g, v.b, v.a, v.s, v.t, v.q,
             float(v.u) / 16.0f, float(v.v) / 16.0f, v.f};
  shade(p, ctx_[p.ctxt], f);
}

void Gs::draw_line(const Vertex& a, const Vertex& b) {
  const Prim p = current_prim();
  const Context& c = ctx_[p.ctxt];
  const float x0 = a.x / 16.0f, y0 = a.y / 16.0f, x1 = b.x / 16.0f, y1 = b.y / 16.0f;
  const int steps = std::max(1, int(std::ceil(std::max(std::fabs(x1 - x0), std::fabs(y1 - y0)))));
  for (int i = 0; i < steps; ++i) {
    const float t = float(i) / float(steps);
    auto lerp = [t](float u, float v) { return u + (v - u) * t; };
    const Vertex& col = p.iip ? a : b;
    Fragment f;
    f.x = int(std::lround(lerp(x0, x1)));
    f.y = int(std::lround(lerp(y0, y1)));
    f.z = uint32_t(double(a.z) + (double(b.z) - double(a.z)) * t);
    f.r = p.iip ? int(lerp(a.r, b.r)) : col.r;
    f.g = p.iip ? int(lerp(a.g, b.g)) : col.g;
    f.b = p.iip ? int(lerp(a.b, b.b)) : col.b;
    f.a = p.iip ? int(lerp(a.a, b.a)) : col.a;
    f.s = lerp(a.s, b.s);
    f.t = lerp(a.t, b.t);
    f.q = lerp(a.q, b.q);
    f.u = lerp(a.u, b.u) / 16.0f;
    f.v = lerp(a.v, b.v) / 16.0f;
    f.fog = int(lerp(a.f, b.f));
    if (backend_) {  // one point per visited pixel
      DrawPrim d;
      d.type = DrawPrim::kPoint;
      DrawVertex& dv = d.v[0];
      dv.z = f.z;
      dv.rgba = uint32_t(f.r & 0xFF) | (uint32_t(f.g & 0xFF) << 8) | (uint32_t(f.b & 0xFF) << 16) |
                (uint32_t(f.a & 0xFF) << 24);
      dv.s = f.s; dv.t = f.t; dv.q = f.q;
      dv.u = f.u; dv.v = f.v;
      dv.fog = uint32_t(f.fog & 0xFF);
      d.minx = d.maxx = f.x;
      d.miny = d.maxy = f.y;
      emit(p, d);
      continue;
    }
    shade(p, c, f);
  }
}

void Gs::draw_triangle(const Vertex& v0, const Vertex& v1, const Vertex& v2) {
  const Prim p = current_prim();
  const Context& c = ctx_[p.ctxt];
  const Vertex* vs[3] = {&v0, &v1, &v2};
  int64_t area = int64_t(v1.x - v0.x) * (v2.y - v0.y) - int64_t(v1.y - v0.y) * (v2.x - v0.x);
  if (area == 0) return;
  if (area < 0) {
    std::swap(vs[1], vs[2]);
    area = -area;
  }
  const Vertex& a = *vs[0];
  const Vertex& b = *vs[1];
  const Vertex& d = *vs[2];

  const int sx0 = int(bits(c.scissor, 0, 11)), sx1 = int(bits(c.scissor, 16, 11));
  const int sy0 = int(bits(c.scissor, 32, 11)), sy1 = int(bits(c.scissor, 48, 11));
  int minx = std::max((std::min({a.x, b.x, d.x}) + 15) >> 4, sx0);
  int maxx = std::min((std::max({a.x, b.x, d.x}) - 1) >> 4, sx1);
  int miny = std::max((std::min({a.y, b.y, d.y}) + 15) >> 4, sy0);
  int maxy = std::min((std::max({a.y, b.y, d.y}) - 1) >> 4, sy1);
  if (minx > maxx || miny > maxy) return;

  // Edge functions in 12.4; top-left rule via a bias on the other edges.
  auto edge = [](const Vertex& p0, const Vertex& p1, int64_t px, int64_t py) {
    return int64_t(p1.x - p0.x) * (py - p0.y) - int64_t(p1.y - p0.y) * (px - p0.x);
  };
  auto top_left = [](const Vertex& p0, const Vertex& p1) {
    const int dy = p1.y - p0.y, dx = p1.x - p0.x;
    return dy < 0 || (dy == 0 && dx > 0);
  };
  const int64_t bias0 = top_left(b, d) ? 0 : -1;
  const int64_t bias1 = top_left(d, a) ? 0 : -1;
  const int64_t bias2 = top_left(a, b) ? 0 : -1;
  const double inv = 1.0 / double(area);
  const Vertex& flat = v2;  // flat shading takes the last vertex's colour

  if (backend_) {
    DrawPrim dp;
    dp.type = DrawPrim::kTriangle;
    dp.v[0] = draw_vertex(a);
    dp.v[1] = draw_vertex(b);
    dp.v[2] = draw_vertex(d);
    if (!p.iip) {
      const uint32_t rgba = draw_vertex(flat).rgba;
      dp.v[0].rgba = dp.v[1].rgba = dp.v[2].rgba = rgba;
    }
    dp.area = area;
    dp.bias = (bias0 ? 1u : 0u) | (bias1 ? 2u : 0u) | (bias2 ? 4u : 0u);
    dp.minx = minx; dp.maxx = maxx;
    dp.miny = miny; dp.maxy = maxy;
    emit(p, dp, false);
    return;
  }

  for (int y = miny; y <= maxy; ++y) {
    for (int x = minx; x <= maxx; ++x) {
      const int64_t px = int64_t(x) * 16, py = int64_t(y) * 16;
      const int64_t w0 = edge(b, d, px, py), w1 = edge(d, a, px, py), w2 = edge(a, b, px, py);
      if (w0 + bias0 < 0 || w1 + bias1 < 0 || w2 + bias2 < 0) continue;
      const double l0 = double(w0) * inv, l1 = double(w1) * inv, l2 = double(w2) * inv;
      auto mix = [&](double p0, double p1, double p2) { return p0 * l0 + p1 * l1 + p2 * l2; };
      Fragment f;
      f.x = x;
      f.y = y;
      // Exact where depth is constant (the radar masks with z = 0xFFFFFF
      // against map tiles at 0xFFFFFE), so allow for rounding error.
      f.z = a.z == b.z && a.z == d.z ? a.z : uint32_t(std::clamp(mix(a.z, b.z, d.z) + 1.0 / 1024.0, 0.0, 4294967295.0));
      if (p.iip) {
        f.r = int(mix(a.r, b.r, d.r));
        f.g = int(mix(a.g, b.g, d.g));
        f.b = int(mix(a.b, b.b, d.b));
        f.a = int(mix(a.a, b.a, d.a));
      } else {
        f.r = flat.r; f.g = flat.g; f.b = flat.b; f.a = flat.a;
      }
      f.s = float(mix(a.s, b.s, d.s));
      f.t = float(mix(a.t, b.t, d.t));
      f.q = float(mix(a.q, b.q, d.q));
      f.u = float(mix(a.u, b.u, d.u)) / 16.0f;
      f.v = float(mix(a.v, b.v, d.v)) / 16.0f;
      f.fog = int(mix(a.f, b.f, d.f));
      shade(p, c, f);
    }
  }
}

// Recognises the sprites of the radiosity glow: the in-place 2:1
// downsamples of a copy of the frame (their first texel is at 2.5) and the
// 4x upscale that adds the result back (it samples the downsampled buffer).
Gs::RadiosityPass Gs::radiosity_pass(const Context& c, const Vertex& a, const Vertex& b) {
  const uint32_t tbp = bits(c.tex0, 0, 14), fbp = bits(c.frame, 0, 9) * 32;
  const int dx = std::abs(b.x - a.x), du = std::abs(int(b.u) - int(a.u));
  if (dx == 0) return RadiosityPass::kNone;
  if (tbp == fbp && bits(c.tex0, 20, 6) == bits(c.frame, 24, 6) && (a.x <= b.x ? a : b).u == 40 &&
      (a.y <= b.y ? a : b).v == 40 && std::abs(du - 2 * dx) <= dx / 16) {
    radiosity_tbp_ = tbp;
    return RadiosityPass::kDownsample;
  }
  if (tbp == radiosity_tbp_ && tbp != fbp && std::abs(4 * du - dx) <= dx / 16) return RadiosityPass::kUpscale;
  return RadiosityPass::kNone;
}

void Gs::draw_sprite(const Vertex& v0, const Vertex& v1) {
  const Prim p = current_prim();
  const Context& c = ctx_[p.ctxt];
  if (p.tme && p.fst) {
    const RadiosityPass pass = radiosity_pass(c, v0, v1);
    if (pass == RadiosityPass::kUpscale && !radiosity_) return;
    // The game samples its downsamples from texel 2.5 and its upscale from
    // texel 0.5, off the centre of the pixels they stand for, so the glow
    // comes back about 4 pixels (of 640) up and left of what it came from:
    // a dark ghost beside every edge against the sky. A texel less in each
    // downsample and a quarter less in the upscale (a pixel of the frame
    // each) centres it, as measured against frames without the glow.
    if (pass != RadiosityPass::kNone && radiosity_aligned_) {
      const uint32_t shift = pass == RadiosityPass::kDownsample ? 16 : 4;  // in 1/16 texels
      Vertex a = v0, b = v1;
      for (Vertex* v : {&a, &b}) {
        v->u = v->u >= shift ? v->u - shift : 0;
        v->v = v->v >= shift ? v->v - shift : 0;
      }
      return draw_sprite_at(a, b);
    }
  }
  draw_sprite_at(v0, v1);
}

void Gs::draw_sprite_at(const Vertex& v0, const Vertex& v1) {
  const Prim p = current_prim();
  const Context& c = ctx_[p.ctxt];
  const Vertex& lo_x = v0.x <= v1.x ? v0 : v1;
  const Vertex& hi_x = v0.x <= v1.x ? v1 : v0;
  const Vertex& lo_y = v0.y <= v1.y ? v0 : v1;
  const Vertex& hi_y = v0.y <= v1.y ? v1 : v0;
  const int sx0 = int(bits(c.scissor, 0, 11)), sx1 = int(bits(c.scissor, 16, 11));
  const int sy0 = int(bits(c.scissor, 32, 11)), sy1 = int(bits(c.scissor, 48, 11));
  const int minx = std::max((lo_x.x + 15) >> 4, sx0), maxx = std::min((hi_x.x - 1) >> 4, sx1);
  const int miny = std::max((lo_y.y + 15) >> 4, sy0), maxy = std::min((hi_y.y - 1) >> 4, sy1);
  if (minx > maxx || miny > maxy) return;
  if (backend_) {
    DrawPrim d;
    d.type = DrawPrim::kSprite;
    DrawVertex& tl = d.v[0];
    DrawVertex& br = d.v[1];
    br = draw_vertex(v1);  // z, colour, q and fog come from the second vertex
    tl.x = lo_x.x; tl.s = lo_x.s; tl.u = float(lo_x.u) / 16.0f;
    tl.y = lo_y.y; tl.t = lo_y.t; tl.v = float(lo_y.v) / 16.0f;
    br.x = hi_x.x; br.s = hi_x.s; br.u = float(hi_x.u) / 16.0f;
    br.y = hi_y.y; br.t = hi_y.t; br.v = float(hi_y.v) / 16.0f;
    d.minx = minx; d.maxx = maxx;
    d.miny = miny; d.maxy = maxy;
    emit(p, d, false);
    return;
  }
  const float dx = float(hi_x.x - lo_x.x), dy = float(hi_y.y - lo_y.y);
  for (int y = miny; y <= maxy; ++y) {
    const float ty = dy > 0 ? (float(y * 16 - lo_y.y)) / dy : 0.0f;
    for (int x = minx; x <= maxx; ++x) {
      const float tx = dx > 0 ? (float(x * 16 - lo_x.x)) / dx : 0.0f;
      Fragment f;
      f.x = x;
      f.y = y;
      f.z = v1.z;
      f.r = v1.r; f.g = v1.g; f.b = v1.b; f.a = v1.a;
      f.s = lo_x.s + (hi_x.s - lo_x.s) * tx;
      f.t = lo_y.t + (hi_y.t - lo_y.t) * ty;
      f.q = v1.q;
      f.u = (float(lo_x.u) + (float(hi_x.u) - float(lo_x.u)) * tx) / 16.0f;
      f.v = (float(lo_y.v) + (float(hi_y.v) - float(lo_y.v)) * ty) / 16.0f;
      f.fog = v1.f;
      shade(p, c, f);
    }
  }
}

// ---------------------------------------------------------------------------
// Display
// ---------------------------------------------------------------------------

DisplayRegs Gs::display_regs() const {
  DisplayRegs r;
  r.pmode = priv_[kPmode];
  r.dispfb[0] = priv_[kDispfb1];
  r.dispfb[1] = priv_[kDispfb2];
  r.display[0] = priv_[kDisplay1];
  r.display[1] = priv_[kDisplay2];
  return r;
}

bool Gs::read_display(std::vector<uint32_t>& rgba, int& width, int& height, bool late) {
  if (backend_) {
    flush_upload();
    return backend_->display(display_regs(), full_colour_, late, rgba, width, height);
  }
  return decode_display(display_regs(), rgba, width, height);
}

bool Gs::display_on_device(uint64_t& buffer, int& width, int& height) {
  if (!backend_) return false;
  flush_upload();
  return backend_->display_on_device(display_regs(), full_colour_, buffer, width, height);
}

bool Gs::decode_display(const DisplayRegs& r, std::vector<uint32_t>& rgba, int& width, int& height) {
  DisplayFrame f;
  if (!display_frame(r, f)) return false;
  width = f.width;
  height = f.height;
  rgba.assign(size_t(width) * size_t(height), 0);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const uint32_t v = mem_.read(f.psm, f.fbp, f.fbw, f.dbx + uint32_t(x), f.dby + uint32_t(y));
      const uint32_t out = f.psm == kPsmCt16 || f.psm == kPsmCt16S
                               ? ((v & 31) << 3) | (((v >> 5) & 31) << 11) | (((v >> 10) & 31) << 19)
                               : v & 0xFFFFFF;
      rgba[size_t(y) * size_t(width) + size_t(x)] = out | 0xFF000000u;
    }
  }
  return true;
}

}  // namespace ballas::gs
