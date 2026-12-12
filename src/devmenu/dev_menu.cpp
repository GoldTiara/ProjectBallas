// SPDX-License-Identifier: GPL-3.0-or-later
#include "devmenu/dev_menu.h"

#include <imgui.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace ballas::devmenu {

namespace {

constexpr size_t kLogLines = 200;

bool contains_ci(std::string_view text, std::string_view needle) {
  if (needle.empty()) return true;
  auto it = std::search(text.begin(), text.end(), needle.begin(), needle.end(),
                        [](char a, char b) { return std::tolower(uint8_t(a)) == std::tolower(uint8_t(b)); });
  return it != text.end();
}

std::string fmt(const char* f, auto... args) {
  char buf[256];
  std::snprintf(buf, sizeof buf, f, args...);
  return buf;
}

const char* weather_name(int n) {
  const auto names = game::weather_names();
  return n >= 0 && n < int(names.size()) ? names[n] : "?";
}

void help_marker(const char* text) {
  ImGui::SameLine();
  ImGui::TextDisabled("(?)");
  if (ImGui::BeginItemTooltip()) {
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
  }
}

}  // namespace

DevMenu::DevMenu(game::DevTools& tools, const game::GameCatalog& catalog, Host host)
    : tools_(tools), catalog_(catalog), host_(std::move(host)) {
  load_bookmarks();
  log_.push_back("Developer menu. F1 closes it. Type help in the console for the commands.");
}

void DevMenu::run(const std::string& command) {
  std::string message;
  const bool ok = tools_.execute(command, &message);
  log_.push_back("> " + command);
  std::istringstream lines(message);
  for (std::string line; std::getline(lines, line);) log_.push_back((ok ? "  " : "  ! ") + line);
  while (log_.size() > kLogLines) log_.pop_front();
  scroll_log_ = true;
  std::fprintf(stderr, "[dev] %s: %s\n", command.c_str(), message.c_str());
}

void DevMenu::draw() {
  const game::GameStatus st = tools_.status();
  const ImGuiViewport* vp = ImGui::GetMainViewport();
  ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + 16, vp->WorkPos.y + 16), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(560, 640), ImGuiCond_FirstUseEver);
  if (!ImGui::Begin("Developer menu  (F1)")) {
    ImGui::End();
    return;
  }
  draw_status(st);
  ImGui::Separator();
  if (ImGui::BeginTabBar("tabs")) {
    if (ImGui::BeginTabItem("Player")) {
      tab_player(st);
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("World")) {
      tab_world(st);
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Vehicles")) {
      tab_vehicles();
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Teleport")) {
      tab_teleport(st);
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Missions")) {
      tab_missions(st);
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Cutscenes")) {
      tab_cutscenes();
      ImGui::EndTabItem();
    }
    if (host_.performance_tab && ImGui::BeginTabItem("Performance")) {
      host_.performance_tab();
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Debug")) {
      tab_debug(st);
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Console")) {
      tab_console();
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }
  ImGui::End();
}

void DevMenu::draw_status(const game::GameStatus& st) {
  if (!st.in_game) {
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "Not in the game yet: most actions wait for a started game.");
    return;
  }
  ImGui::Text("%02d:%02d%s   %s%s", st.hour, st.minute, tools_.clock_frozen() ? " (frozen)" : "",
              weather_name(st.weather_new), st.weather_forced >= 0 ? " (forced)" : "");
  ImGui::SameLine(ImGui::GetContentRegionAvail().x - 120);
  if (st.on_mission) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), "on a mission");
  if (st.have_position)
    ImGui::Text("Position %.1f, %.1f, %.1f   heading %.0f", st.x, st.y, st.z, st.heading);
}

