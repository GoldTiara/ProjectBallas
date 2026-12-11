// SPDX-License-Identifier: GPL-3.0-or-later
//
// The PC release's textures as a texture source for the high-level renderer
// (option pc_textures): the user's own copy of the game, read where it is.
//
// Reading a dictionary from the archives and decoding its textures takes
// tens of milliseconds, too long for the game's thread (the frame it draws
// would be late, and the game would jump). So textures are loaded on a
// thread of their own: find() answers kPending the first time and the
// renderer uses the game's own texture until the PC one is ready. With
// set_synchronous (deterministic runs), find() loads at once.
#pragma once
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "assets/pc_textures.h"
#include "hlr/frame.h"

namespace ballas::hlr {

class PcTextureSource : public TextureSource {
 public:
  PcTextureSource() = default;
  ~PcTextureSource() override;
  PcTextureSource(const PcTextureSource&) = delete;
  PcTextureSource& operator=(const PcTextureSource&) = delete;

  // Indexes the game folder; false with error set when it is not one.
  bool open(const std::string& game_dir, std::string& error) { return pc_.open(game_dir, error); }
  size_t dictionaries() const { return pc_.dictionaries(); }
  // Loads textures in find() itself, so runs repeat exactly.
  void set_synchronous(bool on) { synchronous_ = on; }

  Lookup find(uint32_t txd_key, std::string_view name, Image& out) override;

 private:
  struct Request {
    uint32_t key = 0;
    std::string name;  // lower case
  };
  struct Result {
    bool found = false;
    assets::RgbaImage image;
  };
  static std::string id(uint32_t key, const std::string& name);
  void run();

  assets::PcTextures pc_;
  bool synchronous_ = false;
  std::mutex mutex_;
  std::condition_variable wake_;
  std::thread worker_;
  bool stop_ = false;
  std::deque<Request> queue_;
  std::unordered_set<std::string> queued_;   // requested and not yet taken
  std::unordered_map<std::string, Result> done_;  // loaded, not yet taken
  std::unordered_set<std::string> missing_;  // not in the folder
};

}  // namespace ballas::hlr
