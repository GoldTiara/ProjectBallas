// SPDX-License-Identifier: GPL-3.0-or-later
#include "iop/audio_driver.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "audio/adpcm.h"

namespace ballas::iop {

namespace {

// Sound banks live in AUDIO/SFX/<name>01.PAK (the 02 files are copies placed
// elsewhere on the disc). AUDIO/CONFIG/PAKFILES.DAT lists the names (52-byte
// records), BANKLKUP.DAT locates each bank: {uint8 pak, pad[3], uint32
// offset, uint32 size}. A bank is a 4804-byte header, {uint16 count, pad,
// then 400 x {uint32 offset, int32 loop offset, uint16 rate, int16
// headroom}}, followed by `size` bytes of SPU ADPCM.
constexpr size_t kPakName = 52, kLookup = 12, kHeader = 4804, kEntry = 12, kMaxSounds = 400;

template <typename T>
T get(const uint8_t* p) {
  T v;
  std::memcpy(&v, p, sizeof v);
  return v;
}
template <typename T>
T get(const std::vector<uint8_t>& t, size_t o) {
  return get<T>(t.data() + o);
}
template <typename T>
void put(std::vector<uint8_t>& t, size_t o, T v) {
  std::memcpy(t.data() + o, &v, sizeof v);
}

bool read_file(const iso::Image& disc, const char* path, std::vector<uint8_t>& out) {
  const auto e = disc.find(path);
  return e && disc.read_file(*e, out);
}

}  // namespace

SfxDriver::SfxDriver(const iso::Image& disc, audio::Mixer* mixer) : disc_(disc), mixer_(mixer) {
  trace_ = std::getenv("BALLAS_TRACE_AUDIO") != nullptr;
  std::vector<uint8_t> b;
  if (read_file(disc, "AUDIO/CONFIG/BANKLKUP.DAT", b))
    for (size_t o = 0; o + kLookup <= b.size(); o += kLookup)
      lookup_.push_back({b[o], get<uint32_t>(b, o + 4), get<uint32_t>(b, o + 8)});
  if (read_file(disc, "AUDIO/CONFIG/PAKFILES.DAT", b))
    for (size_t o = 0; o + kPakName <= b.size(); o += kPakName)
      paks_.emplace_back(reinterpret_cast<const char*>(b.data() + o), strnlen(reinterpret_cast<const char*>(b.data() + o), kPakName));
  if (lookup_.empty() || paks_.empty()) std::fprintf(stderr, "[audio] sound bank tables not found on the disc\n");
}

std::shared_ptr<const SfxDriver::Bank> SfxDriver::load_bank(int16_t bank, int16_t only_sound) {
  const auto key = std::make_pair(bank, only_sound);
  if (auto it = cache_.find(key); it != cache_.end()) return it->second;
  if (bank < 0 || size_t(bank) >= lookup_.size() || lookup_[size_t(bank)].pak >= paks_.size()) return nullptr;
  const Lookup& l = lookup_[size_t(bank)];
  const auto pak = disc_.find("AUDIO/SFX/" + paks_[l.pak] + "01.PAK");
  if (!pak) return nullptr;
  std::vector<uint8_t> header(kHeader);
  if (!disc_.read(*pak, l.offset, header)) return nullptr;
  const size_t count = std::min<size_t>(get<uint16_t>(header, 0), kMaxSounds);
  auto out = std::make_shared<Bank>();
  out->sounds.resize(count);
  for (size_t i = 0; i < count; ++i) {
    if (only_sound >= 0 && i != size_t(only_sound)) continue;
    const uint8_t* e = header.data() + 4 + i * kEntry;
    const uint32_t begin = get<uint32_t>(e), end = i + 1 < count ? get<uint32_t>(e + kEntry) : l.size;
    if (begin >= end || end > l.size) continue;
    std::vector<uint8_t> adpcm(end - begin);
    if (!disc_.read(*pak, uint64_t(l.offset) + kHeader + begin, adpcm)) continue;
    auto s = std::make_shared<audio::Sound>();
    int loop_frame = -1;
    s->pcm = audio::decode_adpcm(adpcm.data(), adpcm.size(), &loop_frame);
    const int32_t loop = get<int32_t>(e + 4);
    s->loop_start = loop >= 0 ? loop / 16 * 28 : loop_frame >= 0 ? loop_frame * 28 : -1;
    s->rate = std::max<uint16_t>(get<uint16_t>(e + 8), 1000);
    s->headroom = get<int16_t>(e + 10);
    out->sounds[i] = std::move(s);
  }
  if (cache_.size() > 512) cache_.clear();
  cache_[key] = out;
  return out;
}

std::shared_ptr<const audio::Sound> SfxDriver::sound_of(int16_t slot, int16_t sound) const {
  if (slot < 0 || slot >= kSlots || sound < 0) return nullptr;
  const Slot& s = slots_[slot];
  if (!s.data) return nullptr;
  // A slot holding one sound of a bank answers to that sound's number.
  if (s.sound >= 0) return size_t(s.sound) < s.data->sounds.size() ? s.data->sounds[size_t(s.sound)] : nullptr;
  return size_t(sound) < s.data->sounds.size() ? s.data->sounds[size_t(sound)] : nullptr;
}

void SfxDriver::exchange(std::vector<uint8_t>& t, uint64_t now_ms) {
  if (t.size() < 0x6B4 + kVoices) return;
  const double dt = last_ms_ ? double(now_ms - last_ms_) / 1000.0 : 0.0;
  last_ms_ = now_ms;

  // Bank slots: loads complete at once.
  for (int i = 0; i < kSlots; ++i) {
    const int16_t bank = get<int16_t>(t, size_t(i) * 2), sound = get<int16_t>(t, 0x78 + size_t(i) * 2);
    Slot& s = slots_[i];
    if (bank != s.bank || sound != s.sound) {
      s.bank = bank;
      s.sound = sound;
      s.data = bank >= 0 ? load_bank(bank, sound) : nullptr;
      if (trace_) std::fprintf(stderr, "[audio] slot %d <- bank %d sound %d%s\n", i, bank, sound, s.data ? "" : " (failed)");
      if (s.data) headroom_queue_.push_back(int16_t(i));
    }
  }
  int16_t reported = -1;
  if (!headroom_queue_.empty()) {
    reported = headroom_queue_.front();
    headroom_queue_.erase(headroom_queue_.begin());
    const Slot& s = slots_[reported];
    for (size_t k = 0; k < 200; ++k) {
      int16_t h = 0;
      const size_t idx = s.sound >= 0 ? size_t(s.sound) : k;
      if ((s.sound < 0 || k == 0) && s.data && idx < s.data->sounds.size() && s.data->sounds[idx])
        h = s.data->sounds[idx]->headroom;
      put<int16_t>(t, 0xF0 + k * 2, h);
    }
  }
  put<int16_t>(t, 0x410, reported);

  for (int i = 0; i < kVoices; ++i) {
    Voice& v = voices_[i];
    const int16_t request = get<int16_t>(t, 0x594 + size_t(i) * 2);
    const int16_t slot = get<int16_t>(t, 0x5F4 + size_t(i) * 2), sound = get<int16_t>(t, 0x654 + size_t(i) * 2);
    v.p.speed = float(get<int32_t>(t, 0x414 + size_t(i) * 4)) / 4096.0f;
    v.p.left = get<int16_t>(t, 0x4D4 + size_t(i) * 4);
    v.p.right = get<int16_t>(t, 0x4D6 + size_t(i) * 4);
    v.p.loop = t[0x6B4 + size_t(i)] != 0;

    if (v.active) {
      v.pos += dt * double(v.p.speed) * double(v.s->rate);
      if (v.pos >= double(v.s->pcm.size()) && !v.p.loop) v.active = false;
    }
    if (slot < 0 || sound < 0) {
      v.active = false;
    } else if (request >= 0 && (v.request < 0 || slot != v.slot || sound != v.sound)) {
      v.s = sound_of(slot, sound);
      v.active = v.s != nullptr;
      v.pos = v.active ? double(request) / 1000.0 * double(v.s->rate) : 0;
      if (trace_) std::fprintf(stderr, "[audio] voice %d plays slot %d sound %d%s\n", i, slot, sound, v.active ? "" : " (missing)");
      if (v.active && mixer_) mixer_->start(i, v.s, v.p, v.pos);
    }
    v.request = request;
    v.slot = slot;
    v.sound = sound;
    if (!v.active) {
      v.s.reset();
      if (mixer_) mixer_->stop(i);
    } else if (mixer_) {
      mixer_->update(i, v.p);
    }
    const double ms = v.active ? v.pos / double(v.s->rate) * 1000.0 : -1.0;
    put<int16_t>(t, 0x594 + size_t(i) * 2, int16_t(v.active ? std::min(ms, 32767.0) : -1));
  }
}

}  // namespace ballas::iop
