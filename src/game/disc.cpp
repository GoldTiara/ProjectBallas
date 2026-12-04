// SPDX-License-Identifier: GPL-3.0-or-later
#include "game/disc.h"

#include <algorithm>
#include <cctype>

#include "common/bytes.h"
#include "common/sha1.h"

namespace ballas::game {

uint32_t Module::word(uint32_t addr) const { return rd32le(&bytes[addr - base]); }

std::map<std::string, std::string> parse_system_cnf(const std::vector<uint8_t>& d) {
  std::map<std::string, std::string> kv;
  std::string text(d.begin(), d.end());
  auto trim = [](std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    return s;
  };
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find_first_of("\r\n", pos);
    if (end == std::string::npos) end = text.size();
    std::string line = text.substr(pos, end - pos);
    pos = end + 1;
    if (auto eq = line.find('='); eq != std::string::npos)
      kv[trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
  }
  return kv;
}

bool load_disc(const std::string& path, Disc& d, std::string* error) {
  auto fail = [&](std::string m) {
    if (error) *error = std::move(m);
    return false;
  };
  std::string err;
  if (!d.image.open(path, &err)) return fail(path + ": " + err);
  auto cnf = d.image.find("SYSTEM.CNF");
  if (!cnf) return fail("SYSTEM.CNF not found (does not look like a PS2 disc)");
  std::vector<uint8_t> buf;
  if (!d.image.read_file(*cnf, buf)) return fail("could not read SYSTEM.CNF");
  d.system_cnf = parse_system_cnf(buf);
  d.boot_path = iso::normalize_ps2_path(d.system_cnf["BOOT2"]);
  auto boot = d.image.find(d.boot_path);
  if (!boot || !d.image.read_file(*boot, d.elf_bytes)) return fail("boot executable '" + d.boot_path + "' not found");
  if (!elf::parse(d.elf_bytes, d.elf, &err)) return fail("invalid boot ELF: " + err);
  d.elf_sha1 = Sha1::of(d.elf_bytes);
  return true;
}

bool load_main_module(const Disc& d, Module& m, std::string* error) {
  for (const auto& s : d.elf.segments) {
    if (s.type != elf::kPtLoad || s.filesz == 0) continue;
    if (uint64_t(s.offset) + s.filesz > d.elf_bytes.size()) break;
    m.name = d.boot_path;
    m.overlay_id = 0;
    m.base = s.vaddr;
    m.bytes.assign(d.elf_bytes.begin() + s.offset, d.elf_bytes.begin() + s.offset + s.filesz);
    m.code_start = m.base;
    m.code_end = m.end();
    m.mem_size = s.memsz;
    return true;
  }
  if (error) *error = "boot ELF has no loadable segment";
  return false;
}

bool load_overlay_modules(const Disc& d, std::vector<Module>& out, std::vector<mwo3::Overlay>* meta,
                          std::string* error) {
  std::vector<iso::Entry> root;
  if (!d.image.list(d.image.root(), root)) {
    if (error) *error = "could not list disc root";
    return false;
  }
  std::vector<std::pair<Module, mwo3::Overlay>> found;
  for (const auto& e : root) {
    if (e.is_dir || e.name.size() < 4) continue;
    std::string ext = e.name.substr(e.name.size() - 3);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::toupper);
    if (ext != ".NM") continue;
    std::vector<uint8_t> buf;
    mwo3::Overlay ov;
    std::string err;
    if (!d.image.read_file(e, buf) || !mwo3::parse(buf, ov, &err)) {
      if (error) *error = "invalid overlay " + e.name + ": " + err;
      return false;
    }
    Module m;
    m.name = e.name;
    m.overlay_id = ov.id;
    m.base = ov.load_addr;  // the header is loaded too
    m.bytes.assign(buf.begin(), buf.begin() + ov.file_size());
    m.code_start = ov.text_start();
    m.code_end = ov.text_end();
    m.mem_size = ov.mem_size();
    found.emplace_back(std::move(m), ov);
  }
  std::sort(found.begin(), found.end(),
            [](const auto& a, const auto& b) { return a.first.overlay_id < b.first.overlay_id; });
  out.clear();
  if (meta) meta->clear();
  for (auto& [m, ov] : found) {
    out.push_back(std::move(m));
    if (meta) meta->push_back(ov);
  }
  return true;
}

}  // namespace ballas::game
