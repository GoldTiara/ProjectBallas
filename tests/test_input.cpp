// SPDX-License-Identifier: GPL-3.0-or-later
//
// Tests for the PC control scheme: the key mapping per context and the
// reading of the player's state from (synthetic) guest memory.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "game/player_view.h"
#include "game/sa_controls.h"
#include "input/pc_controls.h"
#include "runtime/memory.h"

using namespace ballas;
using input::Activity;
using input::HostInput;
namespace key = input::key;

static int g_fail = 0, g_ok = 0;

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (cond) ++g_ok;                                                   \
    else {                                                              \
      ++g_fail;                                                         \
      std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
    }                                                                   \
  } while (0)

static HostInput keys(std::initializer_list<uint16_t> ks) {
  HostInput in;
  for (uint16_t k : ks) in.keys.set(k);
  return in;
}

static void test_contexts() {
  input::PcControls pc;
  // W walks on foot (left stick up) and accelerates in a vehicle (cross).
  auto out = pc.update(keys({key::kW}), Activity::OnFoot, false);
  CHECK(out.pad.ly == 0x00 && !(out.pad.buttons & PadInput::kCross));
  out = pc.update(keys({key::kW}), Activity::Driving, false);
  CHECK(out.pad.ly == 0x80 && (out.pad.buttons & PadInput::kCross));
  out = pc.update(keys({key::kW}), Activity::Cycling, false);
  CHECK(out.pad.buttons & PadInput::kCross);
  out = pc.update(keys({key::kS}), Activity::Driving, false);
  CHECK(out.pad.buttons == PadInput::kSquare);
  // Space sprints on foot, is the handbrake in a vehicle.
  out = pc.update(keys({key::kSpace}), Activity::OnFoot, false);
  CHECK(out.pad.buttons == PadInput::kCross);
  out = pc.update(keys({key::kSpace}), Activity::Driving, false);
  CHECK(out.pad.buttons == PadInput::kR1);
  // Left Shift jumps on foot, bunnyhops on a bicycle.
  out = pc.update(keys({key::kLeftShift}), Activity::OnFoot, false);
  CHECK(out.pad.buttons == PadInput::kSquare);
  out = pc.update(keys({key::kLeftShift}), Activity::Cycling, false);
  CHECK(out.pad.buttons == PadInput::kCircle);
  // A / D steer; keypad 8 / 5 lean.
  out = pc.update(keys({key::kD, key::kKeypad8}), Activity::Driving, false);
  CHECK(out.pad.lx == 0xFF && out.pad.ly == 0x00);
  // Left Alt walks: a partial push.
  out = pc.update(keys({key::kW, key::kLeftAlt}), Activity::OnFoot, false);
  CHECK(out.pad.ly > 0x00 && out.pad.ly < 0x60);
  // Mouse buttons.
  HostInput m;
  m.mouse_buttons = HostInput::kMouseLeft | HostInput::kMouseRight;
  out = pc.update(m, Activity::OnFoot, false);
  CHECK(out.pad.buttons == (PadInput::kCircle | PadInput::kR1));
  // Esc opens the pause menu; in the menu it goes back and Enter selects.
  out = pc.update(keys({key::kEscape}), Activity::OnFoot, false);
  CHECK(out.pad.buttons == PadInput::kStart);
  pc.update(HostInput{}, Activity::Menu, false);  // released as the menu opens
  out = pc.update(keys({key::kEscape}), Activity::Menu, false);
  CHECK(out.pad.buttons == PadInput::kTriangle);
  out = pc.update(keys({key::kReturn}), Activity::Menu, false);
  CHECK(out.pad.buttons == PadInput::kCross);
  pc.update(HostInput{}, Activity::OnFoot, false);
  out = pc.update(keys({key::kReturn}), Activity::OnFoot, false);
  CHECK(out.pad.buttons == PadInput::kTriangle);
}

