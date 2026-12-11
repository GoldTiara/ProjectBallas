// SPDX-License-Identifier: GPL-3.0-or-later
#include "game/widescreen.h"

#include <algorithm>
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

// The game culls entities (buildings, props, cars, peds) with its own
// frustum, whose side planes come from the field of view at 4:3: with the
// view widened, things at the sides of the wider view would vanish. After
// the camera works its frustum out, its side planes are moved out to the
// widened half view, tan(half') = tan(half) x aspect / normal, and rotated
// to world space again as the game does.
float widened(Context& c) {
  const float aspect = mem::read<float>(c, sa::var::kGp + sa::var::kAspectRatioGp);
  if (!mem::read<uint8_t>(c, sa::var::kWidescreenFlag) || !std::isfinite(aspect) || aspect <= kFourThirds + 0.01f ||
      aspect >= 4.0f)
    return 1.0f;
  return aspect / (mem::read<uint8_t>(c, sa::var::kNarrowAspectFlag) ? 1.25f : kFourThirds);
}

bool on_camera_derived_values(Context& c, uint32_t addr) {
  const uint32_t cam = c.gpr[4].uw[0];
  const bool mirrored = c.gpr[5].uw[0] != 0;
  rt::call_unhooked(c, addr);
  const float k = widened(c);
  if (k <= 1.0f) return true;
  auto rd = [&](uint32_t a) { return mem::read<float>(c, a); };
  auto wr = [&](uint32_t a, float v) { mem::write<float>(c, a, v); };
  const uint32_t normals = cam + sa::off::kCamFrustumNormals;
  const float cos_h = rd(normals), sin_h = -rd(normals + 4);
  if (!(cos_h > 0.0f && sin_h > 0.0f)) return true;
  const float half = std::atan(sin_h / cos_h * k);
  const float cw = std::cos(half), sw = std::sin(half);
  wr(normals + 0x00, cw);
  wr(normals + 0x04, -sw);
  wr(normals + 0x10, -cw);
  wr(normals + 0x14, -sw);
  const uint32_t m = cam + sa::off::kCamViewMatrix;
  const uint32_t mp = mem::read<uint32_t>(c, cam + sa::off::kCamMatrixPtr);
  const uint32_t pos = mp ? mp + 0x30 : cam + sa::off::kCamPosition;
  const uint32_t world = cam + (mirrored ? sa::off::kCamFrustumWorldMirror : sa::off::kCamFrustumWorld);
  const uint32_t dist = cam + (mirrored ? sa::off::kCamFrustumDistMirror : sa::off::kCamFrustumDist);
  for (uint32_t i = 0; i < 2; ++i) {
    const float x = rd(normals + i * 16), y = rd(normals + i * 16 + 4), z = rd(normals + i * 16 + 8);
    float d = 0.0f;
    for (uint32_t j = 0; j < 3; ++j) {
      const float w = rd(m + j * 4) * x + rd(m + 0x10 + j * 4) * y + rd(m + 0x20 + j * 4) * z;
      wr(world + i * 16 + j * 4, w);
      d += w * rd(pos + j * 4);
    }
    wr(dist + i * 4, d);
  }
  return true;
}

// The HUD in widescreen. The game draws it for a 4:3 screen and lets the TV
// stretch it, so the radar comes out as an ellipse and text too wide. While
// it draws the HUD and text, everything 2D (Im2D primitives, and the 2D
// batch's sprites, which hold the text's glyphs) is squeezed horizontally by
// 4:3 over the screen's ratio about the screen's centre, as if the 4:3
// screen sat in the middle: menus, boxes and their text keep their layout.
// The parts of the HUD the game puts at a screen edge go to that edge of
// the wide screen instead: while their functions run, their Im2D draws are
// squeezed toward the edge, and so are the glyphs of the strings they queue
// for the font, which draws its queue later. Elements as wide as the screen
// (fades, bars) are left alone.
constexpr float kScreenWidth = 640.0f;
float g_squeeze = 1.0f;  // during the HUD, else 1

