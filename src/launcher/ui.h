// SPDX-License-Identifier: GPL-3.0-or-later
//
// The launcher window: Dear ImGui on SDL3 + Vulkan. It has its own window
// and Vulkan device, closed before the game opens its display.
#pragma once
#include <string>

#include "launcher/model.h"

namespace ballas::launcher {

enum class Result {
  Play,  // settings saved; start the game with model.settings()
  Quit,
  Failed,  // no window could be opened (see *error)
};

Result run(Model& model, std::string* error);

}  // namespace ballas::launcher
