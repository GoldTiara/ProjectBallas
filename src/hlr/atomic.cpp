// SPDX-License-Identifier: GPL-3.0-or-later
#include "hlr/atomic.h"

#include <cstring>

#include "game/sa_engine.h"
#include "hlr/ps2_geometry.h"

namespace ballas::hlr {

namespace sa = game::sa;

namespace {

// RwFrame private flags (the byte at +3): a frame whose modelling matrix
// changed since its world matrix was last worked out is marked to have its
// subtree's LTMs synced, which RenderWare does lazily (RwFrameGetLTM, or the
// dirty list at the next camera update).
constexpr uint8_t kFrameSubtreeSyncLtm = 0x04;

using Rows = float[4][3];

// The frame's world matrix as RwFrameGetLTM gives it: the stored LTM unless
// it or an ancestor is marked stale, else modelling x parent's LTM.
bool frame_ltm(const Guest& g, uint32_t frame, Rows& out, int depth, bool& stale) {
  namespace off = sa::off;
  if (depth > 32 || !g.valid(frame, off::kFrameLTM + 64)) return false;
  const uint32_t parent = g.u32(frame + 4);
  Rows parent_ltm{};
  bool parent_stale = false;
  const bool has_parent = parent && parent != frame && frame_ltm(g, parent, parent_ltm, depth + 1, parent_stale);
  stale = parent_stale || (g.u8(frame + 3) & kFrameSubtreeSyncLtm);
  if (!stale) {
    for (int r = 0; r < 4; ++r)
      for (int c = 0; c < 3; ++c) out[r][c] = g.f32(frame + off::kFrameLTM + 16 * r + 4 * c);
    return true;
  }
  Rows m{};
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 3; ++c) m[r][c] = g.f32(frame + off::kFrameModelling + 16 * r + 4 * c);
  if (!has_parent) {
    std::memcpy(out, m, sizeof m);
    return true;
  }
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 3; ++c) {
      float v = m[r][0] * parent_ltm[0][c] + m[r][1] * parent_ltm[1][c] + m[r][2] * parent_ltm[2][c];
      if (r == 3) v += parent_ltm[3][c];
      out[r][c] = v;
    }
  return true;
}

}  // namespace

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
  // The game may change a frame just before drawing (the 3D markers scale
  // theirs to pulse) and leave its LTM to be synced by the pipeline.
  bool stale = false;
  if (!frame_ltm(g, out.frame, out.world, 0, stale)) { error = "atomic has no frame"; return false; }
  return true;
}

float position_scale(uint32_t pipeline) {
  // Vehicles and skinned peds keep finer positions (librwgta agrees).
  return pipeline == sa::pipe::kVehicle || pipeline == sa::pipe::kSkinPed ? kScaleFine : kScaleWorld;
}

}  // namespace ballas::hlr
