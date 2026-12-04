// SPDX-License-Identifier: GPL-3.0-or-later
#include "elf/elf.h"

#include <cstring>

#include "common/bytes.h"

namespace ballas::elf {

const Section* File::find_section(std::string_view name) const {
  for (const auto& s : sections)
    if (s.name == name) return &s;
  return nullptr;
}

namespace {

std::string cstr_at(std::span<const uint8_t> d, uint64_t off) {
  if (off >= d.size()) return {};
  size_t n = 0;
  while (off + n < d.size() && d[off + n] != 0) ++n;
  return std::string(reinterpret_cast<const char*>(d.data() + off), n);
}

}  // namespace

bool parse(std::span<const uint8_t> d, File& out, std::string* error) {
  auto fail = [&](const char* m) {
    if (error) *error = m;
    return false;
  };
  out = File{};
  if (d.size() < 52 || std::memcmp(d.data(), "\x7f" "ELF", 4) != 0) return fail("not an ELF file");
  if (d[4] != 1) return fail("not ELF32");
  if (d[5] != 1) return fail("not little-endian");

  const uint8_t* h = d.data();
  out.type = rd16le(h + 16);
  out.machine = rd16le(h + 18);
  out.entry = rd32le(h + 24);
  const uint32_t phoff = rd32le(h + 28), shoff = rd32le(h + 32);
  out.flags = rd32le(h + 36);
  const uint16_t phentsize = rd16le(h + 42), phnum = rd16le(h + 44);
  const uint16_t shentsize = rd16le(h + 46), shnum = rd16le(h + 48), shstrndx = rd16le(h + 50);

  if (phnum) {
    if (phentsize < 32 || uint64_t(phoff) + uint64_t(phnum) * phentsize > d.size())
      return fail("program header table out of bounds");
    for (unsigned i = 0; i < phnum; ++i) {
      const uint8_t* p = h + phoff + i * phentsize;
      out.segments.push_back({rd32le(p), rd32le(p + 4), rd32le(p + 8), rd32le(p + 12),
                              rd32le(p + 16), rd32le(p + 20), rd32le(p + 24), rd32le(p + 28)});
    }
  }

  if (shnum) {
    if (shentsize < 40 || uint64_t(shoff) + uint64_t(shnum) * shentsize > d.size())
      return fail("section header table out of bounds");
    std::vector<uint32_t> name_off;
    for (unsigned i = 0; i < shnum; ++i) {
      const uint8_t* s = h + shoff + i * shentsize;
      name_off.push_back(rd32le(s));
      out.sections.push_back({{}, rd32le(s + 4), rd32le(s + 8), rd32le(s + 12), rd32le(s + 16),
                              rd32le(s + 20), rd32le(s + 24), rd32le(s + 28), rd32le(s + 32),
                              rd32le(s + 36)});
    }
    if (shstrndx < shnum) {
      const Section& strtab = out.sections[shstrndx];
      for (unsigned i = 0; i < shnum; ++i)
        if (strtab.offset + uint64_t(name_off[i]) < d.size())
          out.sections[i].name = cstr_at(d, uint64_t(strtab.offset) + name_off[i]);
    }
  }

  // Symbols (the SA executable has none, but test homebrew does).
  for (const Section& s : out.sections) {
    if (s.type != 2 /*SHT_SYMTAB*/ || s.size == 0 || s.link >= out.sections.size()) continue;
    const Section& str = out.sections[s.link];
    if (uint64_t(s.offset) + s.size > d.size()) continue;
    for (uint32_t off = 0; off + 16 <= s.size; off += 16) {
      const uint8_t* p = h + s.offset + off;
      Symbol sym{cstr_at(d, uint64_t(str.offset) + rd32le(p)), rd32le(p + 4), rd32le(p + 8), p[12],
                 rd16le(p + 14)};
      out.symbols.push_back(std::move(sym));
    }
  }

  // .iopmod of IRX modules.
  for (const Section& s : out.sections) {
    if (s.type != kShtIopMod || s.size < 26 || uint64_t(s.offset) + s.size > d.size()) continue;
    const uint8_t* p = h + s.offset;
    IopModInfo m{rd32le(p), rd32le(p + 4), rd32le(p + 8), rd32le(p + 12), rd32le(p + 16),
                 rd32le(p + 20), rd16le(p + 24), cstr_at(d.first(s.offset + s.size), s.offset + 26)};
    out.iopmod = std::move(m);
    break;
  }
  return true;
}

std::string describe_mips_flags(uint32_t f) {
  std::string s;
  switch (f >> 28) {
    case 0: s = "mips1"; break;
    case 1: s = "mips2"; break;
    case 2: s = "mips3"; break;
    case 3: s = "mips4"; break;
    default: s = "arch?"; break;
  }
  if (((f >> 16) & 0xFF) == 0x92) s += ", R5900";
  switch (f & 0xF000) {
    case 0x1000: s += ", o32"; break;
    case 0x2000: s += ", o64"; break;
    case 0x3000: s += ", eabi32"; break;
    case 0x4000: s += ", eabi64"; break;
    default: break;
  }
  if (f & 0x20) s += ", 32bitmode";
  return s;
}

}  // namespace ballas::elf
