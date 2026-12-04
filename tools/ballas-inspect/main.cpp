// SPDX-License-Identifier: GPL-3.0-or-later
//
// ballas-inspect: inspects the user's ISO without modifying or extracting anything.
//
//   ballas-inspect info   <iso>                       full report
//   ballas-inspect ls     <iso> [path]                list files
//   ballas-inspect disasm <iso> <address> [n] [--overlay NAME] [--raw]
//   ballas-inspect stats  <iso> [--overlay NAME]      instruction histogram
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "common/bytes.h"
#include "common/sha1.h"
#include "common/versions.h"
#include "elf/elf.h"
#include "elf/mwo3.h"
#include "iso/iso9660.h"
#include "r5900/disasm.h"

using namespace ballas;

namespace {

int usage() {
  std::fprintf(stderr,
               "usage:\n"
               "  ballas-inspect info   <iso>\n"
               "  ballas-inspect ls     <iso> [path]\n"
               "  ballas-inspect disasm <iso> <address> [count] [--overlay NAME] [--raw]\n"
               "  ballas-inspect stats  <iso> [--overlay NAME]\n");
  return 2;
}

std::string human(uint64_t n) {
  char b[32];
  if (n >= (1ull << 30)) std::snprintf(b, sizeof b, "%.2f GiB", double(n) / (1ull << 30));
  else if (n >= (1ull << 20)) std::snprintf(b, sizeof b, "%.2f MiB", double(n) / (1ull << 20));
  else if (n >= 1024) std::snprintf(b, sizeof b, "%.1f KiB", double(n) / 1024);
  else std::snprintf(b, sizeof b, "%" PRIu64 " B", n);
  return b;
}

std::map<std::string, std::string> parse_system_cnf(const std::vector<uint8_t>& d) {
  std::map<std::string, std::string> kv;
  std::string text(d.begin(), d.end());
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find_first_of("\r\n", pos);
    if (end == std::string::npos) end = text.size();
    std::string line = text.substr(pos, end - pos);
    pos = end + 1;
    auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    auto trim = [](std::string s) {
      while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
      while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
      return s;
    };
    kv[trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
  }
  return kv;
}

// Everything from the disc that matters for analysis, loaded in memory.
struct Disc {
  iso::Image img;
  std::map<std::string, std::string> cnf;
  std::string boot_path;
  std::vector<uint8_t> elf_bytes;
  elf::File elf;
  std::string elf_sha1;
};

bool load_disc(const std::string& path, Disc& d) {
  std::string err;
  if (!d.img.open(path, &err)) {
    std::fprintf(stderr, "error: %s: %s\n", path.c_str(), err.c_str());
    return false;
  }
  auto cnf = d.img.find("SYSTEM.CNF");
  if (!cnf) {
    std::fprintf(stderr, "error: SYSTEM.CNF not found (does not look like a PS2 disc)\n");
    return false;
  }
  std::vector<uint8_t> buf;
  d.img.read_file(*cnf, buf);
  d.cnf = parse_system_cnf(buf);
  d.boot_path = iso::normalize_ps2_path(d.cnf["BOOT2"]);
  auto boot = d.img.find(d.boot_path);
  if (!boot || !d.img.read_file(*boot, d.elf_bytes)) {
    std::fprintf(stderr, "error: boot executable '%s' not found\n", d.boot_path.c_str());
    return false;
  }
  if (!elf::parse(d.elf_bytes, d.elf, &err)) {
    std::fprintf(stderr, "error: invalid boot ELF: %s\n", err.c_str());
    return false;
  }
  d.elf_sha1 = Sha1::of(d.elf_bytes);
  return true;
}

// A loadable code region: the main ELF segment or an overlay.
struct CodeImage {
  std::string name;
  uint32_t base = 0;
  std::vector<uint8_t> bytes;  // contents as laid out in memory (no BSS)
};

bool load_main_image(const Disc& d, CodeImage& out) {
  for (const auto& s : d.elf.segments) {
    if (s.type == elf::kPtLoad && s.filesz > 0) {
      out.name = d.boot_path;
      out.base = s.vaddr;
      out.bytes.assign(d.elf_bytes.begin() + s.offset, d.elf_bytes.begin() + s.offset + s.filesz);
      return true;
    }
  }
  return false;
}

std::vector<std::pair<std::string, iso::Entry>> find_overlays(const iso::Image& img) {
  std::vector<std::pair<std::string, iso::Entry>> out;
  std::vector<iso::Entry> root;
  img.list(img.root(), root);
  for (const auto& e : root) {
    if (e.is_dir || e.name.size() < 4) continue;
    std::string ext = e.name.substr(e.name.size() - 3);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::toupper);
    if (ext == ".NM") out.emplace_back(e.name, e);
  }
  return out;
}

