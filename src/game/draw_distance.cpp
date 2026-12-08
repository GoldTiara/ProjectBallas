// SPDX-License-Identifier: GPL-3.0-or-later
#include "game/draw_distance.h"

#include <atomic>
#include <bit>
#include <cmath>

#include "game/sa_engine.h"
#include "runtime/dispatch.h"
#include "runtime/memory.h"

namespace ballas::game {

namespace {

// The game finds what to draw and stream by scanning the view frustum over
// its world grid, cell by cell; a far plane much beyond the map makes that
// scan cover millions of cells (the camera of the loading screens has one).
// So the scaled plane stays within the map's size, and larger planes are
// left as they are.
constexpr float kMaxFar = 3000.0f;

std::atomic<float> g_scale{1.0f};
uint32_t g_fog_written = 0;  // the fog distance as last scaled, so it is scaled once a frame

// RwCameraSetFarClipPlane(camera, f12 far): for the scene camera the far
// plane is scaled, and so is the time cycle's fog distance, which the frame
// code reads right after this call to set the camera's fog plane.
bool on_set_far_clip(Context& c, uint32_t) {
  const float k = g_scale.load(std::memory_order_relaxed);
  if (k == 1.0f || c.gpr[4].uw[0] != mem::read<uint32_t>(c, sa::var::kSceneCamera)) return false;
  const float far = std::bit_cast<float>(c.fpr[12]);
  if (!std::isfinite(far) || far <= 0.0f || far >= kMaxFar) return false;
  c.fpr[12] = std::bit_cast<uint32_t>(std::fmin(far * k, kMaxFar));
  const uint32_t fog_bits = mem::read<uint32_t>(c, sa::var::kTimeCycleFogStart);
  if (fog_bits != g_fog_written) {
    const float fog = std::bit_cast<float>(fog_bits);
    if (std::isfinite(fog) && fog > 0.0f) {
      g_fog_written = std::bit_cast<uint32_t>(fog * k);
      mem::write<uint32_t>(c, sa::var::kTimeCycleFogStart, g_fog_written);
    }
  }
  return false;
}

}  // namespace

DrawDistance::DrawDistance(Context& c) : c_(c) {}

DrawDistance::~DrawDistance() {
  if (installed_) rt::set_entry_hook(0, sa::fn::kRwCameraSetFarClipPlane, nullptr);
}

bool DrawDistance::install() {
  if (!installed_) installed_ = rt::set_entry_hook(0, sa::fn::kRwCameraSetFarClipPlane, on_set_far_clip);
  return installed_;
}

void DrawDistance::set_scale(float scale) {
  if (std::isfinite(scale)) g_scale.store(std::fmin(std::fmax(scale, 0.5f), 4.0f), std::memory_order_relaxed);
}

float DrawDistance::scale() const { return g_scale.load(std::memory_order_relaxed); }

}  // namespace ballas::game
