// SPDX-License-Identifier: GPL-3.0-or-later
//
// Draw distance: scales how far the game's camera sees.
//
// Each frame the game sets the scene camera's far plane from its time cycle
// (the weather and the hour decide it: about 450 to 1500 units) and the
// distance fog starts at a second time-cycle value. Both are multiplied by
// a factor here, so the fog keeps its shape and simply moves out; the
// renderers follow the camera. Objects then show as far as the game has
// them loaded: the low-detail models of distant areas are drawn from far
// away, and nearer detail still streams in at the game's own distances.
#pragma once
#include <cstdint>

#include "runtime/context.h"

namespace ballas::game {

class DrawDistance {
 public:
  explicit DrawDistance(Context& c);
  ~DrawDistance();

  // Hooks the camera's far plane; true once done (call until it succeeds).
  bool install();

  // 1 is the game's own distance.
  void set_scale(float scale);
  float scale() const;

 private:
  [[maybe_unused]] Context& c_;  // the hook reads guest memory through the context it is given
  bool installed_ = false;
};

}  // namespace ballas::game