bool load_overlay_image(const Disc& d, const std::string& name, CodeImage& out, mwo3::Overlay* meta) {
  auto e = d.img.find(name);
  if (!e) {
    std::string upper = name;
    std::transform(upper.begin(), upper.end(), upper.begin(), ::toupper);
    if (upper.find('.') == std::string::npos) upper += ".NM";
    e = d.img.find(upper);
  }
  if (!e) {
    std::fprintf(stderr, "error: overlay '%s' not found\n", name.c_str());
    return false;
  }
  std::vector<uint8_t> buf;
  mwo3::Overlay ov;
  std::string err;
  if (!d.img.read_file(*e, buf) || !mwo3::parse(buf, ov, &err)) {
    std::fprintf(stderr, "error: invalid overlay '%s': %s\n", name.c_str(), err.c_str());
    return false;
  }
  out.name = e->name;
  out.base = ov.load_addr;
  out.bytes.assign(buf.begin() + ov.body_offset(), buf.begin() + ov.body_offset() + ov.body_size());
  if (meta) *meta = ov;
  return true;
}

struct Stats {
  uint64_t words = 0, invalid = 0;
  std::map<r5900::Op, uint64_t> per_op;
  std::map<uint32_t, uint64_t> jal_targets;
  uint64_t count_flag(uint32_t f) const {
    uint64_t n = 0;
    for (auto& [op, c] : per_op)
      if (r5900::info(op).flags & f) n += c;
    return n;
  }
};

Stats compute_stats(const CodeImage& img, uint32_t limit_bytes) {
  Stats st;
  const uint32_t n = std::min<uint32_t>(limit_bytes, uint32_t(img.bytes.size())) / 4;
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t w = rd32le(&img.bytes[i * 4]);
    auto in = r5900::decode(w, img.base + i * 4);
    ++st.words;
    if (in.op == r5900::Op::INVALID) ++st.invalid;
    ++st.per_op[in.op];
    if (in.op == r5900::Op::JAL) ++st.jal_targets[in.branch_target()];
  }
  return st;
}

void print_stats_summary(const Stats& st, const char* indent) {
  using r5900::Op;
  auto g = [&](Op op) {
    auto it = st.per_op.find(op);
    return it == st.per_op.end() ? uint64_t(0) : it->second;
  };
  uint64_t mmi = 0, fpu = 0, vu0 = st.count_flag(r5900::F_VU0);
  for (auto& [op, c] : st.per_op) {
    if (op >= Op::MADD && op <= Op::PEXCW) mmi += c;
    if (op >= Op::MFC1 && op <= Op::CVT_S_W) fpu += c;
  }
  std::printf("%swords scanned            %" PRIu64 " (%" PRIu64 " do not decode: data mixed with code)\n",
              indent, st.words, st.invalid);
  std::printf("%sdistinct jal targets     %zu (rough function count)\n", indent, st.jal_targets.size());
  std::printf("%sFPU (COP1)               %" PRIu64 "\n", indent, fpu + g(Op::LWC1) + g(Op::SWC1));
  std::printf("%sMMI                      %" PRIu64 "\n", indent, mmi);
  std::printf("%sLQ / SQ                  %" PRIu64 " / %" PRIu64 "\n", indent, g(Op::LQ), g(Op::SQ));
  std::printf("%sCOP2 / VU0 macro         %" PRIu64 " (+ %" PRIu64 " lqc2/sqc2)\n", indent, vu0,
              g(Op::LQC2) + g(Op::SQC2));
  std::printf("%sVCALLMS / VCALLMSR       %" PRIu64 " / %" PRIu64 "\n", indent, g(Op::VCALLMS), g(Op::VCALLMSR));
  std::printf("%sSYSCALL                  %" PRIu64 "\n", indent, g(Op::SYSCALL));
  std::printf("%sCOP0 (privileged)        %" PRIu64 "\n", indent, st.count_flag(r5900::F_PRIV));
}

