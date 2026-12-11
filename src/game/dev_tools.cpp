// SPDX-License-Identifier: GPL-3.0-or-later
#include "game/dev_tools.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "game/sa_gameplay.h"
#include "game/scm.h"
#include "runtime/memory.h"

namespace ballas::game {

namespace gp = sa::gameplay;
using scm::Writer;

namespace {

constexpr const char* kScriptName = "devmenu";
// Cutscenes run under their own name, so that nothing that would clash with
// one (a mission, which often opens with its own cutscene, or a second
// cutscene) starts until it has been cleared.
constexpr const char* kCutsceneScriptName = "devcut";

std::string lower(std::string_view s) {
  std::string out(s);
  for (char& ch : out) ch = char(std::tolower(uint8_t(ch)));
  return out;
}

std::optional<int> parse_int(std::string_view s) {
  int v = 0;
  const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc() || p != s.data() + s.size()) return std::nullopt;
  return v;
}

std::optional<float> parse_float(std::string_view s) {
  // from_chars for float is not in every standard library yet.
  std::string t(s);
  char* end = nullptr;
  const float v = std::strtof(t.c_str(), &end);
  if (t.empty() || end != t.c_str() + t.size() || !std::isfinite(v)) return std::nullopt;
  return v;
}

std::optional<bool> parse_on_off(std::string_view s) {
  const std::string v = lower(s);
  if (v == "on" || v == "1" || v == "true") return true;
  if (v == "off" || v == "0" || v == "false") return false;
  return std::nullopt;
}

std::string join(const std::vector<std::string>& w, size_t from) {
  std::string s;
  for (size_t k = from; k < w.size(); ++k) s += (k > from ? " " : "") + w[k];
  return s;
}

// The player's ped and player handles, as the main script keeps them.
Writer& actor(Writer& w) { return w.global(gp::kGlobalPlayerActor); }
Writer& player(Writer& w) { return w.global(gp::kGlobalPlayerChar); }

// Waits until a condition opcode (with one integer parameter, or none) holds.
void wait_until(Writer& w, uint16_t condition, std::optional<int> arg = std::nullopt) {
  const auto again = w.label();
  w.bind(again);
  w.op(sa::op::kWait).i(0);
  w.op(sa::op::kAndOr).i(0);
  w.op(condition);
  if (arg) w.i(*arg);
  w.op(sa::op::kGotoIfFalse).target(again);
}

void load_model(Writer& w, int model) {
  w.op(sa::op::kRequestModel).i(model);
  w.op(sa::op::kLoadAllModelsNow);
  wait_until(w, sa::op::kHasModelLoaded, model);
}

void teleport(Writer& w, float x, float y, std::optional<float> z) {
  // Outdoors: leave any interior first.
  w.op(sa::op::kSelectInterior).i(0);
  actor(w.op(sa::op::kSetCharInterior)).i(0);
  w.op(sa::op::kRequestCollision).f(x).f(y);
  w.op(sa::op::kLoadScene).f(x).f(y).f(z.value_or(20.0f));
  if (z) {
    actor(w.op(sa::op::kSetCharCoordinates)).f(x).f(y).f(*z);
  } else {
    // Move there first so the world streams in around the player, give it
    // a moment, then land on the highest ground at (x, y), plus a metre.
    actor(w.op(sa::op::kSetCharCoordinates)).f(x).f(y).f(500.0f);
    w.op(sa::op::kWait).i(500);
    w.op(sa::op::kRequestCollision).f(x).f(y);
    w.op(sa::op::kLoadScene).f(x).f(y).f(20.0f);
    w.op(sa::op::kGetGroundZ).f(x).f(y).f(1000.0f).local(0);
    w.op(sa::op::kAddFloatLocal).local(0).f(1.0f);
    actor(w.op(sa::op::kSetCharCoordinates)).f(x).f(y).local(0);
  }
  w.op(sa::op::kSetCameraBehindPlayer);
  w.op(sa::op::kRestoreCameraJumpcut);
}

void give_weapon(Writer& w, const WeaponInfo& weapon, int ammo) {
  load_model(w, weapon.model);
  actor(w.op(sa::op::kGiveWeaponToChar)).i(weapon.type).i(ammo);
  w.op(sa::op::kMarkModelAsNoLongerNeeded).i(weapon.model);
}

const WeaponInfo* find_weapon(int type) {
  for (const WeaponInfo& w : weapons())
    if (w.type == type) return &w;
  return nullptr;
}

constexpr int kWeaponPacks[3][8] = {
    {5, 22, 25, 28, 30, 33, 35, 16},
    {4, 24, 27, 29, 31, 34, 36, 18},
    {9, 23, 26, 32, 38, 37, 39, 46},
};

}  // namespace

