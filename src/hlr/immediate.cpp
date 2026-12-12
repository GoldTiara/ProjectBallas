// SPDX-License-Identifier: GPL-3.0-or-later
#include "hlr/immediate.h"

#include <cmath>

#include "game/sa_engine.h"
#include "hlr/plants.h"

namespace ballas::hlr {

namespace sa = game::sa;
namespace off = sa::off;

void RenderStates::set(uint32_t state, uint32_t value) {
  switch (state) {
    case kRaster: raster = value; break;
    case kZTest: ztest = value != 0; break;
    case kZWrite: zwrite = value != 0; break;
    case kSrcBlend: src_blend = uint8_t(value); break;
    case kDestBlend: dest_blend = uint8_t(value); break;
    case kVertexAlpha: vertex_alpha = value != 0; break;
    case kFog: fog = value != 0; break;
    case kFogColour: fog_colour = value; break;
    case kCull: cull = uint8_t(value); break;
    default: break;
  }
}

bool read_im3d_vertices(const Guest& g, uint32_t vertices, uint32_t count, uint32_t matrix,
                        std::vector<ImmediateVertex>& out) {
  out.clear();
  if (count == 0 || count > 0x10000 || !g.valid(vertices, count * off::kIm3DVertexSize)) return false;
  float m[4][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, 0}};
  if (matrix) {
    if (!g.valid(matrix, 64)) return false;
    for (int r = 0; r < 4; ++r)
      for (int k = 0; k < 3; ++k) m[r][k] = g.f32(matrix + 16 * r + 4 * k);
  }
  out.resize(count);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t v = vertices + i * off::kIm3DVertexSize;
    const float p[3] = {g.f32(v), g.f32(v + 4), g.f32(v + 8)};
    ImmediateVertex& o = out[i];
    for (int k = 0; k < 3; ++k) o.pos[k] = p[0] * m[0][k] + p[1] * m[1][k] + p[2] * m[2][k] + m[3][k];
    o.colour = g.u32(v + off::kIm3DVertexColour);
    o.uv[0] = g.f32(v + off::kIm3DVertexU);
    o.uv[1] = g.f32(v + off::kIm3DVertexV);
  }
  return true;
}

bool read_im3d_primitive(const Guest& g, uint32_t type, uint32_t indices, uint32_t count,
                         const std::vector<ImmediateVertex>& vertices, ImmediateBatch& out) {
  if (type != ImmediateBatch::kLines && type != ImmediateBatch::kTriangles) return false;
  const uint32_t per = type == ImmediateBatch::kLines ? 2 : 3;
  count -= count % per;
  if (count == 0 || count > 0x30000 || !g.valid(indices, count * 2) || vertices.empty()) return false;
  out.primitive = ImmediateBatch::Primitive(type);
  out.vertices = vertices;
  out.indices.resize(count);
  for (uint32_t i = 0; i < count; ++i) {
    uint16_t idx = 0;
    g.read(indices + 2 * i, idx);
    if (idx >= vertices.size()) return false;
    out.indices[i] = idx;
  }
  out.source = 0;
  return true;
}

bool immediate_taken(const ImmediateBatch& b) {
  switch (b.phase) {
    case ImmediateBatch::kBackground:
    case ImmediateBatch::kScene: return true;
    case ImmediateBatch::kWorld:
      if (b.source == kPlantSource) return true;
      if (b.source >= kWaterSource) return water_type_known(b.source - kWaterSource);
      // Im3D (lights' beams, the moving fog), the game batch's sprites
      // and triangles (shadows, particles).
      return b.source == 0 || batch_type_known(b.source);
    default: return false;
  }
}

