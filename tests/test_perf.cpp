// SPDX-License-Identifier: GPL-3.0-or-later
//
// Tests for the performance monitor: frame-time figures (1% lows,
// percentiles) and DRM fdinfo parsing. Synthetic data only.
#include <cmath>
#include <cstdio>
#include <vector>

#include "perf/perf_monitor.h"

using namespace ballas;

static int g_fail = 0, g_ok = 0;

#define CHECK(cond)                                                 \
  do {                                                              \
    if (cond) ++g_ok;                                               \
    else {                                                          \
      ++g_fail;                                                     \
      std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    }                                                               \
  } while (0)

static bool near(double a, double b, double eps = 1e-6) { return std::fabs(a - b) <= eps; }

static void test_summary() {
  // 990 frames at 30 fps and 10 at 10 fps: the 1% low is the slow ones.
  std::vector<float> t(990, 1000.0f / 30.0f);
  t.insert(t.end(), 10, 100.0f);
  const perf::FrameSummary s = perf::summarize(t);
  CHECK(s.frames == 1000);
  CHECK(near(s.low1_fps, 10.0, 1e-4));
  CHECK(near(s.low01_fps, 10.0, 1e-4));
  CHECK(near(s.max_ms, 100.0));
  CHECK(near(s.min_fps, 10.0));
  CHECK(near(s.seconds, (990 * (1000.0 / 30.0) + 1000.0) / 1000.0, 1e-3));
  CHECK(near(s.avg_fps, 1000.0 / s.seconds, 1e-3));
  // The 99th percentile sits at the edge of the slow frames.
  CHECK(near(s.p99_ms, 100.0) || near(s.p99_ms, 1000.0 / 30.0, 1e-3));

  // Steady frames: no spread, lows equal the average.
  const perf::FrameSummary even = perf::summarize(std::vector<float>(100, 20.0f));
  CHECK(near(even.avg_fps, 50.0, 1e-4));
  CHECK(near(even.low1_fps, 50.0, 1e-4));
  CHECK(near(even.stdev_ms, 0.0, 1e-4));

  // Empty and non-positive input.
  CHECK(perf::summarize(std::vector<float>{}).frames == 0);
  CHECK(perf::summarize(std::vector<float>{0.0f, -1.0f}).frames == 0);
}

static void test_history() {
  perf::FrameHistory h;
  for (size_t i = 0; i < perf::FrameHistory::kCapacity + 10; ++i) {
    perf::FrameSample f;
    f.frame_ms = float(i);
    h.push(f);
  }
  CHECK(h.size() == perf::FrameHistory::kCapacity);
  CHECK(h.at(0).frame_ms == 10.0f);  // the oldest ten fell off
  CHECK(h.last().frame_ms == float(perf::FrameHistory::kCapacity + 9));

  // A window in seconds takes the newest frames that fit.
  perf::FrameHistory w;
  for (int i = 0; i < 100; ++i) {
    perf::FrameSample f;
    f.frame_ms = i < 50 ? 100.0f : 10.0f;  // old slow frames, then fast ones
    w.push(f);
  }
  const perf::FrameSummary last = perf::summarize(w, 0.5);  // the 50 fast frames = 0.5 s
  CHECK(last.frames == 50);
  CHECK(near(last.avg_fps, 100.0, 1e-3));
  CHECK(perf::summarize(w, 0).frames == 100);
}

static void test_fdinfo() {
  // xe: cycles over the GPU's cycle clock, memory with units.
  const char* xe =
      "pos:\t0\nflags:\t02100002\n"
      "drm-driver:\txe\ndrm-client-id:\t4786\ndrm-pdev:\t0000:03:00.0\n"
      "drm-total-vram0:\t512000 KiB\ndrm-resident-vram0:\t409600 KiB\n"
      "drm-resident-gtt:\t2 MiB\ndrm-resident-system:\t0\n"
      "drm-cycles-rcs:\t1000\ndrm-total-cycles-rcs:\t2731984711226\n"
      "drm-cycles-vcs:\t0\ndrm-total-cycles-vcs:\t2731984711226\ndrm-engine-capacity-vcs:\t2\n";
  perf::DrmClient c;
  CHECK(perf::parse_fdinfo(xe, c));
  CHECK(c.driver == "xe");
  CHECK(c.pdev == "0000:03:00.0");
  CHECK(c.has_id && c.client_id == 4786);
  CHECK(c.vram_bytes == 409600ull * 1024);
  CHECK(c.gtt_bytes == 2ull << 20);
  CHECK(c.engines.size() == 2);
  CHECK(c.engines["rcs"].busy == 1000 && c.engines["rcs"].total == 2731984711226ull);
  CHECK(c.engines["vcs"].capacity == 2);

  // amdgpu / i915: engine time in ns.
  const char* amd =
      "drm-driver:\tamdgpu\ndrm-client-id:\t12\ndrm-engine-gfx:\t123456789 ns\ndrm-engine-compute:\t5 ns\n"
      "drm-memory-vram:\t1024 KiB\ndrm-memory-gtt:\t4 KiB\n";
  CHECK(perf::parse_fdinfo(amd, c));
  CHECK(c.driver == "amdgpu");
  CHECK(c.engines["gfx"].busy == 123456789ull && c.engines["gfx"].total == 0);
  CHECK(c.vram_bytes == 1024ull * 1024 && c.gtt_bytes == 4096);
  const char* i915 = "drm-driver:\ti915\ndrm-engine-render:\t42 ns\ndrm-resident-local0:\t8 MiB\n";
  CHECK(perf::parse_fdinfo(i915, c));
  CHECK(c.vram_bytes == 8ull << 20);
  CHECK(!c.has_id);

  // Not a DRM file.
  CHECK(!perf::parse_fdinfo("pos:\t0\nflags:\t02\n", c));
}

static void test_sampler() {
  // Runs on any Linux machine: the second sample has CPU and memory figures.
  perf::SystemSampler s;
  CHECK(s.update(0));
  CHECK(!s.stats().valid);
  volatile double x = 0;
  for (int i = 0; i < 2000000; ++i) x = x + std::sqrt(double(i));
  CHECK(s.update(0));
  CHECK(s.stats().valid);
  CHECK(s.stats().process_cpu >= 0);
  CHECK(s.stats().main_thread_cpu >= 0);
  CHECK(s.stats().rss_bytes > 0);
  CHECK(s.stats().ram_total > s.stats().ram_available);
  CHECK(!s.update(60));  // too soon
}

int main() {
  test_summary();
  test_history();
  test_fdinfo();
  test_sampler();
  std::printf("%d passed, %d failed\n", g_ok, g_fail);
  return g_fail ? 1 : 0;
}
