// SPDX-License-Identifier: GPL-3.0-or-later
#include "iop/audio_driver.h"

#include <algorithm>
#include <cmath>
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
constexpr size_t kStreamPakName = 16, kTrackHeader = 8068, kTrackChannelTable = 8000, kTrackChannels = 8,
                 kTrackInterleave = 0x10000, kTrackChunk = 2 * kTrackInterleave + 0x1000;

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

AudioDriver::AudioDriver(const iso::Image& disc, audio::Mixer* mixer) : disc_(disc), mixer_(mixer) {
  trace_ = std::getenv("BALLAS_TRACE_AUDIO") != nullptr;
  std::vector<uint8_t> b;
  if (read_file(disc, "AUDIO/CONFIG/BANKLKUP.DAT", b))
    for (size_t o = 0; o + kLookup <= b.size(); o += kLookup)
      lookup_.push_back({b[o], get<uint32_t>(b, o + 4), get<uint32_t>(b, o + 8)});
  if (read_file(disc, "AUDIO/CONFIG/PAKFILES.DAT", b))
    for (size_t o = 0; o + kPakName <= b.size(); o += kPakName)
      paks_.emplace_back(reinterpret_cast<const char*>(b.data() + o), strnlen(reinterpret_cast<const char*>(b.data() + o), kPakName));
  if (lookup_.empty() || paks_.empty()) std::fprintf(stderr, "[audio] sound bank tables not found on the disc\n");
  if (read_file(disc, "AUDIO/CONFIG/TRAKLKUP.DAT", b))
    for (size_t o = 0; o + kLookup <= b.size(); o += kLookup)
      tracks_.push_back({b[o], get<uint32_t>(b, o + 4), get<uint32_t>(b, o + 8)});
  if (read_file(disc, "AUDIO/CONFIG/STRMPAKS.DAT", b))
    for (size_t o = 0; o + kStreamPakName <= b.size(); o += kStreamPakName)
      stream_paks_.emplace_back(reinterpret_cast<const char*>(b.data() + o),
                                strnlen(reinterpret_cast<const char*>(b.data() + o), kStreamPakName));
}

// Streamed tracks: AUDIO/STREAMS/<name>.PAK (names in STRMPAKS.DAT, 16-byte
// records), located by TRAKLKUP.DAT records laid out like BANKLKUP's. A track
// is an 8068-byte header (beat markers, then at 8000 up to 8 {length in
// bytes, rate} channel records) and SPU ADPCM in 132 KB chunks. Each chunk
// holds a part of every channel, in channel order: 64 KB of a 24 kHz
// channel, and of a slower one as many bytes as its rate gives for the same
// time (2 KB at 750 Hz). The rest of the chunk is padding. (Reading the
// radio's music from the start of the chunk played 4 KB of its 750 Hz
// channels as music every 2.7 s, heard as a short, high, fast sound.)
// Cutscene and ambience tracks are two 24 kHz channels (0 left, 1 right).
// Radio tracks have four: two 750 Hz channels first, then the music pair as
// channels 2 and 3. Sound <n> of bank slot 0 is channel <n>: the EE plays
// the radio as sounds 2 and 3 (and 0 and 1 at zero volume).
std::shared_ptr<const AudioDriver::Bank> AudioDriver::load_track(int32_t track, uint32_t* length_ms) {
  *length_ms = 0;
  if (track < 0 || size_t(track) >= tracks_.size() || tracks_[size_t(track)].pak >= stream_paks_.size()) return nullptr;
  const TrackLookup& l = tracks_[size_t(track)];
  const auto pak = disc_.find("AUDIO/STREAMS/" + stream_paks_[l.pak] + ".PAK");
  if (!pak || l.size <= kTrackHeader) return nullptr;
  std::vector<uint8_t> data(l.size);
  if (!disc_.read(*pak, l.offset, data)) return nullptr;
  struct Channel {
    uint32_t bytes, rate;
    size_t at = 0, interleave = 0;  // place and size of its part of a chunk
  };
  std::vector<Channel> chans;
  uint32_t top = 0;
  for (size_t k = 0; k < kTrackChannels; ++k) {
    const uint32_t bytes = get<uint32_t>(data, kTrackChannelTable + k * 8), rate = get<uint32_t>(data, kTrackChannelTable + k * 8 + 4);
    if (!bytes || !rate) break;
    chans.push_back({bytes, rate});
    top = std::max(top, rate);
  }
  if (chans.empty()) return nullptr;
  size_t at = 0;
  for (Channel& c : chans) {
    c.interleave = size_t(uint64_t(kTrackInterleave) * c.rate / top) / 16 * 16;
    c.at = at;
    at += c.interleave;
  }
  if (at > kTrackChunk) return nullptr;
  auto out = std::make_shared<Bank>();
  for (const Channel& c : chans) {
    std::vector<uint8_t> adpcm;
    adpcm.reserve(c.bytes);
    for (size_t chunk = kTrackHeader; adpcm.size() < c.bytes && c.interleave && chunk + c.at < data.size(); chunk += kTrackChunk) {
      const size_t from = chunk + c.at;
      const size_t to = std::min({data.size(), from + c.interleave, from + (c.bytes - adpcm.size())});
      adpcm.insert(adpcm.end(), data.begin() + long(from), data.begin() + long(to));
    }
    auto s = std::make_shared<audio::Sound>();
    // Every frame carries loop flags (the SPU plays a ring buffer): decode
    // them all, up to the channel's length.
    s->pcm.resize(adpcm.size() / 16 * 28);
    audio::AdpcmState st;
    for (size_t f = 0; f < adpcm.size() / 16; ++f) audio::decode_adpcm_frame(adpcm.data() + f * 16, s->pcm.data() + f * 28, st);
    s->rate = c.rate;
    *length_ms = std::max(*length_ms, uint32_t(uint64_t(s->pcm.size()) * 1000 / c.rate));
    out->sounds.push_back(std::move(s));
  }
  return out;
}