void DevMenu::tab_player(const game::GameStatus&) {
  ImGui::SeparatorText("Health");
  if (ImGui::Button("Full health")) run("health");
  ImGui::SameLine();
  if (ImGui::Button("Full armour")) run("armour");
  ImGui::SameLine();
  if (ImGui::Button("Repair vehicle")) run("fixcar");
  ImGui::SameLine();
  if (ImGui::Button("Save game")) run("save");
  help_marker("Opens the game's save screen here, as a safehouse's save point does (not during a mission).");
  bool god = tools_.god_mode();
  if (ImGui::Checkbox("God mode", &god)) run(god ? "god on" : "god off");
  help_marker("Bullet, fire, explosion, collision and melee proof. Falls and drowning still hurt.");

  ImGui::SeparatorText("Money and police");
  ImGui::SetNextItemWidth(160);
  ImGui::InputInt("##money", &money_, 1000, 10000);
  ImGui::SameLine();
  if (ImGui::Button("Add money")) run(fmt("money %d", money_));
  ImGui::SameLine();
  if (ImGui::Button("+ $1,000,000")) run("money 1000000");
  ImGui::SetNextItemWidth(160);
  ImGui::SliderInt("##wanted", &wanted_, 0, 6, "%d stars");
  ImGui::SameLine();
  if (ImGui::Button("Set wanted level")) run(fmt("wanted %d", wanted_));
  ImGui::SameLine();
  if (ImGui::Button("Clear")) run("wanted 0");
  bool never = tools_.never_wanted();
  if (ImGui::Checkbox("Never wanted", &never)) run(never ? "neverwanted on" : "neverwanted off");

  ImGui::SeparatorText("Weapons");
  if (ImGui::Button("Pack 1")) run("weapons 1");
  ImGui::SameLine();
  if (ImGui::Button("Pack 2")) run("weapons 2");
  ImGui::SameLine();
  if (ImGui::Button("Pack 3")) run("weapons 3");
  ImGui::SameLine();
  if (ImGui::Button("Jetpack")) run("jetpack");
  ImGui::SameLine();
  if (ImGui::Button("Parachute")) run("weapon 46");
  if (ImGui::BeginChild("weapons", ImVec2(0, 0), ImGuiChildFlags_Borders)) {
    for (const game::WeaponInfo& w : game::weapons()) {
      ImGui::PushID(w.type);
      if (ImGui::Selectable(fmt("%-22s type %d", w.name, w.type).c_str(), false,
                            ImGuiSelectableFlags_AllowDoubleClick) &&
          ImGui::IsMouseDoubleClicked(0))
        run(fmt("weapon %d", w.type));
      if (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_Enter)) run(fmt("weapon %d", w.type));
      ImGui::PopID();
    }
  }
  ImGui::EndChild();
}

void DevMenu::tab_world(const game::GameStatus& st) {
  ImGui::SeparatorText("Time");
  ImGui::SetNextItemWidth(120);
  ImGui::SliderInt("hour", &hour_, 0, 23);
  ImGui::SameLine();
  ImGui::SetNextItemWidth(120);
  ImGui::SliderInt("minute", &minute_, 0, 59);
  ImGui::SameLine();
  if (ImGui::Button("Set time")) run(fmt("time %d %d", hour_, minute_));
  for (int h : {0, 6, 12, 18, 21}) {
    if (ImGui::Button(fmt("%02d:00", h).c_str())) run(fmt("time %d 0", h));
    ImGui::SameLine();
  }
  bool frozen = tools_.clock_frozen();
  if (ImGui::Checkbox("Freeze clock", &frozen)) run(frozen ? "freeze on" : "freeze off");

  ImGui::SeparatorText("Weather");
  const auto names = game::weather_names();
  ImGui::SetNextItemWidth(240);
  if (ImGui::BeginCombo("##weather", fmt("%d  %s", weather_, names[weather_]).c_str())) {
    for (int k = 0; k < int(names.size()); ++k)
      if (ImGui::Selectable(fmt("%d  %s", k, names[k]).c_str(), k == weather_)) weather_ = k;
    ImGui::EndCombo();
  }
  ImGui::SameLine();
  if (ImGui::Button("Set weather")) run(fmt("weather %d", weather_));
  ImGui::SameLine();
  if (ImGui::Button("Release")) run("weather release");
  help_marker("Set weather holds it until released; release lets the game change it again.");
  ImGui::Text("Now: %s -> %s", weather_name(st.weather_old), weather_name(st.weather_new));

  ImGui::SeparatorText("Game speed");
  ImGui::SetNextItemWidth(240);
  ImGui::SliderFloat("##speed", &speed_, 0.1f, 3.0f, "%.2fx");
  ImGui::SameLine();
  if (ImGui::Button("Set speed")) run(fmt("speed %.2f", speed_));
  ImGui::SameLine();
  if (ImGui::Button("Normal")) {
    speed_ = 1.0f;
    run("speed 1");
  }
  help_marker("The game's own time scale (slow motion or fast forward), as missions use it.");
}

void DevMenu::tab_vehicles() {
  ImGui::SetNextItemWidth(-1);
  ImGui::InputTextWithHint("##filter", "filter (name, model or class)", filter_, sizeof filter_);
  ImGui::TextDisabled("Double-click (or Enter) spawns the vehicle in front of the player.");
  if (catalog_.vehicles().empty()) ImGui::TextDisabled("No vehicle list (DATA/VEHICLES.IDE was not read).");
  if (ImGui::BeginTable("vehicles", 3,
                        ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersOuter)) {
    ImGui::TableSetupColumn("Name");
    ImGui::TableSetupColumn("Model", ImGuiTableColumnFlags_WidthFixed, 130);
    ImGui::TableSetupColumn("Class", ImGuiTableColumnFlags_WidthFixed, 70);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    for (const game::VehicleInfo& v : catalog_.vehicles()) {
      if (!contains_ci(v.name, filter_) && !contains_ci(v.model_name, filter_) && !contains_ci(v.kind, filter_) &&
          std::to_string(v.model) != filter_)
        continue;
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      ImGui::PushID(v.model);
      if (ImGui::Selectable(v.name.c_str(), false,
                            ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick) &&
          ImGui::IsMouseDoubleClicked(0))
        run(fmt("car %d", v.model));
      if (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_Enter)) run(fmt("car %d", v.model));
      ImGui::PopID();
      ImGui::TableNextColumn();
      ImGui::Text("%d %s", v.model, v.model_name.c_str());
      ImGui::TableNextColumn();
      ImGui::TextUnformatted(v.kind.c_str());
    }
    ImGui::EndTable();
  }
}

