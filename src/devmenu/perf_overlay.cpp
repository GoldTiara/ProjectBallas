// SPDX-License-Identifier: GPL-3.0-or-later
#include "devmenu/perf_overlay.h"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ballas::devmenu {

namespace {

constexpr const char* kModeKeys[] = {"off", "fps", "compact", "full"};
constexpr const char* kModeNames[] = {"Off", "FPS only", "Compact", "Full (with graph)"};
constexpr const char* kCornerKeys[] = {"top-left", "top-right", "bottom-left", "bottom-right"};
constexpr const char* kCornerNames[] = {"Top left", "Top right", "Bottom left", "Bottom right"};

const ImVec4 kGood(0.45f, 0.90f, 0.45f, 1.0f);
const ImVec4 kWarn(1.00f, 0.80f, 0.30f, 1.0f);
const ImVec4 kBad(1.00f, 0.40f, 0.35f, 1.0f);
const ImVec4 kDim(0.65f, 0.65f, 0.70f, 1.0f);
const ImVec4 kLabel(0.55f, 0.75f, 1.00f, 1.0f);

// Colours of the frame-time breakdown, in drawing order.
// The game thread's time, frame by frame.
constexpr int kStages = 7;
const ImU32 kStageColours[kStages] = {
    IM_COL32(90, 160, 255, 255),   // EE + GS front end (the rest of the game thread)
    IM_COL32(170, 110, 255, 255),  // VU1
    IM_COL32(255, 120, 200, 255),  // waiting for GS batches
    IM_COL32(255, 160, 60, 255),   // HLR CPU
    IM_COL32(230, 210, 80, 255),   // waiting for the HLR's GPU work
    IM_COL32(255, 90, 90, 255),    // present
    IM_COL32(110, 110, 120, 255),  // idle
};
const char* kStageNames[kStages] = {"EE + GS front end",  "VU1",      "GS waits for the GPU",
                                    "World renderer (CPU)", "World renderer waits for the GPU",
                                    "Present",            "Idle (ahead of the PS2 clock)"};

std::string bytes(uint64_t b) {
  char buf[32];
  if (b >= (1ull << 30)) std::snprintf(buf, sizeof buf, "%.2f GB", double(b) / double(1ull << 30));
  else std::snprintf(buf, sizeof buf, "%.0f MB", double(b) / double(1ull << 20));
  return buf;
}

ImVec4 rate_colour(double fps, double target) {
  return fps >= target * 0.95 ? kGood : fps >= target * 0.75 ? kWarn : kBad;
}
ImVec4 load_colour(double pct) { return pct < 70 ? kGood : pct < 90 ? kWarn : kBad; }

void label(const char* text) {
  ImGui::TextColored(kLabel, "%s", text);
  ImGui::SameLine(46);
}

}  // namespace

struct PerfOverlay::Averages {
  int frames = 0;
  double frame = 0, present = -1, idle = -1, vu1 = -1, hlr_cpu = -1, gs_gpu = -1, hlr_gpu = -1, gs_wait = -1;
  double gs_prims = 0, hlr_draws = 0, hlr_triangles = 0;
  double speed = -1;  // game time over wall time
};

const char* PerfOverlay::mode_key(Mode m) { return kModeKeys[std::clamp(int(m), 0, 3)]; }
PerfOverlay::Mode PerfOverlay::mode_from_key(const std::string& key) {
  for (int i = 0; i < int(Mode::kCount); ++i)
    if (key == kModeKeys[i]) return Mode(i);
  return Mode::kOff;
}
const char* PerfOverlay::corner_key(Corner c) { return kCornerKeys[std::clamp(int(c), 0, 3)]; }
PerfOverlay::Corner PerfOverlay::corner_from_key(const std::string& key) {
  for (int i = 0; i < int(Corner::kCount); ++i)
    if (key == kCornerKeys[i]) return Corner(i);
  return Corner::kTopLeft;
}

PerfOverlay::PerfOverlay(const perf::FrameHistory& frames, const perf::SystemSampler& system, Info info)
    : frames_(frames), system_(system), info_(std::move(info)) {}

void PerfOverlay::set_mode(Mode m) {
  if (m == mode_) return;
  mode_ = m;
  if (on_change_) on_change_();
}

