// SPDX-License-Identifier: GPL-3.0-or-later
//
// Decodes RenderWare's native PS2 geometry into host vertex and index
// buffers.
//
// A native RpGeometry has no vertex arrays in main memory. Each mesh (one
// per material) has a RwResEntry holding a DMA template: a chain of DMA tags
// whose VIF codes unpack the vertices into VU1 memory, a batch at a time, and
// start the pipeline's microprogram on each batch. Every batch is a triangle
// strip; a vertex whose ADC flag is set does not close a triangle, which is
// how one batch holds several strips. This file runs the template's VIF codes
// on the host instead and keeps the vertices.
//
// The attribute of each input slot comes from its UNPACK format, which is
// the same for all of the game's PS2All pipelines: slot 0 is the position as
// V4-16 (xyz times the pipeline's scale, w the ADC flag); slot 1 the texture
// coordinates (V2-16, or V4-16 with a second set) in units of 1/4096; slots 2
// and 3 hold, by format, RGBA (V4-8 unsigned), day and night colours
// interleaved byte by byte (V4-16 unsigned), a normal (V4-8 signed, 1/127)
// or skin weights (V4-32). The layout matches librwgta's description of the
// game's pipelines; docs/ENGINE_MAP.md says how it was checked.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "hlr/guest.h"

namespace ballas::hlr {

// Which optional attributes a mesh has.
enum Attr : uint32_t {
  kAttrUv = 1u << 0,
  kAttrUv2 = 1u << 1,
  kAttrColour = 1u << 2,       // RGBA, or the day colour
  kAttrNightColour = 1u << 3,  // the night colour of a day/night pair
  kAttrNormal = 1u << 4,
  kAttrWeights = 1u << 5,
};

struct Vertex {
  float pos[3] = {};
  float uv[2] = {};
  float uv2[2] = {};
  // Colours as the game stores them: 0x80 is 1.0 on the PS2.
  uint8_t colour[4] = {};
  uint8_t night[4] = {};
  float normal[3] = {};
  float weights[4] = {};
  uint8_t bones[4] = {};
};

struct Mesh {
  uint32_t attrs = 0;
  std::vector<Vertex> vertices;
  std::vector<uint32_t> indices;  // triangle list
  uint32_t batches = 0;
};

// Positions are stored as 16-bit integers in units of 1/128 (buildings and
// most of the world) or 1/1024 (vehicles and skinned peds).
constexpr float kScaleWorld = 1.0f / 128.0f;
constexpr float kScaleFine = 1.0f / 1024.0f;

// Runs the DMA template at `tmpl` (a chain of cnt/ref tags ending with ret)
// and appends its batches to `out`. On failure `error` says why and `out`
// may hold the batches before it.
bool decode_mesh_template(const Guest& g, uint32_t tmpl, float position_scale, Mesh& out, std::string& error);

// One mesh of a geometry: its material and decoded data.
struct GeometryMesh {
  uint32_t material = 0;  // RpMaterial*
  Mesh mesh;
};

// True when every mesh of the geometry has its instance data: the game
// builds it the first time the geometry is drawn, so an atomic the game has
// never drawn must be drawn by the game once before it can be decoded.
bool geometry_instanced(const Guest& g, uint32_t geometry);

// Decodes every mesh of the native geometry at `geometry`.
bool decode_geometry(const Guest& g, uint32_t geometry, float position_scale, std::vector<GeometryMesh>& out,
                     std::string& error);

}  // namespace ballas::hlr
