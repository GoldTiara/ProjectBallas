// SPDX-License-Identifier: GPL-3.0-or-later
//
// Builds script bytecode in the format of the game's MAIN.SCM, so the
// developer menu can run its own short scripts through the game's script
// engine (game/script_bridge.h). Each instruction is a 16-bit opcode followed
// by typed parameters:
//
//   0x01 int32   0x02 global variable (byte offset)   0x03 local variable (index)
//   0x04 int8    0x05 int16   0x06 float32   0x09 text label (8 bytes)
//
// Jumps take an int32: a negative target is an offset from the script's
// base address (the bridge points the base at the script's own buffer), a
// positive one an offset into the main script. Labels here are always
// negative, so the code starts with a NOP and no label sits at offset 0.
#pragma once
#include <cstdint>
#include <string_view>
#include <vector>

namespace ballas::game::scm {

class Writer {
 public:
  using Label = size_t;

  Writer();

  Writer& op(uint16_t opcode);
  Writer& i(int32_t v);  // the smallest integer type that holds v
  Writer& f(float v);
  Writer& global(uint16_t byte_offset);
  Writer& local(uint16_t index);
  Writer& text(std::string_view label);  // 7 characters at most

  // A label to jump to; bind() places it at the current position.
  Label label();
  void bind(Label l);
  // A jump target parameter (for kGoto, kGotoIfFalse).
  Writer& target(Label l);

  // The finished bytecode: labels resolved. Every label used must be bound.
  std::vector<uint8_t> finish() const;
  size_t size() const { return code_.size(); }

 private:
  void put8(uint8_t v) { code_.push_back(v); }
  void put16(uint16_t v);
  void put32(uint32_t v);

  std::vector<uint8_t> code_;
  std::vector<size_t> labels_;                    // position, or SIZE_MAX while unbound
  std::vector<std::pair<size_t, Label>> fixups_;  // int32 parameter at position -> label
};

}  // namespace ballas::game::scm
