// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests. Synthetic data only: no game files.
#include <bit>
#include <random>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "common/pad_script.h"
#include "common/sha1.h"
#include "config/fixes.h"
#include "config/ini.h"
#include "config/settings.h"
#include "mods/mods.h"
#include "iop/memcard.h"
#include "hlr/vulkan/range_allocator.h"
#include "iop/pad.h"
#include "launcher/model.h"
#include "elf/mwo3.h"
#include "iso/iso9660.h"
#include "r5900/disasm.h"
#include "r5900/semantics.h"
#include "assets/img_archive.h"
#include "assets/pc_textures.h"
#include "assets/rw_txd.h"
#include "runtime/dispatch.h"
#include "runtime/interpreter.h"
#include "runtime/memory.h"
#include "gs/gif.h"
#include "gs/vulkan/gs_vulkan.h"
#include "gs/gs.h"
#include "game/sa_engine.h"
#include "hlr/frame.h"
#include "hlr/guest.h"
#include "hlr/ps2_geometry.h"
#include "hlr/ps2_texture.h"
#include "vu/vif.h"
#include "vu/vu_micro.h"

using namespace ballas;

static int g_fail = 0, g_ok = 0;

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (cond) ++g_ok;                                                  \
    else { ++g_fail; std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
  } while (0)

static void check_eq(const std::string& got, const std::string& want, int line) {
  if (got == want) { ++g_ok; return; }
  ++g_fail;
  std::printf("FAILED line %d:\n  got:      '%s'\n  expected: '%s'\n", line, got.c_str(), want.c_str());
}
#define CHECK_EQ(a, b) check_eq((a), (b), __LINE__)

static std::string dis(uint32_t w, uint32_t pc = 0x00100000) {
  return r5900::format(r5900::decode(w, pc));
}

static void test_gs_memory() {
  using ballas::gs::Memory;
  // Known positions of the column layouts.
  CHECK(Memory::addr32(0, 1, 2, 0) == 16);
  CHECK(Memory::addr32(0, 1, 0, 2) == 64);
  CHECK(Memory::addr32(0, 1, 8, 0) == 256);    // next block
  CHECK(Memory::addr32(0, 1, 0, 8) == 512);    // block 2
  CHECK(Memory::addr32(0, 2, 64, 0) == 8192);  // next page
  CHECK(Memory::addr16(0, 1, 8, 0) == 2);
  CHECK(Memory::addr16(0, 1, 0, 1) == 8);
  CHECK(Memory::addr8(0, 2, 0, 2) == 33);
  CHECK(Memory::addr8(0, 2, 4, 4) == 64);
  CHECK(Memory::addr8(0, 2, 0, 4) == 96);
  CHECK(Memory::nibble4(0, 2, 0, 2) == 65);
  CHECK(Memory::nibble4(0, 2, 8, 2) == 67);
  CHECK(Memory::nibble4(0, 2, 0, 1) == 16);
  // Every format maps a page onto its 8 KB one to one.
  auto bijective = [](int w, int h, int units, auto fn) {
    std::vector<uint8_t> seen(size_t(units), 0);
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < w; ++x) {
        const uint32_t a = fn(uint32_t(x), uint32_t(y));
        if (a >= uint32_t(units) || seen[a]) return false;
        seen[a] = 1;
      }
    return true;
  };
  CHECK(bijective(64, 32, 2048, [](uint32_t x, uint32_t y) { return Memory::addr32(0, 1, x, y) / 4; }));
  CHECK(bijective(64, 32, 2048, [](uint32_t x, uint32_t y) { return Memory::addr32(0, 1, x, y, ballas::gs::kPsmZ32) / 4; }));
  CHECK(bijective(64, 64, 4096, [](uint32_t x, uint32_t y) { return Memory::addr16(0, 1, x, y) / 2; }));
  CHECK(bijective(64, 64, 4096, [](uint32_t x, uint32_t y) { return Memory::addr16(0, 1, x, y, ballas::gs::kPsmCt16S) / 2; }));
  CHECK(bijective(128, 64, 8192, [](uint32_t x, uint32_t y) { return Memory::addr8(0, 2, x, y); }));
  CHECK(bijective(128, 128, 16384, [](uint32_t x, uint32_t y) { return Memory::nibble4(0, 2, x, y); }));

  auto gs = std::make_unique<ballas::gs::Gs>();
  gs->mem().write(ballas::gs::kPsmT4, 0, 2, 5, 7, 0xA);
  gs->mem().write(ballas::gs::kPsmT4, 0, 2, 4, 7, 0x3);
  CHECK(gs->mem().read(ballas::gs::kPsmT4, 0, 2, 5, 7) == 0xA);
  CHECK(gs->mem().read(ballas::gs::kPsmT4, 0, 2, 4, 7) == 0x3);
  gs->mem().write(ballas::gs::kPsmCt32, 64, 1, 3, 3, 0x11223344);
  gs->mem().write(ballas::gs::kPsmT8H, 64, 1, 3, 3, 0xEE);
  CHECK(gs->mem().read(ballas::gs::kPsmCt32, 64, 1, 3, 3) == 0xEE223344);
}

static void test_gs_draw() {
  using namespace ballas::gs;
  auto gs = std::make_unique<Gs>();
  Gif gif(*gs);
  auto qw = [&](uint64_t lo, uint64_t hi) {
    const uint32_t q[4] = {uint32_t(lo), uint32_t(lo >> 32), uint32_t(hi), uint32_t(hi >> 32)};
    gif.write_qword(3, q);
  };
  auto ad = [&](uint8_t reg, uint64_t v) { qw(v, reg); };
  // GIFtag: NLOOP 7, EOP, PACKED, NREG 1, REGS = A+D.
  qw(7 | (1ull << 15) | (1ull << 60), 0xE);
  ad(kZbuf_1, 1ull << 32);                                   // ZMSK: no depth writes
  ad(kFrame_1, (0ull) | (1ull << 16));                       // FBP 0, FBW 1 (64), CT32
  ad(kScissor_1, (63ull << 16) | (63ull << 48));            // 0..63 x 0..63
  ad(kTest_1, 1ull << 17);                                   // ZTST always, ZTE 0
  ad(kPrim, 6);                                              // sprite
  ad(kRgbaq, 0x80112233);
  ad(kXyz2, 0);
  qw(1 | (1ull << 15) | (1ull << 60), 0xE);
  ad(kXyz2, (16ull * 16) | ((8ull * 16) << 16));             // to (16, 8)
  CHECK(gs->mem().read(kPsmCt32, 0, 1, 0, 0) == 0x80112233);
  CHECK(gs->mem().read(kPsmCt32, 0, 1, 15, 7) == 0x80112233);
  CHECK(gs->mem().read(kPsmCt32, 0, 1, 16, 7) == 0);   // right edge excluded
  CHECK(gs->mem().read(kPsmCt32, 0, 1, 15, 8) == 0);   // bottom edge excluded

  // IMAGE transfer of a 4x2 CT32 rectangle to (8, 20), then read back.
  qw(4 | (1ull << 15) | (1ull << 60), 0xE);
  ad(kBitbltbuf, (0ull << 32) | (1ull << 48));
  ad(kTrxpos, (8ull << 32) | (20ull << 48));
  ad(kTrxreg, 4ull | (2ull << 32));
  ad(kTrxdir, 0);
  qw(2 | (1ull << 15) | (2ull << 58), 0);  // IMAGE, 2 quadwords
  qw(0x0000000200000001ull, 0x0000000400000003ull);
  qw(0x0000000600000005ull, 0x0000000800000007ull);
  CHECK(gs->mem().read(kPsmCt32, 0, 1, 8, 20) == 1);
  CHECK(gs->mem().read(kPsmCt32, 0, 1, 11, 20) == 4);
  CHECK(gs->mem().read(kPsmCt32, 0, 1, 8, 21) == 5);
  CHECK(gs->mem().read(kPsmCt32, 0, 1, 11, 21) == 8);
  CHECK(gif.idle(3));

  // A depth-format texture holds colours (games copy the frame through one):
  // a DECAL sprite reading Z24 must copy RGB, not look it up in the CLUT.
  gs->mem().write(kPsmZ24, 64, 1, 2, 3, 0x00A1B2C3);
  qw(6 | (1ull << 15) | (1ull << 60), 0xE);
  ad(kTex0_1, 64ull | (1ull << 14) | (uint64_t(kPsmZ24) << 20) | (6ull << 26) | (6ull << 30) | (1ull << 35));
  ad(kPrim, 6 | (1 << 4) | (1 << 8));                       // sprite, TME, FST (UV)
  ad(kRgbaq, 0x80000000);
  ad(kUv, (2ull * 16 + 8) | ((3ull * 16 + 8) << 16));
  ad(kXyz2, (40ull * 16) | ((40ull * 16) << 16));
  ad(kXyz2, (41ull * 16) | ((41ull * 16) << 16));
  CHECK((gs->mem().read(kPsmCt32, 0, 1, 40, 40) & 0xFFFFFF) == 0xA1B2C3);

  // A sprite that samples its own frame one pixel to the left reads memory
  // as it was before the sprite, not the pixels it has just written (which
  // would smear the first pixel along the row).
  for (uint32_t x = 0; x < 16; ++x) gs->mem().write(kPsmCt32, 0, 1, x, 50, 0x80000000u | (x + 1));
  qw(5 | (1ull << 15) | (1ull << 60), 0xE);
  ad(kTex0_1, 0ull | (1ull << 14) | (uint64_t(kPsmCt32) << 20) | (6ull << 26) | (6ull << 30) | (1ull << 34) |
                  (1ull << 35));                            // the frame itself, TCC, DECAL
  ad(kUv, (0ull * 16 + 8) | ((50ull * 16 + 8) << 16));
  ad(kXyz2, (1ull * 16) | ((50ull * 16) << 16));
  ad(kUv, (15ull * 16 + 8) | ((51ull * 16 + 8) << 16));
  ad(kXyz2, (16ull * 16) | ((51ull * 16) << 16));
  for (uint32_t x = 1; x < 16; ++x) CHECK((gs->mem().read(kPsmCt32, 0, 1, x, 50) & 0xFF) == x);
}

// Draws the same random scene with the software reference and the Vulkan
// backend and compares local memory. Skipped without a usable GPU.
static void test_gs_vulkan_matches_reference() {
  using namespace ballas::gs;
  std::string err;
  auto gpu = VulkanBackend::create({}, &err);
  if (!gpu) {
    std::printf("  (skipping GPU comparison: %s)\n", err.c_str());
    return;
  }
  auto ref = std::make_unique<Gs>();
  auto dut = std::make_unique<Gs>();
  dut->set_backend(gpu.get());
  auto both = [&](uint8_t reg, uint64_t v) {
    ref->write(reg, v);
    dut->write(reg, v);
  };
  uint64_t rng = 0x9E3779B97F4A7C15ull;
  auto rnd = [&rng](uint32_t n) {
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return uint32_t(rng % n);
  };
  auto upload = [&](uint32_t bp, uint32_t bw, uint32_t psm, uint32_t w, uint32_t h, int bpp) {
    both(kBitbltbuf, (uint64_t(bp) << 32) | (uint64_t(bw) << 48) | (uint64_t(psm) << 56));
    both(kTrxpos, 0);
    both(kTrxreg, w | (uint64_t(h) << 32));
    both(kTrxdir, 0);
    std::vector<uint32_t> words(w * h * uint32_t(bpp) / 32);
    for (auto& x : words) x = rnd(0xFFFFFFFFu) | (rnd(2) << 31);
    for (size_t i = 0; i < words.size(); i += 2) {
      const uint64_t v = words[i] | (uint64_t(words[i + 1]) << 32);
      both(kHwreg, v);
    }
  };
  // The scene, drawn by both renderers.
  auto run_scene = [&]() {
    // Textures: CT32 64x64 at block 0x1000, T8 64x64 at 0x1200 with a CT32
    // CLUT at 0x1300, T4 64x64 at 0x1400 with a CT16 CLUT at 0x1500.
    upload(0x1000, 1, kPsmCt32, 64, 64, 32);
    upload(0x1200, 1, kPsmT8, 64, 64, 8);
    upload(0x1300, 1, kPsmCt32, 16, 16, 32);
    upload(0x1400, 1, kPsmT4, 64, 64, 4);
    upload(0x1500, 1, kPsmCt16, 8, 2, 16);
    const uint64_t tex[3] = {
        0x1000ull | (1ull << 14) | (uint64_t(kPsmCt32) << 20) | (6ull << 26) | (6ull << 30),
        0x1200ull | (1ull << 14) | (uint64_t(kPsmT8) << 20) | (6ull << 26) | (6ull << 30) | (0x1300ull << 37) |
            (1ull << 61),
        0x1400ull | (1ull << 14) | (uint64_t(kPsmT4) << 20) | (6ull << 26) | (6ull << 30) | (0x1500ull << 37) |
            (uint64_t(kPsmCt16) << 51) | (1ull << 61),
    };
    for (int pass = 0; pass < 2; ++pass) {
      const uint32_t fpsm = pass == 0 ? kPsmCt32 : kPsmCt16;
      // 256x128 frame at block 0, 24-bit Z at block 0x200 (pass 1: 0x100).
      both(kFrame_1, 0 | (4ull << 16) | (uint64_t(fpsm) << 24));
      both(kZbuf_1, (pass == 0 ? 0x10ull : 0x8ull) | (1ull << 24));
      both(kScissor_1, (255ull << 16) | (127ull << 48));
      both(kXyoffset_1, 0);
      both(kTexa, 0x80 | (0x80ull << 32));
      both(kFogcol, 0x204060);
      for (int i = 0; i < 400; ++i) {
        const uint32_t type = rnd(8) < 3 ? 6 : rnd(8) < 1 ? rnd(3) : 3 + rnd(3);  // mostly sprites/triangles
        const bool tme = rnd(3) != 0, abe = rnd(3) == 0, fge = rnd(5) == 0, iip = rnd(2), fst = rnd(2);
        both(kTex0_1, tex[rnd(3)] | (uint64_t(rnd(4)) << 35) | (uint64_t(rnd(2)) << 34));
        both(kClamp_1, rnd(2) | (uint64_t(rnd(2)) << 2));
        both(kAlpha_1, rnd(3) | (rnd(3) << 2) | (rnd(3) << 4) | (rnd(3) << 6) | (uint64_t(rnd(256)) << 32));
        both(kTest_1, (rnd(2) ? 1 | (uint64_t(rnd(8)) << 1) | (uint64_t(rnd(256)) << 4) | (uint64_t(rnd(4)) << 12) : 0) |
                          (1ull << 16) | (uint64_t(1 + rnd(3)) << 17));
        both(kPrim, type | (iip << 3) | (uint64_t(tme) << 4) | (uint64_t(fge) << 5) | (uint64_t(abe) << 6) |
                        (uint64_t(fst) << 8));
        const int verts = type == 6 || type == 1 ? 2 : type == 0 ? 1 : 3 + int(rnd(3));
        for (int v = 0; v < verts; ++v) {
          both(kRgbaq, rnd(0xFFFFFFFFu) | (uint64_t(0x3F800000u) << 32));
          float s = float(rnd(1000)) / 500.0f, t = float(rnd(1000)) / 500.0f;
          uint32_t sb, tb;
          std::memcpy(&sb, &s, 4);
          std::memcpy(&tb, &t, 4);
          both(kSt, sb | (uint64_t(tb) << 32));
          both(kUv, rnd(64 * 16) | (uint64_t(rnd(64 * 16)) << 16));
          const uint64_t x = rnd(300 * 16) - 20 * 16, y = rnd(150 * 16) - 10 * 16;
          both(kXyzf2, (x & 0xFFFF) | ((y & 0xFFFF) << 16) | (uint64_t(rnd(1 << 24)) << 32) |
                           (uint64_t(rnd(256)) << 56));
        }
      }
      // A local copy into the texture area, then more drawing reads it back.
      both(kBitbltbuf, 0 | (4ull << 16) | (uint64_t(fpsm) << 24) | (0x1000ull << 32) | (1ull << 48));
      both(kTrxpos, (8ull) | (8ull << 16));
      both(kTrxreg, 64 | (64ull << 32));
      both(kTrxdir, 2);
    }
  };
  run_scene();
  dut->sync();
  const uint32_t* a = reinterpret_cast<const uint32_t*>(ref->mem().data());
  const uint32_t* b = reinterpret_cast<const uint32_t*>(dut->mem().data());
  size_t differ = 0, total = Memory::kSize / 4, written = 0;
  for (size_t i = 0; i < total; ++i) {
    if (a[i]) ++written;
    if (a[i] == b[i]) continue;
    // Allow +-2 per byte: the GPU interpolates in single precision.
    bool close = true;
    for (int k = 0; k < 4; ++k) {
      const int da = int((a[i] >> (k * 8)) & 0xFF), db = int((b[i] >> (k * 8)) & 0xFF);
      if (std::abs(da - db) > 2) close = false;
    }
    if (!close && differ < 12) std::printf("    diff at %06zx: ref %08x gpu %08x\n", i * 4, a[i], b[i]);
    if (!close) ++differ;
  }
  std::printf("  GPU vs reference: %zu of %zu written words differ\n", differ, written);
  CHECK(written > 10000);
  CHECK(differ * 1000 <= written);  // under 0.1%

  // Above scale 1 local memory must still come out exactly as at scale 1:
  // the sub-samples live beside it. Same scene again at scale 2 with AA.
  VulkanBackend::Options hi_opts;
  hi_opts.scale = 2;
  hi_opts.aa = 2;
  auto hi = VulkanBackend::create(hi_opts, &err);
  CHECK(hi != nullptr);
  if (!hi) return;
  auto hgs = std::make_unique<Gs>();
  hgs->set_backend(hi.get());
  rng = 0x9E3779B97F4A7C15ull;
  ref = std::make_unique<Gs>();  // `both` writes the reference too; start it afresh
  std::swap(dut, hgs);
  run_scene();
  dut->sync();
  const uint32_t* c = reinterpret_cast<const uint32_t*>(dut->mem().data());
  const uint32_t* d = reinterpret_cast<const uint32_t*>(hgs->mem().data());
  size_t hi_differ = 0;
  for (size_t i = 0; i < total; ++i) hi_differ += c[i] != d[i];
  std::printf("  GPU at scale 2 with AA vs scale 1: %zu words differ\n", hi_differ);
  CHECK(hi_differ == 0);
  CHECK(hi->scale() == 2);

  // And with more sub-samples across than down (widescreen): 6 x 4.
  VulkanBackend::Options wide_opts = hi_opts;
  wide_opts.horizontal = 1.5f;
  uint32_t wsx = 0, wsy = 0;
  VulkanBackend::samples(wide_opts, wsx, wsy);
  CHECK(wsx == 6 && wsy == 4);
  auto wide = VulkanBackend::create(wide_opts, &err);
  CHECK(wide != nullptr);
  if (!wide) return;
  auto wgs = std::make_unique<Gs>();
  wgs->set_backend(wide.get());
  rng = 0x9E3779B97F4A7C15ull;
  ref = std::make_unique<Gs>();
  std::swap(dut, wgs);
  run_scene();
  dut->sync();
  const uint32_t* e = reinterpret_cast<const uint32_t*>(dut->mem().data());
  size_t wide_differ = 0;
  for (size_t i = 0; i < total; ++i) wide_differ += e[i] != d[i];
  std::printf("  GPU at 6 x 4 sub-samples vs scale 1: %zu words differ\n", wide_differ);
  CHECK(wide_differ == 0);
  CHECK(wide->scale() == 2);
  wide_opts.scale = 4;  // 8 down: no more than 64 a pixel
  VulkanBackend::samples(wide_opts, wsx, wsy);
  CHECK(wsx == 8 && wsy == 8);
  wide_opts.scale = 1, wide_opts.aa = 1, wide_opts.horizontal = 4.0f / 3.0f;  // rounds to 1 x 1
  VulkanBackend::samples(wide_opts, wsx, wsy);
  CHECK(wsx == 1 && wsy == 1);
}

