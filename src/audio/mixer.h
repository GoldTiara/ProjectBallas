// SPDX-License-Identifier: GPL-3.0-or-later
//
// Software voice mixer standing in for the SPU2: the game's audio driver
// (iop/audio_driver) starts, adjusts and stops voices from the emulation
// thread; the host audio device pulls mixed 48 kHz stereo from its own thread.
#pragma once
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace ballas::audio {

constexpr int kOutputRate = 48000;

// A decoded sound: mono 16-bit PCM at `rate` Hz.
struct Sound {
  std::vector<int16_t> pcm;
  int32_t loop_start = -1;  // sample to jump back to when looping (-1: from the start)
  uint32_t rate = 22050;
  int16_t headroom = 0;
};

// Parameters of a playing voice. Volumes are SPU-style: 0x7FFF is full
// scale, negative values invert the phase.
struct VoiceParams {
  float speed = 1.0f;  // 1.0 plays at the sound's own rate
  int16_t left = 0, right = 0;
  bool loop = false;
};

class Mixer {
 public:
  explicit Mixer(int voices);

  void start(int voice, std::shared_ptr<const Sound> sound, const VoiceParams& p, double start_sample);
  void update(int voice, const VoiceParams& p);
  void stop(int voice);

  // Adds `frames` interleaved stereo frames to `out` (host audio thread).
  void mix(float* out, int frames);

  void set_master(float gain) {
    std::lock_guard lock(mu_);
    master_ = gain;
  }

 private:
  struct Voice {
    std::shared_ptr<const Sound> sound;
    VoiceParams p;
    double pos = 0;  // in samples of the sound
    // Volumes as last mixed, ramped towards p to avoid clicks.
    float cur_l = 0, cur_r = 0;
  };
  std::mutex mu_;
  std::vector<Voice> voices_;
  // The SPU doubles the 15-bit volume of its fixed-volume mode.
  float master_ = 2.0f;
};

}  // namespace ballas::audio
