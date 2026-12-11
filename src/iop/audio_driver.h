// SPDX-License-Identifier: GPL-3.0-or-later
//
// The game's IOP audio driver (IOPAUDIO.IRX), in C++.
// Once per frame the EE sends a request table over SIF RPC ("game audio 2",
// function 1) and gets the driver's state back in the same layout:
//   0x000 int16[60]  bank wanted in each bank slot (-1: none)
//   0x078 int16[60]  single sound of that bank to load (-1: the whole bank)
//   0x0F0 int16[200] (reply) headroom of each sound of slot [0x410]
//   0x410 int16      (reply) slot the headroom list belongs to (-1: none)
//   0x414 int32[48]  voice speed, 0x1000 = the sound's own rate
//   0x4D4 int16[48][2] voice left/right volume (0x7FFF full, < 0 inverted)
//   0x594 int16[48]  request: >= 0 starts the voice at that offset (ms);
//                    reply: play position (ms), -1 once stopped
//   0x5F4 int16[48]  bank slot of the voice's sound (-1 with 0x654: stop)
//   0x654 int16[48]  sound within the slot
//   0x6B4 uint8[48]  per-voice flag (set for one-shot sounds too; not used)
//   0xA04 stream section (0xC4 bytes), see exchange_stream()
// Bank slot 0 holds the streamed track: sound <n> is its channel <n> (0 left
// and 1 right for cutscenes; the radio's music is 2 and 3), played by voices
// the EE starts like any other.
// The EE side (CAEAudioHardware) turns the game's channels, 3D positions and
// dB volumes into these per-voice values.
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "audio/mixer.h"
#include "iso/iso9660.h"

namespace ballas::iop {

class AudioDriver {
 public:
  static constexpr int kVoices = 48;
  static constexpr int kSlots = 60;

  // `mixer` may be null (no audio output): the state the game sees is the
  // same, so runs stay deterministic.
  AudioDriver(const iso::Image& disc, audio::Mixer* mixer);

  // Applies the request in `table` and writes the reply over it.
  void exchange(std::vector<uint8_t>& table, uint64_t now_ms);

 private:
  struct Bank {
    std::vector<std::shared_ptr<const audio::Sound>> sounds;
  };
  struct Slot {
    int16_t bank = -1, sound = -1;
    std::shared_ptr<const Bank> data;
  };
  struct Voice {
    bool active = false;
    int16_t request = -1, slot = -1, sound = -1;
    std::shared_ptr<const audio::Sound> s;
    double pos = 0;  // samples
    audio::VoiceParams p;
  };

  std::shared_ptr<const Bank> load_bank(int16_t bank, int16_t only_sound);
  std::shared_ptr<const Bank> load_track(int32_t track, uint32_t* length_ms);
  void exchange_stream(std::vector<uint8_t>& table);
  std::shared_ptr<const audio::Sound> sound_of(int16_t slot, int16_t sound) const;

  const iso::Image& disc_;
  audio::Mixer* mixer_;
  struct Lookup {
    uint8_t pak;
    uint32_t offset, size;
  };
  std::vector<Lookup> lookup_;
  std::vector<std::string> paks_;
  std::map<std::pair<int16_t, int16_t>, std::shared_ptr<const Bank>> cache_;
  Slot slots_[kSlots];
  std::vector<int16_t> headroom_queue_;  // slots whose headroom is still to report
  Voice voices_[kVoices];

  struct TrackLookup {
    uint8_t pak;
    uint32_t offset, size;
  };
  std::vector<TrackLookup> tracks_;
  std::vector<std::string> stream_paks_;
  int32_t stream_status_ = -6, stream_track_ = -1;
  uint32_t stream_length_ms_ = 0, stream_offset_ms_ = 0;
  uint64_t last_ms_ = 0;
  bool trace_ = false;
};

}  // namespace ballas::iop