// Merging a layer from the high-level renderer: software reference, the GPU
// at scale 1, and the GPU at scale 2 with AA (whose local memory keeps the
// centre sub-sample, the one the reference samples) must agree.
static void test_gs_inject() {
  using namespace ballas::gs;
  constexpr uint32_t W = 64, H = 32, N = 4;  // layer: 4 x 4 pixels per GS pixel
  std::vector<uint32_t> rgba(W * N * H * N), depth(rgba.size());
  for (uint32_t y = 0; y < H * N; ++y)
    for (uint32_t x = 0; x < W * N; ++x) {
      const size_t i = size_t(y) * W * N + x;
      rgba[i] = 0xFF000000u | (x << 8) | y;
      // Nothing drawn in every third cell; elsewhere a slope that passes the
      // depth already there (x * 1000) on part of the frame.
      depth[i] = (x / N + y / N) % 3 == 0 ? 0 : 20000 + y * 300;
    }
  const Layer layer{W * N, H * N, rgba.data(), depth.data()};
  auto setup = [&](Gs& gs, const Layer& merged) {
    gs.write(kFrame_1, 0 | (1ull << 16) | (uint64_t(kPsmCt32) << 24));
    gs.write(kZbuf_1, 1 | (uint64_t(kPsmZ24 & 0xF) << 24));
    gs.write(kScissor_1, uint64_t(W - 1) << 16 | uint64_t(H - 1) << 48);
    // Frame: grey. Depth: x * 1000.
    for (int buf = 0; buf < 2; ++buf) {
      gs.write(kBitbltbuf, (uint64_t(buf ? 32 : 0) << 32) | (1ull << 48) |
                               (uint64_t(buf ? kPsmZ32 : kPsmCt32) << 56));  // Z24's layout, 32 bits a pixel
      gs.write(kTrxpos, 0);
      gs.write(kTrxreg, W | (uint64_t(H) << 32));
      gs.write(kTrxdir, 0);
      for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; x += 2) {
          const uint32_t a = buf ? x * 1000 : 0x80404040u, b = buf ? (x + 1) * 1000 : 0x80404040u;
          gs.write(kHwreg, a | (uint64_t(b) << 32));
        }
    }
    gs.inject(0, merged);
    gs.sync();
  };
  Gs ref;
  setup(ref, layer);
  // Spot checks against the rule.
  const Memory& m = ref.peek_mem();
  const uint32_t lx = 11 * N + N / 2, ly = 20 * N + N / 2;  // pixel (11, 20): drawn, 44600 >= 11000
  CHECK(m.read(kPsmCt32, 0, 1, 11, 20) == ((rgba[ly * W * N + lx] & 0xFFFFFFu) | 0x80000000u));
  CHECK(m.read(kPsmZ24, 32, 1, 11, 20) == 20000 + ly * 300);
  CHECK(m.read(kPsmCt32, 0, 1, 50, 20) == 0x80404040u);  // fails the depth test
  CHECK(m.read(kPsmZ24, 32, 1, 50, 20) == 50000);
  CHECK(m.read(kPsmCt32, 0, 1, 1, 2) == 0x80404040u);    // nothing drawn there
  std::string err;
  // Scale 1, 2 with AA, and 2 with AA and 6 x 4 sub-samples (widescreen).
  for (unsigned scale : {1u, 2u, 3u}) {
    VulkanBackend::Options o;
    o.scale = std::min(scale, 2u);
    o.aa = scale >= 2 ? 2 : 1;
    o.horizontal = scale == 3 ? 1.5f : 1.0f;
    auto gpu = VulkanBackend::create(o, &err);
    if (!gpu) {
      std::printf("  (skipping GPU merge: %s)\n", err.c_str());
      return;
    }
    Gs dut;
    dut.set_backend(gpu.get());
    setup(dut, layer);
    size_t differ = 0;
    for (uint32_t y = 0; y < H; ++y)
      for (uint32_t x = 0; x < W; ++x)
        differ += m.read(kPsmCt32, 0, 1, x, y) != dut.peek_mem().read(kPsmCt32, 0, 1, x, y) ||
                  m.read(kPsmZ24, 32, 1, x, y) != dut.peek_mem().read(kPsmZ24, 32, 1, x, y);
    std::printf("  merge on the GPU (case %u): %zu pixels differ from the reference\n", scale, differ);
    CHECK(differ == 0);
  }

  // The same layer left on the GPU by another renderer on a shared device.
  auto dev = ballas::gpu::VulkanDevice::create(&err);
  if (!dev) return;
  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bci.size = rgba.size() * 8;
  bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  VkBuffer buf = VK_NULL_HANDLE;
  CHECK(vkCreateBuffer(dev->device(), &bci, nullptr, &buf) == VK_SUCCESS);
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(dev->device(), buf, &req);
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = dev->memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  VkDeviceMemory mem = VK_NULL_HANDLE;
  CHECK(vkAllocateMemory(dev->device(), &mai, nullptr, &mem) == VK_SUCCESS);
  vkBindBufferMemory(dev->device(), buf, mem, 0);
  void* p = nullptr;
  vkMapMemory(dev->device(), mem, 0, VK_WHOLE_SIZE, 0, &p);
  std::memcpy(p, rgba.data(), rgba.size() * 4);
  std::memcpy(static_cast<uint8_t*>(p) + rgba.size() * 4, depth.data(), depth.size() * 4);
  {
    VulkanBackend::Options o;
    o.scale = 2;
    o.aa = 2;
    o.device = dev;
    auto gpu = VulkanBackend::create(o, &err);
    CHECK(gpu != nullptr);
    if (gpu) {
      Gs dut;
      dut.set_backend(gpu.get());
      Layer on_device;
      on_device.width = layer.width;
      on_device.height = layer.height;
      on_device.device_buffer = uint64_t(buf);
      setup(dut, on_device);
      size_t differ = 0;
      for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x)
          differ += m.read(kPsmCt32, 0, 1, x, y) != dut.peek_mem().read(kPsmCt32, 0, 1, x, y) ||
                    m.read(kPsmZ24, 32, 1, x, y) != dut.peek_mem().read(kPsmZ24, 32, 1, x, y);
      std::printf("  merge from a device buffer: %zu pixels differ from the reference\n", differ);
      CHECK(differ == 0);
    }
  }
  vkDestroyBuffer(dev->device(), buf, nullptr);
  vkFreeMemory(dev->device(), mem, nullptr);
}

static void test_memory_mirrors() {
  using ballas::mem::phys_addr;
  CHECK(phys_addr(0x0066D6C0) == 0x0066D6C0);
  CHECK(phys_addr(0x2066D6C0) == 0x0066D6C0);  // uncached
  CHECK(phys_addr(0x3066D6C0) == 0x0066D6C0);  // uncached accelerated
  CHECK(phys_addr(0x8066D6C0) == 0x0066D6C0);  // kseg0
  CHECK(phys_addr(0xA066D6C0) == 0x0066D6C0);  // kseg1
  CHECK(phys_addr(0x12001000) == 0x12001000);  // GS registers stay MMIO
}

// The fast VU interpreter must match the reference on random microprograms.
static void test_vu_fast_matches_reference() {
  std::mt19937 rng(1234);
  auto rnd = [&](uint32_t n) { return uint32_t(rng() % n); };
  const uint32_t kExt[] = {0x30, 0x31, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3C, 0x3D, 0x3E, 0x3F, 0x40,
                           0x41, 0x42, 0x43, 0x64, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x78, 0x79, 0x7A,
                           0x7C, 0x7D, 0x7E, 0x68, 0x69, 0x7B};
  auto random_upper = [&]() {
    for (;;) {
      uint32_t w = rng() & 0x01FFFFFFu;
      if ((w & 0x3F) >= 0x30 && (w & 0x3F) < 0x3C) continue;  // lower-only macro forms
      if ((w & 0x3F) >= 0x3C && (((w & 3) | ((w >> 4) & 0x7C)) >= 0x30)) continue;
      const auto in = ballas::r5900::decode(0x4A000000u | w, 0);
      if (in.op == ballas::r5900::Op::INVALID) continue;
      if (rnd(8) == 0) w = 0x2FF;  // NOP
      if (rnd(6) == 0) w |= 0x80000000u;  // I bit
      return w;
    }
  };
  auto random_lower = [&]() -> uint32_t {
    const uint32_t dest = rnd(16) << 21, t = rnd(32) << 16, f = rnd(32) << 11;
    switch (rnd(9)) {
      case 0: return 0x8000033Cu;
      case 1: { const uint32_t ops[] = {0x00, 0x01, 0x04, 0x05}; return (ops[rnd(4)] << 25) | dest | t | f | rnd(2048); }
      case 2: return ((0x08 + rnd(2)) << 25) | t | f | rnd(1u << 15);  // IADDIU/ISUBIU (bits overlap: fine)
      case 3: { const uint32_t ops[] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x1A, 0x1B, 0x1C};
                return (ops[rnd(12)] << 25) | (rng() & 0x01FFFFFFu); }
      case 4: { const uint32_t fn[] = {0x30, 0x31, 0x32, 0x34, 0x35};
                return 0x80000000u | t | f | (rnd(16) << 6) | fn[rnd(5)]; }
      default: {
        const uint32_t ext = kExt[rnd(sizeof kExt / 4)];
        return 0x80000000u | dest | t | f | ((ext >> 2) << 6) | 0x3C | (ext & 3);
      }
    }
  };
  int mismatches = 0;
  for (int prog = 0; prog < 300 && mismatches < 5; ++prog) {
    static uint8_t micro[16384], mem_a[16384], mem_b[16384];
    const int n = 4 + int(rnd(60));
    for (int i = 0; i < n; ++i) {
      uint32_t up = random_upper();
      if (i == n - 1) up |= 0x40000000u;  // E
      const uint32_t lo = (up & 0x80000000u) ? std::bit_cast<uint32_t>(float(int(rnd(200)) - 100) / 8) : random_lower();
      std::memcpy(micro + i * 8, &lo, 4);
      std::memcpy(micro + i * 8 + 4, &up, 4);
    }
    const uint32_t nop[2] = {0x8000033Cu, 0x2FF};
    std::memcpy(micro + n * 8, nop, 8);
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
    // Twice through the fast path, so the second run uses cached decodes.
    for (int pass = 0; pass < 2; ++pass) {
      uint32_t ea = 0, eb = 0;
      const uint64_t pa = ballas::vu::vu_run_reference(*a, ua, 0, &ea);
      const uint64_t pb = ballas::vu::vu_run(*b, ub, 0, &eb);
      bool same = pa == pb && ea == eb && std::memcmp(a->vf, b->vf, sizeof a->vf) == 0 &&
                  std::memcmp(a->vi, b->vi, sizeof a->vi) == 0 && std::memcmp(&a->vacc, &b->vacc, 16) == 0 &&
                  std::bit_cast<uint32_t>(a->vq) == std::bit_cast<uint32_t>(b->vq) &&
                  std::bit_cast<uint32_t>(a->vp) == std::bit_cast<uint32_t>(b->vp) &&
                  std::bit_cast<uint32_t>(a->vi_reg) == std::bit_cast<uint32_t>(b->vi_reg) && a->vmac == b->vmac &&
                  a->vstatus == b->vstatus && a->vclip == b->vclip && a->vr == b->vr &&
                  std::memcmp(mem_a, mem_b, sizeof mem_a) == 0;
      if (!same) {
        std::printf("  vu program %d pass %d differs (%d pairs)\n", prog, pass, n);
        ++mismatches;
        break;
      }
    }
  }
  CHECK(mismatches == 0);
}

