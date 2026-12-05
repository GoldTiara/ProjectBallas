// SPDX-License-Identifier: GPL-3.0-or-later
//
// The state of one DualShock 2 in analog mode, as the host input layer fills
// it and the PADMAN replacement reports it to the game.
#pragma once
#include <cstdint>

namespace ballas {

// Buttons use the pad's own bit order and are active high here (the pad
// reports them inverted). Sticks are 0..255 with 0x80 centred; y grows
// downwards.
struct PadInput {
  enum Button : uint16_t {
    kSelect = 1u << 0, kL3 = 1u << 1, kR3 = 1u << 2, kStart = 1u << 3,
    kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7,
    kL2 = 1u << 8, kR2 = 1u << 9, kL1 = 1u << 10, kR1 = 1u << 11,
    kTriangle = 1u << 12, kCircle = 1u << 13, kCross = 1u << 14, kSquare = 1u << 15,
  };
  uint16_t buttons = 0;
  uint8_t rx = 0x80, ry = 0x80, lx = 0x80, ly = 0x80;
};

}  // namespace ballas
