// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the PC control scheme needs to know about the running game, read
// from guest memory once a vblank: is the pause menu open, is the player on
// foot or in a vehicle (and which kind), and can the camera be turned
// directly. Also turns the camera for mouse look. Addresses in
// game/sa_controls.h; only valid for the known executable (SLUS-20946 v3.00).
#pragma once
#include <cstdint>

#include "input/pc_controls.h"
#include "runtime/context.h"

namespace ballas::game {

struct PlayerView {
  input::Activity activity = input::Activity::OnFoot;
  int16_t camera_mode = -1;   // the active CCam's mode, -1 if unknown
  int32_t vehicle_subclass = -1;  // when in a vehicle (sa::controls::VehicleSubclass)
  // The active camera follows the player (on foot or in their vehicle) and
  // takes its angles from the stick: turn_camera() can steer it.
  bool camera_turnable = false;
};

PlayerView read_player_view(Context& c);

// Turns the active camera by yaw (radians, positive to the right) and pitch
// (positive looking up), when read_player_view() said it can. The follow
// cameras work their angles out again each frame from where they stand
// around the target, so the camera's position is moved with the angles.
void turn_camera(Context& c, float yaw, float pitch = 0);

// Mouse look applied once per game frame: queue_camera_turn() adds to a
// pending turn that a hook at the start of the frame's drawing (after the
// game logic of that frame) hands to turn_camera(), so a frame gets the
// whole turn since the last one, whatever the frame rate. The hook then
// holds the camera where the mouse left it: on foot until the mouse moves it
// again, in a vehicle for a moment before the game swings it back behind.
// set_camera_stick(true) while the right stick turns the camera lets the
// stick take over. install_camera_turn_hook() needs the recompiled code
// registered (call it once the game runs); without it, turn at the vblank
// instead.
void queue_camera_turn(float yaw, float pitch = 0);
void set_camera_stick(bool active);
bool install_camera_turn_hook();

}  // namespace ballas::game
