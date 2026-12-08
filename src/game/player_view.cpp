// SPDX-License-Identifier: GPL-3.0-or-later
#include "game/player_view.h"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "game/sa_controls.h"
#include "game/sa_engine.h"
#include "runtime/dispatch.h"
#include "runtime/memory.h"

namespace ballas::game {

namespace sc = sa::controls;

namespace {

// A pointer into main memory the game's heap could hold.
bool plausible(uint32_t p) { return p >= 0x00100000u && p < 0x02000000u && (p & 3) == 0; }

uint32_t active_cam(Context& c) {
  const uint8_t index = mem::read<uint8_t>(c, sc::kTheCamera + sc::kCameraActiveCam);
  return sc::kTheCamera + sc::kCameraCams + std::min<uint32_t>(index, 2) * sc::kCamSize;
}

}  // namespace

PlayerView read_player_view(Context& c) {
  PlayerView v;
  if (mem::read<uint8_t>(c, sc::kGp + sc::kUserPauseGp)) {
    v.activity = input::Activity::Menu;
    return v;
  }
  const uint32_t cam = active_cam(c);
  v.camera_mode = mem::read<int16_t>(c, cam + sc::kCamMode);
  const uint32_t ped = mem::read<uint32_t>(c, sc::kPlayers);
  if (!plausible(ped)) return v;
  const uint32_t flags = mem::read<uint32_t>(c, ped + sc::kPedFlags);
  const uint32_t vehicle = mem::read<uint32_t>(c, ped + sc::kPedVehicle);
  if ((flags & sc::kPedFlagInVehicle) && plausible(vehicle)) {
    v.vehicle_subclass = int32_t(mem::read<uint32_t>(c, vehicle + sc::kVehicleSubclass));
    switch (v.vehicle_subclass) {
      case sc::kBmx: v.activity = input::Activity::Cycling; break;
      case sc::kHeli:
      case sc::kPlane:
      case sc::kRcHeli:
      case sc::kRcPlane: v.activity = input::Activity::Flying; break;
      default: v.activity = input::Activity::Driving; break;
    }
  }
  // Mouse look steers the camera that follows the player on foot or their
  // vehicle (which swings back behind the vehicle by itself, as with the
  // stick); other modes (aiming, cutscenes, fixed cameras) get the mouse as
  // a stick.
  const uint32_t target = mem::read<uint32_t>(c, cam + sc::kCamTargetEntity);
  if (v.activity == input::Activity::OnFoot)
    v.camera_turnable = v.camera_mode == sc::kModeFollowPed && target == ped;
  else if (v.activity != input::Activity::Menu)
    v.camera_turnable = (v.camera_mode == sc::kModeCamOnAString || v.camera_mode == sc::kModeBehindCar ||
                         v.camera_mode == sc::kModeBehindBoat) &&
                        target == vehicle;
  return v;
}

void turn_camera(Context& c, float yaw) {
  if (yaw == 0 || !std::isfinite(yaw)) return;
  const uint32_t cam = active_cam(c);
  // The game's beta grows as the view turns left: subtract to turn right.
  float beta = mem::read<float>(c, cam + sc::kCamBeta) - yaw;
  constexpr float kPi = std::numbers::pi_v<float>;
  if (beta > kPi) beta -= 2 * kPi;
  if (beta < -kPi) beta += 2 * kPi;
  mem::write<float>(c, cam + sc::kCamBeta, beta);
  mem::write<float>(c, cam + sc::kCamTrueBeta, beta < 0 ? beta + 2 * kPi : beta);
  // On foot the camera works its angle out again each frame from where it
  // stands around the player: move it there too, or it eases back to the
  // old angle (and jumps when the next turn comes).
  if (mem::read<int16_t>(c, cam + sc::kCamMode) != sc::kModeFollowPed) return;
  const uint32_t target = mem::read<uint32_t>(c, cam + sc::kCamTargetEntity);
  if (!plausible(target)) return;
  const uint32_t matrix = mem::read<uint32_t>(c, target + sc::kPlaceableMatrix);
  if (!plausible(matrix)) return;
  const float px = mem::read<float>(c, matrix + sc::kMatrixPos);
  const float py = mem::read<float>(c, matrix + sc::kMatrixPos + 4);
  const float cs = std::cos(-yaw), sn = std::sin(-yaw);
  for (uint32_t point : sc::kCamFollowPoints) {
    const float x = mem::read<float>(c, cam + point) - px;
    const float y = mem::read<float>(c, cam + point + 4) - py;
    mem::write<float>(c, cam + point, px + x * cs - y * sn);
    mem::write<float>(c, cam + point + 4, py + x * sn + y * cs);
  }
  // The view direction (horizontal part) follows the new angle.
  const float fx = mem::read<float>(c, cam + sc::kCamFront), fy = mem::read<float>(c, cam + sc::kCamFront + 4);
  const float h = std::sqrt(fx * fx + fy * fy);
  mem::write<float>(c, cam + sc::kCamFront, -std::cos(beta) * h);
  mem::write<float>(c, cam + sc::kCamFront + 4, -std::sin(beta) * h);
}

namespace {
float g_pending_yaw = 0;

bool on_render_frame(Context& c, uint32_t) {
  if (g_pending_yaw != 0) {
    if (read_player_view(c).camera_turnable) turn_camera(c, g_pending_yaw);
    g_pending_yaw = 0;
  }
  return false;
}
}  // namespace

void queue_camera_turn(float yaw) { g_pending_yaw += yaw; }

bool install_camera_turn_hook() { return rt::add_entry_hook(0, sa::fn::kRenderFrame, on_render_frame); }

}  // namespace ballas::game
