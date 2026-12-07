// SPDX-License-Identifier: GPL-3.0-or-later
//
// Host window: an SDL3 window presenting frames through Vulkan. For now it
// shows the GS display output produced by the reference rasterizer: each
// frame is uploaded as an image and blitted (scaled) to the swapchain.
#pragma once
#include <cstdint>
#include <memory>
#include <string>

#include "common/pad_input.h"

namespace ballas::host {

class Display {
 public:
  Display();
  ~Display();
  Display(const Display&) = delete;
  Display& operator=(const Display&) = delete;

  // Opens the window. On failure returns false and fills *error.
  bool open(const std::string& title, int width, int height, std::string* error);

  // Shows a width x height RGBA8 frame (R in the low byte). Returns false
  // once the window has been closed.
  bool present(const uint32_t* rgba, int width, int height);

  // Handles window events; returns false once the user closed the window.
  bool pump_events();

  // The controller as the keyboard and the first connected gamepad hold it
  // now (keys and gamepad are merged). Up to date as of the last
  // present() or pump_events(). Neutral when the window is not focused.
  PadInput pad() const;

  // True once per press of function key Fn (1-12) since the last call.
  bool take_function_key(int n);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace ballas::host