// The four-lane forms of the COP2 arithmetic against the per-lane rules
// (fin/fout around every step), on edge values: zeros, denormals, infinities,
// NaNs, FLT_MAX and random bits.
static void test_vu_simd_matches_scalar() {
  using namespace ballas::sem;
  std::mt19937 rng(77);
  const uint32_t kEdge[] = {0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x7F800000u, 0xFF800000u,
                            0x7FC00000u, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x3F800000u, 0xBF800000u, 0x00800000u,
                            0x7F000000u, 0xFF000000u, 0x01000000u};
  auto value = [&]() { return (rng() & 1) ? kEdge[rng() % (sizeof kEdge / 4)] : uint32_t(rng()); };
  enum Kind { Add, Sub, Mul, Max, Min };
  enum Src { Vec, Bc, Q, I };
  struct Op {
    uint32_t w;  // without dest/ft/fs/fd
    Kind kind;
    Src src;
    bool acc;
    int mac;  // 0: none, 1: add, -1: sub
  };
  std::vector<Op> ops;
  auto upper = [](uint32_t funct) { return funct; };
  auto special = [](uint32_t op) { return ((op >> 2) << 6) | 0x3C | (op & 3); };
  for (uint32_t bc = 0; bc < 4; ++bc) {
    ops.push_back({upper(0x00 + bc), Add, Bc, false, 0});
    ops.push_back({upper(0x04 + bc), Sub, Bc, false, 0});
    ops.push_back({upper(0x08 + bc), Mul, Bc, false, 1});
    ops.push_back({upper(0x0C + bc), Mul, Bc, false, -1});
    ops.push_back({upper(0x10 + bc), Max, Bc, false, 0});
    ops.push_back({upper(0x14 + bc), Min, Bc, false, 0});
    ops.push_back({upper(0x18 + bc), Mul, Bc, false, 0});
    ops.push_back({special(0x00 + bc), Add, Bc, true, 0});
    ops.push_back({special(0x04 + bc), Sub, Bc, true, 0});
    ops.push_back({special(0x08 + bc), Mul, Bc, true, 1});
    ops.push_back({special(0x0C + bc), Mul, Bc, true, -1});
    ops.push_back({special(0x18 + bc), Mul, Bc, true, 0});
  }
  const Op rest[] = {
      {upper(0x1C), Mul, Q, false, 0},  {upper(0x1D), Max, I, false, 0},  {upper(0x1E), Mul, I, false, 0},
      {upper(0x1F), Min, I, false, 0},  {upper(0x20), Add, Q, false, 0},  {upper(0x21), Mul, Q, false, 1},
      {upper(0x22), Add, I, false, 0},  {upper(0x23), Mul, I, false, 1},  {upper(0x24), Sub, Q, false, 0},
      {upper(0x25), Mul, Q, false, -1}, {upper(0x26), Sub, I, false, 0},  {upper(0x27), Mul, I, false, -1},
      {upper(0x28), Add, Vec, false, 0}, {upper(0x29), Mul, Vec, false, 1}, {upper(0x2A), Mul, Vec, false, 0},
      {upper(0x2B), Max, Vec, false, 0}, {upper(0x2C), Sub, Vec, false, 0}, {upper(0x2D), Mul, Vec, false, -1},
      {upper(0x2F), Min, Vec, false, 0}, {special(0x1C), Mul, Q, true, 0}, {special(0x1E), Mul, I, true, 0},
      {special(0x20), Add, Q, true, 0}, {special(0x21), Mul, Q, true, 1}, {special(0x22), Add, I, true, 0},
      {special(0x23), Mul, I, true, 1}, {special(0x24), Sub, Q, true, 0}, {special(0x25), Mul, Q, true, -1},
      {special(0x26), Sub, I, true, 0}, {special(0x27), Mul, I, true, -1}, {special(0x28), Add, Vec, true, 0},
      {special(0x29), Mul, Vec, true, 1}, {special(0x2A), Mul, Vec, true, 0}, {special(0x2C), Sub, Vec, true, 0},
      {special(0x2D), Mul, Vec, true, -1}};
  for (const Op& o : rest) ops.push_back(o);

  auto c = std::make_unique<Context>();
  Context ref;
  int bad = 0;
  for (int iter = 0; iter < 20000; ++iter) {
    const Op& o = ops[rng() % ops.size()];
    const uint32_t dest = rng() & 15, ft = rng() & 31, fs = rng() & 31, fd = rng() & 31;
    const uint32_t w = 0x4A000000u | (dest << 21) | (ft << 16) | (fs << 11) | (o.acc ? 0 : fd << 6) | o.w;
    for (int r = 1; r < 32; ++r)
      for (int l = 0; l < 4; ++l) c->vf[r].uw[l] = value();
    for (int l = 0; l < 4; ++l) c->vacc.uw[l] = value();
    c->vq = std::bit_cast<float>(value());
    c->vi_reg = std::bit_cast<float>(value());
    std::memcpy(ref.vf, c->vf, sizeof ref.vf);
    ref.vacc = c->vacc;
    const auto in = ballas::r5900::decode(w, 0);
    CHECK(in.op != ballas::r5900::Op::INVALID);
    execute(*c, in.op, w, 0);

    // The per-lane rules.
    const Reg128 s = ref.vf[fs], t = ref.vf[ft], acc = ref.vacc;
    Reg128& dst = o.acc ? ref.vacc : ref.vf[fd];
    if (o.acc || fd != 0) {
      for (int i = 0; i < 4; ++i) {
        if (!lane_on(dest, i)) continue;
        const float a = vin(s, i);
        float b = 0;
        switch (o.src) {
          case Vec: b = vin(t, i); break;
          case Bc: b = vin(t, int(w & 3)); break;
          case Q: b = c->vq; break;
          case I: b = c->vi_reg; break;
        }
        uint32_t r = 0;
        if (o.mac) {
          r = fout(fin(acc.uw[i]) + float(o.mac) * fin(fout(a * b)));
        } else {
          switch (o.kind) {
            case Add: r = fout(a + b); break;
            case Sub: r = fout(a - b); break;
            case Mul: r = fout(fin(fout(a * b))); break;
            case Max: case Min: {
              // Bit patterns compared as sign-magnitude integers, passed through.
              uint32_t bb = 0;
              switch (o.src) {
                case Vec: bb = t.uw[i]; break;
                case Bc: bb = t.uw[w & 3]; break;
                case Q: bb = std::bit_cast<uint32_t>(c->vq); break;
                case I: bb = std::bit_cast<uint32_t>(c->vi_reg); break;
              }
              const uint32_t aa = s.uw[i];
              auto key = [](uint32_t u) { return int32_t(u & 0x80000000u ? u ^ 0x7FFFFFFFu : u); };
              const bool a_wins = o.kind == Max ? key(aa) > key(bb) : key(aa) < key(bb);
              r = a_wins ? aa : bb;
              break;
            }
          }
        }
        dst.uw[i] = r;
      }
    }
    if (std::memcmp(ref.vf, c->vf, sizeof ref.vf) != 0 || std::memcmp(&ref.vacc, &c->vacc, 16) != 0) {
      if (++bad <= 5) std::printf("  vu simd mismatch: %08x\n", w);
    }
  }
  CHECK(bad == 0);
}

static void test_vu0_micro() {
  auto ctx = std::make_unique<Context>();
  Context& c = *ctx;
  ballas::vu::Vif::Config cfg;
  cfg.unit = 0;
  cfg.data = c.vu0_mem;
  cfg.data_size = sizeof c.vu0_mem;
  cfg.micro = c.vu0_micro;
  cfg.micro_size = sizeof c.vu0_micro;
  cfg.run = [&c](uint32_t start) { ballas::vu::vu0_run(c, start); };
  ballas::vu::Vif vif(cfg);
  // Upload with MPG at pair 2: a branch over a pair, a delay slot, then E.
  const uint32_t lower_nop = 0x8000033C, upper_nop = 0x000002FF;
  const uint32_t vadd = 0x01E00000 | (2u << 16) | (1u << 11) | (3u << 6) | 0x28;  // ADD.xyzw vf3, vf1, vf2
  const uint32_t prog[] = {
      0x10000000 | (1u << 16) | 5, vadd,              // IADDIU vi1, vi0, 5 | ADD vf3
      0x40000000 | 2, upper_nop,                      // B +2: target is pc + 8 + 2*8 (skips a pair)
      0x10000000 | (2u << 16) | 7, upper_nop,         // delay slot: IADDIU vi2, vi0, 7
      0x10000000 | (3u << 16) | 9, upper_nop,         // skipped
      0x02000000 | 0x01E00000 | (3u << 11) | (1u << 16) | 0, upper_nop | 0x40000000,  // SQ vf3, 0(vi1) | E
      lower_nop, upper_nop,                           // runs after E
  };
  vif.write_word(0x4A000000 | (6u << 16) | 2);  // MPG 6 pairs at pair 2
  for (uint32_t w : prog) vif.write_word(w);
  // UNPACK V4-32 one quadword to address 0, used as vf1 input by hand below.
  c.vf[1].f[0] = 1; c.vf[1].f[1] = 2; c.vf[1].f[2] = 3; c.vf[1].f[3] = 4;
  c.vf[2].f[0] = 10; c.vf[2].f[1] = 20; c.vf[2].f[2] = 30; c.vf[2].f[3] = 40;
  vif.write_word(0x14000002);  // MSCAL pair 2
  CHECK(c.vi[1] == 5);
  CHECK(c.vi[2] == 7);
  CHECK(c.vi[3] == 0);
  float out[4];
  std::memcpy(out, c.vu0_mem + 5 * 16, 16);
  CHECK(out[0] == 11 && out[1] == 22 && out[2] == 33 && out[3] == 44);
  CHECK((c.vmac & 0xF0u) == 0);  // no negative lanes
  // UNPACK V4-16 signed into address 1.
  vif.write_word(0x01000101);                  // STCYCL cl=1 wl=1
  vif.write_word(0x6D000000 | (1u << 16) | 1);  // UNPACK V4-16, num 1, addr 1
  vif.write_word(0xFFFE0001);
  vif.write_word(0x00030002);
  int32_t q[4];
  std::memcpy(q, c.vu0_mem + 16, 16);
  CHECK(q[0] == 1 && q[1] == -2 && q[2] == 2 && q[3] == 3);

  // An upper instruction aimed at vf0 stores nothing but sets the flags from
  // its result (games cull back faces this way): SUB.z vf0, vf0, vf1.
  const uint32_t sub_vf0 = (2u << 21) | (1u << 16) | (0u << 11) | (0u << 6) | 0x2C;
  const uint32_t prog2[] = {lower_nop, sub_vf0, lower_nop, upper_nop | 0x40000000, lower_nop, upper_nop};
  std::memcpy(c.vu0_micro, prog2, sizeof prog2);
  c.vf[1].f[2] = 3;
  c.vf[2].f[0] = 10;
  c.vmac = 0;
  ballas::vu::vu0_run(c, 0);
  CHECK((c.vmac & 0xF0u) == 0x20u);  // z negative: 0 - 3
  CHECK(c.vf[0].f[2] == 0 && c.vf[0].f[3] == 1);
  CHECK(c.vf[2].f[0] == 10);  // the scratch register is put back
}

// Random VIF streams (STCYCL, STMOD, STMASK, STROW, STCOL, UNPACK of every
// format) against a plain model of UNPACK, fed one word at a time and in
// random chunks.
namespace vif_ref {
struct State {
  uint32_t cl = 1, wl = 1, mode = 0, mask = 0, row[4] = {}, col[4] = {};
  uint8_t mem[4096] = {};
};
void unpack(State& st, uint32_t code, const std::vector<uint32_t>& data) {
  const uint32_t vl = (code >> 24) & 3, vn = (code >> 26) & 3;
  const bool masked = (code >> 28) & 1, usn = (code >> 14) & 1;
  const uint32_t addr = code & 0x3FF, num = ((code >> 16) & 0xFF) ? (code >> 16) & 0xFF : 256;
  size_t bitpos = 0;
  auto take = [&](uint32_t n) {
    uint32_t v = 0;
    for (uint32_t i = 0; i < n; ++i, ++bitpos) {
      const uint32_t word = bitpos / 32 < data.size() ? data[bitpos / 32] : 0;
      v |= ((word >> (bitpos % 32)) & 1u) << i;
    }
    return v;
  };
  for (uint32_t n = 0; n < num; ++n) {
    const uint32_t cycle = st.wl ? n % st.wl : 0;
    uint32_t qaddr = addr + n;
    bool has_data = true;
    if (st.wl <= st.cl)
      qaddr = addr + (st.wl ? (n / st.wl) * st.cl : 0) + cycle;
    else
      has_data = cycle < st.cl;
    uint32_t in[4] = {};
    if (has_data) {
      if (vl == 3) {
        const uint32_t v = take(16);
        in[0] = (v & 0x1F) << 3, in[1] = ((v >> 5) & 0x1F) << 3, in[2] = ((v >> 10) & 0x1F) << 3;
        in[3] = ((v >> 15) & 1) << 7;
      } else {
        const uint32_t width = 32u >> vl;
        for (uint32_t i = 0; i <= vn; ++i) {
          uint32_t v = take(width);
          if (!usn && width < 32) v = (v ^ (1u << (width - 1))) - (1u << (width - 1));
          in[i] = v;
        }
        if (vn == 0) in[1] = in[2] = in[3] = in[0];
      }
    }
    uint8_t* p = st.mem + ((qaddr * 16) & 4095);
    uint32_t out[4];
    std::memcpy(out, p, 16);
    for (uint32_t i = 0; i < 4; ++i) {
      if (has_data && vl != 3 && vn > 0 && i > vn) continue;
      uint32_t m = masked ? (st.mask >> (std::min(cycle, 3u) * 8 + i * 2)) & 3 : 0;
      if (!has_data && m == 0) m = 1;
      if (m == 0) {
        uint32_t v = in[i];
        if (st.mode == 1) {
          v += st.row[i];
        } else if (st.mode == 2) {
          v += st.row[i];
          st.row[i] = v;
        }
        out[i] = v;
      } else if (m == 1) {
        out[i] = st.row[i];
      } else if (m == 2) {
        out[i] = st.col[std::min(cycle, 3u)];
      }
    }
    std::memcpy(p, out, 16);
  }
}
}  // namespace vif_ref

