// SPDX-License-Identifier: GPL-3.0-or-later
#include "game/widescreen.h"

#include <bit>
#include <cmath>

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

}  // namespace

bool Widescreen::install() {
  if (!installed_) installed_ = rt::set_entry_hook(0, sa::fn::kCameraSize, on_camera_size);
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
