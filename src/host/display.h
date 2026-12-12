// SPDX-License-Identifier: GPL-3.0-or-later
//
// Host window: an SDL3 window presenting frames through Vulkan. A frame is
// copied into an image and blitted (scaled) to the swapchain: from host
// memory (the software GS), or, on the renderers' own device, straight from
// the buffer the Vulkan GS built it in.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "common/pad_input.h"
#include "gpu/vulkan_device.h"
#include "input/pc_controls.h"

namespace ballas::host {

class Display {
 public:
  Display();
  ~Display();
  Display(const Display&) = delete;
  Display& operator=(const Display&) = delete;

  // Opens the window. On failure returns false and fills *error.
  bool open(const std::string& title, int width, int height, std::string* error);

  // Or presents from the renderers' device, so frames they leave on the GPU
  // reach the screen without a copy through host memory: open_window(), then
  // vulkan_target() for creating the device, then attach() it.
  bool open_window(const std::string& title, int width, int height, std::string* error);
  bool vulkan_target(gpu::VulkanDevice::Window& out, std::string* error);
  // The height in pixels of the screen the window is on (the largest it can
  // be shown at), or 0 before a window is open or when unknown.
  int screen_height() const;
  // Shows the window over the whole screen (borderless, at the desktop's
  // resolution) or back as a window. F11 switches it too.
  void set_fullscreen(bool on);
  bool attach(std::shared_ptr<gpu::VulkanDevice> device, std::string* error);

  // Shows a width x height RGBA8 frame (R in the low byte). Returns false
  // once the window has been closed.
  bool present(const uint32_t* rgba, int width, int height);
  // Shows a width x height RGBA8 frame from a buffer on the attached device,
  // written by work already submitted to its queue. Returns false once the
  // window has been closed.
  bool present_buffer(VkBuffer buffer, int width, int height);

  // The shape the frame is shown at, width over height: 4:3 by default, 16:9
  // when the game draws for a widescreen TV (squeezed horizontally, as the
  // PS2 sent it to the TV to stretch).
  void set_aspect(float aspect);

  // Handles window events; returns false once the user closed the window.
  bool pump_events();

  // The controller as the keyboard and the first connected gamepad hold it
  // now (keys and gamepad are merged). Up to date as of the last
  // present() or pump_events(). Neutral when the window is not focused.
  PadInput pad() const;

  // True once per press of function key Fn (1-12) since the last call.
  bool take_function_key(int n);

  // For the PC control scheme (input/pc_controls.h): the keyboard and mouse
  // since the last call (motion and wheel are consumed), and the first
  // gamepad alone. Both neutral when the window is not focused.
  input::HostInput take_host_input();
  PadInput gamepad_pad() const;
  // Mouse look: hides the pointer and reports relative motion while the
  // window has focus.
  void set_mouse_captured(bool captured);

  // Developer overlay: Dear ImGui drawn over the game picture. `draw` makes
  // the ImGui calls for one frame; it runs inside present() on the caller's
  // thread while the overlay is open. F1 (or the gamepad's guide button)
  // opens and closes it; while it is open the game gets a neutral pad, and
  // keyboard, mouse and gamepad go to the overlay.
  void set_overlay(std::function<void()> draw);
  bool overlay_open() const;
  void set_overlay_open(bool open);

  // Heads-up display: ImGui drawn over the game picture whether or not the
  // overlay is open, taking no input (the performance overlay). `visible`
  // is asked every frame; while it is true, `draw` makes that frame's ImGui
  // calls before the overlay's own.
  void set_hud(std::function<bool()> visible, std::function<void()> draw);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace ballas::host
