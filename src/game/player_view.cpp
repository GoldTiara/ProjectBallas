// SPDX-License-Identifier: GPL-3.0-or-later
#include "game/player_view.h"

#include <algorithm>
#include <chrono>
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

void turn_camera(Context& c, float yaw, float pitch) {
  if (!std::isfinite(yaw) || !std::isfinite(pitch) || (yaw == 0 && pitch == 0)) return;
  const uint32_t cam = active_cam(c);
  const uint32_t target = mem::read<uint32_t>(c, cam + sc::kCamTargetEntity);
  if (!plausible(target)) return;
  const uint32_t matrix = mem::read<uint32_t>(c, target + sc::kPlaceableMatrix);
  if (!plausible(matrix)) return;
  constexpr float kPi = std::numbers::pi_v<float>;
  // The game's beta grows as the view turns left: subtract to turn right.
  float beta = mem::read<float>(c, cam + sc::kCamBeta) - yaw;
  if (beta > kPi) beta -= 2 * kPi;
  if (beta < -kPi) beta += 2 * kPi;
  const float alpha0 = mem::read<float>(c, cam + sc::kCamAlpha);
  const float alpha = std::clamp(alpha0 + pitch, sc::kCamAlphaMin, sc::kCamAlphaMax);
  mem::write<float>(c, cam + sc::kCamBeta, beta);
  mem::write<float>(c, cam + sc::kCamTrueBeta, beta < 0 ? beta + 2 * kPi : beta);
  if (alpha != alpha0) {
    mem::write<float>(c, cam + sc::kCamAlpha, alpha);
    mem::write<float>(c, cam + sc::kCamTrueAlpha, -alpha);
  }
  // The follow cameras work their angles out again each frame from where they
  // stand around the player or vehicle: move the camera there too, or it
  // eases back to the old angles (and jumps when the next turn comes).
  // Sideways, the camera's points turn about the target.
  const float px = mem::read<float>(c, matrix + sc::kMatrixPos);
  const float py = mem::read<float>(c, matrix + sc::kMatrixPos + 4);
  const float cs = std::cos(-yaw), sn = std::sin(-yaw);
  for (uint32_t point : sc::kCamFollowPoints) {
    const float x = mem::read<float>(c, cam + point) - px;
    const float y = mem::read<float>(c, cam + point + 4) - py;
    mem::write<float>(c, cam + point, px + x * cs - y * sn);
    mem::write<float>(c, cam + point + 4, py + x * sn + y * cs);
  }
  // Up and down, the camera moves on the sphere about the point it looks at
  // (above the target, along the old view direction), keeping its distance.
  float fx = mem::read<float>(c, cam + sc::kCamFront), fy = mem::read<float>(c, cam + sc::kCamFront + 4);
  const float fz = mem::read<float>(c, cam + sc::kCamFront + 8);
  const float h = std::sqrt(fx * fx + fy * fy);
  if (alpha != alpha0 && h > 0.05f) {
    const uint32_t src = cam + sc::kCamFollowPoints[0];
    const float sx = mem::read<float>(c, src), sy = mem::read<float>(c, src + 4), sz = mem::read<float>(c, src + 8);
    const float r = std::sqrt((sx - px) * (sx - px) + (sy - py) * (sy - py));
    const float lz = sz + r * fz / h;  // the look-at point's height
    const float dist = std::sqrt(r * r + (sz - lz) * (sz - lz));
    const float nfx = -std::cos(beta) * std::cos(alpha), nfy = -std::sin(beta) * std::cos(alpha), nfz = std::sin(alpha);
    // Look-at point: along the old direction from the source.
    const float lx = sx + fx / h * r, ly = sy + fy / h * r;
    const float dx = (lx - dist * nfx) - sx, dy = (ly - dist * nfy) - sy, dz = (lz - dist * nfz) - sz;
    for (uint32_t point : sc::kCamFollowPoints) {
      mem::write<float>(c, cam + point, mem::read<float>(c, cam + point) + dx);
      mem::write<float>(c, cam + point + 4, mem::read<float>(c, cam + point + 4) + dy);
      mem::write<float>(c, cam + point + 8, mem::read<float>(c, cam + point + 8) + dz);
    }
    mem::write<float>(c, cam + sc::kCamFront + 8, nfz);
    fx = nfx;
    fy = nfy;
    mem::write<float>(c, cam + sc::kCamFront, fx);
    mem::write<float>(c, cam + sc::kCamFront + 4, fy);
    return;
  }
  // The view direction (horizontal part) follows the new angle.
  mem::write<float>(c, cam + sc::kCamFront, -std::cos(beta) * h);
  mem::write<float>(c, cam + sc::kCamFront + 4, -std::sin(beta) * h);
}