// High-level renderer data bridge: native geometry and raster decoding on
// synthetic guest memory.
namespace hlr_test {

struct Ram {
  std::vector<uint8_t> bytes = std::vector<uint8_t>(0x10000);
  void w32(uint32_t a, uint32_t v) { std::memcpy(&bytes[a], &v, 4); }
  void w16(uint32_t a, uint16_t v) { std::memcpy(&bytes[a], &v, 2); }
  void w64(uint32_t a, uint64_t v) { std::memcpy(&bytes[a], &v, 8); }
  hlr::Guest guest() const { return hlr::Guest(bytes.data(), uint32_t(bytes.size())); }
};

// A DMA tag at `t` with two VIF codes in its upper half.
void tag(Ram& r, uint32_t t, uint32_t id, uint32_t qwc, uint32_t addr, uint32_t vif0, uint32_t vif1) {
  r.w32(t, (id << 28) | qwc);
  r.w32(t + 4, addr);
  r.w32(t + 8, vif0);
  r.w32(t + 12, vif1);
}

void test_geometry() {
  Ram r;
  // Four vertices of one batch: positions (V4-16, slot 0), UVs (V2-16,
  // slot 1), day/night colours (V4-16 unsigned, slot 2). Vertex 2 has ADC.
  const int16_t pos[4][4] = {{128, 0, 0, 0}, {0, 256, 0, 0}, {-128, 0, 64, int16_t(0x8000)}, {0, 0, 128, 0}};
  for (int i = 0; i < 4; ++i)
    for (int k = 0; k < 4; ++k) r.w16(0x2000 + 8 * i + 2 * k, uint16_t(pos[i][k]));
  for (int i = 0; i < 4; ++i) {
    r.w16(0x2100 + 4 * i, uint16_t(4096 * i / 4));
    r.w16(0x2102 + 4 * i, uint16_t(-2048));
  }
  for (int i = 0; i < 4; ++i)
    for (int k = 0; k < 4; ++k) r.w16(0x2200 + 8 * i + 2 * k, uint16_t(0x1080 + i * 0x0101 + k));
  const uint32_t stcycl = 0x01000103;
  tag(r, 0x1000, 3, 2, 0x2000, stcycl, 0x6D000000 | (4 << 16) | 0x8000 | 0);  // ref, UNPACK V4-16 to 0
  tag(r, 0x1010, 3, 1, 0x2100, stcycl, 0x65000000 | (4 << 16) | 0x8000 | 1);  // ref, UNPACK V2-16 to 1
  tag(r, 0x1020, 3, 2, 0x2200, stcycl, 0x6D000000 | (4 << 16) | 0xC000 | 2);  // ref, UNPACK V4-16 usn to 2
  tag(r, 0x1030, 6, 0, 0, 0x04000004, 0x15000000);                         // ret: ITOP 4, MSCALF
  hlr::Mesh m;
  std::string err;
  CHECK(hlr::decode_mesh_template(r.guest(), 0x1000, hlr::kScaleWorld, m, err));
  CHECK(err.empty());
  CHECK(m.vertices.size() == 4 && m.batches == 1);
  CHECK(m.attrs == (hlr::kAttrUv | hlr::kAttrColour | hlr::kAttrNightColour));
  CHECK(m.vertices.size() == 4 && m.vertices[1].pos[1] == 2.0f && m.vertices[2].pos[0] == -1.0f &&
        m.vertices[3].pos[2] == 1.0f);
  CHECK(m.vertices.size() == 4 && m.vertices[2].uv[0] == 0.5f && m.vertices[2].uv[1] == -0.5f);
  CHECK(m.vertices.size() == 4 && m.vertices[1].colour[0] == 0x81 && m.vertices[1].night[0] == 0x11 &&
        m.vertices[1].colour[3] == 0x84);
  // Vertex 2 closes no triangle; vertex 3 closes one, wound as odd.
  CHECK(m.indices == std::vector<uint32_t>({2, 1, 3}));

  // A tag the template should not hold fails cleanly.
  tag(r, 0x1030, 5, 0, 0x1000, 0, 0);  // call
  hlr::Mesh bad;
  CHECK(!hlr::decode_mesh_template(r.guest(), 0x1000, hlr::kScaleWorld, bad, err) && !err.empty());
}

// GIF A+D packet with the given register writes, at `a`; returns its size.
uint32_t ad_packet(Ram& r, uint32_t a, std::initializer_list<std::pair<uint8_t, uint64_t>> regs) {
  r.w64(a, uint64_t(regs.size()) | (1ull << 60));
  r.w64(a + 8, 0xE);
  uint32_t p = a + 16;
  for (const auto& [reg, v] : regs) {
    r.w64(p, v);
    r.w64(p + 8, reg);
    p += 16;
  }
  return p - a;
}

// One upload (cnt with BITBLTBUF, ref with the transfer) at tag address t.
uint32_t upload(Ram& r, uint32_t t, uint32_t ref_data, uint32_t dbp, uint32_t dbw,
                uint32_t dpsm, uint32_t w, uint32_t h, const std::vector<uint32_t>& pixels) {
  // cnt: its data follows the tag.
  const uint32_t n0 = ad_packet(r, t + 16, {{0x50, (uint64_t(dbp) << 32) | (uint64_t(dbw) << 48) |
                                                        (uint64_t(dpsm) << 56)}}) / 16;
  tag(r, t, 1, n0, 0, 0, 0x50000000 | n0);
  // ref: TRXPOS/TRXREG/TRXDIR, then the IMAGE data.
  uint32_t p = ref_data + ad_packet(r, ref_data, {{0x51, 0}, {0x52, w | (uint64_t(h) << 32)}, {0x53, 0}});
  const uint32_t qw = uint32_t((pixels.size() * 4 + 15) / 16);
  r.w64(p, qw | (2ull << 58));
  r.w64(p + 8, 0);
  for (size_t i = 0; i < pixels.size(); ++i) r.w32(p + 16 + 4 * uint32_t(i), pixels[i]);
  const uint32_t n1 = (p + 16 + qw * 16 - ref_data) / 16;
  tag(r, t + 16 + n0 * 16, 3, n1, ref_data, 0, 0x50000000 | n1);
  return t + 16 + n0 * 16 + 16;  // next tag
}

void test_texture() {
  using namespace ballas::gs;
  hlr::TextureDecoder dec;
  std::string err;
  {
    // 4x2 CT32 texture; TEX0 says the cache put it at block 0x100 (ignored).
    Ram r;
    const std::vector<uint32_t> px = {0x80FF0000, 0x4000FF00, 0x000000FF, 0x80123456,
                                      0x10101010, 0x20202020, 0x30303030, 0x7F404040};
    r.w32(0x3000, 1);
    upload(r, 0x3010, 0x4000, 0, 1, kPsmCt32, 4, 2, px);
    const uint64_t tex0 = 0x100 | (1ull << 14) | (uint64_t(kPsmCt32) << 20) | (2ull << 26) | (1ull << 30);
    hlr::Image img;
    CHECK(dec.decode(r.guest(), 0x3000, tex0, 0, 4, 2, img, err));
    CHECK(img.width == 4 && img.height == 2 && img.rgba.size() == 8);
    CHECK(img.rgba.size() == 8 && img.rgba[0] == 0xFFFF0000 && img.rgba[1] == 0x8000FF00 &&
          img.rgba[3] == 0xFF123456 && img.rgba[7] == 0xFE404040);
  }
  {
    // 8x4 T4 texture with a CT32 palette (CSM1) two uploads later, as the
    // game's rasters are laid out: pixels at block 0, palette at 0x20.
    Ram r;
    std::vector<uint32_t> nib(4);  // 32 pixels, index = x + y (mod 16)
    for (uint32_t y = 0; y < 4; ++y)
      for (uint32_t x = 0; x < 8; ++x) nib[y] |= ((x + y) & 15) << (4 * x);
    std::vector<uint32_t> pal(16);
    for (uint32_t i = 0; i < 16; ++i) pal[i] = 0x80000000u | (i * 0x10);
    r.w32(0x3000, 2);
    const uint32_t t2 = upload(r, 0x3010, 0x4000, 0, 1, kPsmT4, 8, 4, nib);
    upload(r, t2, 0x5000, 0x20, 1, kPsmCt32, 8, 2, pal);
    // TEX0 still holds the addresses of an older placement in the cache:
    // only the palette offset says where the palette is.
    const uint64_t tex0 = 0x2EC0 | (1ull << 14) | (uint64_t(kPsmT4) << 20) | (3ull << 26) | (2ull << 30) |
                          (uint64_t(0x1000) << 37);
    hlr::Image img;
    CHECK(dec.decode(r.guest(), 0x3000, tex0, 0x20, 8, 4, img, err));
    bool same = img.rgba.size() == 32;
    for (uint32_t y = 0; same && y < 4; ++y)
      for (uint32_t x = 0; x < 8; ++x) same &= img.rgba[y * 8 + x] == (0xFF000000u | (((x + y) & 15) * 0x10));
    CHECK(same);
  }
}


void test_collector() {
  // A frame with one atomic and the game's camera, in a synthetic RDRAM.
  Ram r;
  r.bytes.resize(8u << 20);
  namespace sa = game::sa;
  const uint32_t atomic = 0x1000, frame = 0x1100, camera = 0x1200, cam_frame = 0x1300;
  r.w32(atomic, 1);
  r.w32(atomic + sa::off::kAtomicFrame, frame);
  r.w32(atomic + sa::off::kAtomicSync, sa::fn::kAtomicSyncFrame);
  r.w32(atomic + sa::off::kAtomicGeometry, 0x4000);
  r.w32(atomic + sa::off::kAtomicPipeline, sa::pipe::kBuilding);
  const float pos[3] = {10, 20, 30};
  for (int k = 0; k < 3; ++k) std::memcpy(&r.bytes[frame + sa::off::kFrameLTM + 48 + 4 * k], &pos[k], 4);
  r.w32(sa::var::kSceneCamera, camera);
  r.w32(camera, 4);
  r.w32(camera + sa::off::kCameraFrame, cam_frame);
  const float vw = 0.7f, far = 450.0f;
  std::memcpy(&r.bytes[camera + sa::off::kCameraViewWindow], &vw, 4);
  std::memcpy(&r.bytes[camera + sa::off::kCameraFar], &far, 4);

  hlr::FrameCollector fc(r.guest());
  fc.atomic(atomic);  // before the first frame: ignored
  CHECK(fc.latest() == nullptr);
  fc.begin_frame();
  fc.atomic(atomic);
  fc.atomic(0x1004);  // not an atomic
  CHECK(fc.latest() == nullptr);
  fc.begin_frame();
  const hlr::Frame* f = fc.latest();
  CHECK(f && f->items.size() == 1 && f->has_camera);
  CHECK(f && f->items.size() == 1 && f->items[0].atomic.world[3][1] == 20.0f &&
        f->items[0].atomic.pipeline == sa::pipe::kBuilding);
  CHECK(f && f->camera.view_window[0] == 0.7f && f->camera.far_plane == 450.0f);
  CHECK(!fc.atomic(atomic));  // replace off: the game still draws it

  // Replace on: the game skips the atomics the high-level renderer draws
  // once it has instanced their geometry, and the world point is followed
  // from the scratchpad into main memory.
  fc.set_replace(true);
  CHECK(!fc.atomic(atomic));  // never drawn by the game: no instance data yet
  auto instance = [&](uint32_t geo, uint32_t header, uint32_t native) {
    r.w32(geo + sa::off::kGeometryFlags, 0x01000000);
    r.w32(geo + sa::off::kGeometryMeshHeader, header);
    r.w32(header + sa::off::kMeshHeaderCount, 1);
    r.w32(geo + sa::off::kGeometryNativeData, native);
    r.w32(native, 1);
    r.w32(native + 4, native + 0x100);
    r.w32(native + 0x100 + sa::off::kResEntryTemplate, 0x6000);
  };
  instance(0x4000, 0x4800, 0x5000);
  CHECK(fc.atomic(atomic));
  fc.world_marker(0x70002040);           // 0x40 into the second scratchpad half
  fc.scratch_copied(0x2000, 0x300000, 2);  // a copy that ends before it
  CHECK(fc.vif1_tag(0x300020) == nullptr);
  fc.scratch_copied(0x2000, 0x310000, 8);  // the copy that holds it
  CHECK(fc.vif1_tag(0x310030) == nullptr);  // a tag before the point
  fc.begin_frame();  // frame 2 completes; the GS reaches its world point during frame 3
  const hlr::Frame* reached = fc.vif1_tag(0x310050);
  CHECK(reached && reached->number == 2 && reached->items.size() == 3 && !reached->items[1].drawn && reached->items[2].drawn);
  CHECK(fc.vif1_tag(0x310050) == nullptr);  // once
  // The game keeps two packets. A frame still being built has not been
  // sent, even when the GS reads the packet at its point (the frame before
  // in the same memory); once its scene ends it can be. Two frames built
  // into the same packet before it is sent: the packet holds the newer.
  fc.world_marker(0x320000);  // frame 3
  CHECK(fc.vif1_tag(0x320000) == nullptr);
  fc.scene_end();
  const hlr::Frame* sent = fc.vif1_tag(0x320000);
  CHECK(sent && sent->number == 3);
  fc.begin_frame();
  fc.world_marker(0x330000);  // frame 4
  fc.scene_end();
  fc.begin_frame();
  fc.world_marker(0x330000);  // frame 5, same packet
  fc.scene_end();
  sent = fc.vif1_tag(0x330010);
  CHECK(sent && sent->number == 5);
  CHECK(fc.vif1_tag(0x330010) == nullptr);  // frame 4's marker went with it

  // Vehicle paint: marker colours become the table entries the vehicle's
  // four colour indices pick.
  const uint32_t gp = 0x2000;
  r.w32(gp + sa::var::kVehicleColoursGp, 3 | (5u << 8) | (0u << 16) | (1u << 24));
  r.w32(sa::var::kVehicleColourTable + 4 * 3, 0xFF1020C0u);
  r.w32(sa::var::kVehicleColourTable + 4 * 5, 0xFF336699u);
  r.w32(sa::var::kVehicleColourTable + 4 * 1, 0xFFFFFFFFu);
  std::vector<hlr::MaterialState> mats(4);
  mats[0].colour = 0xFF00FF3Cu;  // primary
  mats[1].colour = 0x80AF00FFu;  // secondary, half transparent
  mats[2].colour = 0xFF808080u;  // not a marker
  mats[3].colour = 0xFFFF00FFu;  // quaternary
  hlr::apply_vehicle_paint(r.guest(), gp, mats);
  CHECK(mats[0].colour == 0xFF1020C0u && mats[1].colour == 0x80336699u && mats[2].colour == 0xFF808080u &&
        mats[3].colour == 0xFFFFFFFFu);

  // Vehicle lights: materials with the lights texture turn white, and the
  // lights that are on take the lit texture and full brightness.
  {
    const uint32_t off_tex = 0x3000, on_tex = 0x3100, mat_a = 0x3200, mat_b = 0x3300;
    r.w32(off_tex + sa::off::kTextureRaster, 0x4000);
    r.w32(on_tex + sa::off::kTextureRaster, 0x4100);
    r.w32(gp + sa::var::kVehicleLightsOffGp, off_tex);
    r.w32(gp + sa::var::kVehicleLightsOnTextureGp, on_tex);
    r.w32(gp + sa::var::kVehicleLightsOnGp, 0x00000100u);  // front right on, front left off
    r.w32(mat_a + sa::off::kMaterialTexture, off_tex);
    r.w32(mat_b + sa::off::kMaterialTexture, off_tex);
    std::vector<hlr::MaterialState> lights(2);
    lights[0].material = mat_a, lights[0].colour = 0xFF00AFFFu, lights[0].raster = 0x4000;  // front left
    lights[1].material = mat_b, lights[1].colour = 0xFFC8FF00u, lights[1].raster = 0x4000;  // front right
    hlr::apply_vehicle_paint(r.guest(), gp, lights);
    CHECK(lights[0].colour == 0xFFFFFFFFu && lights[0].raster == 0x4000 && lights[0].ambient == 1.0f);
    CHECK(lights[1].colour == 0xFFFFFFFFu && lights[1].raster == 0x4100 &&
          lights[1].ambient == sa::var::kLitLightAmbient);
  }

  // Vehicle reflections: the environment map coefficient is scaled by the
  // shininess in the vehicle pipeline's plugin data, at the offset in
  // gp + kEnvMapPluginGp of each material.
  {
    const uint32_t vgp = 0xF000, mat = 0xE000, data = 0xE100;
    r.w32(vgp + sa::var::kEnvMapPluginGp, 0x48);
    r.w32(mat + 0x48, data);
    r.bytes[data + sa::off::kEnvMapShininess] = 51;
    std::vector<hlr::MaterialState> env(2);
    env[0].material = mat;
    env[0].env_raster = 0x1234;
    env[0].env_coefficient = 1.0f;
    env[1].material = mat;  // no environment map: left alone
    env[1].env_coefficient = 1.0f;
    hlr::apply_vehicle_env(r.guest(), vgp, env);
    CHECK(env[0].env_coefficient > 0.199f && env[0].env_coefficient < 0.201f && env[1].env_coefficient == 1.0f);
  }

  // Materials: colour, ambient coefficient and a MatFX environment map.
  {
    const uint32_t geo = 0xD000, header = 0xD100, m0 = 0xD200, m1 = 0xD300, fx = 0xD400, tex = 0xD500;
    r.w32(geo + sa::off::kGeometryMeshHeader, header);
    r.w32(header + sa::off::kMeshHeaderCount, 2);
    r.w32(header + sa::off::kMeshHeaderMeshes + sa::off::kMeshMaterial, m0);
    r.w32(header + sa::off::kMeshHeaderMeshes + sa::off::kMeshSize + sa::off::kMeshMaterial, m1);
    r.w32(m0 + sa::off::kMaterialColour, 0xFF102030u);
    float half = 0.5f, coef = 0.75f;
    uint32_t bits;
    std::memcpy(&bits, &half, 4);
    r.w32(m0 + sa::off::kMaterialAmbient, bits);
    r.w32(m0 + sa::off::kMaterialMatFX, fx);
    r.w32(fx + sa::off::kMatFXEnvTexture, tex);
    std::memcpy(&bits, &coef, 4);
    r.w32(fx + sa::off::kMatFXEnvCoefficient, bits);
    r.w32(fx + sa::off::kMatFXType, 2);
    r.w32(tex + sa::off::kTextureRaster, 0xD600);
    r.w32(m1 + sa::off::kMaterialColour, 0xFFFFFFFFu);
    std::vector<hlr::MaterialState> ms;
    hlr::read_materials(r.guest(), geo, ms);
    CHECK(ms.size() == 2 && ms[0].colour == 0xFF102030u && ms[0].ambient == 0.5f && ms[0].env_raster == 0xD600 &&
          ms[0].env_coefficient == 0.75f && ms[0].material == m0);
    CHECK(ms[1].env_raster == 0 && ms[1].env_coefficient == 0.0f && ms[1].ambient == 0.0f);
  }

  // A skinned atomic: each bone's matrix is its inverse bind matrix, then
  // its node's world matrix. Without its bones the game keeps drawing it.
  {
    const uint32_t ped = 0x8000, geo = 0x8100, skin = 0x8200, hier = 0x8300, inv = 0x8400, ltm = 0x8600;
    r.w32(ped, 1);
    r.w32(ped + sa::off::kAtomicFrame, frame);
    r.w32(ped + sa::off::kAtomicSync, sa::fn::kAtomicSyncFrame);
    r.w32(ped + sa::off::kAtomicGeometry, geo);
    r.w32(ped + sa::off::kAtomicPipeline, sa::pipe::kSkinPed);
    hlr::DrawItem item;
    CHECK(hlr::read_draw_item(r.guest(), ped, 0, item) && !item.drawn);
    r.w32(geo + sa::off::kGeometrySkin, skin);
    r.w32(skin + sa::off::kSkinNumBones, 2);
    r.w32(skin + sa::off::kSkinInverseBind, inv);
    r.w32(ped + sa::off::kAtomicHierarchy, hier);
    r.w32(hier + sa::off::kHierarchyNumNodes, 2);
    r.w32(hier + sa::off::kHierarchyMatrices, ltm);
    auto matrix = [&](uint32_t at, const float (&m)[4][3]) {
      for (int row = 0; row < 4; ++row)
        for (int c = 0; c < 3; ++c) std::memcpy(&r.bytes[at + 16 * row + 4 * c], &m[row][c], 4);
    };
    const float identity[4][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, 0}};
    const float unbind[4][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {-1, 0, 0}};
    const float posed[4][3] = {{0, 1, 0}, {-1, 0, 0}, {0, 0, 1}, {5, 0, 0}};  // a quarter turn about z, moved
    matrix(inv, identity);
    matrix(inv + 64, unbind);
    matrix(ltm, identity);
    matrix(ltm + 64, posed);
    CHECK(hlr::read_draw_item(r.guest(), ped, 0, item) && !item.drawn && item.bones.size() == 2);
    instance(geo, 0x8800, 0x8A00);
    CHECK(hlr::read_draw_item(r.guest(), ped, 0, item) && item.drawn && item.bones.size() == 2);
    const float p1[3] = {1, 0, 0}, p2[3] = {2, 0, 0};
    float q1[3] = {}, q2[3] = {};
    if (item.bones.size() == 2) {
      hlr::transform_point(item.bones[1], p1, q1);
      hlr::transform_point(item.bones[1], p2, q2);
    }
    CHECK(q1[0] == 5 && q1[1] == 0 && q2[0] == 5 && q2[1] == 1);
    // Lit with the game's current lights when its geometry asks for lighting.
    CHECK(!item.lighting.lit);
    const uint32_t amb = 0x9000, dir = 0x9100, dir_frame = 0x9200;
    r.w32(gp + sa::var::kAmbientLightGp, amb);
    r.w32(gp + sa::var::kDirectionalLightGp, dir);
    r.w32(amb, 0x00010203u);  // light, ambient, lights atomics
    r.w32(dir, 0x00010103u);  // light, directional, lights atomics
    r.w32(dir + sa::off::kLightFrame, dir_frame);
    const float grey = 0.25f, white = 1.0f, down = -1.0f;
    for (int k = 0; k < 3; ++k) {
      std::memcpy(&r.bytes[amb + sa::off::kLightColour + 4 * k], &grey, 4);
      std::memcpy(&r.bytes[dir + sa::off::kLightColour + 4 * k], &white, 4);
    }
    std::memcpy(&r.bytes[dir_frame + sa::off::kFrameLTM + 32 + 8], &down, 4);  // at = (0, 0, -1)
    // The light setup reads the modelling matrix.
    std::memcpy(&r.bytes[dir_frame + sa::off::kFrameModelling + 32 + 8], &down, 4);
    r.w32(geo + sa::off::kGeometryFlags, 0x01000020);
    CHECK(hlr::read_draw_item(r.guest(), ped, gp, item) && item.lighting.lit && item.lighting.ambient[1] == 0.25f &&
          item.lighting.count == 1 && item.lighting.directional[0].colour[2] == 1.0f &&
          item.lighting.directional[0].direction[2] == -1.0f);
    // Cutscenes add directional lights from a list (their count at gp +
    // 0xD4), lighting the actor whether or not they are flagged on.
    {
      const uint32_t extra = 0x9300, extra_frame = 0x9400;
      r.bytes.resize(sa::var::kExtraLights + 0x10);  // the list is at a fixed address
      r.w32(gp + sa::var::kExtraLightCountGp, 1);
      r.w32(sa::var::kExtraLights, extra);
      r.w32(extra, 0x00000103u);
      r.w32(extra + sa::off::kLightFrame, extra_frame);
      const float half = 0.5f, up = 1.0f;
      for (int k = 0; k < 3; ++k) std::memcpy(&r.bytes[extra + sa::off::kLightColour + 4 * k], &half, 4);
      std::memcpy(&r.bytes[extra_frame + sa::off::kFrameModelling + 32 + 8], &up, 4);
      CHECK(hlr::read_draw_item(r.guest(), ped, gp, item) && item.lighting.count == 2 &&
            item.lighting.directional[1].colour[0] == 0.5f && item.lighting.directional[1].direction[2] == 1.0f);
      r.w32(gp + sa::var::kExtraLightCountGp, 0);
    }
    // Other atomics use the world's lights that are on: here the same two,
    // and a third directional light that is off.
    const uint32_t world = 0x9400, off_light = 0x9300;
    r.w32(sa::var::kSceneWorld, world);
    const uint32_t head = world + sa::off::kWorldLights;
    r.w32(off_light, 0x00000103u);
    r.w32(head, amb + sa::off::kLightWorldLink);
    r.w32(amb + sa::off::kLightWorldLink, off_light + sa::off::kLightWorldLink);
    r.w32(off_light + sa::off::kLightWorldLink, dir + sa::off::kLightWorldLink);
    r.w32(dir + sa::off::kLightWorldLink, head);
    hlr::Lighting world_light;
    CHECK(hlr::read_world_lighting(r.guest(), world_light) && world_light.lit && world_light.count == 1 &&
          world_light.ambient[0] == 0.25f && world_light.directional[0].direction[2] == -1.0f);
    r.w32(skin + sa::off::kSkinNumBones, 3);  // more bones than the hierarchy has nodes
    CHECK(hlr::read_draw_item(r.guest(), ped, 0, item) && !item.drawn);
  }

