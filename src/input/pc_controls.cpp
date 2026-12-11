// SPDX-License-Identifier: GPL-3.0-or-later
#include "input/pc_controls.h"

#include <algorithm>
#include <iterator>
#include <cmath>

namespace ballas::input {

namespace {

using B = PadInput;
using M = HostInput;

// A key or mouse button pressing a pad button.
struct Bind {
  uint16_t key;    // HID usage id, or 0
  uint8_t mouse;   // HostInput::MouseButton, or 0
  uint16_t button;
};

// Bindings per context. Defaults follow the PC version's (see
// docs/CONTROLS.md for the full table and the PS2 button each one stands for).
constexpr Bind kMenu[] = {
    {key::kUp, 0, B::kUp},           {key::kDown, 0, B::kDown},       {key::kLeft, 0, B::kLeft},
    {key::kRight, 0, B::kRight},     {key::kW, 0, B::kUp},            {key::kS, 0, B::kDown},
    {key::kA, 0, B::kLeft},          {key::kD, 0, B::kRight},         {key::kReturn, 0, B::kCross},
    {key::kSpace, 0, B::kCross},     {0, M::kMouseLeft, B::kCross},   {key::kEscape, 0, B::kTriangle},
    {key::kBackspace, 0, B::kTriangle}, {0, M::kMouseRight, B::kTriangle}, {key::kQ, 0, B::kL1},
    {key::kE, 0, B::kR1},            {key::kTab, 0, B::kSquare},      {key::kF, 0, B::kCircle},
};

// Every gameplay context.
constexpr Bind kGameplay[] = {
    {key::kEscape, 0, B::kStart}, {key::kV, 0, B::kSelect},
    {key::kY, 0, B::kRight},      {key::kN, 0, B::kLeft},  // conversation yes / no, trip skip
};

constexpr Bind kOnFoot[] = {
    {key::kSpace, 0, B::kCross},           // sprint (swim)
    {key::kLeftShift, 0, B::kSquare},      // jump, climb (swim up)
    {key::kF, 0, B::kTriangle},            // enter a vehicle
    {key::kReturn, 0, B::kTriangle},
    {0, M::kMouseLeft, B::kCircle},        // attack, fire (dive)
    {key::kLeftCtrl, 0, B::kCircle},
    {0, M::kMouseRight, B::kR1},           // target, aim
    {key::kTab, 0, B::kL1},                // action, centre the camera
    {key::kC, 0, B::kL3},                  // crouch
    {0, M::kMouseMiddle, B::kR3},          // look behind
    {key::kQ, 0, B::kL2},                  // previous weapon
    {key::kE, 0, B::kR2},                  // next weapon
    {key::kG, 0, B::kUp},                  // recruit (gang)
    {key::kH, 0, B::kDown},                // dismiss (gang)
    {key::kUp, 0, B::kUp},   {key::kDown, 0, B::kDown}, {key::kLeft, 0, B::kLeft}, {key::kRight, 0, B::kRight},
};

constexpr Bind kDriving[] = {
    {key::kW, 0, B::kCross},          {key::kUp, 0, B::kCross},         // accelerate
    {key::kS, 0, B::kSquare},         {key::kDown, 0, B::kSquare},      // brake, reverse
    {key::kSpace, 0, B::kR1},                                           // handbrake
    {0, M::kMouseLeft, B::kCircle},                                     // vehicle weapon
    {key::kLeftCtrl, 0, B::kL1},      {key::kLeftAlt, 0, B::kL1},       // nitro / weapon
    {key::kF, 0, B::kTriangle},       {key::kReturn, 0, B::kTriangle},  // get out
    {key::kQ, 0, B::kL2},             {key::kE, 0, B::kR2},             // look left / right (both: behind)
    {key::kH, 0, B::kL3},             {key::kCapsLock, 0, B::kL3},      // horn, siren
    {key::k2, 0, B::kR3},                                               // sub-mission
    {key::kR, 0, B::kUp},                                               // next radio station
};

constexpr Bind kCycling[] = {
    {key::kW, 0, B::kCross},          {key::kUp, 0, B::kCross},         // pedal
    {key::kS, 0, B::kSquare},         {key::kDown, 0, B::kSquare},      // brake
    {key::kSpace, 0, B::kR1},                                           // handbrake
    {key::kLeftShift, 0, B::kCircle}, {0, M::kMouseLeft, B::kCircle},   // bunnyhop
    {key::kF, 0, B::kTriangle},       {key::kReturn, 0, B::kTriangle},  // get off
    {key::kQ, 0, B::kL2},             {key::kE, 0, B::kR2},             // look left / right
    {key::k2, 0, B::kR3},                                               // sub-mission
};

constexpr Bind kFlying[] = {
    {key::kW, 0, B::kCross},          // thrust, ascend
    {key::kS, 0, B::kSquare},         // reverse thrust, descend
    {key::kQ, 0, B::kL2},             {key::kE, 0, B::kR2},             // rudder
    {0, M::kMouseLeft, B::kCircle},   {key::kLeftAlt, 0, B::kCircle},   // primary weapon
    {key::kLeftCtrl, 0, B::kL1},                                        // other weapon
    {key::kF, 0, B::kTriangle},       {key::kReturn, 0, B::kTriangle},  // get out
    {key::kSpace, 0, B::kL3},                                           // hover (helicopter)
    {key::k2, 0, B::kR3},                                               // landing gear
};

template <size_t N>
uint16_t press(const HostInput& in, const Bind (&binds)[N]) {
  uint16_t buttons = 0;
  for (const Bind& b : binds)
    if ((b.key && in.keys.test(b.key)) || (b.mouse && (in.mouse_buttons & b.mouse))) buttons |= b.button;
  return buttons;
}

// Two keys pulling a stick axis each way: all the way, or `reach` (< 127)
// from the centre.
uint8_t axis(const HostInput& in, uint16_t neg, uint16_t pos, int reach = 127) {
  const bool n = in.keys.test(neg), p = in.keys.test(pos);
  if (n == p) return 0x80;
  if (reach >= 127) return n ? 0x00 : 0xFF;
  return uint8_t(n ? 0x80 - reach : 0x80 + reach);
}

uint8_t axis_any(uint8_t a, uint8_t b) { return a != 0x80 ? a : b; }

// Radians the camera turns per pixel of mouse motion at sensitivity 1 (the
// PC version's default speed is close to this).
constexpr float kRadiansPerPixel = 0.0025f;
// The right stick as the game reads it: how far it is pushed (from the
// centre, out of 127) against how fast it turns the camera (radians per
// vblank), measured with the follow camera. Pushes under 52 are the game's
// dead zone, and the speed grows faster than the push past it.
struct StickPoint {
  float push, speed;
};
constexpr StickPoint kStickCurve[] = {
    {52, 0.0f}, {56, 0.00097f}, {64, 0.0025f}, {80, 0.0076f}, {127, 0.0385f},
};

// The push that turns the camera at `speed` radians per vblank (signed):
// just past the dead zone for the slowest motion, so small mouse moves
// still move the camera.
uint8_t stick_for_speed(float speed) {
  const float v = std::fabs(speed);
  float push = 127;
  for (size_t i = 1; i < std::size(kStickCurve); ++i) {
    const StickPoint& a = kStickCurve[i - 1];
    const StickPoint& b = kStickCurve[i];
    if (v <= b.speed) {
      push = a.push + (b.push - a.push) * (v - a.speed) / (b.speed - a.speed);
      break;
    }
  }
  push = std::max(push, kStickCurve[0].push + 1);
  return uint8_t(std::lround(128.0f + (speed < 0 ? -std::min(push, 128.0f) : std::min(push, 127.0f))));
}

}  // namespace

std::string_view activity_name(Activity a) {
  switch (a) {
    case Activity::Menu: return "menu";
    case Activity::OnFoot: return "on foot";
    case Activity::Driving: return "driving";
    case Activity::Cycling: return "cycling";
    case Activity::Flying: return "flying";
  }
  return "?";
}

bool PcControls::WheelPulse::step() {
  // 3 vblanks held, 3 released: the game samples at 30 fps, so each press
  // and each gap spans at least one of its frames.
  constexpr int kHold = 3, kGap = 3;
  if (phase > 0) {
    if (--phase == 0) phase = -kGap;
    return true;
  }
  if (phase < 0) {
    ++phase;
    return false;
  }
  if (pending > 0) {
    --pending;
    phase = kHold - 1;
    if (phase == 0) phase = -kGap;
    return true;
  }
  return false;
}

PcControls::Output PcControls::update(const HostInput& raw, Activity activity, bool direct_camera) {
  // Keys and buttons held when the pause menu opens or closes stay unused
  // until released: Esc goes back in the menu (Triangle), which closes it
  // from the top level, and the same Esc still held would then pause again
  // (Start) as soon as play resumes.
  const bool menu_now = activity == Activity::Menu;
  if (menu_now != in_menu_) {
    held_keys_ = raw.keys;
    held_mouse_ = raw.mouse_buttons;
    in_menu_ = menu_now;
  }
  held_keys_ &= raw.keys;
  held_mouse_ &= raw.mouse_buttons;
  HostInput in = raw;
  in.keys &= ~held_keys_;
  in.mouse_buttons &= uint8_t(~held_mouse_);

  Output out;
  PadInput& pad = out.pad;
  // Wheel notches queue presses (at most a few, so a fast spin does not keep
  // cycling for seconds afterwards).
  if (in.wheel > 0) wheel_up_.pending = std::min(wheel_up_.pending + in.wheel, 4);
  if (in.wheel < 0) wheel_down_.pending = std::min(wheel_down_.pending - in.wheel, 4);
  const bool wheel_up = wheel_up_.step(), wheel_down = wheel_down_.step();

  if (activity == Activity::Menu) {
    pad.buttons = press(in, kMenu);
    if (wheel_up) pad.buttons |= B::kUp;
    if (wheel_down) pad.buttons |= B::kDown;
    stick_vx_ = stick_vy_ = 0;
    return out;
  }

  pad.buttons = press(in, kGameplay);
  switch (activity) {
    case Activity::Menu: break;
    case Activity::OnFoot:
      pad.buttons |= press(in, kOnFoot);
      // Wheel cycles weapons (PS2: L2 / R2).
      if (wheel_up) pad.buttons |= B::kL2;
      if (wheel_down) pad.buttons |= B::kR2;
      {
        // Left Alt walks: a small push of the stick, as on the pad.
        const int reach = in.keys.test(key::kLeftAlt) ? 48 : 127;
        pad.lx = axis(in, key::kA, key::kD, reach);
        pad.ly = axis(in, key::kW, key::kS, reach);
      }
      break;
    case Activity::Driving:
    case Activity::Cycling:
      pad.buttons |= activity == Activity::Driving ? press(in, kDriving) : press(in, kCycling);
      // Radio stations (PS2: d-pad up / down).
      if (activity == Activity::Driving) {
        if (wheel_up) pad.buttons |= B::kUp;
        if (wheel_down) pad.buttons |= B::kDown;
      }
      pad.lx = axis_any(axis(in, key::kA, key::kD), axis(in, key::kLeft, key::kRight));
      // Leaning forward / back (bikes) and steering up / down: keypad 8 / 5.
      pad.ly = axis(in, key::kKeypad8, key::kKeypad5);
      break;
    case Activity::Flying:
      pad.buttons |= press(in, kFlying);
      pad.lx = axis_any(axis(in, key::kA, key::kD), axis(in, key::kLeft, key::kRight));
      // Pitch: keypad 8 / 5 or the arrows (nose down / up).
      pad.ly = axis_any(axis(in, key::kKeypad8, key::kKeypad5), axis(in, key::kUp, key::kDown));
      break;
  }

  // Right stick: I J K L, then the mouse.
  pad.rx = axis(in, key::kJ, key::kL);
  pad.ry = axis(in, key::kI, key::kK);
  const float dx = in.mouse_dx * options_.mouse_sensitivity;
  const float dy = (options_.invert_mouse_y ? -in.mouse_dy : in.mouse_dy) * options_.mouse_sensitivity;
  if (direct_camera) {
    // Turned directly, as on PC: mouse up looks up.
    out.yaw = dx * kRadiansPerPixel;
    out.pitch = -dy * kRadiansPerPixel;
    stick_vx_ = stick_vy_ = 0;
  } else {
    // Mouse speed, smoothed over a few vblanks, as a stick push that turns
    // the camera about as fast as the mouse moves. Mouse up looks up: the
    // PS2 cameras look up with the stick pulled down.
    stick_vx_ = 0.5f * stick_vx_ + 0.5f * dx;
    stick_vy_ = 0.5f * stick_vy_ - 0.5f * dy;
  }
  if (pad.rx == 0x80 && std::fabs(stick_vx_) > 0.05f) pad.rx = stick_for_speed(stick_vx_ * kRadiansPerPixel);
  if (pad.ry == 0x80 && std::fabs(stick_vy_) > 0.05f) pad.ry = stick_for_speed(stick_vy_ * kRadiansPerPixel);
  return out;
}

std::span<const HelpRow> help() {
  static constexpr HelpRow kRows[] = {
      {"on foot", "W A S D", "move (hold Left Alt to walk)"},
      {"on foot", "Mouse", "turn the camera"},
      {"on foot", "Space", "sprint, swim"},
      {"on foot", "Left Shift", "jump, climb"},
      {"on foot", "F / Enter", "enter a vehicle"},
      {"on foot", "Left mouse / Left Ctrl", "attack, fire"},
      {"on foot", "Right mouse", "target, aim"},
      {"on foot", "Mouse wheel / Q E", "previous / next weapon"},
      {"on foot", "Tab", "action, centre the camera"},
      {"on foot", "C", "crouch"},
      {"on foot", "Middle mouse", "look behind"},
      {"on foot", "G / H", "recruit / dismiss gang members"},
      {"on foot", "Y / N", "answer yes / no"},
      {"driving", "W / S", "accelerate / brake, reverse"},
      {"driving", "A D", "steer"},
      {"driving", "Keypad 8 / 5", "lean forward / back (motorbikes)"},
      {"driving", "Space", "handbrake"},
      {"driving", "Left mouse", "vehicle weapon"},
      {"driving", "Left Ctrl / Left Alt", "nitro, vehicle weapon"},
      {"driving", "Q / E", "look left / right (both: behind)"},
      {"driving", "H / Caps Lock", "horn, siren"},
      {"driving", "R / mouse wheel", "radio station"},
      {"driving", "2", "sub-mission"},
      {"driving", "F / Enter", "get out"},
      {"driving", "Mouse", "look around"},
      {"cycling", "W", "pedal (tap to go faster)"},
      {"cycling", "Left Shift / Left mouse", "bunnyhop"},
      {"flying", "W / S", "thrust, climb / reverse, descend"},
      {"flying", "A D", "roll"},
      {"flying", "Keypad 8 / 5 or Up / Down", "pitch"},
      {"flying", "Q / E", "rudder"},
      {"flying", "Left mouse / Left Alt", "primary weapon"},
      {"flying", "Left Ctrl", "secondary weapon"},
      {"flying", "Space / 2", "hover / landing gear"},
      {"always", "Esc", "pause menu"},
      {"always", "V", "camera view"},
      {"always", "I J K L", "turn the camera without a mouse"},
      {"menus", "Arrows / W A S D / mouse wheel", "move"},
      {"menus", "Enter / Space / left mouse", "select"},
      {"menus", "Esc / Backspace / right mouse", "back"},
  };
  return kRows;
}

}  // namespace ballas::input
