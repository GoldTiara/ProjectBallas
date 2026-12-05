// SPDX-License-Identifier: GPL-3.0-or-later
#include "iop/pad.h"

#include <algorithm>

#include "runtime/memory.h"

namespace ballas::iop {

namespace {

// The pad's reply to a poll: status, mode (0x73 = analog, 3 halfwords),
// buttons (active low), then right and left sticks.
void reply(const PadInput& in, uint8_t out[8]) {
  const uint16_t b = uint16_t(~in.buttons);
  out[0] = 0;
  out[1] = 0x73;
  out[2] = uint8_t(b);
  out[3] = uint8_t(b >> 8);
  out[4] = in.rx;
  out[5] = in.ry;
  out[6] = in.lx;
  out[7] = in.ly;
}

void write_data(Context& ee, uint32_t addr, const PadInput& in) {
  uint8_t data[8];
  reply(in, data);
  for (uint32_t i = 0; i < 32; ++i) mem::write<uint8_t>(ee, addr + i, i < 8 ? data[i] : 0);
}

}  // namespace

void Pads::open(Context& ee, uint32_t port, uint32_t slot, uint32_t buf) {
  (void)slot;
  auto b8 = [&](uint32_t off, uint8_t v) { mem::write<uint8_t>(ee, buf + off, v); };
  auto b32 = [&](uint32_t off, uint32_t v) { mem::write<uint32_t>(ee, buf + off, v); };
  Buffer b;
  b.port = port;
  b.addr = buf;
  b.ex = mem::read<uint8_t>(ee, buf) == 0xFF && mem::read<uint8_t>(ee, buf + 0x80) == 0xFF;
  if (b.ex) {
    write_data(ee, buf, last_);
    b32(0x58, 0); b32(0x60, 32); b8(0x64, 1); b8(0x65, 0x70); b8(0x68, 4); b8(0x69, 0);
    mem::write<uint16_t>(ee, buf + 0x50, 7);
    b8(0x70, 6); b8(0x71, 0); b8(0x72, 1);  // state stable, request complete, ok
  } else {
    b.frame_size = mem::read<uint8_t>(ee, buf + 0x88) == 0xFF ? 0x80 : 0x40;
    for (uint32_t f = 0; f < 2; ++f) {
      const uint32_t base = f * b.frame_size;
      b32(base + 0x00, f);
      b8(base + 0x04, 6); b8(base + 0x05, 0); b8(base + 0x06, 1);
      write_data(ee, buf + base + 0x08, last_);
      b32(base + 0x28, 32);
    }
  }
  buffers_.erase(std::remove_if(buffers_.begin(), buffers_.end(),
                                [&](const Buffer& o) { return o.addr == buf; }),
                 buffers_.end());
  buffers_.push_back(b);
}

void Pads::update(Context& ee, const PadInput& in) {
  last_ = in;
  for (const Buffer& b : buffers_) {
    if (b.port != 0) continue;  // one controller for now
    if (b.ex) {
      write_data(ee, b.addr, in);
    } else {
      for (uint32_t f = 0; f < 2; ++f) write_data(ee, b.addr + f * b.frame_size + 0x08, in);
    }
  }
}

Pads& pads() {
  static Pads p;
  return p;
}

}  // namespace ballas::iop