  // The geometry fingerprint follows the instance data's DMA tags.
  tag(r, 0x6000, 3, 2, 0x7000, 0, 0);
  tag(r, 0x6010, 6, 0, 0, 0, 0);
  const uint64_t a = hlr::geometry_fingerprint(r.guest(), 0x4000);
  CHECK(a == hlr::geometry_fingerprint(r.guest(), 0x4000));
  tag(r, 0x6000, 3, 2, 0x7100, 0, 0);
  CHECK(a != hlr::geometry_fingerprint(r.guest(), 0x4000));
}

// Immediate-mode drawing: render states, Im3D vertices and primitives, and
// the game's primitive batch.
void test_immediate() {
  namespace off = game::sa::off;
  Ram r;
  auto wf = [&](uint32_t a, float f) {
    uint32_t b;
    std::memcpy(&b, &f, 4);
    r.w32(a, b);
  };
  hlr::RenderStates st;
  st.set(hlr::RenderStates::kRaster, 0x1234);
  st.set(hlr::RenderStates::kZWrite, 0);
  st.set(hlr::RenderStates::kSrcBlend, hlr::RenderStates::kBlendOne);
  st.set(hlr::RenderStates::kVertexAlpha, 1);
  st.set(hlr::RenderStates::kFog, 1);
  st.set(hlr::RenderStates::kFogColour, 0xFF102030u);
  st.set(99, 5);  // unknown: ignored
  CHECK(st.raster == 0x1234 && !st.zwrite && st.ztest && st.src_blend == hlr::RenderStates::kBlendOne &&
        st.vertex_alpha && st.fog && st.fog_colour == 0xFF102030u);

  // Two Im3D vertices moved by a matrix (scale 2, then +10 in x).
  const uint32_t verts = 0x1000, matrix = 0x1100, idx = 0x1200;
  for (uint32_t i = 0; i < 2; ++i) {
    const uint32_t v = verts + i * off::kIm3DVertexSize;
    wf(v, 1.0f + i);
    wf(v + 4, 2.0f);
    wf(v + 8, 3.0f);
    r.w32(v + off::kIm3DVertexColour, 0x80FF0000u + i);
    wf(v + off::kIm3DVertexU, 0.25f);
    wf(v + off::kIm3DVertexV, 0.75f);
  }
  wf(matrix + 0, 2);
  wf(matrix + 20, 2);
  wf(matrix + 40, 2);
  wf(matrix + 48, 10);
  std::vector<hlr::ImmediateVertex> iv;
  CHECK(hlr::read_im3d_vertices(r.guest(), verts, 2, matrix, iv));
  CHECK(iv.size() == 2 && iv[1].pos[0] == 14.0f && iv[1].pos[1] == 4.0f && iv[1].pos[2] == 6.0f &&
        iv[1].colour == 0x80FF0001u && iv[0].uv[0] == 0.25f && iv[0].uv[1] == 0.75f);
  r.w16(idx, 0);
  r.w16(idx + 2, 1);
  r.w16(idx + 4, 1);
  hlr::ImmediateBatch b;
  CHECK(hlr::read_im3d_primitive(r.guest(), 1, idx, 3, iv, b));  // a line list: the odd index is dropped
  CHECK(b.primitive == hlr::ImmediateBatch::kLines && b.indices.size() == 2 && b.indices[1] == 1);
  CHECK(!hlr::read_im3d_primitive(r.guest(), 5, idx, 3, iv, b));  // a fan: not handled
  r.w16(idx, 7);
  CHECK(!hlr::read_im3d_primitive(r.guest(), 1, idx, 2, iv, b));  // index out of range

  // The game's batch: one sprite facing the camera, unrotated.
  hlr::CameraInfo cam;
  cam.right[0] = -1;  // RenderWare's right points to the screen's left
  cam.up[2] = 1;
  cam.at[1] = 1;
  cam.view_window[0] = 0.5f;
  cam.view_window[1] = 0.5f;
  const uint32_t batch = 0x2000, e = batch + off::kBatchElements;
  r.w32(batch + off::kBatchCount, 1);
  r.bytes[batch + off::kBatchType] = 1;
  wf(e, 100);
  wf(e + 4, 200);
  wf(e + 8, 30);
  wf(e + 0x0C, 640);  // half width 640 * 0.5 / 320 = 1
  wf(e + 0x10, 896);  // half height 896 * 0.5 / 224 = 2
  r.w16(e + 0x14, 0);
  r.w16(e + 0x16, 0);
  r.w16(e + 0x18, 0x1000);
  r.w16(e + 0x1A, 0x800);
  r.w32(e + 0x1C, 0xFF102030u);
  wf(e + 0x20, 0);  // sin
  wf(e + 0x24, 1);  // cos
  CHECK(hlr::read_batch(r.guest(), batch, cam, b));
  CHECK(b.source == 1 && b.vertices.size() == 4 && b.indices.size() == 6);
  // The first corner is the top left: 1 to the screen's left, 2 up.
  CHECK(b.vertices[0].pos[0] == 99.0f && b.vertices[0].pos[1] == 200.0f && b.vertices[0].pos[2] == 32.0f &&
        b.vertices[0].uv[0] == 0.0f && b.vertices[0].uv[1] == 0.0f && b.vertices[2].pos[0] == 101.0f &&
        b.vertices[2].pos[2] == 28.0f && b.vertices[2].uv[0] == 1.0f && b.vertices[2].uv[1] == 0.5f &&
        b.vertices[0].colour == 0xFF102030u);

  // Triangles: three positions, UVs in 4.12, colours.
  r.bytes[batch + off::kBatchType] = 9;
  for (uint32_t k = 0; k < 3; ++k) {
    wf(e + 12 * k, float(k));
    wf(e + 12 * k + 4, 0);
    wf(e + 12 * k + 8, 0);
    r.w16(e + 0x24 + 4 * k, uint16_t(0x1000 * k));
    r.w16(e + 0x26 + 4 * k, uint16_t(int16_t(-0x800)));
    r.w32(e + 0x30 + 4 * k, 0x11223300u + k);
  }
  CHECK(hlr::read_batch(r.guest(), batch, cam, b));
  CHECK(b.source == 9 && b.vertices.size() == 3 && b.vertices[2].pos[0] == 2.0f && b.vertices[2].uv[0] == 2.0f &&
        b.vertices[1].uv[1] == -0.5f && b.vertices[2].colour == 0x11223302u);
  // RwIm3DRenderPrimitive's vertices in order: a strip keeps its winding.
  {
    std::vector<hlr::ImmediateVertex> v(5);
    hlr::ImmediateBatch l;
    CHECK(hlr::read_im3d_list(4, v, l) && l.primitive == hlr::ImmediateBatch::kTriangles &&
          l.indices == std::vector<uint32_t>({0, 1, 2, 1, 3, 2, 2, 3, 4}));
    CHECK(hlr::read_im3d_list(5, v, l) && l.indices == std::vector<uint32_t>({0, 1, 2, 0, 2, 3, 0, 3, 4}));
    CHECK(hlr::read_im3d_list(3, v, l) && l.indices.size() == 3);
    CHECK(!hlr::read_im3d_list(6, v, l));
    v.resize(2);
    CHECK(!hlr::read_im3d_list(3, v, l));
  }
  r.bytes[batch + off::kBatchType] = 3;  // not understood
  CHECK(!hlr::read_batch(r.guest(), batch, cam, b));
  r.bytes[batch + off::kBatchType] = 9;
  r.w32(batch + off::kBatchCount, 0);  // empty
  CHECK(!hlr::read_batch(r.guest(), batch, cam, b));

  // What the high-level renderer takes: all before the world point; after
  // it, Im3D and the game batch's sprites and triangles; nothing after the
  // frame function.
  hlr::ImmediateBatch t;
  t.phase = hlr::ImmediateBatch::kBackground;
  CHECK(hlr::immediate_taken(t));
  t.phase = hlr::ImmediateBatch::kWorld;
  CHECK(hlr::immediate_taken(t));
  t.source = 9;
  CHECK(hlr::immediate_taken(t));
  t.source = 3;
  CHECK(!hlr::immediate_taken(t));
  t.source = hlr::kWaterSource + 2;
  CHECK(hlr::immediate_taken(t));
  t.source = hlr::kWaterSource + 1;
  CHECK(!hlr::immediate_taken(t));
  t.phase = hlr::ImmediateBatch::kPost;
  t.source = 1;
  CHECK(!hlr::immediate_taken(t));

  // The water batch: quads of x, y, width, height, UVs, a colour and four
  // corner heights, two triangles each.
  const uint32_t water = 0xE000;
  const uint32_t q = water + off::kWaterBatchElements + off::kWaterQuadSize;  // the second quad
  r.w32(water + off::kWaterBatchType, 2);
  wf(q, 100);
  wf(q + 4, -200);
  wf(q + 8, 10);
  wf(q + 12, 20);
  wf(q + off::kWaterQuadUV, 0.5f);
  wf(q + off::kWaterQuadUV + 4, 1);
  wf(q + off::kWaterQuadUV + 8, 2);
  wf(q + off::kWaterQuadUV + 12, 4);
  r.w32(q + off::kWaterQuadColour, 0xDE616133u);
  for (uint32_t k = 0; k < 4; ++k) wf(q + off::kWaterQuadHeights + 4 * k, float(k));
  hlr::ImmediateBatch w;
  CHECK(hlr::read_water_batch(r.guest(), water, 2, w));
  CHECK(w.source == hlr::kWaterSource + 2 && w.vertices.size() == 8 && w.indices.size() == 12);
  // Corner 2 of the second quad is (x + w, y + h) at height 2.
  const hlr::ImmediateVertex& c = w.vertices[6];
  CHECK(c.pos[0] == 110.0f && c.pos[1] == -180.0f && c.pos[2] == 2.0f && c.uv[0] == 2.5f && c.uv[1] == 5.0f &&
        c.colour == 0xDE616133u);
  CHECK(w.indices[6] == 5 && w.indices[7] == 4 && w.indices[8] == 6 && w.indices[11] == 7);
  r.w32(water + off::kWaterBatchType, 0);  // another layout
  CHECK(!hlr::read_water_batch(r.guest(), water, 2, w));
  r.w32(water + off::kWaterBatchType, 3);
  CHECK(!hlr::read_water_batch(r.guest(), water, 25, w));  // more than the batch holds

  // Plants: taken after the world point. The placer loads a program from
  // a DMA packet of MPG codes; this one only ends (NOP pairs, the second
  // with the E bit), so it kicks nothing and places nothing.
  t.phase = hlr::ImmediateBatch::kWorld;
  t.source = hlr::kPlantSource;
  CHECK(hlr::immediate_taken(t));
  const uint32_t packet = 0xD000;
  r.w32(packet, 2);  // a tag of two quadwords
  r.w32(packet + 8, 0);
  r.w32(packet + 12, 0x4A020000u);  // MPG of two pairs at 0
  for (uint32_t k = 0; k < 2; ++k) {
    r.w32(packet + 16 + 8 * k, 0x8000033Cu);                      // lower: NOP
    r.w32(packet + 20 + 8 * k, k == 1 ? 0x400002FFu : 0x000002FFu);  // upper: NOP, then with E
  }
  hlr::PlantPlacer placer;
  CHECK(!placer.loaded());
  CHECK(placer.load_program(r.guest(), packet) && placer.loaded());
  hlr::PlantInputs pin;
  pin.records = 0xC000;
  pin.count = 1;
  pin.table = 0xC100;
  hlr::ImmediateBatch pb;
  CHECK(!placer.place(r.guest(), pin, pb) && pb.vertices.empty());
  pin.count = off::kPlantBatchMax + 1;  // more than the game batches
  CHECK(!placer.place(r.guest(), pin, pb));
  CHECK(!placer.load_program(r.guest(), 0x20000000u));  // not in memory
}

}  // namespace hlr_test