void DevMenu::tab_teleport(const game::GameStatus& st) {
  ImGui::SeparatorText("Coordinates");
  ImGui::SetNextItemWidth(320);
  ImGui::InputFloat3("##xyz", tp_, "%.1f");
  ImGui::SameLine();
  ImGui::Checkbox("ground", &tp_ground_);
  help_marker("On: the z value is ignored and the player lands on the highest ground at x, y.");
  if (ImGui::Button("Teleport")) {
    if (tp_ground_) run(fmt("tp %.2f %.2f", tp_[0], tp_[1]));
    else run(fmt("tp %.2f %.2f %.2f", tp_[0], tp_[1], tp_[2]));
  }
  ImGui::SameLine();
  if (ImGui::Button("Use current position") && st.have_position) {
    tp_[0] = st.x;
    tp_[1] = st.y;
    tp_[2] = st.z;
  }

  ImGui::SeparatorText("Saved spots");
  ImGui::SetNextItemWidth(220);
  ImGui::InputTextWithHint("##bmname", "name", bookmark_name_, sizeof bookmark_name_);
  ImGui::SameLine();
  ImGui::BeginDisabled(!st.have_position);
  if (ImGui::Button("Save current position")) {
    bookmarks_.push_back({bookmark_name_[0] ? bookmark_name_ : fmt("spot %zu", bookmarks_.size() + 1), st.x, st.y,
                          st.z});
    bookmark_name_[0] = 0;
    save_bookmarks();
  }
  ImGui::EndDisabled();
  int remove = -1;
  for (size_t k = 0; k < bookmarks_.size(); ++k) {
    const Bookmark& b = bookmarks_[k];
    ImGui::PushID(int(k));
    if (ImGui::SmallButton("Go")) run(fmt("tp %.2f %.2f %.2f", b.x, b.y, b.z));
    ImGui::SameLine();
    if (ImGui::SmallButton("Delete")) remove = int(k);
    ImGui::SameLine();
    ImGui::Text("%s  (%.0f, %.0f, %.0f)", b.name.c_str(), b.x, b.y, b.z);
    ImGui::PopID();
  }
  if (remove >= 0) {
    bookmarks_.erase(bookmarks_.begin() + remove);
    save_bookmarks();
  }

  ImGui::SeparatorText("Places");
  if (ImGui::BeginChild("places", ImVec2(0, 0), ImGuiChildFlags_Borders)) {
    const auto places = game::places();
    for (size_t k = 0; k < places.size(); ++k) {
      ImGui::PushID(int(k));
      if (ImGui::Selectable(places[k].name, false, ImGuiSelectableFlags_AllowDoubleClick) &&
          ImGui::IsMouseDoubleClicked(0))
        run(fmt("place %zu", k));
      if (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_Enter)) run(fmt("place %zu", k));
      ImGui::PopID();
    }
  }
  ImGui::EndChild();
}

void DevMenu::tab_missions(const game::GameStatus& st) {
  if (st.on_mission) {
    ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), "A mission is running.");
    ImGui::SameLine();
    if (ImGui::Button("Fail current mission")) run("failmission");
  } else {
    ImGui::TextDisabled("No mission running.");
  }
  ImGui::TextWrapped(
      "Double-click starts a mission now, out of story order: it may expect things an earlier mission sets up. "
      "Keep a save from before experimenting.");
  ImGui::SetNextItemWidth(-1);
  ImGui::InputTextWithHint("##mfilter", "filter", filter_, sizeof filter_);
  if (ImGui::BeginTable("missions", 3,
                        ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersOuter)) {
    ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 36);
    ImGui::TableSetupColumn("Script", ImGuiTableColumnFlags_WidthFixed, 90);
    ImGui::TableSetupColumn("Title");
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    for (const game::MissionInfo& m : catalog_.missions()) {
      if (!contains_ci(m.script, filter_) && !contains_ci(m.title, filter_)) continue;
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      ImGui::PushID(m.index);
      if (ImGui::Selectable(std::to_string(m.index).c_str(), false,
                            ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick) &&
          ImGui::IsMouseDoubleClicked(0))
        run(fmt("mission %d", m.index));
      if (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_Enter)) run(fmt("mission %d", m.index));
      ImGui::PopID();
      ImGui::TableNextColumn();
      ImGui::TextUnformatted(m.script.c_str());
      ImGui::TableNextColumn();
      ImGui::TextUnformatted(m.title.c_str());
    }
    ImGui::EndTable();
  }
}