// Stream section, at 0xA04 in the table. Request fields written by the EE:
//   +0xAC track id (-1: none/stop)   +0xB8 start offset (ms, >= 0 to load)
// State fields the driver writes back:
//   +0xAC current track   +0xB4 current track again   +0xB8 status or position
//   +0xBC length (ms)     +0xC0 paused flag (byte)
// Status values: -6 idle, -1 loading, -2 loaded (waiting to play), -3
// playing (the field then holds the play position in ms instead), -4 ending.
// Playback starts when the EE starts a voice of bank slot 0.
void AudioDriver::exchange_stream(std::vector<uint8_t>& t) {
  constexpr size_t kStream = 0xA04;
  constexpr int32_t kIdle = -6, kLoading = -1, kLoaded = -2, kPlaying = -3;
  if (t.size() < kStream + 0xC4) return;
  const int32_t req = get<int32_t>(t, kStream + 0xAC), offset = get<int32_t>(t, kStream + 0xB8);
  if (trace_) {
    static std::string last;
    char buf[512];
    std::snprintf(buf, sizeof buf, "track %d offset %d status %d", req, offset, stream_status_);
    if (last != buf) std::fprintf(stderr, "[audio] stream at %llu ms: %s\n", (unsigned long long)last_ms_, buf);
    last = buf;
  }
  const Voice* playing = nullptr;
  for (const Voice& v : voices_)
    if (v.active && v.slot == 0) {
      playing = &v;
      break;
    }
  // A start offset (>= 0) with a track is a load command, in any state: the
  // track is played from that offset (cutscenes resume their track there).
  if (req >= 0 && offset >= 0) {
    for (int i = 0; i < kVoices; ++i)
      if (voices_[i].active && voices_[i].slot == 0) {
        voices_[i].active = false;
        voices_[i].s.reset();
        if (mixer_) mixer_->stop(i);
      }
    playing = nullptr;
    stream_status_ = kLoading;
    stream_track_ = req;
    stream_offset_ms_ = uint32_t(offset);
  }
  switch (stream_status_) {
    case kIdle:
      break;
    case kLoading:
      if (req == -1) {
        stream_status_ = kIdle;
      } else {
        slots_[0].data = load_track(stream_track_, &stream_length_ms_);
        if (trace_) std::fprintf(stderr, "[audio] track %d loaded, %u ms, from %u ms\n", stream_track_, stream_length_ms_, stream_offset_ms_);
        stream_status_ = kLoaded;
      }
      break;
    case kLoaded:
      if (req == -1) stream_status_ = kIdle;
      else if (playing) stream_status_ = kPlaying;
      break;
    default:
      if (req == -1) stream_status_ = kIdle;
      break;
  }
  if (stream_status_ == kIdle) {
    stream_track_ = -1;
    slots_[0].data.reset();
    stream_length_ms_ = 0;
  }
  int32_t position = stream_status_;
  if (stream_status_ == kPlaying) {
    position = int32_t(stream_length_ms_);
    if (playing) position = int32_t(std::min(playing->pos / double(playing->s->rate) * 1000.0, double(stream_length_ms_)));
  }
  put<int32_t>(t, kStream + 0xAC, stream_track_);
  put<int32_t>(t, kStream + 0xB4, stream_track_);
  put<int32_t>(t, kStream + 0xB8, position);
  put<int32_t>(t, kStream + 0xBC, stream_status_ == kPlaying ? int32_t(stream_length_ms_) : 0);
  t[kStream + 0xC0] = 0;
}