enum class Anchor { kCentre, kLeft, kRight };
Anchor g_anchor = Anchor::kCentre;

struct QueuedRange {
  uint32_t begin, end;
  Anchor anchor;
};
std::vector<QueuedRange> g_queued;  // this HUD pass's strings from edge parts

struct Squeeze {
  float a = 1.0f, b = 0.0f;  // x' = a x + b
  float operator()(float x) const { return a * x + b; }
};

Squeeze squeeze(Anchor anchor) {
  const float s = g_squeeze;
  switch (anchor) {
    case Anchor::kLeft: return {s, 0.0f};
    case Anchor::kRight: return {s, kScreenWidth * (1 - s)};
    case Anchor::kCentre: break;
  }
  return {s, kScreenWidth / 2 * (1 - s)};
}

bool on_draw_hud(Context& c, uint32_t addr) {
  const float aspect = std::bit_cast<float>(mem::read<uint32_t>(c, sa::var::kGp + sa::var::kAspectRatioGp));
  const bool wide = mem::read<uint8_t>(c, sa::var::kWidescreenFlag) && std::isfinite(aspect) &&
                    aspect > kFourThirds + 0.01f && aspect < 4.0f;
  g_squeeze = wide ? kFourThirds / aspect : 1.0f;
  g_anchor = Anchor::kCentre;
  g_queued.clear();
  rt::call_unhooked(c, addr);
  g_squeeze = 1.0f;
  return true;
}

// Text is drawn later than it is queued: the font queues strings in a
// buffer (from 0x7C3100, write pointer at gp + kFontQueueWriteGp) and draws
// the queue glyph by glyph (fn::kPrintChar, from fn::kFontRender, whose
// read pointer is in s3) into the 2D batch, then empties it. The queue an
// edge part wrote is kept as a range, and the glyphs drawn from it are
// moved as soon as they are in the batch so that the centre squeeze at the
// flush puts them at that edge (not before: the font drops glyphs off the
// 640-pixel screen). A part may draw the queue itself (the help box does):
// glyphs past the queue's state at its start are then its own.
constexpr uint32_t kFontQueue = 0x007C3100;
uint32_t g_part_begin = 0;  // the queue's write pointer when the current edge part started

uint32_t queue_write(Context& c) { return mem::read<uint32_t>(c, sa::var::kGp + sa::var::kFontQueueWriteGp); }

template <Anchor A>
bool on_hud_part(Context& c, uint32_t addr) {
  if (g_squeeze >= 1.0f) return false;
  const Anchor saved = g_anchor;
  const uint32_t saved_begin = g_part_begin;
  g_anchor = A;
  g_part_begin = queue_write(c);
  rt::call_unhooked(c, addr);
  const uint32_t end = queue_write(c);
  if (end > g_part_begin) g_queued.push_back({g_part_begin, end, A});
  g_anchor = saved;
  g_part_begin = saved_begin;
  return true;
}

bool on_font_render(Context& c, uint32_t addr) {
  if (g_squeeze >= 1.0f) return false;
  rt::call_unhooked(c, addr);
  g_queued.clear();
  g_part_begin = kFontQueue;
  return true;
}

