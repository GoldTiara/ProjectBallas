// SPDX-License-Identifier: GPL-3.0-or-later
#include "hlr/camera.h"

#include "game/sa_engine.h"

namespace ballas::hlr {

bool read_camera(const Guest& g, uint32_t camera, CameraInfo& out, std::string& error) {
  namespace sa = game::sa;
  namespace off = sa::off;
  if (!camera) camera = g.u32(sa::var::kSceneCamera);
  if (!g.valid(camera, off::kCameraZShift + 4) || (g.u32(camera) & 0xFF) != 4) { error = "no camera"; return false; }
  const uint32_t frame = g.u32(camera + off::kCameraFrame);
  if (!g.valid(frame, off::kFrameLTM + 64)) { error = "camera has no frame"; return false; }
  out = {};
  out.camera = camera;
  float* rows[4] = {out.right, out.up, out.at, out.pos};
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 3; ++c) rows[r][c] = g.f32(frame + off::kFrameLTM + 16 * r + 4 * c);
  for (int k = 0; k < 2; ++k) {
    out.view_window[k] = g.f32(camera + off::kCameraViewWindow + 4 * k);
    out.view_offset[k] = g.f32(camera + off::kCameraViewOffset + 4 * k);
  }
  out.near_plane = g.f32(camera + off::kCameraNear);
  out.far_plane = g.f32(camera + off::kCameraFar);
  out.fog_plane = g.f32(camera + off::kCameraFog);
  out.z_scale = g.f32(camera + off::kCameraZScale);
  out.z_shift = g.f32(camera + off::kCameraZShift);
  out.perspective = g.u32(camera + off::kCameraProjection) != 2;
  return true;
}

}  // namespace ballas::hlr
