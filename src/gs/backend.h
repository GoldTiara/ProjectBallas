// SPDX-License-Identifier: GPL-3.0-or-later
//
// Renderer backend of the GS. The Gs front end decodes registers, assembles
// primitives and unpacks transfers; a backend owns local memory and does the
// pixel work. Without a backend the Gs draws with its software reference
// rasterizer. Commands reach the backend in GS order and must take effect in
// that order.
#pragma once
#include <cstdint>
#include <vector>

#include "gs/gs_memory.h"

namespace ballas::gs {

// Register state a primitive is drawn with (one GS context plus the shared
// registers), as raw 64-bit register values.
struct DrawState {
  uint64_t frame = 0, zbuf = 0, test = 0, alpha = 0, tex0 = 0, clamp = 0, fba = 0, scissor = 0;
  uint64_t texa = 0, fogcol = 0, colclamp = 0, pabe = 0;
  uint64_t tex1 = 0, miptbp1 = 0, miptbp2 = 0, dimx = 0;
  uint32_t flags = 0;  // DrawFlags
  uint32_t clut_slot = 0;  // for a backend's own use: which of its CLUT copies the primitive reads

  bool operator==(const DrawState&) const = default;
};

enum DrawFlags : uint32_t {
  kFlagIip = 1, kFlagTme = 2, kFlagFge = 4, kFlagAbe = 8, kFlagFst = 16, kFlagDthe = 32,
  // Set by a backend for its own use: textures come from a snapshot of memory.
  kFlagSnapshot = 64,
};

// One vertex in GS window space.
struct DrawVertex {
  int32_t x = 0, y = 0;   // 12.4 fixed point
  uint32_t z = 0;
  uint32_t rgba = 0;      // R in the low byte
  float s = 0, t = 0, q = 1;
  float u = 0, v = 0;     // texels (UV / 16)
  uint32_t fog = 0;
  uint32_t pad[2] = {};
};

// A primitive ready to rasterize. Lines arrive as points (one per pixel the
// reference DDA visits), so backends handle three shapes.
struct DrawPrim {
  enum Type : uint32_t { kPoint = 0, kTriangle = 1, kSprite = 2 };
  // Inclusive pixel bounds, already clipped to the scissor and to 0..2047.
  int32_t minx = 0, miny = 0, maxx = 0, maxy = 0;
  uint32_t type = kPoint;
  uint32_t state = 0;   // filled in by the backend
  uint32_t bias = 0;    // triangles: top-left rule, bit i set when edge i is not top/left
  uint32_t pad0 = 0;
  int64_t area = 0;     // triangles: twice the signed area (positive; vertices reordered)
  uint32_t pad1[2] = {};
  // Points: v[0]. Triangles: v[0..2] counter-clockwise, flat colour already
  // copied from the last vertex. Sprites: v[0] top-left, v[1] bottom-right
  // (each axis sorted independently, as the reference does).
  DrawVertex v[3];
};
static_assert(sizeof(DrawVertex) == 48);
static_assert(sizeof(DrawPrim) == 192);
static_assert(sizeof(DrawState) == 136);

// The display registers that pick what is shown.
struct DisplayRegs {
  uint64_t pmode = 0, dispfb[2] = {}, display[2] = {};
};

// The frame buffer rectangle a display shows.
struct DisplayFrame {
  uint32_t fbp = 0, fbw = 0, psm = 0, dbx = 0, dby = 0;
  int width = 0, height = 0;
};

// The rectangle shown by the first enabled read circuit; false when none is
// enabled or the size is out of range.
inline bool display_frame(const DisplayRegs& r, DisplayFrame& f) {
  int circuit;
  if (r.pmode & 1) circuit = 0;
  else if (r.pmode & 2) circuit = 1;
  else return false;
  const uint64_t dispfb = r.dispfb[circuit], display = r.display[circuit];
  auto field = [](uint64_t v, int lo, int n) { return uint32_t((v >> lo) & ((1ull << n) - 1)); };
  f.fbp = field(dispfb, 0, 9) * 32;
  f.fbw = field(dispfb, 9, 6);
  f.psm = field(dispfb, 15, 5);
  f.dbx = field(dispfb, 32, 11);
  f.dby = field(dispfb, 43, 11);
  const uint32_t magh = field(display, 23, 4) + 1, magv = field(display, 27, 2) + 1;
  f.width = int((field(display, 32, 12) + 1) / magh);
  f.height = int((field(display, 44, 11) + 1) / magv);
  return f.width > 0 && f.height > 0 && f.width <= 2048 && f.height <= 2048;
}

// An image drawn by another renderer (the high-level renderer) to merge into
// a frame and its depth buffer, as if the GS had drawn it there. Pixels map
// onto the frame's top-left `width` x `height` GS pixels, stretched to fit:
// the layer is meant to have one pixel per sub-sample of the backend.
struct Layer {
  uint32_t width = 0, height = 0;
  const uint32_t* rgba = nullptr;  // R in the low byte; alpha is written as 0x80 (1.0)
  const uint32_t* depth = nullptr; // GS Z values; 0 where the layer draws nothing
  // Instead of rgba and depth: a VkBuffer on the GPU backend's own device
  // holding the colour values and then the depth values, written by work
  // submitted to the device's queue before the backend's next flush.
  uint64_t device_buffer = 0;
};

class Backend {
 public:
  virtual ~Backend() = default;

  virtual void draw(const DrawState& state, const DrawPrim& prim) = 0;
  // Pixels of a host->local transfer, one value per pixel in transfer order,
  // starting at pixel `first` of the BITBLTBUF/TRXPOS/TRXREG rectangle.
  virtual void upload(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg, uint32_t first,
                      const std::vector<uint32_t>& pixels) = 0;
  virtual void copy_local(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg) = 0;
  // Loads the CLUT buffer from memory (TEX0 with CLD already resolved).
  virtual void load_clut(uint64_t tex0, uint64_t texclut) = 0;
  // Merges `layer` into the 32- or 24-bit frame and depth buffer of FRAME and
  // ZBUF over `width` x `height` GS pixels: each sub-sample the layer covers
  // takes its colour and depth where its depth passes a greater-or-equal test.
  virtual void inject(uint64_t frame, uint64_t zbuf, uint32_t width, uint32_t height, const Layer& layer) = 0;
  // Finishes all work and copies local memory into `mem`.
  virtual void sync(Memory& mem) = 0;
  // Builds the displayed image of `regs` at the backend's own resolution
  // (full_colour: from its full-colour, high-resolution shadow where valid).
  // With `late`, starts building it and returns instead the image the
  // previous late call started, without waiting for the GPU (false when
  // there was none). Returns false when there is nothing to show.
  virtual bool display(const DisplayRegs& regs, bool full_colour, bool late, std::vector<uint32_t>& rgba,
                       int& width, int& height) = 0;
  // The same image left on the GPU for a window on the backend's device to
  // present: `buffer` is the backend's handle of it (a VkBuffer, RGBA8 row
  // by row), valid for work submitted after this call and until the next
  // one. Nothing is read back. False when there is nothing to show or the
  // backend has no device.
  virtual bool display_on_device(const DisplayRegs& regs, bool full_colour, uint64_t& buffer, int& width,
                                 int& height) {
    (void)regs, (void)full_colour, (void)buffer, (void)width, (void)height;
    return false;
  }
};

}  // namespace ballas::gs