std::vector<std::string> split_command(std::string_view line) {
  std::vector<std::string> out;
  size_t k = 0;
  while (k < line.size()) {
    while (k < line.size() && std::isspace(uint8_t(line[k]))) ++k;
    if (k >= line.size()) break;
    std::string word;
    if (line[k] == '"' || line[k] == '\'') {
      const char q = line[k++];
      while (k < line.size() && line[k] != q) word += line[k++];
      ++k;
    } else {
      while (k < line.size() && !std::isspace(uint8_t(line[k]))) word += line[k++];
    }
    out.push_back(std::move(word));
  }
  return out;
}

DevTools::DevTools(Context& c, ScriptBridge& bridge, const GameCatalog& catalog)
    : c_(c), bridge_(bridge), catalog_(catalog) {}

const char* DevTools::help() {
  return "time <h> <m> | freeze on|off | weather <0-22>|release | speed <scale>\n"
         "tp <x> <y> [z] | place <n|name> | car <model id|name> | weapon <type> [ammo] | weapons <1-3>\n"
         "health | armour | money <amount> | wanted <0-6> | neverwanted on|off | god on|off\n"
         "jetpack | fixcar | mission <n|script|title> | failmission | cutscene <name> | save | where | help";
}

GameStatus DevTools::status() const {
  GameStatus s;
  auto rd8 = [&](uint32_t a) { return mem::read<uint8_t>(c_, a); };
  auto rd16 = [&](uint32_t a) { return mem::read<int16_t>(c_, a); };
  auto rd32 = [&](uint32_t a) { return mem::read<uint32_t>(c_, a); };
  auto rdf = [&](uint32_t a) { return mem::read<float>(c_, a); };
  s.hour = rd8(gp::kGp + gp::kClockHoursGp);
  s.minute = rd8(gp::kGp + gp::kClockMinutesGp);
  s.weather_old = rd16(gp::kGp + gp::kWeatherOldGp);
  s.weather_new = rd16(gp::kGp + gp::kWeatherNewGp);
  s.weather_forced = rd16(gp::kGp + gp::kWeatherForcedGp);
  s.on_mission = rd32(gp::kScriptSpace + gp::kGlobalOnMission) != 0;
  // The player: in game once the main script runs and $PLAYER_ACTOR names a
  // live ped.
  const uint32_t pool = rd32(gp::kGp + gp::kPedPoolGp);
  const uint32_t handle = rd32(gp::kScriptSpace + gp::kGlobalPlayerActor);
  if (pool && pool < kRdramSize && handle && rd32(gp::kGp + gp::kActiveScriptsGp)) {
    const uint32_t objects = rd32(pool), flags = rd32(pool + 4), size = rd32(pool + 8);
    const uint32_t index = handle >> 8;
    if (objects && index < size && !(rd8(flags + index) & 0x80)) {
      s.in_game = true;
      const uint32_t matrix = rd32(objects + index * gp::kPedSize + gp::kPlaceableMatrix);
      if (matrix && matrix < kRdramSize) {
        s.have_position = true;
        s.x = rdf(matrix + 0x30);
        s.y = rdf(matrix + 0x34);
        s.z = rdf(matrix + 0x38);
        const float fx = rdf(matrix + 0x10), fy = rdf(matrix + 0x14);
        s.heading = std::fmod(std::atan2(-fx, fy) * 57.29578f + 360.0f, 360.0f);
      }
    }
  }
  return s;
}

