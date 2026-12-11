// SPDX-License-Identifier: GPL-3.0-or-later
//
// Graphics Synthesizer: the general-purpose registers written through the GIF,
// image transfers into local memory, and a software reference rasterizer that
// draws primitives straight into GS memory. The rasterizer is the correctness
// baseline: the Vulkan renderer is checked against it.
#pragma once
#include <cstdint>
#include <memory>
#include <vector>

#include "gs/backend.h"
#include "gs/gs_memory.h"

namespace ballas::gs {

// General-purpose register numbers (A+D addresses).
enum Reg : uint8_t {
  kPrim = 0x00, kRgbaq = 0x01, kSt = 0x02, kUv = 0x03, kXyzf2 = 0x04, kXyz2 = 0x05,
  kTex0_1 = 0x06, kTex0_2 = 0x07, kClamp_1 = 0x08, kClamp_2 = 0x09, kFog = 0x0A,
  kXyzf3 = 0x0C, kXyz3 = 0x0D, kTex1_1 = 0x14, kTex1_2 = 0x15, kTex2_1 = 0x16,
  kTex2_2 = 0x17, kXyoffset_1 = 0x18, kXyoffset_2 = 0x19, kPrmodecont = 0x1A,
  kPrmode = 0x1B, kTexclut = 0x1C, kScanmsk = 0x22, kMiptbp1_1 = 0x34, kMiptbp1_2 = 0x35,
  kMiptbp2_1 = 0x36, kMiptbp2_2 = 0x37, kTexa = 0x3B, kFogcol = 0x3D, kTexflush = 0x3F,
  kScissor_1 = 0x40, kScissor_2 = 0x41, kAlpha_1 = 0x42, kAlpha_2 = 0x43, kDimx = 0x44,
  kDthe = 0x45, kColclamp = 0x46, kTest_1 = 0x47, kTest_2 = 0x48, kPabe = 0x49,
  kFba_1 = 0x4A, kFba_2 = 0x4B, kFrame_1 = 0x4C, kFrame_2 = 0x4D, kZbuf_1 = 0x4E,
  kZbuf_2 = 0x4F, kBitbltbuf = 0x50, kTrxpos = 0x51, kTrxreg = 0x52, kTrxdir = 0x53,
  kHwreg = 0x54, kSignal = 0x60, kFinish = 0x61, kLabel = 0x62,
};

// Privileged registers (EE-mapped at 0x12000000), by offset / 16.
enum PrivReg : uint32_t {
  kPmode = 0x00, kSmode1 = 0x01, kSmode2 = 0x02, kDispfb1 = 0x07, kDisplay1 = 0x08,
  kDispfb2 = 0x09, kDisplay2 = 0x0A, kBgcolor = 0x0E,
};

struct Vertex {
  int32_t x = 0, y = 0;  // 12.4 window coordinates (XYOFFSET already applied)
  uint32_t z = 0;
  uint8_t r = 0, g = 0, b = 0, a = 0, f = 0;
  float s = 0, t = 0, q = 1;
  uint32_t u = 0, v = 0;  // 10.4 texel coordinates
};

struct Stats {
  uint64_t prims = 0, pixels = 0, transfers = 0;
  uint64_t flips = 0;  // DISPFB1 writes: the game sets up the display once per frame
};

class Gs {
 public:
  Gs();

  // Sends pixel work to `backend` instead of the software rasterizer. Set it
  // before the first register write; nullptr goes back to software.
  void set_backend(Backend* backend) { backend_ = backend; }
  // Brings mem() up to date with the backend (no-op in software mode).
  void sync();

  // A general-purpose register write (A+D, REGLIST, or decoded PACKED data).
  void write(uint8_t reg, uint64_t data);
  // PACKED RGBAQ takes Q from the last PACKED ST.
  void set_packed_q(float q) { packed_q_ = q; }
  float packed_q() const { return packed_q_; }

  // Merges an image drawn by another renderer into the frame and depth
  // buffer of drawing context `ctx`, over its scissor rectangle, in order
  // with everything the GS has been sent (see Layer and Backend::inject).
  void inject(int ctx, const Layer& layer);

  // IMAGE-mode GIF data (or HWREG writes): pixels of a host->local transfer.
  void transfer_data(const uint32_t* words, int n);

  void write_priv(uint32_t index, uint64_t value) {
    index &= 0x7F;
    if (index == kDispfb1) ++stats_.flips;
    priv_[index] = value;
  }
  uint64_t priv(uint32_t index) const { return priv_[index & 0x7F]; }

  // FINISH / SIGNAL events raised since the last call.
  bool take_finish();
  bool take_signal();
  uint64_t siglblid() const { return siglblid_; }

