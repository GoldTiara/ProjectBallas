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

// Turns the active camera sideways by yaw (radians, positive to the right),
// when read_player_view() said it can. The game keeps its own turn speed,
// so a vehicle camera goes on following the vehicle. (The vertical
// angle is left to the stick: the game eases it back to the angle the stick
// last set.)
void turn_camera(Context& c, float yaw);

// Mouse look applied once per game frame: queue_camera_turn() adds to a
// pending turn that a hook at the start of the frame's drawing (after the
// game logic of that frame) hands to turn_camera(), so a frame gets the
// whole turn since the last one, whatever the frame rate.
// install_camera_turn_hook() needs the
// recompiled code registered (call it once the game runs); without it, turn
// at the vblank instead.
void queue_camera_turn(float yaw);
bool install_camera_turn_hook();

}  // namespace ballas::game