static void test_hlr() {
  hlr_test::test_geometry();
  hlr_test::test_texture();
  hlr_test::test_collector();
  hlr_test::test_immediate();
}

static void test_vif_unpack() {
  std::mt19937 rng(5);
  auto rnd = [&](uint32_t n) { return uint32_t(rng() % n); };
  int bad = 0;
  for (int round = 0; round < 400; ++round) {
    std::vector<uint8_t> init(4096);
    for (auto& b : init) b = uint8_t(rng());
    vif_ref::State ref;
    std::memcpy(ref.mem, init.data(), 4096);
    std::vector<uint32_t> stream;
    for (int cmd = 0; cmd < 20; ++cmd) {
      switch (rnd(6)) {
        case 0:
          ref.cl = 1 + rnd(4), ref.wl = 1 + rnd(4);
          stream.push_back(0x01000000 | (ref.wl << 8) | ref.cl);
          break;
        case 1:
          ref.mode = rnd(3);
          stream.push_back(0x05000000 | ref.mode);
          break;
        case 2:
          ref.mask = uint32_t(rng());
          stream.push_back(0x20000000);
          stream.push_back(ref.mask);
          break;
        case 3: {
          const bool row = rnd(2);
          stream.push_back(row ? 0x30000000 : 0x31000000);
          for (uint32_t& v : row ? ref.row : ref.col) {
            v = uint32_t(rng());
            stream.push_back(v);
          }
          break;
        }
        default: {
          const uint32_t vl = rnd(4), vn = vl == 3 ? 3 : rnd(4), num = 1 + rnd(40);
          uint32_t code = 0x60000000 | (vn << 26) | (vl << 24) | (num << 16) | rnd(256);
          if (rnd(2)) code |= 1u << 28;  // masked
          if (rnd(2)) code |= 1u << 14;  // unsigned
          const uint32_t elements = ref.wl > ref.cl ? ref.cl * (num / ref.wl) + std::min(num % ref.wl, ref.cl) : num;
          const uint32_t bits = elements * (vl == 3 ? 16 : (32u >> vl) * (vn + 1));
          std::vector<uint32_t> data((bits + 31) / 32);
          for (uint32_t& v : data) v = uint32_t(rng());
          stream.push_back(code);
          stream.insert(stream.end(), data.begin(), data.end());
          vif_ref::unpack(ref, code, data);
          break;
        }
      }
    }
    for (int way = 0; way < 2; ++way) {
      std::vector<uint8_t> mem = init;
      ballas::vu::Vif::Config cfg;
      cfg.unit = 0;
      cfg.data = mem.data();
      cfg.data_size = 4096;
      ballas::vu::Vif vif(cfg);
      if (way == 0) {
        for (uint32_t w : stream) vif.write_word(w);
      } else {
        for (size_t i = 0; i < stream.size();) {
          const size_t k = std::min<size_t>(stream.size() - i, 1 + rnd(64));
          vif.write(stream.data() + i, k);
          i += k;
        }
      }
      if (std::memcmp(mem.data(), ref.mem, 4096) != 0) ++bad;
    }
  }
  CHECK(bad == 0);
}

static void test_sha1() {
  const char* abc = "abc";
  CHECK_EQ(Sha1::of({reinterpret_cast<const uint8_t*>(abc), 3}), "a9993e364706816aba3e25717850c26c9cd0d89d");
  CHECK_EQ(Sha1::of({}), "da39a3ee5e6b4b0d3255bfef95601890afd80709");
  std::string m(1000, 'a');
  Sha1 s;  // in uneven chunks, to exercise buffering
  for (size_t i = 0; i < m.size(); i += 7)
    s.update({reinterpret_cast<const uint8_t*>(m.data()) + i, std::min<size_t>(7, m.size() - i)});
  CHECK_EQ(Sha1::hex(s.finish()), Sha1::of({reinterpret_cast<const uint8_t*>(m.data()), m.size()}));
}

static void test_disasm() {
  CHECK_EQ(dis(0x00000000), "nop");
  CHECK_EQ(dis(0x27BDFFC0), "addiu   sp, sp, -0x40");
  CHECK_EQ(dis(0x03E00008), "jr      ra");
  CHECK_EQ(dis(0x0C040002), "jal     0x00100008");
  CHECK_EQ(dis(0x10850004, 0x1000), "beq     a0, a1, 0x00001014");
  CHECK_EQ(dis(0x00851018), "mult    v0, a0, a1");
  CHECK_EQ(dis(0x0000000C), "syscall");
  CHECK_EQ(dis(0x7BA40010), "lq      a0, 0x10(sp)");
  CHECK_EQ(dis(0x70A62008), "paddw   a0, a1, a2");
  CHECK_EQ(dis(0x708014A9), "por     v0, a0, zero");
  CHECK_EQ(dis(0x46020800), "add.s   $f0, $f1, $f2");
  CHECK_EQ(dis(0x4BE31068), "vadd.xyzw vf01, vf02, vf03");
  CHECK_EQ(dis(0x4A000838), "vcallms 0x100");
  CHECK_EQ(dis(0x4A8103BD), "vsqrt   Q, vf01y");
  CHECK_EQ(dis(0x00A02021), "move    a0, a1");
  CHECK_EQ(dis(0x24040005), "li      a0, 0x5");

  auto j = r5900::decode(0x0C040002, 0x00100000);
  CHECK(j.op == r5900::Op::JAL && j.has_delay_slot() && j.has_flag(r5900::F_LINK));
  auto bl = r5900::decode(0x50850004, 0x1000);  // beql
  CHECK(bl.op == r5900::Op::BEQL && bl.has_flag(r5900::F_LIKELY));
}

// Sweeps the fields of every table and checks that each Op in the enum is
// reachable by some encoding (no orphan table entries).
static void test_all_ops_reachable() {
  std::set<r5900::Op> seen;
  for (uint32_t op = 0; op < 64; ++op)
    for (uint32_t rs = 0; rs < 32; ++rs)
      for (uint32_t rt = 0; rt < 32; ++rt)
        for (uint32_t sa = 0; sa < 32; ++sa)
          for (uint32_t fn = 0; fn < 64; ++fn) {
            const uint32_t w = (op << 26) | (rs << 21) | (rt << 16) | (sa << 6) | fn;
            seen.insert(r5900::decode(w, 0).op);
          }
  int missing = 0;
  for (uint16_t i = 0; i < uint16_t(r5900::Op::COUNT); ++i) {
    if (!seen.count(r5900::Op(i))) {
      std::printf("  op never decoded: %s\n", r5900::op_name(r5900::Op(i)));
      ++missing;
    }
  }
  CHECK(missing == 0);
}

static void put32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
  for (int i = 0; i < 4; ++i) b[off + i] = uint8_t(v >> (8 * i));
}
static void put_both32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
  put32(b, off, v);
  for (int i = 0; i < 4; ++i) b[off + 4 + i] = uint8_t(v >> (24 - 8 * i));
}

static size_t dir_record(std::vector<uint8_t>& b, size_t off, uint32_t lba, uint32_t size, bool dir,
                         const std::string& name) {
  const size_t len = 33 + name.size() + ((33 + name.size()) & 1);
  b[off] = uint8_t(len);
  put_both32(b, off + 2, lba);
  put_both32(b, off + 10, size);
  b[off + 25] = dir ? 2 : 0;
  b[off + 32] = uint8_t(name.size());
  std::memcpy(&b[off + 33], name.data(), name.size());
  return off + len;
}

static void test_iso() {
  const uint32_t S = iso::kSectorSize;
  std::vector<uint8_t> img(S * 24, 0);
  // PVD at sector 16, terminator at 17.
  uint8_t* pvd = &img[16 * S];
  pvd[0] = 1;
  std::memcpy(pvd + 1, "CD001", 5);
  pvd[6] = 1;
  std::memcpy(pvd + 8, "PLAYSTATION                     ", 32);
  std::memcpy(pvd + 40, "TEST                            ", 32);
  put_both32(img, 16 * S + 80, 24);
  pvd[128] = 0x00; pvd[129] = 0x08;  // block size 2048 LE
  pvd[130] = 0x08; pvd[131] = 0x00;
  std::memcpy(pvd + 813, "2005082406014400", 16);
  dir_record(img, 16 * S + 156, 18, S, true, std::string(1, '\0'));
  img[17 * S] = 255;
  std::memcpy(&img[17 * S + 1], "CD001", 5);

  // Root at sector 18: ".", "..", SYSTEM.CNF;1 (sector 20), DIR (sector 19).
  const std::string cnf = "BOOT2 = cdrom0:\\SLUS_000.00;1\r\nVER = 1.00\r\n";
  size_t o = 18 * S;
  o = dir_record(img, o, 18, S, true, std::string(1, '\0'));
  o = dir_record(img, o, 18, S, true, std::string(1, '\1'));
  o = dir_record(img, o, 19, S, true, "DIR");
  o = dir_record(img, o, 20, uint32_t(cnf.size()), false, "SYSTEM.CNF;1");
  // DIR at sector 19 holding A.BIN;1 (sector 21).
  o = 19 * S;
  o = dir_record(img, o, 19, S, true, std::string(1, '\0'));
  o = dir_record(img, o, 18, S, true, std::string(1, '\1'));
  o = dir_record(img, o, 21, 4, false, "A.BIN;1");
  std::memcpy(&img[20 * S], cnf.data(), cnf.size());
  std::memcpy(&img[21 * S], "OK!!", 4);

  auto path = std::filesystem::temp_directory_path() / "ballas_test.iso";
  { std::ofstream f(path, std::ios::binary); f.write(reinterpret_cast<char*>(img.data()), img.size()); }

  iso::Image im;
  std::string err;
  CHECK(im.open(path.string(), &err));
  CHECK_EQ(im.volume().volume_id, "TEST");
  CHECK_EQ(im.volume().creation_date, "2005-08-24 06:01:44");
  auto e = im.find("cdrom0:\\system.cnf;1");
  CHECK(e.has_value());
  std::vector<uint8_t> buf;
  if (e) {
    CHECK(im.read_file(*e, buf));
    CHECK_EQ(std::string(buf.begin(), buf.end()), cnf);
  }
  auto a = im.find("dir/a.bin");
  CHECK(a.has_value());
  if (a) {
    CHECK(im.read_file(*a, buf));
    CHECK_EQ(std::string(buf.begin(), buf.end()), "OK!!");
  }
  CHECK(!im.find("NADA").has_value());
  int n = 0;
  im.walk([&](const std::string&, const iso::Entry&) { ++n; });
  CHECK(n == 3);
  CHECK_EQ(iso::normalize_ps2_path("cdrom0:\\SLUS_209.46;1"), "SLUS_209.46");
  std::filesystem::remove(path);
}

static void test_mwo3() {
  std::vector<uint8_t> b(0x40 + 0x20, 0);
  put32(b, 0x18, 0x0088E460);
  put32(b, 0x1C, 0x0088E468);
  std::memcpy(b.data(), "MWo3", 4);
  put32(b, 0x04, 3);
  put32(b, 0x08, 0x0088E400);
  put32(b, 0x0C, 0x18);
  put32(b, 0x10, 0x08);
  put32(b, 0x14, 0x100);
  std::memcpy(&b[0x20], "test.nm", 8);
  mwo3::Overlay ov;
  CHECK(mwo3::parse(b, ov));
  CHECK(ov.id == 3 && ov.load_addr == 0x0088E400 && ov.file_size() == 0x60 && ov.mem_size() == 0x160);
  CHECK(ov.text_start() == 0x0088E440 && ov.text_end() == 0x0088E458 && ov.ctor_count() == 2);
  CHECK_EQ(ov.name, "test.nm");
  b.resize(0x50);  // truncated body
  CHECK(!mwo3::parse(b, ov));
}

// ---------------------------------------------------------------------------
// Instruction semantics and the reference interpreter
// ---------------------------------------------------------------------------
namespace enc {
constexpr uint32_t I(uint32_t op, uint32_t rs, uint32_t rt, uint32_t imm) {
  return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF);
}
constexpr uint32_t R(uint32_t rs, uint32_t rt, uint32_t rd, uint32_t sa, uint32_t fn) {
  return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | fn;
}
constexpr uint32_t MMI(uint32_t rs, uint32_t rt, uint32_t rd, uint32_t sa, uint32_t fn) {
  return (0x1Cu << 26) | R(rs, rt, rd, sa, fn);
}
constexpr uint32_t COP1S(uint32_t ft, uint32_t fs, uint32_t fd, uint32_t fn) {
  return (0x11u << 26) | (0x10u << 21) | (ft << 16) | (fs << 11) | (fd << 6) | fn;
}
constexpr uint32_t ADDIU(uint32_t rt, uint32_t rs, int imm) { return I(0x09, rs, rt, uint32_t(imm)); }
constexpr uint32_t LUI(uint32_t rt, uint32_t imm) { return I(0x0F, 0, rt, imm); }
constexpr uint32_t ADDU(uint32_t rd, uint32_t rs, uint32_t rt) { return R(rs, rt, rd, 0, 0x21); }
constexpr uint32_t BNE(uint32_t rs, uint32_t rt, int off) { return I(0x05, rs, rt, uint32_t(off)); }
constexpr uint32_t BEQL(uint32_t rs, uint32_t rt, int off) { return I(0x14, rs, rt, uint32_t(off)); }
constexpr uint32_t JAL(uint32_t target) { return (0x03u << 26) | ((target >> 2) & 0x03FFFFFF); }
constexpr uint32_t JR(uint32_t rs) { return R(rs, 0, 0, 0, 0x08); }
constexpr uint32_t NOP = 0;
}  // namespace enc