  // Converts the displayed frame (read circuit selected by PMODE) to RGBA8,
  // at the backend's resolution (it may be a multiple of the PS2's). Returns
  // false when nothing is enabled. With `late`, a GPU backend need not finish
  // its work first: the frame may be the one displayed at the previous late
  // call.
  bool read_display(std::vector<uint32_t>& rgba, int& width, int& height, bool late = false);
  // The displayed image left on the backend's device (Backend::display_on_device).
  bool display_on_device(uint64_t& buffer, int& width, int& height);
  // Shows 16-bit frames in the full colour they were drawn with, where the
  // backend keeps it (on by default), instead of the PS2's 16-bit output.
  void set_full_colour(bool on) { full_colour_ = on; }
  // The game's radiosity pass adds a blurred, brightened copy of the frame
  // back over it. Near a dark object the sky gets less of that glow, which
  // reads as a dark halo. Off by default here: the glow is dropped, as PCSX2's
  // patch for this game does.
  void set_radiosity(bool on) { radiosity_ = on; }
  // Centres the glow on what it came from (on by default): the game samples
  // its passes off centre, which puts the glow up and left of every edge.
  void set_radiosity_aligned(bool on) { radiosity_aligned_ = on; }

  Memory& mem() { ++mem_gen_; return mem_; }
  // Read-only view of local memory (call sync() first with a backend).
  const Memory& peek_mem() const { return mem_; }
  const Stats& stats() const { return stats_; }

 private:
  struct Context {
    uint64_t xyoffset = 0, tex0 = 0, tex1 = 0, clamp = 0, scissor = 0, alpha = 0, test = 0;
    uint64_t fba = 0, frame = 0, zbuf = 0, miptbp1 = 0, miptbp2 = 0;
  };
  struct Prim {
    uint32_t type = 0;
    bool iip = false, tme = false, fge = false, abe = false, fst = false;
    int ctxt = 0;
  };

  void vertex_kick(uint64_t data, bool fog, bool draw);
  void draw_point(const Vertex& v);
  void draw_line(const Vertex& a, const Vertex& b);
  void draw_triangle(const Vertex& a, const Vertex& b, const Vertex& c);
  void draw_sprite(const Vertex& a, const Vertex& b);
  enum class RadiosityPass { kNone, kDownsample, kUpscale };
  RadiosityPass radiosity_pass(const Context& c, const Vertex& a, const Vertex& b);
  void draw_sprite_at(const Vertex& v0, const Vertex& v1);
  Prim current_prim() const;

  // Pixel pipeline. Colour/alpha are 0-255 (alpha 0x80 = 1.0).
  struct Fragment {
    int x, y;
    uint32_t z;
    int r, g, b, a;
    float s, t, q;  // perspective-correct when !fst
    float u, v;     // texel coordinates when fst
    int fog;
  };
  void shade(const Prim& p, const Context& c, Fragment& f);
  void sample(const Context& c, const Prim& p, const Fragment& f, int& r, int& g, int& b, int& a);
  uint32_t texel(const Context& c, uint32_t tbp, uint32_t tbw, int u, int v);
  // Filtered texel of mip level `level` at texel coordinates (u, v) of that level.
  uint32_t filtered(const Context& c, int level, float u, float v, bool linear);
  void load_clut(uint64_t tex0);

  void start_transfer();
  void local_to_local();
  void flush_upload();

  // Backend path: primitives in the form backends take.
  DrawState draw_state(const Prim& p) const;
  void emit(const Prim& p, DrawPrim& d, bool clip_to_scissor = true);
  static DrawVertex draw_vertex(const Vertex& v);

  Memory mem_;
  // A primitive that samples its own frame or depth buffer reads textures
  // from a copy of memory taken just before it, as the Vulkan renderer does:
  // the GS reads through its texture cache, not the pixels it is writing.
  std::unique_ptr<Memory> snapshot_;
  const Memory* tex_mem_ = &mem_;
  uint64_t mem_gen_ = 0, snapshot_gen_ = ~0ull;  // bumped on every write to mem_
  bool reads_own_target(const Context& c, int maxy) const;
  Context ctx_[2];
  uint64_t prim_ = 0, prmode_ = 0, prmodecont_ = 1, rgbaq_ = 0, st_ = 0, uv_ = 0, fog_ = 0;
  uint64_t texa_ = 0, texclut_ = 0, fogcol_ = 0, colclamp_ = 1, pabe_ = 0, dthe_ = 0, dimx_ = 0;
  uint64_t bitbltbuf_ = 0, trxpos_ = 0, trxreg_ = 0;
  float packed_q_ = 1.0f;
  bool full_colour_ = true;
  bool radiosity_ = false;
  bool radiosity_aligned_ = true;
  uint32_t radiosity_tbp_ = ~0u;  // buffer of the last radiosity downsample

  Vertex queue_[3];
  int queued_ = 0;     // vertices held for the current primitive
  int strip_ = 0;      // vertices seen since PRIM (for strips and fans)

  // Host->local transfer in progress.
  bool xfer_active_ = false;
  uint32_t xfer_x_ = 0, xfer_y_ = 0;
  uint64_t xfer_bits_ = 0;
  int xfer_nbits_ = 0;

  Backend* backend_ = nullptr;
  std::vector<uint32_t> xfer_pixels_;  // backend mode: pixels not yet sent
  uint32_t xfer_first_ = 0;            // index of xfer_pixels_[0] in the transfer

  uint16_t clut_[512] = {};  // CLUT buffer: CT32 entries split in two halves

  uint64_t priv_[128] = {};
  DisplayRegs display_regs() const;
  bool decode_display(const DisplayRegs& r, std::vector<uint32_t>& rgba, int& width, int& height);
  uint64_t siglblid_ = 0;
  bool finish_ = false, signal_ = false;
  Stats stats_;
};

}  // namespace ballas::gs
