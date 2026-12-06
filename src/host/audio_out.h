// SPDX-License-Identifier: GPL-3.0-or-later
//
// Host audio output: an SDL3 playback stream that pulls 48 kHz stereo from
// an audio::Mixer on SDL's audio thread.
#pragma once
#include <cstdint>
#include <string>

#include "audio/mixer.h"

struct SDL_AudioStream;

namespace ballas::host {

class AudioOut {
 public:
  AudioOut() = default;
  ~AudioOut();
  AudioOut(const AudioOut&) = delete;
  AudioOut& operator=(const AudioOut&) = delete;

  // Starts playback of `mixer` (which must outlive this). On failure returns
  // false and fills *error.
  bool open(audio::Mixer* mixer, std::string* error);

 private:
  static void callback(void* user, SDL_AudioStream* stream, int additional, int total);
  audio::Mixer* mixer_ = nullptr;
  SDL_AudioStream* stream_ = nullptr;
};

}  // namespace ballas::host

#include <cstdio>

namespace ballas::host {

// 16-bit stereo WAV file of float frames.
class WavWriter {
 public:
  ~WavWriter();
  bool open(const std::string& path, int rate);
  void write(const float* frames, int count);

 private:
  std::FILE* f_ = nullptr;
  uint32_t frames_ = 0;
  int rate_ = 0;
};

}  // namespace ballas::host