struct TestCpu {
  std::vector<uint8_t> ram = std::vector<uint8_t>(kRdramSize);
  std::vector<uint8_t> spr = std::vector<uint8_t>(kScratchSize);
  Hooks hooks;
  Context c;
  TestCpu() {
    c.reset();
    c.rdram = ram.data();
    c.scratch = spr.data();
    c.hooks = &hooks;
  }
  void run1(uint32_t w) { sem::execute(c, r5900::decode(w, 0x1000).op, w, 0x1000); }
  void load(uint32_t addr, std::initializer_list<uint32_t> words) {
    for (uint32_t w : words) { mem::write<uint32_t>(c, addr, w); addr += 4; }
  }
};

// The memory card as the game uses it: find the card, make a save's folder,
// write a file, list and read it back, rename and delete it.
static void test_range_allocator() {
  hlr::RangeAllocator a(1024);
  uint64_t x = 0, y = 0, z = 0, w = 0;
  CHECK(a.allocate(100, 1, x) && x == 0);
  CHECK(a.allocate(100, 256, y) && y == 256);
  CHECK(a.allocate(100, 1, z) && z == 100);  // first fit: the gap before y
  CHECK(!a.allocate(800, 1, w));
  a.release(y);
  a.release(z);
  CHECK(a.free_ranges() == 1);  // merged back with the tail
  CHECK(a.allocate(900, 4, w) && w == 100);
  a.release(x);
  a.release(w);
  CHECK(a.empty() && a.free_ranges() == 1);
  CHECK(a.allocate(1024, 1, x) && x == 0);
}

static void test_memory_card() {
  namespace fs = std::filesystem;
  TestCpu t;
  const fs::path root = fs::temp_directory_path() / ("ballas_mc_test_" + std::to_string(std::random_device{}()));
  fs::remove_all(root);
  iop::MemoryCards mc(root);
  auto call = [&](uint32_t fn, std::vector<uint32_t> words, const std::string& name = {}) {
    ee::Sif::Call c{0x80000400, fn, {}, 4};
    c.data.resize(name.empty() ? std::max<size_t>(words.size() * 4, 48) : 0x414, 0);
    std::memcpy(c.data.data(), words.data(), words.size() * 4);
    if (!name.empty()) std::memcpy(c.data.data() + 20, name.c_str(), name.size());
    const auto r = mc.call(c, t.c);
    int32_t v = 0;
    std::memcpy(&v, r.data(), 4);
    return v;
  };
  const uint32_t param = 0x10000, buf = 0x20000, table = 0x30000;
  // GetInfo: a new formatted PS2 card in slot 1, the same card after; none in slot 2.
  CHECK(call(0x01, {0, 0, 0, 1, 1, 1, 0, param}) == -1);
  CHECK(mem::read<uint32_t>(t.c, param) == 2 && mem::read<uint32_t>(t.c, param + 144) == 1);
  CHECK(mem::read<uint32_t>(t.c, param + 4) > 8000);
  CHECK(call(0x01, {0, 0, 0, 1, 1, 1, 0, param}) == 0);
  CHECK(call(0x01, {0, 1, 0, 1, 1, 1, 0, param}) == -10 && mem::read<uint32_t>(t.c, param) == 0);
  // A folder, then a file in it through the current directory.
  CHECK(call(0x0C, {0, 0, 0, 0, 0}, "/SAVE") == -4);
  CHECK(call(0x02, {0, 0, 0x40}, "/SAVE") == 0);
  CHECK(call(0x0C, {0, 0, 0, 0, table}, "/SAVE") == 0);
  CHECK(mem::read<uint8_t>(t.c, table) == '/');
  CHECK(call(0x02, {0, 0, 1}, "game.b") == -4);  // missing, no create flag
  const int fd = call(0x02, {0, 0, 0x203}, "game.b");
  CHECK(fd >= 0);
  for (uint32_t i = 0; i < 100; ++i) mem::write<uint8_t>(t.c, buf + i, uint8_t(i));
  CHECK(call(0x06, {uint32_t(fd), 0, 0, 100, 0, 3, buf, 0, 0xAA, 0xBB}) == 103);  // 3 head bytes + 100
  CHECK(call(0x03, {uint32_t(fd)}) == 0);
  CHECK(fs::file_size(root / "SAVE" / "game.b") == 103);
  // List it, read it back.
  CHECK(call(0x0D, {0, 0, 0, 8, table}, "/SAVE/*") == 3);  // ".", "..", "game.b"
  CHECK(std::string(reinterpret_cast<const char*>(t.ram.data() + table + 2 * 64 + 32)) == "game.b");
  CHECK(mem::read<uint32_t>(t.c, table + 2 * 64 + 16) == 103);
  CHECK(call(0x0D, {0, 0, 0, 8, table}, "*.b") == 1);
  CHECK(call(0x0D, {0, 0, 1, 8, table}, "*.b") == 0);  // the listing goes on: nothing left
  const int rd = call(0x02, {0, 0, 1}, "/SAVE/game.b");
  CHECK(rd >= 0 && call(0x04, {uint32_t(rd), 0, 0, 0, 3, 0}) == 3);
  CHECK(call(0x05, {uint32_t(rd), 0, 0, 200, 0, 0, buf + 0x1000, param}) == 100);
  CHECK(mem::read<uint8_t>(t.c, buf + 0x1000 + 42) == 42 && mem::read<uint32_t>(t.c, param) == 0);
  CHECK(call(0x03, {uint32_t(rd)}) == 0);
  // Paths cannot leave the card.
  CHECK(mc.host_path("/../../etc/passwd") == root / "etc" / "passwd");
  // Rename (SetFileInfo with a new name), then delete the file and its folder.
  std::memset(t.ram.data() + table, 0, 64);
  std::strcpy(reinterpret_cast<char*>(t.ram.data() + table + 32), "other.b");
  CHECK(call(0x0E, {0, 0, 0x10, 0, table}, "/SAVE/game.b") == 0);
  CHECK(fs::exists(root / "SAVE" / "other.b"));
  CHECK(call(0x0F, {0, 0}, "/SAVE") == -6);  // not empty
  CHECK(call(0x0F, {0, 0}, "/SAVE/other.b") == 0);
  CHECK(call(0x0F, {0, 0}, "/SAVE") == 0 && !fs::exists(root / "SAVE"));
  fs::remove_all(root);
}

static void test_semantics_integer() {
  TestCpu t;
  auto& g = t.c.gpr;
  g[2].ud[1] = 0x1122334455667788ull;  // upper half must survive 64-bit writes
  t.run1(enc::ADDIU(2, 0, -1));
  CHECK(g[2].sd[0] == -1 && g[2].ud[1] == 0x1122334455667788ull);
  t.run1(enc::LUI(3, 0x8000));
  CHECK(g[3].ud[0] == 0xFFFFFFFF80000000ull);
  t.run1(enc::ADDIU(0, 0, 5));
  CHECK(g[0].ud[0] == 0);

  // MULT also writes LO to rd on the R5900.
  g[4].sd[0] = -3; g[5].sd[0] = 7;
  t.run1(enc::R(4, 5, 6, 0, 0x18));
  CHECK(g[6].sd[0] == -21 && t.c.lo.sd[0] == -21 && t.c.hi.sd[0] == -1);

  // DIV by zero and INT_MIN / -1 do not trap.
  g[4].sd[0] = 9; g[5].sd[0] = 0;
  t.run1(enc::R(4, 5, 0, 0, 0x1A));
  CHECK(t.c.lo.sd[0] == -1 && t.c.hi.sd[0] == 9);
  g[4].sd[0] = -9;
  t.run1(enc::R(4, 5, 0, 0, 0x1A));
  CHECK(t.c.lo.sd[0] == 1 && t.c.hi.sd[0] == -9);
  g[4].sd[0] = INT32_MIN; g[5].sd[0] = -1;
  t.run1(enc::R(4, 5, 0, 0, 0x1A));
  CHECK(t.c.lo.sd[0] == INT32_MIN && t.c.hi.sd[0] == 0);
  g[4].sd[0] = 9; g[5].sd[0] = 0;
  t.run1(enc::R(4, 5, 0, 0, 0x1B));  // DIVU
  CHECK(t.c.lo.sd[0] == -1 && t.c.hi.sd[0] == 9);
}

static void test_semantics_unaligned() {
  TestCpu t;
  auto& g = t.c.gpr;
  for (uint32_t i = 0; i < 32; ++i) t.ram[0x2000 + i] = uint8_t(0x10 + i);
  for (uint32_t off = 0; off < 8; ++off) {
    g[4].sd[0] = 0x2000 + off;
    // lwr t0, 0(a0); lwl t0, 3(a0) loads an unaligned word.
    t.run1(enc::I(0x26, 4, 8, 0));
    t.run1(enc::I(0x22, 4, 8, 3));
    uint32_t want;
    std::memcpy(&want, &t.ram[0x2000 + off], 4);
    CHECK(g[8].sd[0] == int64_t(int32_t(want)));
    // ldr t1, 0(a0); ldl t1, 7(a0) loads an unaligned doubleword.
    t.run1(enc::I(0x1B, 4, 9, 0));
    t.run1(enc::I(0x1A, 4, 9, 7));
    uint64_t want64;
    std::memcpy(&want64, &t.ram[0x2000 + off], 8);
    CHECK(g[9].ud[0] == want64);
  }
  for (uint32_t off = 0; off < 8; ++off) {
    std::memset(&t.ram[0x3000], 0xEE, 32);
    g[4].sd[0] = 0x3000 + off;
    g[8].ud[0] = 0xA1A2A3A4u;
    g[9].ud[0] = 0xB1B2B3B4B5B6B7B8ull;
    t.run1(enc::I(0x2E, 4, 8, 0));   // swr
    t.run1(enc::I(0x2A, 4, 8, 3));   // swl
    uint32_t got;
    std::memcpy(&got, &t.ram[0x3000 + off], 4);
    CHECK(got == 0xA1A2A3A4u);
    CHECK(off == 0 || t.ram[0x3000 + off - 1] == 0xEE);
    CHECK(t.ram[0x3000 + off + 4] == 0xEE);
    t.run1(enc::I(0x2D, 4, 9, 0));   // sdr
    t.run1(enc::I(0x2C, 4, 9, 7));   // sdl
    uint64_t got64;
    std::memcpy(&got64, &t.ram[0x3000 + off], 8);
    CHECK(got64 == 0xB1B2B3B4B5B6B7B8ull);
    CHECK(t.ram[0x3000 + off + 8] == 0xEE);
  }
}

static void test_semantics_mmi() {
  TestCpu t;
  auto& g = t.c.gpr;
  g[4].uw[0] = 1; g[4].uw[1] = 2; g[4].uw[2] = 3; g[4].uw[3] = 4;
  g[5].uw[0] = 5; g[5].uw[1] = 6; g[5].uw[2] = 7; g[5].uw[3] = 0xFFFFFFFF;
  t.run1(enc::MMI(4, 5, 6, 0x12, 0x08));  // pextlw a2, a0, a1
  CHECK(g[6].uw[0] == 5 && g[6].uw[1] == 1 && g[6].uw[2] == 6 && g[6].uw[3] == 2);
  t.run1(enc::MMI(4, 5, 7, 0x0E, 0x09));  // pcpyld a3, a0, a1
  CHECK(g[7].ud[0] == g[5].ud[0] && g[7].ud[1] == g[4].ud[0]);
  t.run1(enc::MMI(4, 5, 8, 0x10, 0x28));  // padduw: saturates
  CHECK(g[8].uw[0] == 6 && g[8].uw[3] == 0xFFFFFFFF);
  // qfsrv with SA = 4 bytes: {a0 (high), a1 (low)} >> 32.
  t.c.sa = 32;
  t.run1(enc::MMI(4, 5, 10, 0x1B, 0x28));  // qfsrv t2, a0, a1
  CHECK(g[10].uw[0] == 6 && g[10].uw[1] == 7 && g[10].uw[2] == 0xFFFFFFFF && g[10].uw[3] == 1);
  g[11].sd[0] = 3;
  t.run1(enc::I(0x01, 11, 0x18, 1));  // mtsab a3, 1  -> ((3 ^ 1) & 15) * 8
  CHECK(t.c.sa == 16);
}

static void test_semantics_fpu() {
  TestCpu t;
  auto bits = [](float f) { return std::bit_cast<uint32_t>(f); };
  t.c.fpr[1] = bits(1.0f);
  t.c.fpr[2] = 0;
  t.run1(enc::COP1S(2, 1, 3, 0x03));  // div.s f3, f1, f2
  CHECK(t.c.fpr[3] == 0x7F7FFFFFu);
  t.c.fpr[1] = 0x7F7FFFFFu;
  t.run1(enc::COP1S(1, 1, 4, 0x00));  // add.s f4, f1, f1 overflows to +FLT_MAX
  CHECK(t.c.fpr[4] == 0x7F7FFFFFu);
  t.c.fpr[5] = 0x00000001u;  // denormal reads as zero
  t.c.fpr[6] = bits(2.0f);
  t.run1(enc::COP1S(6, 5, 7, 0x02));  // mul.s
  CHECK(t.c.fpr[7] == 0);
  t.c.fpr[8] = bits(-2.5f);
  t.run1(enc::COP1S(0, 8, 9, 0x24));  // cvt.w.s truncates
  CHECK(int32_t(t.c.fpr[9]) == -2);
}

static void test_interpreter() {
  TestCpu t;
  using namespace enc;
  // sum = 0; for (i = 10; i != 0; --i) sum += i;   then call a leaf that adds 100.
  t.load(0x100000, {
      ADDU(8, 31, 0),         // t0 = ra
      ADDIU(2, 0, 0),         // v0 = 0
      ADDIU(4, 0, 10),        // a0 = 10
      ADDU(2, 2, 4),          // loop: v0 += a0
      ADDIU(4, 4, -1),        //       a0 -= 1
      BNE(4, 0, -3),          //       bne a0, zero, loop
      NOP,
      BEQL(0, 4, 2),          // taken (a0 == 0): delay slot runs
      ADDIU(2, 2, 1000),
      NOP,
      BEQL(2, 0, 2),          // not taken: delay slot nullified
      ADDIU(2, 2, 5000),
      JAL(0x100100),
      NOP,
      JR(8),                  // return through the saved ra
      NOP,
  });
  // Leaf at 0x100100: v0 += 100 in the delay slot of the return.
  t.load(0x100100, {JR(31), ADDIU(2, 2, 100)});
  const RunResult r = interpret_call(t.c, 0x100000, 1000);
  CHECK(r.reason == StopReason::Returned);
  CHECK(t.c.gpr[2].sd[0] == 55 + 1000 + 100);
  CHECK(interpret_call(t.c, 0x10000C, 3).reason == StopReason::StepLimit);
}

