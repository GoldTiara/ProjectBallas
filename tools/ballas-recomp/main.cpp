// SPDX-License-Identifier: GPL-3.0-or-later
//
// ballas-recomp: generates C++ from the game executable on the user's disc.
//
//   ballas-recomp <game.iso> -o <dir> [--prefix NAME] [--per-file N]
//   ballas-recomp --raw <code.bin> --base ADDR --entry ADDR -o <dir> [--prefix NAME]
//
// The --raw form recompiles a flat binary; the tests use it on synthetic code.
// Generated files are derived from the game: keep them out of version control.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "analysis/analyzer.h"
#include "common/file.h"
#include "common/versions.h"
#include "game/disc.h"
#include "recomp/emitter.h"

using namespace ballas;
namespace fs = std::filesystem;

namespace {

int usage() {
  std::fprintf(stderr,
               "usage: ballas-recomp <game.iso> -o <dir> [--prefix NAME] [--per-file N]\n"
               "       ballas-recomp --raw <code.bin> --base ADDR --entry ADDR -o <dir> [--prefix NAME]\n");
  return 2;
}

// Writes the file only when its contents changed, so rebuilds stay incremental.
bool write_if_changed(const fs::path& path, const std::string& content) {
  {
    std::ifstream in(path, std::ios::binary);
    if (in) {
      std::ostringstream ss;
      ss << in.rdbuf();
      if (ss.str() == content) return true;
    }
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << content;
  return bool(out);
}

}  // namespace

int main(int argc, char** argv) {
  std::string iso, raw, out_dir;
  uint32_t base = 0, entry = 0;
  recomp::Options ropt;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
    if (a == "-o") { if (auto v = next()) out_dir = v; }
    else if (a == "--raw") { if (auto v = next()) raw = v; }
    else if (a == "--base") { if (auto v = next()) base = uint32_t(std::strtoul(v, nullptr, 0)); }
    else if (a == "--entry") { if (auto v = next()) entry = uint32_t(std::strtoul(v, nullptr, 0)); }
    else if (a == "--prefix") { if (auto v = next()) ropt.prefix = v; }
    else if (a == "--per-file") { if (auto v = next()) ropt.functions_per_file = std::strtoul(v, nullptr, 0); }
    else if (!a.empty() && a[0] != '-' && iso.empty()) iso = a;
    else return usage();
  }
  if (out_dir.empty() || (iso.empty() == raw.empty())) return usage();

  std::vector<game::Module> modules;
  analysis::Options aopt;
  std::string err;
  if (!raw.empty()) {
    game::Module m;
    m.name = "raw";
    m.base = base;
    if (!read_whole_file(raw, m.bytes)) {
      std::fprintf(stderr, "error: cannot read %s\n", raw.c_str());
      return 1;
    }
    m.code_start = base;
    m.code_end = m.end();
    m.mem_size = uint32_t(m.bytes.size());
    modules.push_back(std::move(m));
    aopt.entry = entry;
  } else {
    game::Disc disc;
    if (!game::load_disc(iso, disc, &err)) {
      std::fprintf(stderr, "error: %s\n", err.c_str());
      return 1;
    }
    if (!find_known_version(disc.elf_sha1))
      std::fprintf(stderr, "warning: unknown executable version (sha1 %s)\n", disc.elf_sha1.c_str());
    game::Module main_mod;
    std::vector<game::Module> overlays;
    if (!game::load_main_module(disc, main_mod, &err) || !game::load_overlay_modules(disc, overlays, nullptr, &err)) {
      std::fprintf(stderr, "error: %s\n", err.c_str());
      return 1;
    }
    modules.push_back(std::move(main_mod));
    for (auto& o : overlays) modules.push_back(std::move(o));
    aopt.entry = disc.elf.entry;
  }

  std::vector<const game::Module*> mods;
  for (const auto& m : modules) mods.push_back(&m);
  const auto results = analysis::analyze_all(mods, aopt);

  std::vector<recomp::Input> inputs;
  for (size_t i = 0; i < modules.size(); ++i) inputs.push_back({&modules[i], &results[i]});
  recomp::Summary sum;
  const auto files = recomp::emit(inputs, ropt, &sum);

  std::error_code ec;
  fs::create_directories(out_dir, ec);
  for (const auto& f : files) {
    if (!write_if_changed(fs::path(out_dir) / f.name, f.content)) {
      std::fprintf(stderr, "error: cannot write %s\n", (fs::path(out_dir) / f.name).c_str());
      return 1;
    }
  }
  std::printf("%zu functions, %zu instructions, %zu files\n", sum.functions, sum.instructions, files.size());
  std::printf("calls: %zu direct, %zu dynamic; %zu switch jumps\n", sum.direct_calls, sum.dynamic_calls,
              sum.switch_jumps);
  return 0;
}
