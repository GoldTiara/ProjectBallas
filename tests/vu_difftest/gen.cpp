// SPDX-License-Identifier: GPL-3.0-or-later
//
// Writes the random microprograms of programs.h as capture files, the input
// of ballas-recomp --vu1.
#include <cstdio>
#include <string>
#include <vector>

#include "programs.h"
#include "vu/vu_micro.h"

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: ballas-vu-difftest-gen <dir>\n");
    return 2;
  }
  static uint8_t micro[vu_difftest::kMicroSize];
  for (int i = 0; i < vu_difftest::kPrograms; ++i) {
    vu_difftest::make_program(i, micro);
    const std::string path = std::string(argv[1]) + "/prog_" + std::to_string(i) + ".txt";
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) return 1;
    std::fprintf(f, "unit 1\nentry 0000\n");
    for (uint32_t pc : ballas::vu::static_region(micro, sizeof micro, 0)) {
      uint32_t w[2];
      std::memcpy(w, micro + pc, 8);
      std::fprintf(f, "%04x %08x %08x\n", pc, w[0], w[1]);
    }
    std::fclose(f);
  }
  return 0;
}