static void test_pad_input() {
  using ballas::PadInput;
  ballas::PadScript script;
  std::string err;
  CHECK(script.parse("10-12:start,20-30:lup+cross,25-25:rright", &err));
  CHECK(script.at(9).buttons == 0);
  CHECK(script.at(10).buttons == PadInput::kStart);
  CHECK(script.at(12).buttons == PadInput::kStart);
  const PadInput both = script.at(25);
  CHECK(both.buttons == PadInput::kCross && both.ly == 0x00 && both.lx == 0x80 && both.rx == 0xFF);
  CHECK(!script.parse("5-6:jump", &err));

  // The game's buffer (older libpad layout) follows every update.
  TestCpu t;
  Context& c = t.c;
  const uint32_t buf = 0x100000;
  ballas::iop::Pads pads;
  pads.open(c, 0, 0, buf);
  CHECK(mem::read<uint8_t>(c, buf + 0x04) == 6);           // stable
  CHECK(mem::read<uint8_t>(c, buf + 0x08 + 1) == 0x73);    // analog mode
  CHECK(mem::read<uint16_t>(c, buf + 0x08 + 2) == 0xFFFF);  // nothing pressed
  PadInput in;
  in.buttons = PadInput::kCross | PadInput::kStart;
  in.lx = 0x00;
  pads.update(c, in);
  for (uint32_t f = 0; f < 2; ++f) {
    const uint32_t d = buf + f * 0x40 + 0x08;
    CHECK(mem::read<uint16_t>(c, d + 2) == uint16_t(~(PadInput::kCross | PadInput::kStart)));
    CHECK(mem::read<uint8_t>(c, d + 6) == 0x00 && mem::read<uint8_t>(c, d + 7) == 0x80);
  }
}

static void test_settings() {
  using namespace ballas::config;
  Ini ini;
  std::string err;
  CHECK(ini.parse("# top\nloose = 1\n[game]\n iso = \" /a b.iso \"\n[video]\nwidth=640\nmystery = keep\n", &err));
  CHECK(ini.get_or("game", "iso", "") == " /a b.iso ");
  CHECK(ini.get_int("video", "width", 0) == 640);
  CHECK(!ini.parse("[broken\n", &err) && err.find("line 1") != std::string::npos);

  Settings s;
  CHECK(s.fix(fix_id::kFullColour));  // default
  s.read(ini);
  CHECK(s.iso_path == " /a b.iso " && s.window_width == 640 && s.window_height == 960);
  CHECK(!s.fix(fix_id::kRemoveRadiosityHalo));  // default: the glow stays
  s.set_fix(fix_id::kRemoveRadiosityHalo, true);
  s.mods = {"one", "two"};
  CHECK(s.draw_distance == 100);  // default: the game's own
  s.draw_distance = 180;
  CHECK(!s.high_level_renderer);  // default: the GS draws the world
  s.high_level_renderer = true;
  CHECK(!s.pc_textures && s.pc_game_dir.empty());  // default: the PS2's textures
  s.pc_textures = true;
  s.pc_game_dir = "/games/GTA San Andreas";
  s.write(ini);
  Ini back;
  CHECK(back.parse(ini.str(), &err));
  Settings t;
  t.read(back);
  CHECK(t.iso_path == s.iso_path && t.fix(fix_id::kRemoveRadiosityHalo) && t.fix(fix_id::kSkipMovies));
  CHECK(t.mods == s.mods && t.draw_distance == 180 && t.high_level_renderer);
  CHECK(t.pc_textures && t.pc_game_dir == "/games/GTA San Andreas");
  CHECK(back.get_or("video", "mystery", "") == "keep");  // unknown keys survive
  for (const FixInfo& f : fixes()) CHECK(find_fix(f.id) == &f);

  // Round trip through a file, written atomically.
  const auto dir = std::filesystem::temp_directory_path() / "ballas_test_settings";
  std::filesystem::remove_all(dir);
  const std::string path = (dir / "sub" / "settings.ini").string();
  Ini fresh;
  CHECK(save_settings(path, t, fresh, &err));
  Settings u;
  Ini loaded;
  CHECK(load_settings(path, u, loaded, &err) && u.mods == t.mods && u.fix(fix_id::kRemoveRadiosityHalo));
  Settings missing;
  CHECK(load_settings((dir / "none.ini").string(), missing, loaded, &err) && missing.iso_path.empty());
  std::filesystem::remove_all(dir);
}

static void test_mods() {
  using namespace ballas::mods;
  CHECK(valid_mod_id("hd-radar_2.0") && !valid_mod_id("Bad") && !valid_mod_id("") && !valid_mod_id(".hidden"));
  Manifest m;
  std::string err;
  CHECK(parse_manifest("[mod]\nid = base\nname = Base\napi = 1\ngames = SLUS-20946\n[content]\nfiles = files\n", "/m/base", m, &err));
  CHECK(m.id == "base" && m.games.size() == 1 && m.files_dir == "files" && m.dir == "/m/base");
  CHECK(!parse_manifest("[mod]\nid = x\napi = 1\n[content]\nnative = ../../evil.so\n", "/m/x", m, &err));
  CHECK(!parse_manifest("[mod]\nid = x\n", "/m/x", m, &err));  // no api

  const auto dir = std::filesystem::temp_directory_path() / "ballas_test_mods";
  std::filesystem::remove_all(dir);
  auto write = [&](const char* sub, const char* text) {
    std::filesystem::create_directories(dir / sub);
    if (text) std::ofstream(dir / sub / "mod.ini") << text;
  };
  write("base", "[mod]\nid = base\napi = 1\n");
  write("addon", "[mod]\nid = addon\napi = 1\nrequires = base\n");
  write("rival", "[mod]\nid = rival\napi = 1\nconflicts = base\n");
  write("pal", "[mod]\nid = pal\napi = 1\ngames = SLES-52541\n");
  write("future", "[mod]\nid = future\napi = 99\n");
  write("empty", nullptr);
  write("dup", "[mod]\nid = base\napi = 1\n");
  const Scan sc = scan(dir.string());
  CHECK(sc.mods.size() == 6 - 1 && sc.errors.size() == 2);  // empty has no mod.ini, dup repeats an id
  const Plan p = plan(sc, {"addon", "base", "addon", "rival", "pal", "future", "ghost"}, "SLUS-20946");
  // addon comes before base, so it cannot load; then base, and every other one is left out.
  CHECK(p.load.size() == 1 && p.load[0]->id == "base");
  CHECK(p.problems.size() == 5);
  const Plan ok = plan(sc, {"base", "addon"}, "SLUS-20946");
  CHECK(ok.load.size() == 2 && ok.problems.empty());
  CHECK(scan((dir / "nowhere").string()).mods.empty());
  std::filesystem::remove_all(dir);
}

static void test_launcher_model() {
  using namespace ballas::launcher;
  const auto dir = std::filesystem::temp_directory_path() / "ballas_test_launcher";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir / "mods" / "a");
  std::filesystem::create_directories(dir / "mods" / "b");
  std::ofstream(dir / "mods" / "a" / "mod.ini") << "[mod]\nid = a\napi = 1\n";
  std::ofstream(dir / "mods" / "b" / "mod.ini") << "[mod]\nid = b\napi = 1\nrequires = a\n";
  std::ofstream(dir / "junk.iso") << "not a disc";

  CHECK(check_iso("").state == IsoCheck::State::Empty);
  CHECK(check_iso((dir / "none.iso").string()).state == IsoCheck::State::Missing);
  CHECK(check_iso((dir / "junk.iso").string()).state == IsoCheck::State::Invalid);

  Model m;
  std::string err;
  const std::string settings = (dir / "settings.ini").string();
  CHECK(m.load(settings, (dir / "mods").string(), &err));
  CHECK(m.scan().mods.size() == 2 && !m.can_play());
  m.set_mod_enabled("b", true);
  CHECK(!m.problem("b").empty());  // a is not enabled
  m.set_mod_enabled("a", true);    // goes last: still after b
  CHECK(!m.problem("b").empty());
  m.move_mod("a", -1);
  CHECK(m.problem("b").empty() && m.plan().load.size() == 2);
  m.move_mod("a", -5);  // already first
  CHECK((m.settings().mods == std::vector<std::string>{"a", "b"}));
  m.set_mod_enabled("a", false);
  CHECK(!m.mod_enabled("a") && m.problem("a").empty());
  m.set_iso((dir / "junk.iso").string());
  m.settings().set_fix(ballas::config::fix_id::kSkipMovies, false);
  CHECK(m.save(&err));

  Model again;
  CHECK(again.load(settings, (dir / "mods").string(), &err));
  CHECK(again.settings().mods == std::vector<std::string>{"b"});
  CHECK(again.iso().state == IsoCheck::State::Invalid);
  CHECK(!again.settings().fix(ballas::config::fix_id::kSkipMovies));
  std::filesystem::remove_all(dir);
}

// Entry hooks shared by several users: a chain runs in order until one
// returns true, and call_unhooked from a hook runs the rest of the chain and
// then the function.
namespace hook_chain {
rt::EntryHook g_slots[1];
std::string g_log;
void fn(Context& c) {
  if (const auto h = g_slots[0]; h && h(c, 0x1000)) return;
  g_log += "F";
}
bool first(Context& c, uint32_t addr) {
  g_log += "1(";
  rt::call_unhooked(c, addr);
  g_log += ")";
  return true;
}
bool second(Context&, uint32_t) { return g_log += "2", false; }
bool skip(Context&, uint32_t) { return g_log += "S", true; }
}  // namespace hook_chain

static void test_entry_hook_chain() {
  using namespace hook_chain;
  static const rt::FuncEntry funcs[] = {{0x1000, fn}};
  const rt::ModuleTable table{0, 0x1000, 0x2000, funcs, 1, g_slots};
  rt::register_modules(&table, 1);
  auto c = std::make_unique<Context>();
  auto run = [&] { g_log.clear(), fn(*c); return g_log; };
  CHECK(rt::add_entry_hook(0, 0x1000, second));
  CHECK(!rt::add_entry_hook(0, 0x1004, second));
  CHECK_EQ(run(), "2F");
  CHECK(rt::add_entry_hook(0, 0x1000, first, true));
  CHECK(rt::add_entry_hook(0, 0x1000, first, true));  // once only
  CHECK_EQ(run(), "1(2F)");
  rt::remove_entry_hook(0, 0x1000, second);
  CHECK(g_slots[0] == first);
  CHECK_EQ(run(), "1(F)");
  CHECK(rt::add_entry_hook(0, 0x1000, skip));
  CHECK_EQ(run(), "1(S)");
  CHECK(rt::set_entry_hook(0, 0x1000, nullptr));
  CHECK_EQ(run(), "F");
  CHECK(rt::add_entry_hook(0, 0x1000, second));
  CHECK(g_slots[0] == second);
  rt::remove_entry_hook(0, 0x1000, second);
  CHECK(g_slots[0] == nullptr);
  rt::register_modules(nullptr, 0);
}

// The PC release's archives and texture dictionaries, built by hand.
static void test_pc_assets() {
  using namespace ballas::assets;
  CHECK(name_key("vehicle") == 0xDB3AE563u);  // the key the PS2 game keeps for vehicle.txd
  CHECK(name_key("VEHICLE") == name_key("vehicle"));

  std::vector<uint8_t> img(8 + 2 * 32, 0);
  std::memcpy(img.data(), "VER2", 4);
  img[4] = 2;
  auto put32 = [](std::vector<uint8_t>& v, size_t at, uint32_t x) {
    for (int k = 0; k < 4; ++k) v[at + k] = uint8_t(x >> (8 * k));
  };
  put32(img, 8, 1), img[12] = 3, std::memcpy(img.data() + 16, "a.txd", 5);
  put32(img, 40, 4), img[46] = 2, std::memcpy(img.data() + 48, "b.dff", 5);
  std::vector<ImgArchive::Entry> entries;
  CHECK(ImgArchive::parse_directory(img, entries) && entries.size() == 2);
  CHECK(entries[0].offset == 1 && entries[0].size == 3 && entries[0].name == "a.txd");
  CHECK(entries[1].size == 2 && entries[1].name == "b.dff");

  // A dictionary with a 4x4 DXT1 texture (D3D9) and a 2x1 8888 one (D3D8).
  std::vector<uint8_t> txd;
  auto u32 = [&](uint32_t x) { for (int k = 0; k < 4; ++k) txd.push_back(uint8_t(x >> (8 * k))); };
  auto chunk = [&](uint32_t type, size_t size) { u32(type), u32(uint32_t(size)), u32(0x1803FFFF); };
  auto native = [&](uint32_t platform, const char* name, uint32_t format, uint32_t field, uint16_t w, uint16_t h,
                    uint8_t flags, const std::vector<uint8_t>& pixels) {
    const size_t body = 88 + 4 + pixels.size();
    chunk(0x15, 12 + body + 12);
    chunk(0x01, body);
    u32(platform), u32(0x1102);
    char n[32] = {}, m[32] = {};
    std::strncpy(n, name, 31);
    txd.insert(txd.end(), n, n + 32), txd.insert(txd.end(), m, m + 32);
    u32(format), u32(field);
    txd.push_back(uint8_t(w)), txd.push_back(uint8_t(w >> 8)), txd.push_back(uint8_t(h)), txd.push_back(uint8_t(h >> 8));
    txd.push_back(32), txd.push_back(1), txd.push_back(4), txd.push_back(flags);
    u32(uint32_t(pixels.size()));
    txd.insert(txd.end(), pixels.begin(), pixels.end());
    chunk(0x03, 0);
  };
  // DXT1: colour 0 pure red, colour 1 pure blue, indices 0, 1, 2, 3 on the first row, 0 elsewhere.
  const std::vector<uint8_t> dxt = {0x00, 0xF8, 0x1F, 0x00, 0xE4, 0x00, 0x00, 0x00};
  const std::vector<uint8_t> bgra = {0x10, 0x20, 0x30, 0x40, 0x01, 0x02, 0x03, 0xFF};
  std::vector<uint8_t> body;
  txd.clear();
  chunk(0x01, 4), u32(0x00060002);
  native(9, "Red_Blue", 0x0200, 0x31545844, 4, 4, 0x08, dxt);
  native(8, "plain", 0x0500, 1, 2, 1, 0, bgra);
  body.swap(txd);
  chunk(0x16, body.size());
  txd.insert(txd.end(), body.begin(), body.end());

  std::vector<NativeTexture> textures;
  std::string err;
  CHECK(parse_txd(txd, textures, err));
  CHECK(textures.size() == 2);
  if (textures.size() == 2) {
    CHECK(textures[0].name == "Red_Blue" && textures[0].compression == 1 && textures[0].width == 4);
    CHECK(textures[1].name == "plain" && textures[1].alpha && textures[1].compression == 0);
    RgbaImage a, b;
    CHECK(decode_texture(textures[0], a, err) && a.rgba.size() == 16);
    if (a.rgba.size() == 16) {
      CHECK(a.rgba[0] == 0xFF0000FFu);  // red
      CHECK(a.rgba[1] == 0xFFFF0000u);  // blue
      CHECK(a.rgba[2] == 0xFF550000u + 0xAAu);  // two thirds red
      CHECK(a.rgba[4] == 0xFF0000FFu);
    }
    CHECK(decode_texture(textures[1], b, err) && b.rgba.size() == 2);
    if (b.rgba.size() == 2) {
      CHECK(b.rgba[0] == 0x40102030u);  // B, G, R, A stored: R 0x30, G 0x20, B 0x10, A 0x40
      CHECK(b.rgba[1] == 0xFF010203u);
    }
  }
  std::vector<uint8_t> cut(txd.begin(), txd.end() - 20);
  CHECK(!parse_txd(cut, textures, err));
}

int main() {
  test_sha1();
  test_disasm();
  test_all_ops_reachable();
  test_iso();
  test_mwo3();
  test_semantics_integer();
  test_semantics_unaligned();
  test_semantics_mmi();
  test_gs_memory();
  test_gs_draw();
  test_gs_vulkan_matches_reference();
  test_gs_inject();
  test_vu_fast_matches_reference();
  test_vu_simd_matches_scalar();
  test_memory_mirrors();
  test_memory_card();
  test_range_allocator();
  test_vu0_micro();
  test_vif_unpack();
  test_hlr();
  test_pad_input();
  test_settings();
  test_mods();
  test_launcher_model();
  test_semantics_fpu();
  test_interpreter();
  test_entry_hook_chain();
  test_pc_assets();
  std::printf("%d passed, %d failed\n", g_ok, g_fail);
  return g_fail ? 1 : 0;
}