void PerfOverlay::cycle_mode() { set_mode(Mode((int(mode_) + 1) % int(Mode::kCount))); }

void PerfOverlay::set_corner(Corner c) {
  if (c == corner_) return;
  corner_ = c;
  if (on_change_) on_change_();
}

PerfOverlay::Averages PerfOverlay::averages(double seconds) const {
  Averages a;
  double sums[8] = {}, counts[8] = {};
  double wall = 0;
  size_t oldest = frames_.size();
  for (size_t i = frames_.size(); i-- > 0;) {
    const perf::FrameSample& f = frames_.at(i);
    const float v[8] = {f.frame_ms,   f.present_ms, f.idle_ms,    f.vu1_ms,
                        f.hlr_cpu_ms, f.gs_gpu_ms,  f.hlr_gpu_ms, f.gs_wait_ms};
    for (int k = 0; k < 8; ++k)
      if (v[k] >= 0) sums[k] += v[k], counts[k] += 1;
    a.gs_prims += f.gs_prims;
    a.hlr_draws += f.hlr_draws;
    a.hlr_triangles += f.hlr_triangles;
    ++a.frames;
    oldest = i;
    wall += std::max(0.0f, f.frame_ms);
    if (wall >= seconds * 1000.0) break;
  }
  if (!a.frames) return a;
  double* out[8] = {&a.frame, &a.present, &a.idle, &a.vu1, &a.hlr_cpu, &a.gs_gpu, &a.hlr_gpu, &a.gs_wait};
  for (int k = 0; k < 8; ++k)
    if (counts[k] > 0) *out[k] = sums[k] / counts[k];
  a.gs_prims /= a.frames;
  a.hlr_draws /= a.frames;
  a.hlr_triangles /= a.frames;
  // Game speed: vblanks across the window (the first frame's own time
  // ends at its vblank, so it is left out of the wall time).
  if (a.frames >= 2) {
    const double span_ms = wall - std::max(0.0f, frames_.at(oldest).frame_ms);
    const uint64_t vb = frames_.last().vblank - frames_.at(oldest).vblank;
    if (span_ms > 0) a.speed = double(vb) / (span_ms / 1000.0) / 59.94;
  }
  return a;
}

void PerfOverlay::draw_graph(float width, float height, double seconds) const {
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 p0 = ImGui::GetCursorScreenPos();
  const ImVec2 p1(p0.x + width, p0.y + height);
  ImGui::Dummy(ImVec2(width, height));
  const double window_ms = seconds * 1000.0;
  const double target_ms = 1000.0 / info_.target_fps;
  // The scale: twice the target, or more in steps of the target when a
  // frame takes longer.
  double max_ms = 0;
  {
    double t = 0;
    for (size_t i = frames_.size(); i-- > 0 && t < window_ms;) {
      max_ms = std::max(max_ms, double(frames_.at(i).frame_ms));
      t += std::max(0.0f, frames_.at(i).frame_ms);
    }
  }
  const double scale_ms = std::max(2.0, std::ceil(std::min(max_ms, target_ms * 8) / target_ms)) * target_ms;
  dl->AddRectFilled(p0, p1, IM_COL32(0, 0, 0, 110));
  auto y_of = [&](double ms) { return p1.y - float(std::min(ms, scale_ms) / scale_ms) * height; };
  // Bars, newest at the right, each as wide as the time it took.
  double t = 0;
  for (size_t i = frames_.size(); i-- > 0 && t < window_ms;) {
    const double ms = std::max(0.0f, frames_.at(i).frame_ms);
    const float x1 = p1.x - float(t / window_ms) * width;
    t += ms;
    const float x0 = std::max(p0.x, p1.x - float(t / window_ms) * width);
    const ImU32 col = ms <= target_ms * 1.1   ? IM_COL32(90, 220, 110, 220)
                      : ms <= target_ms * 2.1 ? IM_COL32(255, 200, 70, 230)
                                              : IM_COL32(255, 80, 70, 240);
    dl->AddRectFilled(ImVec2(x0, y_of(ms)), ImVec2(std::max(x1, x0 + 1.0f), p1.y), col);
  }
  // Reference lines at the target frame time and its multiples.
  char buf[32];
  // At most four lines: every target multiple, or every second, fourth...
  double step = target_ms;
  while (scale_ms / step > 4.01) step *= 2;
  for (double ms = target_ms; ms < scale_ms + 0.01; ms = ms == target_ms && step > target_ms ? step : ms + step) {
    const float y = y_of(ms);
    dl->AddLine(ImVec2(p0.x, y), ImVec2(p1.x, y), IM_COL32(255, 255, 255, ms == target_ms ? 110 : 50));
    std::snprintf(buf, sizeof buf, "%.0f", ms);
    dl->AddText(ImVec2(p0.x + 2, y), IM_COL32(255, 255, 255, 150), buf);
  }
  std::snprintf(buf, sizeof buf, "max %.1f ms", max_ms);
  const ImVec2 ts = ImGui::CalcTextSize(buf);
  dl->AddText(ImVec2(p1.x - ts.x - 3, p0.y + 1), IM_COL32(255, 255, 255, 170), buf);
  dl->AddRect(p0, p1, IM_COL32(255, 255, 255, 40));
}

