// SPDX-License-Identifier: GPL-3.0-or-later
//
// Performance monitor behind the in-game performance overlay (F3): frame
// times with where each frame's time went, and the process's CPU, memory and
// GPU use as Linux reports them (/proc, DRM fdinfo, the GPU's sysfs).
// Nothing here draws: devmenu/perf_overlay.* shows it.
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace ballas::perf {

// One frame shown in the window, in milliseconds. Fields that a run cannot
// measure stay negative.
struct FrameSample {
  float frame_ms = 0;       // wall time since the previous frame was shown
  float present_ms = -1;    // handing the frame to the window (waits for the GPU when it lags)
  float idle_ms = -1;       // the emulator sleeping, ahead of the PS2 clock
  float vu1_ms = -1;        // VU1 microprograms (CPU)
  float hlr_cpu_ms = -1;    // the high-level renderer building its frame (CPU)
  float gs_gpu_ms = -1;     // the GS emulator's batches on the GPU
  float gs_wait_ms = -1;    // the game thread waiting for those batches
  float hlr_gpu_ms = -1;    // waiting for the high-level renderer's GPU work
  uint32_t gs_prims = 0;    // GS primitives drawn
  uint32_t hlr_draws = 0;   // high-level renderer draw calls
  uint32_t hlr_triangles = 0;
  uint64_t vblank = 0;      // the PS2 clock when it was shown (game speed)
};

// The last kCapacity frames, oldest first.
class FrameHistory {
 public:
  static constexpr size_t kCapacity = 2048;
  void push(const FrameSample& s);
  size_t size() const { return count_; }
  const FrameSample& at(size_t i) const { return ring_[(head_ + kCapacity - count_ + i) % kCapacity]; }
  const FrameSample& last() const { return at(count_ - 1); }
  void clear() { count_ = 0; }

 private:
  FrameSample ring_[kCapacity];
  size_t head_ = 0, count_ = 0;
};

// Frame-rate figures over a window of frames.
struct FrameSummary {
  size_t frames = 0;
  double seconds = 0;     // wall time the frames cover
  double avg_fps = 0;     // frames / seconds
  double avg_ms = 0;
  double low1_fps = 0;    // 1% low: the frame rate of the slowest 1% of frames (mean of their times)
  double low01_fps = 0;   // 0.1% low, likewise
  double min_fps = 0;     // the single slowest frame
  double max_ms = 0;
  double p99_ms = 0;      // 99th percentile frame time
  double stdev_ms = 0;    // frame-time spread: high means stutter even at a good average
};
// Over the newest frames of `h` that fit in `seconds` of wall time (all of
// them when seconds <= 0).
FrameSummary summarize(const FrameHistory& h, double seconds);
// Over frame times given directly (for tests).
FrameSummary summarize(const std::vector<float>& frame_ms);

// What one DRM client (an open GPU device file) reports in
// /proc/<pid>/fdinfo/<fd>, per the kernel's drm-usage-stats format.
struct DrmClient {
  std::string driver, pdev;  // drm-driver, drm-pdev (PCI address)
  uint64_t client_id = 0;
  bool has_id = false;
  // Engine time: drm-engine-<e> in ns (i915, amdgpu, msm, ...), or
  // drm-cycles-<e> over drm-total-cycles-<e> (xe).
  struct Engine {
    uint64_t busy = 0;    // ns, or cycles
    uint64_t total = 0;   // cycles counter (xe); 0 when `busy` is ns
    uint32_t capacity = 1;
  };
  std::map<std::string, Engine, std::less<>> engines;
  uint64_t vram_bytes = 0;  // resident in the GPU's own memory (vram*, local*)
  uint64_t gtt_bytes = 0;   // resident in system memory mapped for the GPU
};
bool parse_fdinfo(std::string_view text, DrmClient& out);

// The machine and the process, sampled a few times a second.
struct SystemStats {
  bool valid = false;
  int cores = 1;
  double process_cpu = -1;      // % of one core, every thread of ours
  double main_thread_cpu = -1;  // % of one core: the thread that runs the game (EE, VU1, GS front end)
  double system_cpu = -1;       // % of every core, the whole machine
  struct Thread {
    std::string name;
    double cpu = 0;  // % of one core
  };
  std::vector<Thread> threads;  // ours, busiest first
  uint64_t rss_bytes = 0;       // our resident memory
  uint64_t ram_total = 0, ram_available = 0;
  // GPU (DRM fdinfo; absent with drivers that do not report it).
  std::string gpu_driver;
  double gpu_busy = -1;         // % of the busiest engine, our work only
  std::vector<std::pair<std::string, double>> gpu_engines;  // name, % busy
  uint64_t vram_bytes = 0;      // ours, resident in VRAM
  uint64_t gtt_bytes = 0;
  bool have_vram = false;
  // The GPU's own sensors (hwmon / sysfs; absent where not exposed).
  double gpu_temp_c = -1;
  double gpu_power_w = -1;
  double gpu_freq_mhz = -1;
};

class SystemSampler {
 public:
  // Call on the thread that runs the game: its CPU time is reported apart.
  SystemSampler();
  ~SystemSampler();
  SystemSampler(const SystemSampler&) = delete;
  SystemSampler& operator=(const SystemSampler&) = delete;

  // Takes a new sample if `interval_s` has passed since the last one.
  // Returns true when it did.
  bool update(double interval_s = 0.5);
  const SystemStats& stats() const { return stats_; }

 private:
  struct Impl;
  Impl* impl_;
  SystemStats stats_;
};

}  // namespace ballas::perf
