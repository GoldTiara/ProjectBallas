// SPDX-License-Identifier: GPL-3.0-or-later
#include "game/scm.h"

#include <cstdint>
#include <cstring>
#include <stdexcept>

namespace ballas::game::scm {

namespace {
constexpr uint8_t kInt32 = 0x01, kGlobal = 0x02, kLocal = 0x03, kInt8 = 0x04, kInt16 = 0x05, kFloat = 0x06,
                  kText = 0x09;
constexpr size_t kUnbound = SIZE_MAX;
}  // namespace

Writer::Writer() { op(0x0000); }  // NOP: keeps every label off offset 0

void Writer::put16(uint16_t v) {
  put8(uint8_t(v));
  put8(uint8_t(v >> 8));
}

void Writer::put32(uint32_t v) {
  put16(uint16_t(v));
  put16(uint16_t(v >> 16));
}

Writer& Writer::op(uint16_t opcode) {
  put16(opcode);
  return *this;
}

Writer& Writer::i(int32_t v) {
  if (v >= INT8_MIN && v <= INT8_MAX) {
    put8(kInt8);
    put8(uint8_t(int8_t(v)));
  } else if (v >= INT16_MIN && v <= INT16_MAX) {
    put8(kInt16);
    put16(uint16_t(int16_t(v)));
  } else {
    put8(kInt32);
    put32(uint32_t(v));
  }
  return *this;
}

Writer& Writer::f(float v) {
  uint32_t bits;
  std::memcpy(&bits, &v, 4);
  put8(kFloat);
  put32(bits);
  return *this;
}

Writer& Writer::global(uint16_t byte_offset) {
  put8(kGlobal);
  put16(byte_offset);
  return *this;
}

Writer& Writer::local(uint16_t index) {
  put8(kLocal);
  put16(index);
  return *this;
}

Writer& Writer::text(std::string_view label) {
  put8(kText);
  for (size_t k = 0; k < 8; ++k) put8(k < label.size() && k < 7 ? uint8_t(label[k]) : 0);
  return *this;
}

Writer::Label Writer::label() {
  labels_.push_back(kUnbound);
  return labels_.size() - 1;
}

void Writer::bind(Label l) { labels_.at(l) = code_.size(); }

Writer& Writer::target(Label l) {
  put8(kInt32);
  fixups_.emplace_back(code_.size(), l);
  put32(0);
  return *this;
}

std::vector<uint8_t> Writer::finish() const {
  std::vector<uint8_t> out = code_;
  for (const auto& [pos, l] : fixups_) {
    const size_t where = labels_.at(l);
    if (where == kUnbound || where == 0) throw std::logic_error("scm::Writer: unbound label");
    const uint32_t v = uint32_t(-int32_t(where));
    for (int k = 0; k < 4; ++k) out[pos + k] = uint8_t(v >> (8 * k));
  }
  return out;
}

}  // namespace ballas::game::scm