void PerfOverlay::draw_breakdown(const Averages& a, float width) const {
  if (a.frame <= 0) return;
  const double known[kStages] = {-1, a.vu1, a.gs_wait, a.hlr_cpu, a.hlr_gpu, a.present, a.idle};
  double parts[kStages], measured = 0;
  for (int k = 1; k < kStages; ++k) measured += parts[k] = std::max(0.0, known[k]);
  parts[0] = std::max(0.0, a.frame - measured);  // the rest: recompiled EE code and the GS front end
  const double total = parts[0] + measured;
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 p0 = ImGui::GetCursorScreenPos();
  const float h = ImGui::GetTextLineHeight() * 0.8f;
  ImGui::Dummy(ImVec2(width, h));
  float x = p0.x;
  for (int k = 0; k < kStages; ++k) {
    const float w = float(parts[k] / total) * width;
    if (w > 0) dl->AddRectFilled(ImVec2(x, p0.y), ImVec2(x + w, p0.y + h), kStageColours[k]);
    x += w;
  }
  for (int k = 0; k < kStages; ++k) {
    if (k > 0 && known[k] < 0) continue;  // not measured in this set-up
    const ImVec2 c = ImGui::GetCursorScreenPos();
    const float s = ImGui::GetTextLineHeight() * 0.6f;
    dl->AddRectFilled(ImVec2(c.x, c.y + s * 0.35f), ImVec2(c.x + s, c.y + s * 1.35f), kStageColours[k]);
    ImGui::Dummy(ImVec2(s + 2, s));
    ImGui::SameLine();
    ImGui::Text("%-32s %5.1f ms", kStageNames[k], parts[k]);
  }
}