void DevMenu::tab_cutscenes() {
  ImGui::TextWrapped("Double-click plays a cutscene where the player stands; control comes back when it ends.");
  ImGui::SetNextItemWidth(-1);
  ImGui::InputTextWithHint("##cfilter", "filter", filter_, sizeof filter_);
  if (ImGui::BeginChild("cutscenes", ImVec2(0, 0), ImGuiChildFlags_Borders)) {
    for (const std::string& name : catalog_.cutscenes()) {
      if (!contains_ci(name, filter_)) continue;
      if (ImGui::Selectable(name.c_str(), false, ImGuiSelectableFlags_AllowDoubleClick) &&
          ImGui::IsMouseDoubleClicked(0))
        run("cutscene " + name);
      if (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_Enter)) run("cutscene " + name);
    }
  }
  ImGui::EndChild();
}

void DevMenu::tab_debug(const game::GameStatus& st) {
  if (!host_.toggles.empty()) ImGui::SeparatorText("Switches");
  for (const Host::Toggle& t : host_.toggles) {
    bool on = t.get();
    if (ImGui::Checkbox(t.label.c_str(), &on)) t.set(on);
    if (!t.help.empty()) help_marker(t.help.c_str());
  }
  for (const Host::Choice& ch : host_.choices) {
    ImGui::SeparatorText(ch.label.c_str());
    if (!ch.help.empty()) {
      ImGui::TextDisabled("%s", ch.help.c_str());
    }
    const int current = ch.get();
    ImGui::PushID(&ch);
    if (ImGui::BeginTable("options", 4)) {
      for (int k = 0; k < int(ch.options.size()); ++k) {
        ImGui::TableNextColumn();
        if (ImGui::RadioButton(ch.options[k].c_str(), current == k)) ch.set(k);
        if (k < int(ch.option_help.size()) && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
          ImGui::SetTooltip("%s", ch.option_help[k].c_str());
      }
      ImGui::EndTable();
    }
    ImGui::PopID();
  }
  ImGui::SeparatorText("Game state");
  ImGui::Text("Clock %02d:%02d   weather old %d new %d forced %d", st.hour, st.minute, st.weather_old,
              st.weather_new, st.weather_forced);
  ImGui::Text("In game: %s   on a mission: %s", st.in_game ? "yes" : "no", st.on_mission ? "yes" : "no");
  ImGui::Text("Time scale set by the menu: %.2f", tools_.time_scale());
  if (host_.stats) {
    ImGui::SeparatorText("Runner");
    ImGui::TextUnformatted(host_.stats().c_str());
  }
}

void DevMenu::tab_console() {
  const float footer = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;
  if (ImGui::BeginChild("log", ImVec2(0, -footer), ImGuiChildFlags_Borders)) {
    for (const std::string& line : log_) {
      const bool error = line.rfind("  !", 0) == 0;
      if (error) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.4f, 1.0f));
      ImGui::TextUnformatted(line.c_str());
      if (error) ImGui::PopStyleColor();
    }
    if (scroll_log_) ImGui::SetScrollHereY(1.0f);
    scroll_log_ = false;
  }
  ImGui::EndChild();
  ImGui::SetNextItemWidth(-1);
  if (ImGui::InputTextWithHint("##cmd", "command (help lists them)", console_input_, sizeof console_input_,
                               ImGuiInputTextFlags_EnterReturnsTrue)) {
    if (console_input_[0]) run(console_input_);
    console_input_[0] = 0;
    ImGui::SetKeyboardFocusHere(-1);
  }
}

void DevMenu::load_bookmarks() {
  if (host_.bookmarks_path.empty()) return;
  std::ifstream in(host_.bookmarks_path);
  for (std::string line; std::getline(in, line);) {
    std::istringstream s(line);
    Bookmark b;
    if (!(s >> b.x >> b.y >> b.z)) continue;
    std::getline(s >> std::ws, b.name);
    bookmarks_.push_back(std::move(b));
  }
}

void DevMenu::save_bookmarks() const {
  if (host_.bookmarks_path.empty()) return;
  std::ofstream out(host_.bookmarks_path);
  for (const Bookmark& b : bookmarks_) out << b.x << ' ' << b.y << ' ' << b.z << ' ' << b.name << '\n';
}

}  // namespace ballas::devmenu
