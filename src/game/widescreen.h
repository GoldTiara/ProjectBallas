// SPDX-License-Identifier: GPL-3.0-or-later
//
// Widescreen: the game's own 16:9 mode, shown at 16:9 with a wider view.
//
// The PS2 game has a widescreen option for 16:9 TVs: it keeps drawing a
// 640x448 frame, squeezed horizontally, and lets the TV stretch it; the HUD
// is squeezed to match. Its camera keeps the 4:3 horizontal view and cuts
// the top and bottom. With this on, the option is forced on, the window
// shows the frame at 16:9 (see aspect()), and the camera's horizontal view
// is widened instead (the vertical one stays as at 4:3), as PC widescreen
// fixes do. Every renderer (the GS, the high-level one) follows the
// camera, so nothing else changes.
#pragma once
#include <cstdint>

#include "runtime/context.h"

namespace ballas::game {

class Widescreen {
 public:
  explicit Widescreen(Context& c) : c_(c) {}

  // Hooks the camera's setup; true once done (the recompiled code registers
  // its functions at boot, so call this until it succeeds).
  bool install();

  // On: the game's widescreen option is held on. Off: it is set off once,
  // then left to the game's own menu.
  void set_enabled(bool on);
  bool enabled() const { return enabled_; }

  // Once a vblank.
  void tick();

  // The shape the game draws for, width over height (4:3 until the game has
  // set it).
  float aspect() const;

 private:
  Context& c_;
  bool enabled_ = false;
  bool clear_ = false;  // set the option off at the next tick
  bool installed_ = false;
};

}  // namespace ballas::game