std::shared_ptr<const AudioDriver::Bank> AudioDriver::load_bank(int16_t bank, int16_t only_sound) {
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
    s->pcm = audio::decode_adpcm(adpcm.data(), adpcm.size());
    // Byte offset of the loop start in the sound's ADPCM, -1: plays once.
    const int32_t loop = get<int32_t>(e + 4);
    s->loop_start = loop >= 0 ? loop / 16 * 28 : -1;
    s->rate = std::max<uint16_t>(get<uint16_t>(e + 8), 1000);
    s->headroom = get<int16_t>(e + 10);
    out->sounds[i] = std::move(s);
  }
  if (cache_.size() > 512) cache_.clear();
  cache_[key] = out;
  return out;
}

std::shared_ptr<const audio::Sound> AudioDriver::sound_of(int16_t slot, int16_t sound) const {
  if (slot < 0 || slot >= kSlots || sound < 0) return nullptr;
  const Slot& s = slots_[slot];
  if (!s.data) return nullptr;
  // A slot holding one sound of a bank answers to that sound's number.
  if (s.sound >= 0) return size_t(s.sound) < s.data->sounds.size() ? s.data->sounds[size_t(s.sound)] : nullptr;
  return size_t(sound) < s.data->sounds.size() ? s.data->sounds[size_t(sound)] : nullptr;
}

void AudioDriver::exchange(std::vector<uint8_t>& t, uint64_t now_ms) {
  if (t.size() < 0x6B4 + kVoices) return;
  const double dt = last_ms_ ? double(now_ms - last_ms_) / 1000.0 : 0.0;
  last_ms_ = now_ms;

  // Bank slots: loads complete at once.
  for (int i = 1; i < kSlots; ++i) {  // slot 0: the streamed track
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
    // As on the SPU, the sound's own data decides: sounds whose last ADPCM
    // frame says "repeat" (the ones with a loop offset in the bank header)
    // loop until stopped, the others play once. The EE's per-voice byte at
    // 0x6B4 is set for one-shot sounds too, so it is not a loop switch.

    v.p.loop = slot != 0 && v.s && v.s->loop_start >= 0;
    if (v.active) {
      v.pos += dt * double(v.p.speed) * double(v.s->rate);
      const double n = double(v.s->pcm.size());
      if (v.pos >= n) {
        // Looping voices wrap like the SPU's play address does.
        const double start = v.s->loop_start >= 0 && double(v.s->loop_start) < n ? double(v.s->loop_start) : 0.0;
        if (v.p.loop) v.pos = start + std::fmod(v.pos - n, std::max(1.0, n - start));
        else v.active = false;
      }
    }
    if (slot < 0 || sound < 0) {
      // Stopped by the EE. (A sound that ran out is left to the mixer, which
      // plays it to its end.)
      if (v.active && mixer_) mixer_->stop(i);
      v.active = false;
    } else if (request >= 0 && (v.request < 0 || slot != v.slot || sound != v.sound)) {
      v.s = sound_of(slot, sound);
      v.active = v.s != nullptr;
      v.p.loop = slot != 0 && v.s && v.s->loop_start >= 0;
      // Stream voices start at the track's load offset.
      // The offset can be past the end (radio and ambience tracks are
      // offset by the game clock): it wraps.
      double from_ms = double(request) + (slot == 0 ? double(stream_offset_ms_) : 0.0);
      if (slot == 0 && stream_length_ms_) from_ms = std::fmod(from_ms, double(stream_length_ms_));
      v.pos = v.active ? from_ms / 1000.0 * double(v.s->rate) : 0;
      if (trace_) std::fprintf(stderr, "[audio] voice %d plays slot %d sound %d vol %d %d speed %.2f%s\n", i, slot, sound, v.p.left, v.p.right, v.p.speed, v.active ? "" : " (missing)");
      if (v.active && mixer_) mixer_->start(i, v.s, v.p, v.pos);
    }
    v.request = request;
    v.slot = slot;
    v.sound = sound;
    if (!v.active) {
      v.s.reset();
    } else if (mixer_) {
      mixer_->update(i, v.p);
    }
    const double ms = v.active ? v.pos / double(v.s->rate) * 1000.0 : -1.0;
    put<int16_t>(t, 0x594 + size_t(i) * 2, int16_t(v.active ? std::min(ms, 32767.0) : -1));
  }
  exchange_stream(t);
}

}  // namespace ballas::iop
