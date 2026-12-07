// SPDX-License-Identifier: GPL-3.0-or-later
//
// Tests for the developer menu's command layer: script bytecode, the disc
// parsers and the commands. Synthetic data only: no game files.
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "game/dev_tools.h"
#include "game/game_catalog.h"
#include "game/sa_gameplay.h"
#include "game/scm.h"
#include "game/script_bridge.h"

using namespace ballas;

static int g_fail = 0, g_ok = 0;

#define CHECK(cond)                                                                   \
  do {                                                                                \
    if (cond) ++g_ok;                                                                 \
    else {                                                                            \
      ++g_fail;                                                                       \
      std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
    }                                                                                 \
  } while (0)

using Bytes = std::vector<uint8_t>;

static void put16(Bytes& b, uint16_t v) {
  b.push_back(uint8_t(v));
  b.push_back(uint8_t(v >> 8));
}
static void put32(Bytes& b, uint32_t v) {
  put16(b, uint16_t(v));
  put16(b, uint16_t(v >> 16));
}
static void put_text(Bytes& b, const char* s, size_t n) {
  for (size_t k = 0; k < n; ++k) b.push_back(k < std::strlen(s) ? uint8_t(s[k]) : 0);
}

static void test_writer() {
  game::scm::Writer w;
  w.op(0x00C0).i(12).i(300).i(70000).f(1.5f).global(0x1C).local(3).text("INTRO1A");
  const Bytes code = w.finish();
  const Bytes want = {0x00, 0x00,                                     // leading NOP
                      0xC0, 0x00, 0x04, 12, 0x05, 0x2C, 0x01,        // int8, int16
                      0x01, 0x70, 0x11, 0x01, 0x00,                  // int32
                      0x06, 0x00, 0x00, 0xC0, 0x3F,                  // float 1.5
                      0x02, 0x1C, 0x00, 0x03, 0x03, 0x00,            // global, local
                      0x09, 'I', 'N', 'T', 'R', 'O', '1', 'A', 0};   // text label
  CHECK(code == want);

  // Labels are negative offsets from the start (the script's base).
  game::scm::Writer j;
  const auto top = j.label();
  j.bind(top);  // offset 2, after the NOP
  j.op(0x0001).i(0);
  j.op(0x0002).target(top);
  const Bytes jc = j.finish();
  CHECK(jc.size() == 2 + 4 + 2 + 5);
  const int32_t t = int32_t(jc[9] | jc[10] << 8 | jc[11] << 16 | uint32_t(jc[12]) << 24);
  CHECK(jc[8] == 0x01 && t == -2);
}

static void test_split() {
  const auto w = game::split_command("  car  'Sanchez'  tp \"1 2\" x");
  CHECK(w.size() == 5 && w[0] == "car" && w[1] == "Sanchez" && w[2] == "tp" && w[3] == "1 2" && w[4] == "x");
  CHECK(game::split_command("   ").empty());
}

// A GXT file (version 4) with only a MAIN table.
static Bytes make_gxt(const std::vector<std::pair<std::string, std::string>>& entries) {
  Bytes text;
  std::vector<std::pair<uint32_t, uint32_t>> keys;
  for (const auto& [k, v] : entries) {
    keys.emplace_back(uint32_t(text.size()), game::GameText::hash(k));
    for (char ch : v) text.push_back(uint8_t(ch));
    text.push_back(0);
  }
  Bytes b;
  put16(b, 4);
  put16(b, 8);
  put_text(b, "TABL", 4);
  put32(b, 12);
  put_text(b, "MAIN", 8);
  put32(b, 24);  // TKEY right after this table list
  put_text(b, "TKEY", 4);
  put32(b, uint32_t(keys.size() * 8));
  for (const auto& [off, h] : keys) {
    put32(b, off);
    put32(b, h);
  }
  put_text(b, "TDAT", 4);
  put32(b, uint32_t(text.size()));
  b.insert(b.end(), text.begin(), text.end());
  return b;
}

static void test_game_text() {
  const Bytes gxt = make_gxt({{"LANDSTK", "Landstalker"}, {"TAXI_M", "~y~'TAXI DRIVER'"}});
  game::GameText t;
  CHECK(t.load(gxt));
  CHECK(t.get("LANDSTK") == "Landstalker");
  CHECK(t.get("landstk") == "Landstalker");  // keys are case-insensitive
  CHECK(t.get("TAXI_M") == "TAXI DRIVER");   // markup and quotes dropped
  CHECK(t.get("NOPE").empty());
}

