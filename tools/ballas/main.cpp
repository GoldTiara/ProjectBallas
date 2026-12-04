// SPDX-License-Identifier: GPL-3.0-or-later
//
// ballas: runs the game from the user's own disc image.
//
//   ballas <game.iso> [--trace-syscalls]
//
// Phase 2 (minimal runtime): the main executable is loaded into emulated
// RDRAM and started under the HLE kernel. Code runs through the recompiled
// functions when the build includes them, otherwise through the interpreter.
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "common/versions.h"
#include "ee/kernel.h"
#include "game/disc.h"
#include "runtime/context.h"
#include "runtime/dispatch.h"

using namespace ballas;

#ifdef BALLAS_HAVE_GENERATED
void ballas_recomp_register();
#endif

int main(int argc, char** argv) {
  std::string iso;
  bool trace = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--trace-syscalls") trace = true;
    else if (iso.empty() && a[0] != '-') iso = a;
    else {
      std::fprintf(stderr, "usage: ballas <game.iso> [--trace-syscalls]\n");
      return 2;
    }
  }
  if (iso.empty()) {
    std::fprintf(stderr, "usage: ballas <game.iso> [--trace-syscalls]\n");
    return 2;
  }

  game::Disc disc;
  std::string err;
  if (!game::load_disc(iso, disc, &err)) {
    std::fprintf(stderr, "error: %s\n", err.c_str());
    return 1;
  }
  const KnownVersion* ver = find_known_version(disc.elf_sha1);
  if (!ver) std::fprintf(stderr, "warning: unknown executable version (sha1 %s)\n", disc.elf_sha1.c_str());

  // Emulated memory.
  std::vector<uint8_t> rdram(kRdramSize), scratch(kScratchSize);
  for (const auto& seg : disc.elf.segments) {
    if (seg.type != 1 || seg.memsz == 0) continue;
    if (uint64_t(seg.vaddr) + seg.memsz > kRdramSize || uint64_t(seg.offset) + seg.filesz > disc.elf_bytes.size()) {
      std::fprintf(stderr, "error: ELF segment at 0x%08x does not fit\n", seg.vaddr);
      return 1;
    }
    std::memset(rdram.data() + seg.vaddr, 0, seg.memsz);
    std::memcpy(rdram.data() + seg.vaddr, disc.elf_bytes.data() + seg.offset, seg.filesz);
  }

  auto ctx = std::make_unique<Context>();
  Context& c = *ctx;
  c.reset();
  c.rdram = rdram.data();
  c.scratch = scratch.data();

  ee::Kernel kernel(c);
  kernel.trace_syscalls = trace;
  c.hooks = &kernel;

#ifdef BALLAS_HAVE_GENERATED
  ballas_recomp_register();
  std::fprintf(stderr, "[ballas] using recompiled code\n");
#else
  std::fprintf(stderr, "[ballas] no recompiled code in this build: running the interpreter\n");
#endif

  std::fprintf(stderr, "[ballas] booting %s (entry 0x%08x)\n", disc.boot_path.c_str(), disc.elf.entry);
  const int code = kernel.run(disc.elf.entry, "cdrom0:\\" + disc.boot_path + ";1");
  const auto& s = kernel.stats();
  const auto& d = rt::stats();
  std::fprintf(stderr, "[ballas] exit %d: %llu syscalls, %llu thread switches, %llu vblanks; calls %llu direct, %llu interpreted\n",
               code, (unsigned long long)s.syscalls, (unsigned long long)s.switches, (unsigned long long)s.vblanks,
               (unsigned long long)d.direct, (unsigned long long)d.interpreted);
  return code;
}
