// SPDX-License-Identifier: GPL-3.0-or-later
//
// The in-game developer menu: Dear ImGui windows drawn by the host display's
// overlay (F1). Every button runs a game::DevTools command, so the console
// tab shows (and accepts) the same commands the buttons send.
#pragma once
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "game/dev_tools.h"
#include "game/game_catalog.h"

namespace ballas::devmenu {

// What the runner offers the menu beyond the game itself.
struct Host {
  struct Toggle {
    std::string label;
    std::string help;
    std::function<bool()> get;
    std::function<void(bool)> set;
  };
  std::vector<Toggle> toggles;          // renderer and debug switches (Debug tab)
  // A choice between named options (Debug tab), such as the renderer's views.
  struct Choice {
    std::string label;
    std::string help;
    std::vector<std::string> options;
    std::vector<std::string> option_help;  // one per option, or empty
    std::function<int()> get;
    std::function<void(int)> set;
  };
  std::vector<Choice> choices;
  std::function<std::string()> stats;   // lines for the Debug tab
  std::function<void()> performance_tab; // draws the Performance tab (perf_overlay.h); empty: no tab
  std::string bookmarks_path;           // saved teleport spots ("x y z name" lines); empty: not saved
};

class DevMenu {
 public:
  DevMenu(game::DevTools& tools, const game::GameCatalog& catalog, Host host);

  // The ImGui calls for one frame (between NewFrame and Render).
  void draw();

  // Runs a command and logs its result in the console.
  void run(const std::string& command);

 private:
  struct Bookmark {
    std::string name;
    float x, y, z;
  };
  void draw_status(const game::GameStatus& st);
  void tab_player(const game::GameStatus& st);
  void tab_world(const game::GameStatus& st);
  void tab_vehicles();
  void tab_teleport(const game::GameStatus& st);
  void tab_missions(const game::GameStatus& st);
  void tab_cutscenes();
  void tab_debug(const game::GameStatus& st);
  void tab_console();
  void load_bookmarks();
  void save_bookmarks() const;

  game::DevTools& tools_;
  const game::GameCatalog& catalog_;
  Host host_;
  std::deque<std::string> log_;
  bool scroll_log_ = false;
  char console_input_[256] = {};
  char filter_[64] = {};
  char bookmark_name_[64] = {};
  float tp_[3] = {2495.0f, -1687.0f, 0.0f};
  bool tp_ground_ = true;
  int hour_ = 12, minute_ = 0;
  int weather_ = 0;
  float speed_ = 1.0f;
  int money_ = 10000;
  int wanted_ = 0;
  std::vector<Bookmark> bookmarks_;
};

}  // namespace ballas::devmenu