int cmd_info(const std::string& path) {
  Disc d;
  if (!load_disc(path, d)) return 1;
  const auto& v = d.img.volume();

  std::printf("== Disc ==\n");
  std::printf("  system        %s\n", v.system_id.c_str());
  std::printf("  volume        %s\n", v.volume_id.c_str());
  std::printf("  publisher     %s\n", v.publisher.c_str());
  std::printf("  preparer      %s\n", v.preparer.c_str());
  std::printf("  created       %s\n", v.creation_date.c_str());
  std::printf("  size          %s (%u blocks)\n", human(d.img.image_size()).c_str(), v.volume_blocks);
  for (auto& [k, val] : d.cnf) std::printf("  SYSTEM.CNF    %s = %s\n", k.c_str(), val.c_str());

  uint64_t files = 0, dirs = 0;
  std::map<std::string, std::pair<uint64_t, uint64_t>> per_top;  // dir -> (files, bytes)
  d.img.walk([&](const std::string& p, const iso::Entry& e) {
    if (e.is_dir) { ++dirs; return; }
    ++files;
    auto slash = p.find('/');
    auto& t = per_top[slash == std::string::npos ? "(root)" : p.substr(0, slash)];
    ++t.first;
    t.second += e.size;
  });
  std::printf("  files         %" PRIu64 " in %" PRIu64 " directories\n", files, dirs);
  for (auto& [dir, t] : per_top)
    std::printf("    %-10s %5" PRIu64 " files  %s\n", dir.c_str(), t.first, human(t.second).c_str());

  std::printf("\n== Boot executable: %s ==\n", d.boot_path.c_str());
  std::printf("  size          %zu bytes\n", d.elf_bytes.size());
  std::printf("  sha1          %s\n", d.elf_sha1.c_str());
  if (auto* kv = find_known_version(d.elf_sha1))
    std::printf("  version       KNOWN: %.*s %.*s v%.*s\n", int(kv->serial.size()), kv->serial.data(),
                int(kv->region.size()), kv->region.data(), int(kv->disc_version.size()), kv->disc_version.data());
  else
    std::printf("  version       UNKNOWN (the project function map does not apply to it)\n");
  std::printf("  entry         0x%08x\n", d.elf.entry);
  std::printf("  flags         0x%08x (%s)\n", d.elf.flags, elf::describe_mips_flags(d.elf.flags).c_str());
  if (auto* c = d.elf.find_section(".comment"); c && c->offset + c->size <= d.elf_bytes.size()) {
    std::string s(d.elf_bytes.begin() + c->offset, d.elf_bytes.begin() + c->offset + c->size);
    std::replace(s.begin(), s.end(), '\0', ' ');
    std::printf("  .comment      %s\n", s.c_str());
  }
  std::printf("  symbols       %zu\n", d.elf.symbols.size());
  std::printf("  segments:\n");
  for (size_t i = 0; i < d.elf.segments.size(); ++i) {
    const auto& s = d.elf.segments[i];
    std::printf("    [%zu] vaddr 0x%08x  file 0x%07x  mem 0x%07x  flags %c%c%c\n", i, s.vaddr, s.filesz,
                s.memsz, (s.flags & 4) ? 'R' : '-', (s.flags & 2) ? 'W' : '-', (s.flags & 1) ? 'X' : '-');
  }

  std::printf("\n== Overlays (MWo3) ==\n");
  for (auto& [name, e] : find_overlays(d.img)) {
    CodeImage ci;
    mwo3::Overlay ov;
    if (!load_overlay_image(d, name, ci, &ov)) continue;
    std::string seg_check = "no segment";
    if (ov.id < d.elf.segments.size()) {
      const auto& s = d.elf.segments[ov.id];
      const uint32_t need = (ov.mem_size() + 0x7F) & ~0x7Fu;
      seg_check = (s.vaddr == ov.load_addr && s.memsz == need) ? "matches segment " + std::to_string(ov.id)
                                                                : "DOES NOT match segment " + std::to_string(ov.id);
    }
    std::printf("  id %u  %-12s load 0x%08x  text 0x%05x  data 0x%05x  bss 0x%05x  A 0x%08x  B 0x%08x  (%s)\n",
                ov.id, ov.name.c_str(), ov.load_addr, ov.text_size, ov.data_size, ov.bss_size, ov.ptr_a,
                ov.ptr_b, seg_check.c_str());
  }

  std::printf("\n== IOP modules ==\n");
  d.img.walk([&](const std::string& p, const iso::Entry& e) {
    if (e.is_dir || p.size() < 4) return;
    std::string ext = p.substr(p.size() - 4);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::toupper);
    if (ext == ".IRX") {
      std::vector<uint8_t> buf;
      elf::File f;
      if (!d.img.read_file(e, buf) || !elf::parse(buf, f)) {
        std::printf("  %-22s (invalid ELF)\n", p.c_str());
        return;
      }
      if (f.iopmod)
        std::printf("  %-22s %-22s v%u.%02u  text 0x%05x data 0x%04x bss 0x%05x\n", p.c_str(),
                    f.iopmod->name.c_str(), f.iopmod->version >> 8, f.iopmod->version & 0xFF,
                    f.iopmod->text_size, f.iopmod->data_size, f.iopmod->bss_size);
      else
        std::printf("  %-22s (no .iopmod)\n", p.c_str());
    } else if (ext == ".IMG" && p.rfind("SYSTEM/", 0) == 0) {
      // IOP reboot image: starts with a ROMDIR of 16-byte entries.
      std::vector<uint8_t> buf;
      if (!d.img.read_file(e, buf)) return;
      std::string names;
      for (size_t off = 0; off + 16 <= buf.size() && off < 0x1000; off += 16) {
        std::string n = fixed_str(&buf[off], 10);
        if (n.empty()) break;
        names += (names.empty() ? "" : " ") + n;
      }
      std::printf("  %-22s ROMDIR: %s\n", p.c_str(), names.c_str());
    }
  });

  std::printf("\n== Instructions (linear sweep, estimate) ==\n");
  CodeImage main_img;
  if (load_main_image(d, main_img)) {
    std::printf("  %s:\n", main_img.name.c_str());
    print_stats_summary(compute_stats(main_img, UINT32_MAX), "    ");
  }
  return 0;
}

