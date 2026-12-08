// SPDX-License-Identifier: GPL-3.0-or-later
#include "game/widescreen.h"

#include <bit>
#include <cmath>
#include <vector>

#include "game/sa_engine.h"
#include "runtime/dispatch.h"
#include "runtime/memory.h"

namespace ballas::game {

namespace {

constexpr float kFourThirds = 4.0f / 3.0f;

// CameraSize(camera, rect, view, aspect): the game sets the view window to
// (view, view / aspect), keeping the horizontal view. When it draws for a
// widescreen TV, the horizontal view is widened by the ratio over the one
// it uses otherwise, so the vertical view stays as without widescreen.
bool on_camera_size(Context& c, uint32_t) {
  const float aspect = std::bit_cast<float>(c.fpr[13]);
  if (mem::read<uint8_t>(c, sa::var::kWidescreenFlag) && std::isfinite(aspect) && aspect > kFourThirds + 0.01f &&
      aspect < 4.0f) {
    const float normal = mem::read<uint8_t>(c, sa::var::kNarrowAspectFlag) ? 1.25f : kFourThirds;
    const float view = std::bit_cast<float>(c.fpr[12]);
    c.fpr[12] = std::bit_cast<uint32_t>(view * aspect / normal);
  }
  return false;
}

// The HUD in widescreen. The game draws it for a 4:3 screen and lets the TV
// stretch it, so the radar comes out as an ellipse and text too wide. While
// it draws the HUD and text, each 2D element (one Im2D primitive, or one run
// of text) is squeezed horizontally by 4:3 over the screen's ratio: elements
// in the left third keep their distance to the left edge in proportion,
// those in the right third to the right edge, and the rest shrink about
// their own centre (so the crosshair stays where the game aims). Elements
// as wide as the screen (fades, bars) are left alone.
constexpr float kScreenWidth = 640.0f;
float g_squeeze = 1.0f;  // during the HUD, else 1

struct Squeeze {
  float a = 1.0f, b = 0.0f;  // x' = a x + b
  float operator()(float x) const { return a * x + b; }
};

Squeeze squeeze_for(float x0, float x1) {
  const float s = g_squeeze;
  if (s >= 1.0f || !(x1 - x0 < kScreenWidth * 0.9f)) return {};
  const float c = (x0 + x1) / 2;
  if (c < kScreenWidth / 3) return {s, 0.0f};
  if (c > kScreenWidth * 2 / 3) return {s, kScreenWidth * (1 - s)};
  return {s, c * (1 - s)};
}

bool on_draw_hud(Context& c, uint32_t addr) {
  const float aspect = std::bit_cast<float>(mem::read<uint32_t>(c, sa::var::kGp + sa::var::kAspectRatioGp));
  const bool wide = mem::read<uint8_t>(c, sa::var::kWidescreenFlag) && std::isfinite(aspect) &&
                    aspect > kFourThirds + 0.01f && aspect < 4.0f;
  g_squeeze = wide ? kFourThirds / aspect : 1.0f;
  rt::call_unhooked(c, addr);
  g_squeeze = 1.0f;
  return true;
}

// Im2D: the vertices are squeezed for the draw and put back after, since
// callers may draw the same buffer again.
bool on_im2d(Context& c, uint32_t addr) {
  const uint32_t verts = c.gpr[6].uw[0], count = c.gpr[7].uw[0];
  if (g_squeeze >= 1.0f || count == 0 || count > 4096) return false;
  constexpr uint32_t kStride = 64;
  static std::vector<float> xs;
  xs.resize(count);
  float x0 = 1e9f, x1 = -1e9f;
  for (uint32_t i = 0; i < count; ++i) {
    xs[i] = std::bit_cast<float>(mem::read<uint32_t>(c, verts + i * kStride));
    x0 = std::fmin(x0, xs[i]), x1 = std::fmax(x1, xs[i]);
  }
  const Squeeze f = squeeze_for(x0, x1);
  if (f.a == 1.0f) return false;
  for (uint32_t i = 0; i < count; ++i) mem::write<uint32_t>(c, verts + i * kStride, std::bit_cast<uint32_t>(f(xs[i])));
  rt::call_unhooked(c, addr);
  for (uint32_t i = 0; i < count; ++i) mem::write<uint32_t>(c, verts + i * kStride, std::bit_cast<uint32_t>(xs[i]));
  return true;
}

// Text: the font code adds a sprite per glyph to the game's 2D batch (type
// 0, 40 bytes: x, y, z, width, height, ...) and draws the batch, often with
// many strings in it. Glyphs that follow each other on one row (same height,
// each starting about where the last one ended, or a shadow just behind it)
// are taken as one line of text and squeezed together.
bool on_batch_flush(Context& c, uint32_t) {
  const uint32_t batch = c.gpr[4].uw[0];
  if (g_squeeze >= 1.0f || batch != sa::var::kBatch || mem::read<uint8_t>(c, batch + sa::off::kBatchType) != 0)
    return false;
  const int32_t n = int32_t(mem::read<uint32_t>(c, batch + sa::off::kBatchCount));
  constexpr uint32_t kElement = 40;
  if (n <= 0 || n > 256) return false;
  auto at = [&](int32_t i, uint32_t off) { return batch + sa::off::kBatchElements + uint32_t(i) * kElement + off; };
  auto f32 = [&](uint32_t a) { return std::bit_cast<float>(mem::read<uint32_t>(c, a)); };
  struct Glyph {
    float x, y, w, h;
  };
  auto glyph = [&](int32_t i) { return Glyph{f32(at(i, 0x0)), f32(at(i, 0x4)), f32(at(i, 0xC)), f32(at(i, 0x10))}; };
  auto squeeze_line = [&](int32_t first, int32_t end) {
    float x0 = 1e9f, x1 = -1e9f;
    for (int32_t i = first; i < end; ++i) {
      const Glyph g = glyph(i);
      x0 = std::fmin(x0, std::fmin(g.x, g.x + g.w)), x1 = std::fmax(x1, std::fmax(g.x, g.x + g.w));
    }
    const Squeeze f = squeeze_for(x0, x1);
    if (f.a == 1.0f) return;
    for (int32_t i = first; i < end; ++i) {
      const Glyph g = glyph(i);
      mem::write<uint32_t>(c, at(i, 0x0), std::bit_cast<uint32_t>(f(g.x)));
      mem::write<uint32_t>(c, at(i, 0xC), std::bit_cast<uint32_t>(g.w * f.a));
    }
  };
  int32_t first = 0;
  Glyph prev = glyph(0);
  for (int32_t i = 1; i < n; ++i) {
    const Glyph g = glyph(i);
    const float h = std::fabs(prev.h);
    const bool same_line = std::fabs(g.y - prev.y) < 0.5f * h && std::fabs(std::fabs(g.h) - h) < 0.25f * h &&
                           g.x > prev.x - std::fabs(prev.w) - 0.5f * h && g.x < prev.x + std::fabs(prev.w) + 1.5f * h;
    if (!same_line) squeeze_line(first, i), first = i;
    prev = g;
  }
  squeeze_line(first, n);
  return false;
}

}  // namespace

bool Widescreen::install() {
  if (!installed_)
    installed_ = rt::add_entry_hook(0, sa::fn::kCameraSize, on_camera_size) &&
                 rt::add_entry_hook(0, sa::fn::kDrawHudAndText, on_draw_hud) &&
                 rt::add_entry_hook(0, sa::fn::kDrawHudAfterFade, on_draw_hud) &&
                 rt::add_entry_hook(0, sa::fn::kIm2DRender, on_im2d) &&
                 // Ahead of the high-level renderer's hook, which may take the batch.
                 rt::add_entry_hook(0, sa::fn::kBatchFlush, on_batch_flush, true);
  return installed_;
}

void Widescreen::set_enabled(bool on) {
  if (enabled_ && !on) clear_ = true;
  enabled_ = on;
}

void Widescreen::tick() {
  if (enabled_) {
    mem::write<uint8_t>(c_, sa::var::kWidescreenFlag, uint8_t(1));
  } else if (clear_) {
    mem::write<uint8_t>(c_, sa::var::kWidescreenFlag, uint8_t(0));
    clear_ = false;
  }
}

float Widescreen::aspect() const {
  const float a = std::bit_cast<float>(mem::read<uint32_t>(c_, sa::var::kGp + sa::var::kAspectRatioGp));
  return std::isfinite(a) && a > 1.0f && a < 4.0f ? a : kFourThirds;
}

}  // namespace ballas::game
