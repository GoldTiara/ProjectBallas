// SPDX-License-Identifier: GPL-3.0-or-later
//
// Host audio output: an SDL3 playback stream fed with 48 kHz stereo that the
// emulation thread mixes as guest time passes, so sound keeps in step with
// the game rather than with the host clock.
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

  // Opens the default playback device. On failure returns false and fills
  // *error.
  bool open(std::string* error);

  // Queues interleaved stereo frames, keeping the queue (the sound's delay
  // behind the picture) near 50 ms.
  void push(const float* frames, int count);

 private:
  SDL_AudioStream* stream_ = nullptr;
  double level_ = 0;  // average queue, in frames
  uint64_t pushes_ = 0;
  bool trace_ = false;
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
