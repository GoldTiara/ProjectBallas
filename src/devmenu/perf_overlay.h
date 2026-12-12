// SPDX-License-Identifier: GPL-3.0-or-later
//
// The performance overlay: a heads-up display in a corner of the window
// (F3 cycles off / FPS / compact / full) with the frame rate, 1% and 0.1%
// lows, a frame-time graph, CPU, RAM, GPU and VRAM use, and where each
// frame's time goes. The developer menu's Performance tab shows every figure
// and its settings. Figures come from perf/perf_monitor.h.
#pragma once
#include <cstdint>
#include <functional>
#include <string>

#include "perf/perf_monitor.h"

namespace ballas::devmenu {

class PerfOverlay {
 public:
  enum class Mode { kOff, kFps, kCompact, kFull, kCount };
  enum class Corner { kTopLeft, kTopRight, kBottomLeft, kBottomRight, kCount };
  static const char* mode_key(Mode m);       // off | fps | compact | full
  static Mode mode_from_key(const std::string& key);
  static const char* corner_key(Corner c);   // top-left | ...
  static Corner corner_from_key(const std::string& key);

  // What the runner knows about its set-up, for the overlay's header.
  struct Info {
    std::string gpu_name;
    std::string renderer;       // e.g. "Vulkan GS 2x, AA, high-level renderer"
    uint64_t vram_total = 0;    // the GPU's device-local memory, bytes (0: unknown)
    double target_fps = 59.94 / 2;  // the game shows a new frame every second vblank
    std::function<std::string()> resolution;  // internal and window size
  };

  PerfOverlay(const perf::FrameHistory& frames, const perf::SystemSampler& system, Info info);

  Mode mode() const { return mode_; }
  void set_mode(Mode m);
  void cycle_mode();  // F3
  Corner corner() const { return corner_; }
  void set_corner(Corner c);
  // Called when the user changes the mode or the corner (to save them).
  void on_change(std::function<void()> f) { on_change_ = std::move(f); }

  bool visible() const { return mode_ != Mode::kOff; }
  // The heads-up display (between ImGui::NewFrame and Render).
  void draw_hud();
  // The developer menu's Performance tab.
  void draw_tab();

 private:
  struct Averages;
  Averages averages(double seconds) const;
  void draw_graph(float width, float height, double seconds) const;
  void draw_breakdown(const Averages& a, float width) const;
  void draw_details();

  const perf::FrameHistory& frames_;
  const perf::SystemSampler& system_;
  Info info_;
  Mode mode_ = Mode::kOff;
  Corner corner_ = Corner::kTopLeft;
  float graph_seconds_ = 10.0f;
  float summary_seconds_ = 10.0f;
  float alpha_ = 0.55f;
  std::function<void()> on_change_;
};

}  // namespace ballas::devmenu