bool on_print_char(Context& c, uint32_t addr) {
  if (g_squeeze >= 1.0f) return false;
  const uint32_t read = c.gpr[19].uw[0];
  Anchor anchor = Anchor::kCentre;
  if (g_anchor != Anchor::kCentre && read >= g_part_begin) anchor = g_anchor;
  for (const QueuedRange& r : g_queued)
    if (read >= r.begin && read < r.end) anchor = r.anchor;
  if (anchor == Anchor::kCentre) return false;
  const float delta = (squeeze(anchor).b - squeeze(Anchor::kCentre).b) / g_squeeze;
  const uint32_t batch = sa::var::kBatch;
  const int32_t before = int32_t(mem::read<uint32_t>(c, batch + sa::off::kBatchCount));
  // Button icons in the text (gp + 0xAFC set) are drawn here through Im2D.
  const Anchor saved = g_anchor;
  g_anchor = anchor;
  rt::call_unhooked(c, addr);
  g_anchor = saved;
  const int32_t after = int32_t(mem::read<uint32_t>(c, batch + sa::off::kBatchCount));
  if (mem::read<uint8_t>(c, batch + sa::off::kBatchType) != 0) return true;
  for (int32_t i = std::max(before, 0); i < std::min(after, 256); ++i) {
    const uint32_t e = batch + sa::off::kBatchElements + uint32_t(i) * 40;
    const float x = std::bit_cast<float>(mem::read<uint32_t>(c, e + 0x0));
    mem::write<uint32_t>(c, e + 0x0, std::bit_cast<uint32_t>(x + delta));
  }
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
  if (!(x1 - x0 < kScreenWidth * 0.9f)) return false;
  const Squeeze f = squeeze(g_anchor);
  for (uint32_t i = 0; i < count; ++i) mem::write<uint32_t>(c, verts + i * kStride, std::bit_cast<uint32_t>(f(xs[i])));
  rt::call_unhooked(c, addr);
  for (uint32_t i = 0; i < count; ++i) mem::write<uint32_t>(c, verts + i * kStride, std::bit_cast<uint32_t>(xs[i]));
  return true;
}

// The 2D batch (type 0: 40-byte sprites with x, y, z, width, height, ...),
// which the font fills with glyphs and draws, often with many strings in
// it: each sprite is squeezed about the centre, but for glyphs from edge
// parts' strings, already squeezed toward their edge (on_print_char).
bool on_batch_flush(Context& c, uint32_t) {
  const uint32_t batch = c.gpr[4].uw[0];
  if (g_squeeze >= 1.0f || batch != sa::var::kBatch || mem::read<uint8_t>(c, batch + sa::off::kBatchType) != 0)
    return false;
  const int32_t n = int32_t(mem::read<uint32_t>(c, batch + sa::off::kBatchCount));
  constexpr uint32_t kElement = 40;
  if (n <= 0 || n > 256) return false;
  const Squeeze f = squeeze(Anchor::kCentre);
  for (int32_t i = 0; i < n; ++i) {
    const uint32_t e = batch + sa::off::kBatchElements + uint32_t(i) * kElement;
    const float x = std::bit_cast<float>(mem::read<uint32_t>(c, e + 0x0));
    const float w = std::bit_cast<float>(mem::read<uint32_t>(c, e + 0xC));
    if (!(std::fabs(w) < kScreenWidth * 0.9f)) continue;
    mem::write<uint32_t>(c, e + 0x0, std::bit_cast<uint32_t>(f(x)));
    mem::write<uint32_t>(c, e + 0xC, std::bit_cast<uint32_t>(w * f.a));
  }
  return false;
}

}  // namespace

bool Widescreen::install() {
  if (!installed_)
    installed_ = rt::add_entry_hook(0, sa::fn::kCameraSize, on_camera_size) &&
                 rt::add_entry_hook(0, sa::fn::kCameraDerivedValues, on_camera_derived_values) &&
                 rt::add_entry_hook(0, sa::fn::kDrawHudAndText, on_draw_hud) &&
                 rt::add_entry_hook(0, sa::fn::kDrawHudAfterFade, on_draw_hud) &&
                 rt::add_entry_hook(0, sa::fn::kIm2DRender, on_im2d) &&
                 rt::add_entry_hook(0, sa::fn::kFontRender, on_font_render) &&
                 rt::add_entry_hook(0, sa::fn::kPrintChar, on_print_char) &&
                 rt::add_entry_hook(0, sa::fn::kHudPlayerInfo, on_hud_part<Anchor::kRight>) &&
                 rt::add_entry_hook(0, sa::fn::kHudAreaName, on_hud_part<Anchor::kRight>) &&
                 rt::add_entry_hook(0, sa::fn::kHudWanted, on_hud_part<Anchor::kRight>) &&
                 rt::add_entry_hook(0, sa::fn::kHudRadar, on_hud_part<Anchor::kLeft>) &&
                 rt::add_entry_hook(0, sa::fn::kHudHelpBox, on_hud_part<Anchor::kLeft>) &&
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
