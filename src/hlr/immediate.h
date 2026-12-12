// SPDX-License-Identifier: GPL-3.0-or-later
//
// Immediate-mode drawing: what the game draws outside atomics, as world-space
// primitives with RenderWare's render states. Two paths feed it: RenderWare's
// Im3D (RwIm3DTransform, then RwIm3DRenderIndexedPrimitive), which the sky
// gradient uses, and the game's own primitive batch (sprites for the clouds,
// triangles for shadows), which a flush function draws. See ENGINE_MAP.md,
// "Immediate-mode drawing".
#pragma once
#include <cstdint>
#include <vector>

#include "hlr/camera.h"
#include "hlr/guest.h"

namespace ballas::hlr {

// RenderWare's render states (RwRenderStateSet), as far as drawing needs.
struct RenderStates {
  // RwRenderState values.
  enum : uint32_t {
    kRaster = 1,
    kZTest = 6,
    kZWrite = 8,
    kSrcBlend = 10,
    kDestBlend = 11,
    kVertexAlpha = 12,
    kFog = 14,
    kFogColour = 15,
    kCull = 20,
  };
  // RwBlendFunction values.
  enum : uint8_t {
    kBlendZero = 1,
    kBlendOne = 2,
    kBlendSrcColour = 3,
    kBlendInvSrcColour = 4,
    kBlendSrcAlpha = 5,
    kBlendInvSrcAlpha = 6,
    kBlendDestAlpha = 7,
    kBlendInvDestAlpha = 8,
    kBlendDestColour = 9,
    kBlendInvDestColour = 10,
    kBlendSrcAlphaSat = 11,
  };
  uint32_t raster = 0;  // RwRaster*, 0 for none
  bool ztest = true, zwrite = true, vertex_alpha = false, fog = false;
  uint8_t src_blend = kBlendSrcAlpha, dest_blend = kBlendInvSrcAlpha;
  uint8_t cull = 1;  // 1 none, 2 back, 3 front
  uint32_t fog_colour = 0;  // RenderWare's packing: A << 24 | R << 16 | G << 8 | B

  // Applies one RwRenderStateSet call (unknown states are ignored).
  void set(uint32_t state, uint32_t value);
};

struct ImmediateVertex {
  float pos[3] = {};
  uint32_t colour = 0xFFFFFFFFu;  // RGBA8, R in the low byte; 255 is full
  float uv[2] = {};
};

struct ImmediateBatch {
  // Where in the frame the game drew it.
  enum Phase : uint8_t {
    kBackground,  // before the frame function (the sky gradient)
    kScene,       // in the frame function, before the world point
    kWorld,       // after the world point, until the frame function returns
    kPost,        // after it (sun, coronas, post effects)
  };
  enum Primitive : uint8_t { kLines = 1, kTriangles = 3 };
  Phase phase = kScene;
  Primitive primitive = kTriangles;
  RenderStates states;
  std::vector<ImmediateVertex> vertices;
  std::vector<uint32_t> indices;  // into vertices, a list of lines or triangles
  // The batch type (game batch), kWaterSource plus the type (water batch),
  // kPlantSource (plants) or 0 (Im3D).
  uint32_t source = 0;
  bool replaced = false;          // the game skipped drawing it
};

// True for the batches the high-level renderer draws itself (and, with
// replace on, has the game skip): everything before the world point, and
// after it Im3D and the game batch's sprites and triangles (shadows, particles,
// lights' beams, the moving fog), until the frame function returns.
bool immediate_taken(const ImmediateBatch& batch);

// The vertices of an RwIm3DTransform call (36-byte RwIm3DVertex), moved to
// world space by `matrix` (an RwMatrix*, or 0 when they already are).
bool read_im3d_vertices(const Guest& g, uint32_t vertices, uint32_t count, uint32_t matrix,
                        std::vector<ImmediateVertex>& out);

// Turns an RwIm3DRenderIndexedPrimitive call into a batch: `type` is
// RenderWare's primitive type (1 line list, 3 triangle list; others fail),
// `indices` u16 into `vertices`, which are copied in.
bool read_im3d_primitive(const Guest& g, uint32_t type, uint32_t indices, uint32_t count,
                         const std::vector<ImmediateVertex>& vertices, ImmediateBatch& out);

// Turns an RwIm3DRenderPrimitive call into a batch: the transformed
// vertices in order as a line list (1), polyline (2), triangle list (3),
// strip (4) or fan (5), as lists. False for other types or too few vertices.
bool read_im3d_list(uint32_t type, const std::vector<ImmediateVertex>& vertices, ImmediateBatch& out);

// ImmediateBatch::source for the water batch: this plus its type.
constexpr uint32_t kWaterSource = 0x100;

// True for the game batch types read_batch understands (sprites, triangles).
bool batch_type_known(uint32_t type);

// Reads the game's primitive batch at `batch` (its count, type and
// elements) into triangles. Sprites become quads facing the camera.
// False for an empty batch or a type batch_type_known rejects.
bool read_batch(const Guest& g, uint32_t batch, const CameraInfo& camera, ImmediateBatch& out);

// True for the water batch types read_water_batch understands (2 and 3, the
// sea's quads).
bool water_type_known(uint32_t type);

// Reads `count` elements of the water batch at `batch` (fn::kQuadBatchRender's
// arguments point at its elements) into triangles, two a quad, as the
// water's vertex program builds them. False for a type water_type_known
// rejects.
bool read_water_batch(const Guest& g, uint32_t batch, uint32_t count, ImmediateBatch& out);

}  // namespace ballas::hlr
