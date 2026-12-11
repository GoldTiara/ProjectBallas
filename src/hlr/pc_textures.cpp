// SPDX-License-Identifier: GPL-3.0-or-later
#include "hlr/pc_textures.h"

#include <cctype>

namespace ballas::hlr {

namespace {
void to_image(assets::RgbaImage&& img, Image& out) {
  out.width = img.width;
  out.height = img.height;
  out.rgba = std::move(img.rgba);
  out.psm = 0;
}
}  // namespace

PcTextureSource::~PcTextureSource() {
  {
    std::lock_guard lock(mutex_);
    stop_ = true;
  }
  wake_.notify_all();
  if (worker_.joinable()) worker_.join();
}

std::string PcTextureSource::id(uint32_t key, const std::string& name) {
  return std::to_string(key) + '/' + name;
}

TextureSource::Lookup PcTextureSource::find(uint32_t txd_key, std::string_view name, Image& out) {
  std::string lower(name.substr(0, name.find('\0')));
  for (char& ch : lower) ch = char(std::tolower(static_cast<unsigned char>(ch)));
  if (synchronous_) {
    assets::RgbaImage img;
    if (!pc_.find(txd_key, lower, img)) return Lookup::kMissing;
    to_image(std::move(img), out);
    return Lookup::kFound;
  }
  const std::string k = id(txd_key, lower);
  std::lock_guard lock(mutex_);
  if (missing_.count(k)) return Lookup::kMissing;
  if (auto it = done_.find(k); it != done_.end()) {
    to_image(std::move(it->second.image), out);
    done_.erase(it);
    queued_.erase(k);
    return Lookup::kFound;
  }
  if (queued_.insert(k).second) {
    queue_.push_back({txd_key, lower});
    if (!worker_.joinable()) worker_ = std::thread([this] { run(); });
    wake_.notify_one();
  }
  return Lookup::kPending;
}

void PcTextureSource::run() {
  std::unique_lock lock(mutex_);
  for (;;) {
    wake_.wait(lock, [this] { return stop_ || !queue_.empty(); });
    if (stop_) return;
    Request r = std::move(queue_.front());
    queue_.pop_front();
    lock.unlock();
    Result result;
    result.found = pc_.find(r.key, r.name, result.image);
    lock.lock();
    const std::string k = id(r.key, r.name);
    if (result.found) {
      done_[k] = std::move(result);
    } else {
      missing_.insert(k);
      queued_.erase(k);
    }
  }
}

}  // namespace ballas::hlr