bool read_im3d_list(uint32_t type, const std::vector<ImmediateVertex>& vertices, ImmediateBatch& out) {
  const uint32_t n = uint32_t(vertices.size());
  if (n > 0x30000) return false;
  out.indices.clear();
  switch (type) {
    case 1:  // line list
      for (uint32_t i = 0; i + 1 < n; i += 2) out.indices.insert(out.indices.end(), {i, i + 1});
      break;
    case 2:  // polyline
      for (uint32_t i = 0; i + 1 < n; ++i) out.indices.insert(out.indices.end(), {i, i + 1});
      break;
    case 3:  // triangle list
      for (uint32_t i = 0; i + 2 < n; i += 3) out.indices.insert(out.indices.end(), {i, i + 1, i + 2});
      break;
    case 4:  // strip: every other triangle turned round to keep its winding
      for (uint32_t i = 0; i + 2 < n; ++i)
        out.indices.insert(out.indices.end(), {i, i % 2 ? i + 2 : i + 1, i % 2 ? i + 1 : i + 2});
      break;
    case 5:  // fan
      for (uint32_t i = 1; i + 1 < n; ++i) out.indices.insert(out.indices.end(), {0u, i, i + 1});
      break;
    default: return false;
  }
  if (out.indices.empty()) return false;
  out.primitive = type <= 2 ? ImmediateBatch::kLines : ImmediateBatch::kTriangles;
  out.vertices = vertices;
  out.source = 0;
  return true;
}

bool batch_type_known(uint32_t type) { return type == 1 || type == 2 || type == 8 || type == 9; }

namespace {

void read_vec(const Guest& g, uint32_t a, float out[3]) {
  for (int k = 0; k < 3; ++k) out[k] = g.f32(a + 4 * k);
}

int16_t s16(const Guest& g, uint32_t a) {
  int16_t v = 0;
  g.read(a, v);
  return v;
}

uint16_t u16(const Guest& g, uint32_t a) {
  uint16_t v = 0;
  g.read(a, v);
  return v;
}

}  // namespace

namespace {
// The screen's half size in pixels that sprite sizes are given in.
constexpr float kSpriteHalfWidth = 320.0f, kSpriteHalfHeight = 224.0f;
}  // namespace

bool read_batch(const Guest& g, uint32_t batch, const CameraInfo& camera, ImmediateBatch& out) {
  if (!g.valid(batch, off::kBatchType + 1)) return false;
  const uint32_t count = g.u32(batch + off::kBatchCount);
  const uint32_t type = g.u8(batch + off::kBatchType);
  if (count == 0 || count > off::kBatchMax || !batch_type_known(type)) return false;
  out.primitive = ImmediateBatch::kTriangles;
  out.source = type;
  out.vertices.clear();
  out.indices.clear();
  const uint32_t base = batch + off::kBatchElements;
  if (type == 1 || type == 2) {
    // A sprite: a quad around its centre, facing the camera, rotated in the
    // screen plane. The camera's `right` points to the screen's left.
    out.vertices.reserve(count * 4);
    out.indices.reserve(count * 6);
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t e = base + i * off::kSpriteSize;
      float c[3];
      read_vec(g, e, c);
      const float w = g.f32(e + 0x0C), h = g.f32(e + 0x10);
      const float u0 = u16(g, e + 0x14) / 4096.0f, v0 = u16(g, e + 0x16) / 4096.0f;
      const float u1 = u16(g, e + 0x18) / 4096.0f, v1 = u16(g, e + 0x1A) / 4096.0f;
      const uint32_t colour = g.u32(e + 0x1C);
      // Width and height are half sizes in screen pixels times the view
      // distance (the microprogram divides by it): in the camera's plane
      // they are this many units at any distance.
      const float sx = camera.view_window[0] / kSpriteHalfWidth, sy = camera.view_window[1] / kSpriteHalfHeight;
      const float sn = g.f32(e + 0x20), cs = g.f32(e + 0x24);
      static constexpr float kCorner[4][2] = {{-1, 1}, {1, 1}, {1, -1}, {-1, -1}};
      const uint32_t first = uint32_t(out.vertices.size());
      for (int k = 0; k < 4; ++k) {
        const float dx = kCorner[k][0] * w, dy = kCorner[k][1] * h;
        const float x = (dx * cs - dy * sn) * sx, y = (dx * sn + dy * cs) * sy;
        ImmediateVertex v;
        for (int a = 0; a < 3; ++a) v.pos[a] = c[a] - camera.right[a] * x + camera.up[a] * y;
        v.colour = colour;
        v.uv[0] = kCorner[k][0] < 0 ? u0 : u1;
        v.uv[1] = kCorner[k][1] > 0 ? v0 : v1;
        out.vertices.push_back(v);
      }
      for (uint32_t k : {0u, 1u, 2u, 0u, 2u, 3u}) out.indices.push_back(first + k);
    }
  } else {
    out.vertices.reserve(count * 3);
    out.indices.reserve(count * 3);
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t e = base + i * off::kTriangleSize;
      for (uint32_t k = 0; k < 3; ++k) {
        ImmediateVertex v;
        read_vec(g, e + 12 * k, v.pos);
        v.uv[0] = s16(g, e + 0x24 + 4 * k) / 4096.0f;
        v.uv[1] = s16(g, e + 0x26 + 4 * k) / 4096.0f;
        v.colour = g.u32(e + 0x30 + 4 * k);
        out.indices.push_back(uint32_t(out.vertices.size()));
        out.vertices.push_back(v);
      }
    }
  }
  return true;
}