int cmd_ls(const std::string& path, const std::string& sub) {
  Disc d;
  if (!d.img.open(path)) {
    std::fprintf(stderr, "error: could not open %s\n", path.c_str());
    return 1;
  }
  std::string prefix = iso::normalize_ps2_path(sub);
  d.img.walk([&](const std::string& p, const iso::Entry& e) {
    if (!prefix.empty() && p.rfind(prefix, 0) != 0) return;
    std::printf("%s %10u  lba %7u  %s\n", e.is_dir ? "d" : "-", e.size, e.lba, p.c_str());
  });
  return 0;
}

int cmd_disasm(const std::string& path, uint32_t addr, uint32_t count, const std::string& overlay, bool raw) {
  Disc d;
  if (!load_disc(path, d)) return 1;
  CodeImage img;
  if (overlay.empty() ? !load_main_image(d, img) : !load_overlay_image(d, overlay, img, nullptr)) return 1;
  if (addr < img.base || addr >= img.base + img.bytes.size()) {
    std::fprintf(stderr, "error: 0x%08x outside %s (0x%08x..0x%08zx)\n", addr, img.name.c_str(), img.base,
                 img.base + img.bytes.size());
    return 1;
  }
  r5900::FormatOptions opt;
  opt.pseudo = !raw;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t pc = (addr & ~3u) + i * 4;
    if (pc + 4 > img.base + img.bytes.size()) break;
    const uint32_t w = rd32le(&img.bytes[pc - img.base]);
    auto in = r5900::decode(w, pc);
    std::printf("%08x:  %08x   %s\n", pc, w, r5900::format(in, opt).c_str());
  }
  return 0;
}

int cmd_stats(const std::string& path, const std::string& overlay) {
  Disc d;
  if (!load_disc(path, d)) return 1;
  CodeImage img;
  uint32_t limit = UINT32_MAX;
  mwo3::Overlay ov;
  if (overlay.empty()) {
    if (!load_main_image(d, img)) return 1;
  } else {
    if (!load_overlay_image(d, overlay, img, &ov)) return 1;
    limit = ov.text_size;
  }
  Stats st = compute_stats(img, limit);
  std::printf("%s (base 0x%08x)\n", img.name.c_str(), img.base);
  print_stats_summary(st, "  ");
  std::vector<std::pair<uint64_t, r5900::Op>> sorted;
  for (auto& [op, c] : st.per_op) sorted.emplace_back(c, op);
  std::sort(sorted.rbegin(), sorted.rend());
  std::printf("\n  %-10s %10s\n", "op", "count");
  for (auto& [c, op] : sorted) std::printf("  %-10s %10" PRIu64 "\n", r5900::op_name(op), c);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) return usage();
  const std::string cmd = argv[1], iso_path = argv[2];
  std::vector<std::string> pos;
  std::string overlay;
  bool raw = false;
  for (int i = 3; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--overlay" && i + 1 < argc) overlay = argv[++i];
    else if (a == "--raw") raw = true;
    else pos.push_back(a);
  }
  if (cmd == "info") return cmd_info(iso_path);
  if (cmd == "ls") return cmd_ls(iso_path, pos.empty() ? "" : pos[0]);
  if (cmd == "stats") return cmd_stats(iso_path, overlay);
  if (cmd == "disasm") {
    if (pos.empty()) return usage();
    uint32_t addr = uint32_t(std::strtoul(pos[0].c_str(), nullptr, 0));
    uint32_t count = pos.size() > 1 ? uint32_t(std::strtoul(pos[1].c_str(), nullptr, 0)) : 32;
    return cmd_disasm(iso_path, addr, count, overlay, raw);
  }
  return usage();
}