static void test_mouse() {
  input::PcControls pc;
  HostInput m;
  m.mouse_dx = 100;
  m.mouse_dy = -40;  // moved up
  auto out = pc.update(m, Activity::OnFoot, true);
  // Directly, both ways: mouse right turns right, mouse up looks up; the
  // stick stays centred.
  CHECK(out.yaw > 0 && out.pitch > 0 && out.pad.rx == 0x80 && out.pad.ry == 0x80);
  // Twice the sensitivity, twice the turn; inverted Y flips the pitch.
  input::PcControls fast({2.0f, true});
  auto out2 = fast.update(m, Activity::OnFoot, true);
  CHECK(std::fabs(out2.yaw - 2 * out.yaw) < 1e-6f && std::fabs(out2.pitch + 2 * out.pitch) < 1e-6f);
  // Without direct camera control the mouse pushes the right stick.
  out = pc.update(m, Activity::Driving, false);
  CHECK(out.yaw == 0 && out.pitch == 0 && out.pad.rx > 0x80 && out.pad.ry > 0x80);  // mouse up: stick down
  // A one-pixel move still gets past the game's dead zone (52).
  input::PcControls slow;
  HostInput tiny;
  tiny.mouse_dx = 1;
  out = slow.update(tiny, Activity::OnFoot, false);
  CHECK(out.pad.rx > 0x80 + 52 && out.pad.rx < 0x80 + 64);
  // ... and lets go once the mouse stops.
  for (int i = 0; i < 20; ++i) out = pc.update(HostInput{}, Activity::Driving, false);
  CHECK(out.pad.rx == 0x80 && out.pad.ry == 0x80);
}

static void test_wheel() {
  input::PcControls pc;
  HostInput w;
  w.wheel = 2;
  // Two notches: two separate presses of L2 (previous weapon) on foot.
  int presses = 0;
  bool was = false;
  for (int i = 0; i < 30; ++i) {
    const auto out = pc.update(i == 0 ? w : HostInput{}, Activity::OnFoot, false);
    const bool held = out.pad.buttons & PadInput::kL2;
    if (held && !was) ++presses;
    was = held;
  }
  CHECK(presses == 2);
  // In a car the wheel changes the radio station (d-pad down).
  w.wheel = -1;
  auto out = pc.update(w, Activity::Driving, false);
  CHECK(out.pad.buttons & PadInput::kDown);
}

