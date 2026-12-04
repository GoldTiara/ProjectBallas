// SPDX-License-Identifier: GPL-3.0-or-later
// Writes the synthetic differential-test program as a flat binary.
#include <cstdio>

#include "program.h"

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: ballas-difftest-gen <out.bin>\n");
    return 2;
  }
  const difftest::Program p = difftest::build_program();
  std::FILE* f = std::fopen(argv[1], "wb");
  if (!f) return 1;
  for (uint32_t w : p.words) {
    const unsigned char b[4] = {uint8_t(w), uint8_t(w >> 8), uint8_t(w >> 16), uint8_t(w >> 24)};
    std::fwrite(b, 1, 4, f);
  }
  return std::fclose(f) == 0 ? 0 : 1;
}