namespace {

// Mouse look, applied once per game frame. After a turn the camera is held
// where the mouse left it: the game would otherwise swing it back (behind
// the vehicle as it drives, and level while walking). On foot it stays
// until the mouse moves it again, as on PC; in a vehicle it is held for a
// moment, then the game brings it back behind the vehicle.
struct MouseLook {
  float pending_yaw = 0, pending_pitch = 0;
  bool stick = false;      // the right stick is turning the camera
  bool holding = false;
  uint32_t target = 0;     // the entity the held camera follows
  int16_t mode = -1;
  float beta = 0, alpha = 0;  // held angles (beta relative to the vehicle's heading in one)
  std::chrono::steady_clock::time_point release;
} g_look;

constexpr auto kVehicleHold = std::chrono::milliseconds(1500);

float wrap_pi(float a) {
  constexpr float kPi = std::numbers::pi_v<float>;
  while (a > kPi) a -= 2 * kPi;
  while (a < -kPi) a += 2 * kPi;
  return a;
}

// The heading of an entity's forward axis, as the camera's beta measures it
// (beta points from the target back to the camera).
float heading(Context& c, uint32_t entity) {
  const uint32_t m = mem::read<uint32_t>(c, entity + sc::kPlaceableMatrix);
  if (!plausible(m)) return 0;
  return std::atan2(mem::read<float>(c, m + sc::kMatrixForward + 4), mem::read<float>(c, m + sc::kMatrixForward));
}

bool on_render_frame(Context& c, uint32_t) {
  MouseLook& l = g_look;
  const PlayerView view = read_player_view(c);
  const uint32_t cam = active_cam(c);
  const uint32_t target = mem::read<uint32_t>(c, cam + sc::kCamTargetEntity);
  const bool on_foot = view.activity == input::Activity::OnFoot;
  if (!view.camera_turnable || l.stick || target != l.target || view.camera_mode != l.mode ||
      (!on_foot && std::chrono::steady_clock::now() > l.release))
    l.holding = false;
  if (!view.camera_turnable) {
    l.pending_yaw = l.pending_pitch = 0;
    return false;
  }
  float yaw = l.pending_yaw, pitch = l.pending_pitch;
  const bool moved = yaw != 0 || pitch != 0;
  l.pending_yaw = l.pending_pitch = 0;
  const float beta = mem::read<float>(c, cam + sc::kCamBeta);
  const float alpha = mem::read<float>(c, cam + sc::kCamAlpha);
  const float base = on_foot ? 0.0f : heading(c, target);
  if (l.holding) {
    // Undo what the game did to the angles since the last frame.
    yaw += wrap_pi(beta - (l.beta + base));
    pitch += l.alpha - alpha;
  }
  if (!moved && !l.holding) return false;
  turn_camera(c, yaw, pitch);
  if (moved) {
    l.holding = true;
    l.target = target;
    l.mode = view.camera_mode;
    l.release = std::chrono::steady_clock::now() + kVehicleHold;
  }
  l.beta = wrap_pi(mem::read<float>(c, cam + sc::kCamBeta) - base);
  l.alpha = mem::read<float>(c, cam + sc::kCamAlpha);
  return false;
}

}  // namespace

void queue_camera_turn(float yaw, float pitch) {
  g_look.pending_yaw += yaw;
  g_look.pending_pitch += pitch;
}

void set_camera_stick(bool active) { g_look.stick = active; }

bool install_camera_turn_hook() { return rt::add_entry_hook(0, sa::fn::kRenderFrame, on_render_frame); }

}  // namespace ballas::game