void PerfOverlay::draw_hud() {
  if (mode_ == Mode::kOff) return;
  const ImGuiViewport* vp = ImGui::GetMainViewport();
  const float pad = 8.0f;
  const int c = int(corner_);
  const bool right = c & 1, bottom = c & 2;
  ImGui::SetNextWindowPos(ImVec2(right ? vp->WorkPos.x + vp->WorkSize.x - pad : vp->WorkPos.x + pad,
                                 bottom ? vp->WorkPos.y + vp->WorkSize.y - pad : vp->WorkPos.y + pad),
                          ImGuiCond_Always, ImVec2(right ? 1.0f : 0.0f, bottom ? 1.0f : 0.0f));
  ImGui::SetNextWindowBgAlpha(alpha_);
  const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                                 ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                 ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus;
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 6));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6, 2));
  if (!ImGui::Begin("##perf_hud", nullptr, flags)) {
    ImGui::End();
    ImGui::PopStyleVar(2);
    return;
  }
  const perf::FrameSummary now = perf::summarize(frames_, 0.5);
  const perf::FrameSummary sum = perf::summarize(frames_, summary_seconds_);
  const perf::SystemStats& s = system_.stats();
  const double target = info_.target_fps;

  ImGui::TextColored(rate_colour(now.avg_fps, target), "%3.0f FPS", now.avg_fps);
  ImGui::SameLine();
  ImGui::Text("%5.1f ms", now.avg_ms);
  ImGui::SameLine();
  ImGui::TextColored(kDim, "1%%");
  ImGui::SameLine();
  ImGui::TextColored(rate_colour(sum.low1_fps, target), "%.0f", sum.low1_fps);
  if (mode_ == Mode::kFps) {
    ImGui::End();
    ImGui::PopStyleVar(2);
    return;
  }
  ImGui::SameLine();
  ImGui::TextColored(kDim, "0.1%%");
  ImGui::SameLine();
  ImGui::TextColored(rate_colour(sum.low01_fps, target), "%.0f", sum.low01_fps);

  if (s.valid) {
    label("CPU");
    // The game thread is the limit: it runs the EE, VU1 and the GS front end.
    ImGui::TextColored(load_colour(s.main_thread_cpu), "%3.0f%%", s.main_thread_cpu);
    ImGui::SameLine();
    ImGui::TextColored(kDim, "game thread");
    ImGui::SameLine();
    ImGui::Text("%.0f%%", s.process_cpu / s.cores);
    ImGui::SameLine();
    ImGui::TextColored(kDim, "all (%d cores)", s.cores);
    label("GPU");
    if (s.gpu_busy >= 0) {
      ImGui::TextColored(load_colour(s.gpu_busy), "%3.0f%%", s.gpu_busy);
    } else {
      ImGui::TextColored(kDim, " n/a");
    }
    if (s.gpu_temp_c >= 0) {
      ImGui::SameLine();
      ImGui::Text("%.0f C", s.gpu_temp_c);
    }
    if (s.gpu_freq_mhz >= 0) {
      ImGui::SameLine();
      ImGui::Text("%.0f MHz", s.gpu_freq_mhz);
    }
    if (s.gpu_power_w >= 0) {
      ImGui::SameLine();
      ImGui::Text("%.0f W", s.gpu_power_w);
    }
    label("RAM");
    ImGui::Text("%s", bytes(s.rss_bytes).c_str());
    if (s.have_vram) {
      ImGui::SameLine();
      ImGui::TextColored(kLabel, " VRAM");
      ImGui::SameLine();
      ImGui::Text("%s", bytes(s.vram_bytes).c_str());
    }
  }

  if (mode_ == Mode::kFull) {
    const float w = 360.0f;
    draw_graph(w, 70.0f, graph_seconds_);
    const Averages a = averages(1.0);
    draw_breakdown(a, w);
    if (a.gs_gpu >= 0) {
      label("GPU");
      ImGui::Text("GS emulator %.1f ms per frame", a.gs_gpu);
    }
    label("Draw");
    ImGui::Text("%.0f GS prims", a.gs_prims);
    if (a.hlr_draws > 0) {
      ImGui::SameLine();
      ImGui::Text("%.0f HLR draws, %.0fk tris", a.hlr_draws, a.hlr_triangles / 1000.0);
    }
    if (a.speed >= 0) {
      label("Game");
      ImGui::TextColored(a.speed >= 0.98 ? kGood : a.speed >= 0.9 ? kWarn : kBad, "%.0f%% speed", a.speed * 100.0);
    }
    if (info_.resolution) {
      label("Res");
      ImGui::Text("%s", info_.resolution().c_str());
    }
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
}