void DevTools::tick() {
  if (!frozen_clock_) return;
  mem::write<uint8_t>(c_, gp::kGp + gp::kClockHoursGp, uint8_t(frozen_clock_->first));
  mem::write<uint8_t>(c_, gp::kGp + gp::kClockMinutesGp, uint8_t(frozen_clock_->second));
  mem::write<uint16_t>(c_, gp::kGp + gp::kClockSecondsGp, 0);
}

bool DevTools::run_script(const char* name, std::vector<uint8_t> code, std::string* message, std::string done) {
  if (!bridge_.installed()) {
    if (message) *message = "the script bridge is not ready yet (the game is still starting)";
    return false;
  }
  if (!bridge_.run(name, std::move(code))) {
    if (message) *message = "script too long";
    return false;
  }
  if (message) *message = std::move(done);
  return true;
}

std::optional<std::vector<uint8_t>> DevTools::compile(std::string_view line, std::string* error) {
  const std::vector<std::string> w = split_command(line);
  auto fail = [&](std::string why) -> std::optional<std::vector<uint8_t>> {
    if (error) *error = std::move(why);
    return std::nullopt;
  };
  if (w.empty()) return fail("empty command");
  const std::string cmd = lower(w[0]);
  Writer s;
  auto int_arg = [&](size_t k) { return k < w.size() ? parse_int(w[k]) : std::nullopt; };
  auto float_arg = [&](size_t k) { return k < w.size() ? parse_float(w[k]) : std::nullopt; };

  if (cmd == "time") {
    const auto h = int_arg(1), m = w.size() > 2 ? int_arg(2) : std::optional<int>(0);
    if (!h || !m || *h < 0 || *h > 23 || *m < 0 || *m > 59) return fail("usage: time <0-23> [0-59]");
    s.op(sa::op::kSetTimeOfDay).i(*h).i(*m);
  } else if (cmd == "weather") {
    if (w.size() > 1 && lower(w[1]) == "release") {
      s.op(sa::op::kReleaseWeather);
    } else {
      const auto n = int_arg(1);
      if (!n || *n < 0 || *n >= int(weather_names().size())) return fail("usage: weather <0-22>|release");
      s.op(sa::op::kForceWeatherNow).i(*n);
    }
  } else if (cmd == "speed") {
    const auto v = float_arg(1);
    if (!v || *v <= 0.0f || *v > 10.0f) return fail("usage: speed <0.1-10>");
    s.op(sa::op::kSetTimeScale).f(*v);
  } else if (cmd == "tp") {
    const auto x = float_arg(1), y = float_arg(2);
    if (!x || !y || (w.size() > 3 && !float_arg(3))) return fail("usage: tp <x> <y> [z]");
    teleport(s, *x, *y, w.size() > 3 ? float_arg(3) : std::nullopt);
  } else if (cmd == "place") {
    const std::string key = lower(join(w, 1));
    const PlaceInfo* place = nullptr;
    if (const auto n = parse_int(key); n && *n >= 0 && *n < int(places().size())) place = &places()[*n];
    for (const PlaceInfo& p : places())
      if (!place && !key.empty() && lower(p.name).find(key) != std::string::npos) place = &p;
    if (!place) return fail("unknown place (see the Teleport tab)");
    teleport(s, place->x, place->y, std::nullopt);
  } else if (cmd == "car") {
    const VehicleInfo* v = catalog_.find_vehicle(join(w, 1));
    if (!v) return fail("unknown vehicle: give a model id (400-611) or a name");
    if (v->kind == "train") return fail("trains run on their tracks: they cannot be spawned this way");
    load_model(s, v->model);
    actor(s.op(sa::op::kGetOffsetFromCharInWorld)).f(0.0f).f(5.0f).f(0.0f).local(0).local(1).local(2);
    s.op(sa::op::kCreateCar).i(v->model).local(0).local(1).local(2).local(3);
    actor(s.op(sa::op::kGetCharHeading)).local(4);
    s.op(sa::op::kSetCarHeading).local(3).local(4);
    s.op(sa::op::kMarkModelAsNoLongerNeeded).i(v->model);
    s.op(sa::op::kMarkCarAsNoLongerNeeded).local(3);
  } else if (cmd == "weapon") {
    const auto t = int_arg(1);
    const WeaponInfo* weapon = t ? find_weapon(*t) : nullptr;
    if (!weapon) return fail("usage: weapon <type> [ammo] (types in the Player tab)");
    give_weapon(s, *weapon, w.size() > 2 && int_arg(2) ? *int_arg(2) : weapon->ammo);
  } else if (cmd == "weapons") {
    const auto n = int_arg(1);
    if (!n || *n < 1 || *n > 3) return fail("usage: weapons <1-3>");
    for (int type : kWeaponPacks[*n - 1])
      if (const WeaponInfo* weapon = find_weapon(type)) give_weapon(s, *weapon, weapon->ammo);
  } else if (cmd == "health") {
    actor(s.op(sa::op::kSetCharHealth)).i(100);
  } else if (cmd == "armour" || cmd == "armor") {
    actor(s.op(sa::op::kAddArmourToChar)).i(100);
  } else if (cmd == "money") {
    const auto n = int_arg(1);
    if (!n) return fail("usage: money <amount> (negative takes money)");
    player(s.op(sa::op::kAddScore)).i(*n);
  } else if (cmd == "wanted") {
    const auto n = int_arg(1);
    if (!n || *n < 0 || *n > 6) return fail("usage: wanted <0-6>");
    if (*n == 0) player(s.op(sa::op::kClearWantedLevel));
    else player(s.op(sa::op::kAlterWantedLevel)).i(*n);
  } else if (cmd == "neverwanted") {
    const auto on = w.size() > 1 ? parse_on_off(w[1]) : std::nullopt;
    if (!on) return fail("usage: neverwanted on|off");
    s.op(sa::op::kSetMaxWantedLevel).i(*on ? 0 : 6);
    if (*on) player(s.op(sa::op::kClearWantedLevel));
  } else if (cmd == "god") {
    const auto on = w.size() > 1 ? parse_on_off(w[1]) : std::nullopt;
    if (!on) return fail("usage: god on|off");
    const int v = *on ? 1 : 0;
    actor(s.op(sa::op::kSetCharProofs)).i(v).i(v).i(v).i(v).i(v);
    if (*on) actor(s.op(sa::op::kSetCharHealth)).i(100);
  } else if (cmd == "jetpack") {
    actor(s.op(sa::op::kTaskJetpack));
  } else if (cmd == "fixcar") {
    const auto done = s.label();
    s.op(sa::op::kAndOr).i(0);
    actor(s.op(sa::op::kIsCharInAnyCar));
    s.op(sa::op::kGotoIfFalse).target(done);
    actor(s.op(sa::op::kStoreCarCharIsInNoSave)).local(0);
    s.op(sa::op::kFixCar).local(0);
    s.bind(done);
  } else if (cmd == "mission") {
    const MissionInfo* m = catalog_.find_mission(join(w, 1));
    if (!m) return fail("unknown mission (see the Missions tab)");
    s.op(sa::op::kLaunchMission).i(m->index);
  } else if (cmd == "save") {
    s.op(sa::op::kActivateSaveMenu);
  } else if (cmd == "failmission") {
    s.op(sa::op::kFailCurrentMission);
  } else if (cmd == "cutscene") {
    if (w.size() < 2 || w[1].empty() || w[1].size() > 7) return fail("usage: cutscene <name> (see the Cutscenes tab)");
    std::string name = w[1];
    for (char& ch : name) ch = char(std::toupper(uint8_t(ch)));
    if (!catalog_.cutscenes().empty() &&
        std::find(catalog_.cutscenes().begin(), catalog_.cutscenes().end(), name) == catalog_.cutscenes().end())
      return fail("no cutscene named " + name + " on the disc");
    player(s.op(sa::op::kSetPlayerControl)).i(0);
    s.op(sa::op::kLoadCutscene).text(name);
    wait_until(s, sa::op::kHasCutsceneLoaded);
    s.op(sa::op::kStartCutscene);
    s.op(sa::op::kDoFade).i(500).i(1);
    wait_until(s, sa::op::kHasCutsceneFinished);
    s.op(sa::op::kClearCutscene);
    s.op(sa::op::kSetCameraBehindPlayer);
    s.op(sa::op::kRestoreCameraJumpcut);
    s.op(sa::op::kDoFade).i(500).i(1);
    player(s.op(sa::op::kSetPlayerControl)).i(1);
  } else {
    return fail("unknown command \"" + w[0] + "\" (try help)");
  }
  s.op(sa::op::kTerminate);
  return s.finish();
}

