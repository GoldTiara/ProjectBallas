// SPDX-License-Identifier: GPL-3.0-or-later
//
// Phase 0 tests. Synthetic data only: no game files.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "common/sha1.h"
#include "elf/mwo3.h"
#include "iso/iso9660.h"
#include "r5900/disasm.h"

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

int main() {
  test_sha1();
  test_disasm();
  test_all_ops_reachable();
  test_iso();
  test_mwo3();
  std::printf("%d passed, %d failed\n", g_ok, g_fail);
  return g_fail ? 1 : 0;
}
