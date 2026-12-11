// SPDX-License-Identifier: GPL-3.0-or-later
//
// The memory card, as the game sees it through MCSERV (SIF RPC server
// 0x80000400, the XMCSERV numbering: 0x01 GetInfo, 0x02 Open, ...). Instead
// of emulating a card's raw flash, each card is a folder on the host and
// every save a folder in it, so saves can be backed up or copied as files.
// Only the card in slot 1 (port 0) exists; slot 2 reports no card.
#pragma once
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "ee/sif.h"
#include "runtime/context.h"

namespace ballas::iop {

class MemoryCards {
 public:
  // `root` holds the card in slot 1 (created on first use). An empty path
  // means no card in either slot.
  explicit MemoryCards(std::filesystem::path root);
  ~MemoryCards();
  MemoryCards(const MemoryCards&) = delete;
  MemoryCards& operator=(const MemoryCards&) = delete;

  // Handles one RPC call: `ee` is where the game's buffers are.
  std::vector<uint8_t> call(ee::Sif::Call& call, Context& ee);

  // The host folder for a path on the card (relative to the current
  // directory unless it starts with '/'); never outside the card's folder.
  std::filesystem::path host_path(const std::string& card_path) const;

 private:
  struct Entry;  // a directory entry as the game reads it (64 bytes)

  int32_t get_info(const ee::Sif::Call& call, Context& ee);
  int32_t open(const ee::Sif::Call& call);
  int32_t close(uint32_t fd);
  int32_t seek(uint32_t fd, int32_t offset, uint32_t origin);
  int32_t read(const ee::Sif::Call& call, Context& ee);
  int32_t write(const ee::Sif::Call& call, Context& ee);
  int32_t chdir(const ee::Sif::Call& call, Context& ee);
  int32_t get_dir(const ee::Sif::Call& call, Context& ee);
  int32_t set_info(const ee::Sif::Call& call, Context& ee);
  int32_t remove(const ee::Sif::Call& call);
  bool present(uint32_t port) const { return port == 0 && !root_.empty(); }
  uint32_t free_clusters() const;

  std::filesystem::path root_;
  std::string cwd_ = "/";  // the card's current directory
  bool known_ = false;     // GetInfo has seen the card (so it is not "new")
  std::vector<std::FILE*> files_;
  std::vector<std::vector<uint8_t>> listing_;  // GetDir results not yet read
  size_t listing_pos_ = 0;
  bool trace_ = false;
};

}  // namespace ballas::iop
