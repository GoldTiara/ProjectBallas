// SPDX-License-Identifier: GPL-3.0-or-later
#include "hlr/atomic.h"

#include "game/sa_engine.h"
#include "hlr/ps2_geometry.h"

namespace ballas::hlr {

namespace sa = game::sa;

bool read_atomic(const Guest& g, uint32_t atomic, AtomicInfo& out, std::string& error) {
  namespace off = sa::off;
  if (!g.valid(atomic, off::kAtomicPipeline + 4)) { error = "atomic out of memory"; return false; }
  if ((g.u32(atomic) & 0xFF) != 1 || g.u32(atomic + off::kAtomicSync) != sa::fn::kAtomicSyncFrame) {
    error = "not an atomic";
    return false;
  }
  out = {};
  out.atomic = atomic;
  out.frame = g.u32(atomic + off::kAtomicFrame);
  out.geometry = g.u32(atomic + off::kAtomicGeometry);
  out.pipeline = g.u32(atomic + off::kAtomicPipeline);
  out.render_callback = g.u32(atomic + off::kAtomicRenderCallBack);
  for (int k = 0; k < 4; ++k) out.sphere[k] = g.f32(atomic + off::kAtomicBoundingSphere + 4 * k);
  if (!g.valid(out.frame, off::kFrameLTM + 64)) { error = "atomic has no frame"; return false; }
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 3; ++c) out.world[r][c] = g.f32(out.frame + off::kFrameLTM + 16 * r + 4 * c);
  return true;
}

float position_scale(uint32_t pipeline) {
  // Vehicles and skinned peds keep finer positions (librwgta agrees).
  return pipeline == sa::pipe::kVehicle || pipeline == sa::pipe::kSkinPed ? kScaleFine : kScaleWorld;
}

}  // namespace ballas::hlr
