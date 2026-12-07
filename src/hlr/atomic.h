// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reads an RpAtomic of the game: what the high-level renderer needs to draw
// it (world matrix, geometry, pipeline). Layouts are in game/sa_engine.h.
#pragma once
#include <cstdint>
#include <string>

#include "hlr/guest.h"

namespace ballas::hlr {

struct AtomicInfo {
  uint32_t atomic = 0, frame = 0, geometry = 0, pipeline = 0, render_callback = 0;
  // World matrix as RenderWare keeps it: rows right, up, at, position; a
  // point p goes to p.x * right + p.y * up + p.z * at + position.
  float world[4][3] = {};
  float sphere[4] = {};  // bounding sphere in object space: centre, radius
};

bool read_atomic(const Guest& g, uint32_t atomic, AtomicInfo& out, std::string& error);

// The scale of the 16-bit positions in the pipeline's instance data.
float position_scale(uint32_t pipeline);

}  // namespace ballas::hlr