static void test_player_view() {
  namespace sc = game::sa::controls;
  std::vector<uint8_t> rdram(kRdramSize), scratch(kScratchSize);
  auto ctx = std::make_unique<Context>();
  Context& c = *ctx;
  c.reset();
  c.rdram = rdram.data();
  c.scratch = scratch.data();
  const uint32_t ped = 0x00E00000, vehicle = 0x00F00000;
  const uint32_t cam = sc::kTheCamera + sc::kCameraCams;  // cam 0 active
  mem::write<uint32_t>(c, sc::kPlayers, ped);
  mem::write<int16_t>(c, cam + sc::kCamMode, sc::kModeFollowPed);
  mem::write<uint32_t>(c, cam + sc::kCamTargetEntity, ped);
  auto v = game::read_player_view(c);
  CHECK(v.activity == Activity::OnFoot && v.camera_turnable);
  // Seated on a BMX.
  mem::write<uint32_t>(c, ped + sc::kPedFlags, sc::kPedFlagInVehicle);
  mem::write<uint32_t>(c, ped + sc::kPedVehicle, vehicle);
  mem::write<uint32_t>(c, vehicle + sc::kVehicleSubclass, sc::kBmx);
  mem::write<int16_t>(c, cam + sc::kCamMode, sc::kModeCamOnAString);
  v = game::read_player_view(c);
  CHECK(v.activity == Activity::Cycling && !v.camera_turnable);  // the camera still looks at the ped
  mem::write<uint32_t>(c, cam + sc::kCamTargetEntity, vehicle);
  v = game::read_player_view(c);
  CHECK(v.activity == Activity::Cycling && v.camera_turnable);
  mem::write<uint32_t>(c, vehicle + sc::kVehicleSubclass, sc::kHeli);
  CHECK(game::read_player_view(c).activity == Activity::Flying);
  mem::write<uint32_t>(c, vehicle + sc::kVehicleSubclass, sc::kAutomobile);
  CHECK(game::read_player_view(c).activity == Activity::Driving);
  // The vehicle pointer alone (getting in) is still on foot.
  mem::write<uint32_t>(c, ped + sc::kPedFlags, 0);
  CHECK(game::read_player_view(c).activity == Activity::OnFoot);
  // Paused.
  mem::write<uint8_t>(c, sc::kGp + sc::kUserPauseGp, 1);
  CHECK(game::read_player_view(c).activity == Activity::Menu);
  // Turning right lowers beta, keeps the game's own turn speed, and swings
  // the camera's position about the target; it wraps.
  const uint32_t matrix = 0x00F10000;
  mem::write<uint32_t>(c, vehicle + sc::kPlaceableMatrix, matrix);
  mem::write<float>(c, matrix + sc::kMatrixPos, 10.0f);
  mem::write<float>(c, matrix + sc::kMatrixPos + 4, 20.0f);
  const uint32_t src = cam + sc::kCamFollowPoints[0];
  mem::write<float>(c, src, 10.0f - 4.0f);  // 4 units behind along -x, looking along +x
  mem::write<float>(c, src + 4, 20.0f);
  mem::write<float>(c, cam + sc::kCamFront, 1.0f);
  mem::write<float>(c, cam + sc::kCamBeta, 1.0f);
  mem::write<float>(c, cam + sc::kCamBetaSpeed, 0.3f);
  game::turn_camera(c, 0.25f);
  CHECK(std::fabs(mem::read<float>(c, cam + sc::kCamBeta) - 0.75f) < 1e-6f);
  CHECK(mem::read<float>(c, cam + sc::kCamBetaSpeed) == 0.3f);
  const float sx = mem::read<float>(c, src) - 10.0f, sy = mem::read<float>(c, src + 4) - 20.0f;
  CHECK(std::fabs(std::hypot(sx, sy) - 4.0f) < 1e-4f && std::fabs(std::atan2(sy, sx) - (3.14159265f - 0.25f)) < 1e-4f);
  mem::write<float>(c, cam + sc::kCamBeta, -3.0f);
  game::turn_camera(c, 0.5f);
  CHECK(mem::read<float>(c, cam + sc::kCamBeta) > 2.5f);
  // Looking up raises alpha, within the game's limits.
  mem::write<float>(c, cam + sc::kCamAlpha, 0.0f);
  game::turn_camera(c, 0.0f, 0.1f);
  CHECK(std::fabs(mem::read<float>(c, cam + sc::kCamAlpha) - 0.1f) < 1e-6f);
  game::turn_camera(c, 0.0f, 5.0f);
  CHECK(mem::read<float>(c, cam + sc::kCamAlpha) == sc::kCamAlphaMax);
}

// Esc closes the pause menu (Triangle at its top level); still held when
// play resumes, it must not pause again until it is pressed anew.
static void test_menu_edges() {
  input::PcControls pc;
  auto out = pc.update(keys({key::kEscape}), Activity::OnFoot, false);
  CHECK(out.pad.buttons == PadInput::kStart);
  // The menu opens while Esc is still down: no Triangle yet.
  out = pc.update(keys({key::kEscape}), Activity::Menu, false);
  CHECK(out.pad.buttons == 0);
  out = pc.update(HostInput{}, Activity::Menu, false);
  out = pc.update(keys({key::kEscape}), Activity::Menu, false);
  CHECK(out.pad.buttons == PadInput::kTriangle);
  // The menu closed under the held Esc: no Start.
  out = pc.update(keys({key::kEscape}), Activity::OnFoot, false);
  CHECK(out.pad.buttons == 0);
  out = pc.update(HostInput{}, Activity::OnFoot, false);
  out = pc.update(keys({key::kEscape}), Activity::OnFoot, false);
  CHECK(out.pad.buttons == PadInput::kStart);
  // Getting into a car does not drop a held W.
  out = pc.update(keys({key::kW}), Activity::OnFoot, false);
  out = pc.update(keys({key::kW}), Activity::Driving, false);
  CHECK(out.pad.buttons & PadInput::kCross);
}

int main() {
  test_menu_edges();
  test_contexts();
  test_mouse();
  test_wheel();
  test_player_view();
  std::printf("%d passed, %d failed\n", g_ok, g_fail);
  return g_fail ? 1 : 0;
}
