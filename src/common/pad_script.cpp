// SPDX-License-Identifier: GPL-3.0-or-later
#include "common/pad_script.h"

#include <cstdlib>
#include <sstream>

namespace ballas {

namespace {

bool add_input(const std::string& name, PadInput& in) {
  static const struct {
    const char* name;
    uint16_t button;
  } kButtons[] = {
      {"cross", PadInput::kCross}, {"circle", PadInput::kCircle}, {"square", PadInput::kSquare},
      {"triangle", PadInput::kTriangle}, {"l1", PadInput::kL1}, {"r1", PadInput::kR1},
      {"l2", PadInput::kL2}, {"r2", PadInput::kR2}, {"l3", PadInput::kL3}, {"r3", PadInput::kR3},
      {"start", PadInput::kStart}, {"select", PadInput::kSelect}, {"up", PadInput::kUp},
      {"down", PadInput::kDown}, {"left", PadInput::kLeft}, {"right", PadInput::kRight},
  };
  for (const auto& b : kButtons)
    if (name == b.name) {
      in.buttons |= b.button;
      return true;
    }
  if (name.size() < 3 || (name[0] != 'l' && name[0] != 'r')) return false;
  uint8_t& x = name[0] == 'l' ? in.lx : in.rx;
  uint8_t& y = name[0] == 'l' ? in.ly : in.ry;
  const std::string dir = name.substr(1);
  if (dir == "up") y = 0x00;
  else if (dir == "down") y = 0xFF;
  else if (dir == "left") x = 0x00;
  else if (dir == "right") x = 0xFF;
  else return false;
  return true;
}

}  // namespace

bool PadScript::parse(const std::string& text, std::string* error) {
  steps_.clear();
  std::stringstream all(text);
  std::string item;
  while (std::getline(all, item, ',')) {
    if (item.empty()) continue;
    const size_t dash = item.find('-'), colon = item.find(':');
    if (dash == std::string::npos || colon == std::string::npos || dash > colon) {
      *error = "bad step '" + item + "' (want <first>-<last>:<inputs>)";
      return false;
    }
    Step s;
    char* end = nullptr;
    s.first = std::strtoull(item.c_str(), &end, 10);
    s.last = std::strtoull(item.c_str() + dash + 1, &end, 10);
    std::stringstream names(item.substr(colon + 1));
    std::string name;
    while (std::getline(names, name, '+'))
      if (!add_input(name, s.input)) {
        *error = "unknown input '" + name + "'";
        return false;
      }
    steps_.push_back(s);
  }
  return true;
}

PadInput PadScript::at(uint64_t vblank) const {
  PadInput in;
  for (const Step& s : steps_)
    if (vblank >= s.first && vblank <= s.last) in = merge(in, s.input);
  return in;
}

PadInput merge(const PadInput& a, const PadInput& b) {
  auto axis = [](uint8_t x, uint8_t y) { return x != 0x80 ? x : y; };
  PadInput r;
  r.buttons = a.buttons | b.buttons;
  r.lx = axis(a.lx, b.lx);
  r.ly = axis(a.ly, b.ly);
  r.rx = axis(a.rx, b.rx);
  r.ry = axis(a.ry, b.ry);
  return r;
}

}  // namespace ballas