bool DevTools::execute(std::string_view line, std::string* message) {
  const std::vector<std::string> w = split_command(line);
  auto reply = [&](bool ok, std::string text) {
    if (message) *message = std::move(text);
    return ok;
  };
  if (w.empty()) return reply(false, "empty command");
  const std::string cmd = lower(w[0]);
  const GameStatus st = status();

  // Commands that need no script.
  if (cmd == "help") return reply(true, help());
  if (cmd == "where") {
    if (!st.have_position) return reply(false, "no player position yet");
    char buf[96];
    std::snprintf(buf, sizeof buf, "%.2f %.2f %.2f heading %.0f", st.x, st.y, st.z, st.heading);
    return reply(true, buf);
  }
  if (cmd == "freeze") {
    const auto on = w.size() > 1 ? parse_on_off(w[1]) : std::nullopt;
    if (!on) return reply(false, "usage: freeze on|off");
    if (*on) frozen_clock_ = std::make_pair(st.hour, st.minute);
    else frozen_clock_.reset();
    return reply(true, *on ? "clock frozen" : "clock running");
  }

  if (!st.in_game) return reply(false, "not in the game yet: start or load a game first");
  if (cmd == "mission" && st.on_mission) return reply(false, "a mission is running: fail it first (failmission)");
  if (cmd == "cutscene" && st.on_mission) return reply(false, "a mission is running: cutscenes would clash with it");
  if (cmd == "save" && st.on_mission) return reply(false, "a mission is running: the game saves only outside missions");
  if ((cmd == "mission" || cmd == "cutscene") && bridge_.running(kCutsceneScriptName))
    return reply(false, "a cutscene is still playing: wait for it to end");

  std::string error;
  auto code = compile(line, &error);
  if (!code) return reply(false, error);

  std::string done = "done: " + join(w, 0);
  if (cmd == "time" && frozen_clock_) {
    frozen_clock_ = std::make_pair(*parse_int(w[1]), w.size() > 2 ? *parse_int(w[2]) : 0);
  } else if (cmd == "god") {
    god_mode_ = *parse_on_off(w[1]);
  } else if (cmd == "neverwanted") {
    never_wanted_ = *parse_on_off(w[1]);
  } else if (cmd == "speed") {
    time_scale_ = *parse_float(w[1]);
  } else if (cmd == "mission") {
    const MissionInfo* m = catalog_.find_mission(join(w, 1));
    done = "starting mission " + std::to_string(m->index) + " " + m->script +
           (m->title.empty() ? "" : " (" + m->title + ")");
  }
  return run_script(cmd == "cutscene" ? kCutsceneScriptName : kScriptName, std::move(*code), message, std::move(done));
}

}  // namespace ballas::game