// A MAIN.SCM: header (three jumps), a main part that shows a title and
// launches mission 1, and two missions with their script names.
static Bytes make_scm() {
  Bytes b;
  auto jump = [&](uint32_t target) {
    put16(b, 0x0002);
    b.push_back(0x01);
    put32(b, target);
  };
  jump(16);                  // over the variables
  while (b.size() < 16) b.push_back(0);
  jump(32);                  // over the models
  while (b.size() < 32) b.push_back(0);
  jump(80);                  // over the missions segment
  b.push_back(1);            // segment number
  const size_t main_size_at = b.size();
  put32(b, 0);               // main size, patched below
  put32(b, 64);              // largest mission
  put16(b, 2);               // missions
  put16(b, 0);
  put32(b, 16);              // most locals
  const size_t offsets_at = b.size();
  put32(b, 0);
  put32(b, 0);
  while (b.size() < 80) b.push_back(0);
  // Main part: print_big 'TITLE_1' 1000 1, then load_and_launch_mission 1.
  put16(b, 0x00BA);
  b.push_back(0x09);
  put_text(b, "TITLE_1", 8);
  b.insert(b.end(), {0x05, 0xE8, 0x03, 0x04, 0x01});
  b.insert(b.end(), {0x17, 0x04, 0x04, 0x01});
  put16(b, 0x004E);
  const uint32_t main_size = uint32_t(b.size());
  std::memcpy(&b[main_size_at], &main_size, 4);
  for (int m = 0; m < 2; ++m) {
    const uint32_t at = uint32_t(b.size());
    std::memcpy(&b[offsets_at + 4 * m], &at, 4);
    put16(b, 0x03A4);
    b.push_back(0x09);
    put_text(b, m == 0 ? "FIRST" : "SECOND", 8);
    put16(b, 0x004E);
  }
  return b;
}

static Bytes make_img() {
  Bytes b;
  put_text(b, "VER2", 4);
  put32(b, 3);
  const char* names[] = {"intro1a.ifp", "intro1a.cut", "sweet1a.cut"};
  for (const char* n : names) {
    put32(b, 0);
    put32(b, 1);
    put_text(b, n, 24);
  }
  return b;
}

static void test_catalog() {
  const Bytes gxt = make_gxt({{"LANDSTK", "Landstalker"}, {"TITLE_1", "Second Mission"}});
  const std::string ide =
      "# vehicles\ncars\n400, landstal, landstal, car, LANDSTAL, LANDSTK, null, richfamily, 10, 7, 0\n"
      "537, freight, freight, train, FREIGHT, FREIGHT, null, ignore, 1, 0, 0\n"
      "468, sanchez, sanchez, bike, SANCHEZ, NOTEXT, null, motorbike, 10, 0, 0\nend\n";
  const Bytes scm = make_scm(), img = make_img();
  game::GameCatalog cat;
  cat.load_parts(gxt, ide, scm, img);
  CHECK(cat.vehicles().size() == 3);
  const game::VehicleInfo* v = cat.find_vehicle("landstalker");
  CHECK(v && v->model == 400 && v->kind == "car" && v->model_name == "landstal");
  CHECK(cat.find_vehicle("468") && cat.find_vehicle("468")->name == "sanchez");  // no text: the model name
  CHECK(cat.missions().size() == 2);
  CHECK(cat.missions().size() == 2 && cat.missions()[0].script == "FIRST" && cat.missions()[0].title.empty());
  CHECK(cat.missions().size() == 2 && cat.missions()[1].script == "SECOND" &&
        cat.missions()[1].title == "Second Mission");
  CHECK(cat.find_mission("second") && cat.find_mission("1") == cat.find_mission("SECOND"));
  CHECK(cat.cutscenes() == std::vector<std::string>({"INTRO1A", "SWEET1A"}));
}

static void test_commands() {
  auto ctx = std::make_unique<Context>();
  std::vector<uint8_t> ram(kRdramSize);
  ctx->rdram = ram.data();
  game::ScriptBridge bridge(*ctx);
  game::GameCatalog cat;
  const std::string ide = "cars\n400, landstal, landstal, car, LANDSTAL, LANDSTK, null, x, 1, 0, 0\n"
                          "537, freight, freight, train, FREIGHT, FREIGHT, null, x, 1, 0, 0\nend\n";
  cat.load_parts({}, ide, {}, make_img());
  game::DevTools tools(*ctx, bridge, cat);
  std::string err;

  auto time = tools.compile("time 12 30", &err);
  CHECK(time && *time == Bytes({0x00, 0x00, 0xC0, 0x00, 0x04, 12, 0x04, 30, 0x4E, 0x00}));
  CHECK(!tools.compile("time 25 0", &err));
  CHECK(!tools.compile("weather 99", &err));
  CHECK(!tools.compile("car freight", &err));  // trains are refused
  auto car = tools.compile("car landstal", &err);
  CHECK(car && car->size() < game::ScriptBridge::kSlotSize);
  CHECK(car && (*car)[2] == 0x47 && (*car)[3] == 0x02);  // request_model first
  auto tp = tools.compile("tp 100 -200", &err);
  CHECK(tp && tp->back() == 0x00 && (*tp)[tp->size() - 2] == 0x4E);
  CHECK(tools.compile("cutscene intro1a", &err));
  CHECK(!tools.compile("cutscene nothere", &err));
  for (int pack = 1; pack <= 3; ++pack) {
    auto w = tools.compile("weapons " + std::to_string(pack), &err);
    CHECK(w && w->size() <= game::ScriptBridge::kSlotSize);
  }
  CHECK(!tools.compile("bogus", &err));

  // Without a game, commands are refused and the clock commands still work.
  std::string msg;
  CHECK(!tools.execute("health", &msg));
  CHECK(tools.execute("freeze on", &msg) && tools.clock_frozen());
  CHECK(tools.execute("freeze off", &msg) && !tools.clock_frozen());
}

int main() {
  test_writer();
  test_split();
  test_game_text();
  test_catalog();
  test_commands();
  std::printf("%d passed, %d failed\n", g_ok, g_fail);
  return g_fail ? 1 : 0;
}