bool water_type_known(uint32_t type) { return type == 2 || type == 3; }

bool read_water_batch(const Guest& g, uint32_t batch, uint32_t count, ImmediateBatch& out) {
  if (!g.valid(batch, off::kWaterBatchType + 4)) return false;
  const uint32_t type = g.u32(batch + off::kWaterBatchType);
  if (count == 0 || count > off::kWaterBatchMax || !water_type_known(type)) return false;
  out.primitive = ImmediateBatch::kTriangles;
  out.source = kWaterSource + type;
  out.vertices.clear();
  out.indices.clear();
  out.vertices.reserve(count * 4);
  out.indices.reserve(count * 6);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t e = batch + off::kWaterBatchElements + i * off::kWaterQuadSize;
    const float x = g.f32(e), y = g.f32(e + 4);
    float w = g.f32(e + 8), h = g.f32(e + 12);
    const float u = g.f32(e + off::kWaterQuadUV), v = g.f32(e + off::kWaterQuadUV + 4);
    float du = g.f32(e + off::kWaterQuadUV + 8), dv = g.f32(e + off::kWaterQuadUV + 12);
    if (type == 3) {
      // 0x3C5590 stores half the size and the change in u and v over the
      // quad divided by that half (the pieces near the camera).
      du *= w;
      dv *= h;
      w *= 2.0f;
      h *= 2.0f;
    }
    const uint32_t colour = g.u32(e + off::kWaterQuadColour);
    // The corners in the order of the heights: (x, y), (x, y + h),
    // (x + w, y + h), (x + w, y).
    static constexpr float kCorner[4][2] = {{0, 0}, {0, 1}, {1, 1}, {1, 0}};
    const uint32_t first = uint32_t(out.vertices.size());
    for (int k = 0; k < 4; ++k) {
      ImmediateVertex vtx;
      vtx.pos[0] = x + kCorner[k][0] * w;
      vtx.pos[1] = y + kCorner[k][1] * h;
      vtx.pos[2] = g.f32(e + off::kWaterQuadHeights + 4 * k);
      vtx.colour = colour;
      vtx.uv[0] = u + kCorner[k][0] * du;
      vtx.uv[1] = v + kCorner[k][1] * dv;
      out.vertices.push_back(vtx);
    }
    // The vertex program's two triangles: (x, y + h), (x, y), (x + w, y + h)
    // and (x + w, y + h), (x, y), (x + w, y).
    for (uint32_t k : {1u, 0u, 2u, 2u, 0u, 3u}) out.indices.push_back(first + k);
  }
  return true;
}

}  // namespace ballas::hlr
