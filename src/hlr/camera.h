// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reads the RwCamera the game draws its 3D scene with (Scene.camera).
#pragma once
#include <cstdint>
#include <string>

#include "hlr/guest.h"

namespace ballas::hlr {

struct CameraInfo {
  uint32_t camera = 0;
  // The camera's frame in world space. RenderWare's camera looks along `at`
  // with `up` up; screen right is at x up (RenderWare's own `right` vector
  // points to the screen's left).
  float right[3] = {}, up[3] = {}, at[3] = {}, pos[3] = {};
  float view_window[2] = {};  // tan of the half field of view, x and y
  float view_offset[2] = {};
  float near_plane = 0, far_plane = 0, fog_plane = 0;
  // The GS depth of a point at view distance w is z_scale / w + z_shift
  // (greater is nearer).
  float z_scale = 0, z_shift = 0;
  bool perspective = true;
};

// The camera at `camera`, or Scene.camera when `camera` is 0.
bool read_camera(const Guest& g, uint32_t camera, CameraInfo& out, std::string& error);

}  // namespace ballas::hlr
