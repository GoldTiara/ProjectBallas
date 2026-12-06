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
  uint32_t pad = 0;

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
  // Finishes all work and copies local memory into `mem`.
  virtual void sync(Memory& mem) = 0;
  // Like sync, but without waiting for the GPU: fills `mem` with local memory
  // as it was at the previous call and returns false when there was none.
  virtual bool sync_late(Memory& mem) {
    sync(mem);
    return true;
  }
  // Full-colour shadow of 16-bit frame buffers, as of the memory the last
  // sync or sync_late filled: one word per 16-bit pixel, indexed by its byte
  // address / 2, holding the colour before it was cut to 5 bits per channel
  // (R in the low byte, bit 31 set when valid). Null when not kept.
  virtual const uint32_t* shadow16() const { return nullptr; }
};

// Full-colour value of a 16-bit pixel `v` from its shadow word `s`, or of v
// itself when the shadow no longer matches (the memory was written since).
inline uint32_t shadow_colour(uint32_t s, uint32_t v) {
  const uint32_t r = (v & 31) << 3, g = ((v >> 5) & 31) << 3, b = ((v >> 10) & 31) << 3;
  if (s >> 31) {
    // Dithering moves a channel by at most one 5-bit step.
    auto near = [](uint32_t full, uint32_t five) { return uint32_t(int(full >> 3) - int(five >> 3) + 1) <= 2; };
    if (near(s & 0xFF, r) && near((s >> 8) & 0xFF, g) && near((s >> 16) & 0xFF, b)) return s & 0xFFFFFF;
  }
  return r | (g << 8) | (b << 16);
}

}  // namespace ballas::gs