void PerfOverlay::draw_details() {
  const perf::FrameSummary sum = perf::summarize(frames_, summary_seconds_);
  const perf::SystemStats& s = system_.stats();
  const Averages a = averages(1.0);
  if (ImGui::BeginTable("perf", 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
    auto row = [](const char* name, const char* fmt, auto... args) {
      ImGui::TableNextRow();
      ImGui::TableSetColumnIndex(0);
      ImGui::TextColored(kLabel, "%s", name);
      ImGui::TableSetColumnIndex(1);
      ImGui::Text(fmt, args...);
    };
    row("Frames", "%zu over %.1f s (target %.2f fps)", sum.frames, sum.seconds, info_.target_fps);
    row("Average", "%.1f fps, %.2f ms", sum.avg_fps, sum.avg_ms);
    row("1% / 0.1% low", "%.1f / %.1f fps", sum.low1_fps, sum.low01_fps);
    row("Slowest frame", "%.1f ms (%.1f fps)", sum.max_ms, sum.min_fps);
    row("99th percentile", "%.1f ms", sum.p99_ms);
    row("Frame-time spread", "%.2f ms (standard deviation)", sum.stdev_ms);
    if (a.speed >= 0) row("Game speed", "%.1f%% of the PS2", a.speed * 100.0);
    if (s.valid) {
      row("Game thread", "%.0f%% of a core", s.main_thread_cpu);
      row("Process CPU", "%.0f%% of a core (%.1f%% of %d)", s.process_cpu, s.process_cpu / s.cores, s.cores);
      row("System CPU", "%.0f%%", s.system_cpu);
      row("RAM", "%s used by the game, %s of %s free", bytes(s.rss_bytes).c_str(), bytes(s.ram_available).c_str(),
          bytes(s.ram_total).c_str());
      if (s.have_vram) {
        if (info_.vram_total)
          row("VRAM", "%s of %s (+ %s system memory)", bytes(s.vram_bytes).c_str(), bytes(info_.vram_total).c_str(),
              bytes(s.gtt_bytes).c_str());
        else
          row("VRAM", "%s (+ %s system memory)", bytes(s.vram_bytes).c_str(), bytes(s.gtt_bytes).c_str());
      }
      if (s.gpu_busy >= 0) {
        std::string engines;
        for (const auto& [name, pct] : s.gpu_engines) {
          char buf[48];
          std::snprintf(buf, sizeof buf, "%s%s %.0f%%", engines.empty() ? "" : ", ", name.c_str(), pct);
          engines += buf;
        }
        row("GPU busy", "%.0f%% (%s)", s.gpu_busy, engines.c_str());
      } else {
        row("GPU busy", "not reported by the %s driver", s.gpu_driver.empty() ? "GPU" : s.gpu_driver.c_str());
      }
      if (s.gpu_temp_c >= 0) row("GPU temperature", "%.0f C", s.gpu_temp_c);
      if (s.gpu_freq_mhz >= 0) row("GPU clock", "%.0f MHz", s.gpu_freq_mhz);
      if (s.gpu_power_w >= 0) row("GPU power", "%.1f W", s.gpu_power_w);
    }
    if (a.gs_gpu >= 0) row("GS on the GPU", "%.2f ms per frame", a.gs_gpu);
    if (a.hlr_gpu >= 0) row("HLR GPU wait", "%.2f ms per frame", a.hlr_gpu);
    row("GS primitives", "%.0f per frame", a.gs_prims);
    if (a.hlr_draws > 0) row("HLR draws", "%.0f per frame, %.0f triangles", a.hlr_draws, a.hlr_triangles);
    if (!info_.gpu_name.empty()) row("GPU", "%s (%s)", info_.gpu_name.c_str(), s.gpu_driver.c_str());
    if (!info_.renderer.empty()) row("Renderer", "%s", info_.renderer.c_str());
    if (info_.resolution) row("Resolution", "%s", info_.resolution().c_str());
    ImGui::EndTable();
  }
  if (s.valid && !s.threads.empty() && ImGui::TreeNode("Threads")) {
    for (const auto& t : s.threads) ImGui::Text("%5.1f%%  %s", t.cpu, t.name.c_str());
    ImGui::TreePop();
  }
}

void PerfOverlay::draw_tab() {
  int m = int(mode_);
  ImGui::SetNextItemWidth(200);
  if (ImGui::Combo("Overlay (F3)", &m, kModeNames, int(Mode::kCount))) set_mode(Mode(m));
  ImGui::SameLine();
  int c = int(corner_);
  ImGui::SetNextItemWidth(140);
  if (ImGui::Combo("Corner", &c, kCornerNames, int(Corner::kCount))) set_corner(Corner(c));
  ImGui::SetNextItemWidth(200);
  ImGui::SliderFloat("Graph length", &graph_seconds_, 2.0f, 60.0f, "%.0f s");
  ImGui::SameLine();
  ImGui::SetNextItemWidth(140);
  ImGui::SliderFloat("Lows over", &summary_seconds_, 2.0f, 60.0f, "%.0f s");
  ImGui::SetNextItemWidth(200);
  ImGui::SliderFloat("Background", &alpha_, 0.0f, 1.0f, "%.2f");

  ImGui::SeparatorText("Frame time");
  draw_graph(ImGui::GetContentRegionAvail().x, 110.0f, graph_seconds_);
  ImGui::SeparatorText("Where a frame's time goes (last second)");
  draw_breakdown(averages(1.0), ImGui::GetContentRegionAvail().x);
  ImGui::SeparatorText("Figures");
  draw_details();
}

}  // namespace ballas::devmenu
