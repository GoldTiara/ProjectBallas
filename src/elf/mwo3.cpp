// SPDX-License-Identifier: GPL-3.0-or-later
#include "elf/mwo3.h"

#include <cstring>

#include "common/bytes.h"

namespace ballas::mwo3 {

bool parse(std::span<const uint8_t> d, Overlay& o, std::string* error) {
  auto fail = [&](const char* m) {
    if (error) *error = m;
    return false;
  };
  if (d.size() < kHeaderSize || std::memcmp(d.data(), "MWo3", 4) != 0)
    return fail("missing MWo3 header");
  const uint8_t* h = d.data();
  o.id = rd32le(h + 0x04);
  o.load_addr = rd32le(h + 0x08);
  o.text_size = rd32le(h + 0x0C);
  o.data_size = rd32le(h + 0x10);
  o.bss_size = rd32le(h + 0x14);
  o.ptr_a = rd32le(h + 0x18);
  o.ptr_b = rd32le(h + 0x1C);
  o.name = fixed_str(h + 0x20, 0x20);
  if (uint64_t(kHeaderSize) + o.body_size() > d.size()) return fail("truncated overlay body");
  return true;
}

}  // namespace ballas::mwo3
