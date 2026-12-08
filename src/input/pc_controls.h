// SPDX-License-Identifier: GPL-3.0-or-later
//
// The PC control scheme: keyboard and mouse played the way the PC version
// of the game plays, turned into the DualShock 2 state the PS2 game reads.
//
// The PS2 game gives each pad button a different job on foot and in a
// vehicle (Cross sprints on foot and accelerates in a car), while a PC
// player expects one key per job (W walks forward and accelerates). So the
// keys are bound to jobs per context, the way the PC version's own control
// manager does it: the runner reads where the player is (game/player_view.h)
// and this class presses the pad buttons that do the job there. The mouse
// turns the camera directly when the game's camera allows it, and pushes the
// right stick otherwise.
//
// No SDL here: keys are USB HID usage ids (the same numbers as SDL
// scancodes), so the mapping can be tested without a window.
#pragma once
#include <bitset>
#include <cstdint>
#include <span>
#include <string_view>

#include "common/pad_input.h"

namespace ballas::input {

// USB HID keyboard usage ids of the keys the scheme uses.
namespace key {
constexpr uint16_t kA = 4, kB = 5, kC = 6, kD = 7, kE = 8, kF = 9, kG = 10, kH = 11, kI = 12, kJ = 13,
                   kK = 14, kL = 15, kN = 17, kQ = 20, kR = 21, kS = 22, kV = 25, kW = 26, kY = 28;
constexpr uint16_t k2 = 31;
constexpr uint16_t kReturn = 40, kEscape = 41, kBackspace = 42, kTab = 43, kSpace = 44, kCapsLock = 57;
constexpr uint16_t kRight = 79, kLeft = 80, kDown = 81, kUp = 82;
constexpr uint16_t kKeypad5 = 93, kKeypad8 = 96;
constexpr uint16_t kLeftCtrl = 224, kLeftShift = 225, kLeftAlt = 226;
}  // namespace key

// Keyboard and mouse as the window saw them since the last frame.
struct HostInput {
  enum MouseButton : uint8_t { kMouseLeft = 1, kMouseMiddle = 2, kMouseRight = 4 };
  std::bitset<256> keys;      // held keys, by HID usage id
  uint8_t mouse_buttons = 0;  // held buttons
  float mouse_dx = 0, mouse_dy = 0;  // relative motion in pixels (y grows downwards)
  int wheel = 0;                     // notches scrolled, positive away from the user
};

// What the player is doing, which decides what each key does.
enum class Activity {
  Menu,      // the pause menu is open
  OnFoot,    // on foot (also swimming), or no player yet
  Driving,   // car, motorbike, boat, quad, train
  Cycling,   // bicycle
  Flying,    // helicopter or plane
};
std::string_view activity_name(Activity a);

struct PcControlsOptions {
  float mouse_sensitivity = 1.0f;  // 1 = the PC version's default speed
  bool invert_mouse_y = false;
};

class PcControls {
 public:
  explicit PcControls(PcControlsOptions options = {}) : options_(options) {}
  void set_options(const PcControlsOptions& o) { options_ = o; }

  struct Output {
    PadInput pad;
    // Horizontal camera turn the mouse asks for this frame, in radians
    // (positive to the right). Only set when the caller said the camera can
    // be turned directly; otherwise the mouse is in pad.rx. Vertical motion
    // always goes through the right stick (pad.ry): the follow camera eases
    // back to the angle the stick last set, so only the stick moves it for
    // good.
    float yaw = 0;
  };

  // One frame (vblank). direct_camera: the camera follows the player on foot
  // and the caller can turn it itself; the mouse then turns it directly
  // sideways, and up / down the way the PC version does (mouse up looks up).
  Output update(const HostInput& in, Activity activity, bool direct_camera);

 private:
  // A wheel notch becomes a short press of a pad button (the game reacts to
  // presses it sees on a frame, at 30 frames a second).
  struct WheelPulse {
    int pending = 0;  // notches still to send
    int phase = 0;    // vblanks left in the current press (> 0) or gap (< 0)
    bool step();      // advances one vblank; true while the button is held
  };

  PcControlsOptions options_;
  WheelPulse wheel_up_, wheel_down_;
  float stick_vx_ = 0, stick_vy_ = 0;  // smoothed mouse speed for the right stick
  // Keys held across the pause menu opening or closing, ignored until
  // released.
  bool in_menu_ = false;
  std::bitset<256> held_keys_;
  uint8_t held_mouse_ = 0;
};

// The scheme's keys in words, for the launcher's key list.
struct HelpRow {
  std::string_view when;  // on foot, driving, cycling, flying, menus, always
  std::string_view keys;
  std::string_view action;
};
std::span<const HelpRow> help();

}  // namespace ballas::input
