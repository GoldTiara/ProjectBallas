// SPDX-License-Identifier: GPL-3.0-or-later
//
// Compiled VU microprograms against the reference interpreter, on the random
// programs of programs.h. Uses no game data.
#include <bit>
#include <cstdio>
#include <memory>
#include <random>

#include "programs.h"
#include "runtime/context.h"
#include "vu/vu_micro.h"

void vu_difftest_register();

using ballas::Context;

int main() {
  vu_difftest_register();
  if (ballas::vu::compiled_count() == 0) {
    std::printf("no compiled programs\n");
    return 1;
  }
  static uint8_t micro[vu_difftest::kMicroSize], mem_a[16384], mem_b[16384];
  std::mt19937 rng(99);
  auto rnd = [&](uint32_t n) { return uint32_t(rng() % n); };
  int mismatches = 0;
  for (int prog = 0; prog < vu_difftest::kPrograms && mismatches < 5; ++prog) {
    const int n = vu_difftest::make_program(prog, micro);
    for (auto& b : mem_a) b = uint8_t(rng());
    std::memcpy(mem_b, mem_a, sizeof mem_a);
    auto a = std::make_unique<Context>(), b = std::make_unique<Context>();
    for (int r = 1; r < 32; ++r)
      for (int l = 0; l < 4; ++l) a->vf[r].f[l] = float(int(rnd(2000)) - 1000) / 16;
    a->vf[0] = {};
    a->vf[0].f[3] = 1;
    for (int r = 1; r < 16; ++r) a->vi[r] = uint16_t(rnd(1024));
    for (int l = 0; l < 4; ++l) a->vacc.f[l] = float(int(rnd(100)));
    a->vq = 2;
    *b = *a;
    ballas::vu::VuUnit ua;
    ua.index = 1;
    ua.data = mem_a;
    ua.data_size = sizeof mem_a;
    ua.micro = micro;
    ua.micro_size = sizeof micro;
    ballas::vu::VuUnit ub = ua;
    ub.data = mem_b;
    const uint64_t entered_before = ballas::vu::compiled_entries();
    uint32_t ea = 0, eb = 0;
    const uint64_t pa = ballas::vu::vu_run_reference(*a, ua, 0, &ea);
    const uint64_t pb = ballas::vu::vu_run(*b, ub, 0, &eb);
    const bool used = ballas::vu::compiled_entries() > entered_before;
    const bool same = pa == pb && ea == eb && std::memcmp(a->vf, b->vf, sizeof a->vf) == 0 &&
                      std::memcmp(a->vi, b->vi, sizeof a->vi) == 0 && std::memcmp(&a->vacc, &b->vacc, 16) == 0 &&
                      std::bit_cast<uint32_t>(a->vq) == std::bit_cast<uint32_t>(b->vq) &&
                      std::bit_cast<uint32_t>(a->vp) == std::bit_cast<uint32_t>(b->vp) &&
                      std::bit_cast<uint32_t>(a->vi_reg) == std::bit_cast<uint32_t>(b->vi_reg) &&
                      a->vmac == b->vmac && a->vstatus == b->vstatus && a->vclip == b->vclip && a->vr == b->vr &&
                      std::memcmp(mem_a, mem_b, sizeof mem_a) == 0;
    if (!used || !same) {
      std::printf("program %d (%d pairs): %s\n", prog, n, !used ? "compiled code not used" : "results differ");
      ++mismatches;
    }
  }
  std::printf("%d of %d programs differ\n", mismatches, vu_difftest::kPrograms);
  return mismatches ? 1 : 0;
}
