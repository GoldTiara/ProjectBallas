// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/audio_out.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace ballas::host {

AudioOut::~AudioOut() {
  if (stream_) SDL_DestroyAudioStream(stream_);
}

bool AudioOut::open(std::string* error) {
  // A small device buffer (~10 ms): what the device holds adds to the delay
  // between the picture and its sound.
  SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");
  if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
    if (error) *error = std::string("SDL audio: ") + SDL_GetError();
    return false;
  }
  SDL_AudioSpec spec{SDL_AUDIO_F32, 2, audio::kOutputRate};
  stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
  if (!stream_) {
    if (error) *error = std::string("SDL audio device: ") + SDL_GetError();
    return false;
  }
  trace_ = std::getenv("BALLAS_TRACE_AUDIO") != nullptr;
  SDL_ResumeAudioStreamDevice(stream_);
  return true;
}

// The queue between the game and the device is the sound's delay behind the
// picture, so it is held near a small target. The game delivers a vblank's
// worth (~17 ms) at a time, and its clock and the device's drift apart: the
// playback rate is nudged (at most 0.5%, inaudible) to steer the queue back
// to the target. Only far off it does the queue jump: after an underrun it
// is padded with silence up to the target, and sound queued far ahead (the
// game caught up after a stall) is dropped down to it. Before, the queue was
// only kept between 25 and 300 ms, so after a stall the sound could stay
// a quarter of a second behind the picture.
void AudioOut::push(const float* frames, int count) {
  if (!stream_ || count <= 0) return;
  constexpr int kBytesPerFrame = 2 * int(sizeof(float));
  constexpr double kTarget = audio::kOutputRate * 0.050, kLow = audio::kOutputRate * 0.008,
                   kHigh = audio::kOutputRate * 0.200, kMaxNudge = 0.005;
  const int queued = SDL_GetAudioStreamQueued(stream_) / kBytesPerFrame;
  if (queued < kLow) {
    const std::vector<float> silence(size_t(kTarget - queued) * 2, 0.0f);
    SDL_PutAudioStreamData(stream_, silence.data(), int(silence.size() * sizeof(float)));
    level_ = kTarget;
  } else if (queued > kHigh) {
    std::vector<float> junk(size_t(queued - kTarget) * 2);
    SDL_GetAudioStreamData(stream_, junk.data(), int(junk.size() * sizeof(float)));
    level_ = kTarget;
  } else {
    // The level read here swings by a device pull (~10 ms): steer on its
    // average.
    level_ += (double(queued) - level_) * 0.05;
  }
  const double nudge = std::clamp((level_ - kTarget) / kTarget * kMaxNudge, -kMaxNudge, kMaxNudge);
  SDL_SetAudioStreamFrequencyRatio(stream_, float(1.0 + nudge));
  if (trace_ && ++pushes_ % 300 == 0)
    std::fprintf(stderr, "[audio] output queue %.0f ms (average %.0f ms), rate %+.2f%%\n", queued * 1000.0 / audio::kOutputRate,
                 level_ * 1000.0 / audio::kOutputRate, nudge * 100);
  std::vector<float> clamped(frames, frames + size_t(count) * 2);
  for (float& x : clamped) x = std::clamp(x, -1.0f, 1.0f);
  SDL_PutAudioStreamData(stream_, clamped.data(), int(clamped.size() * sizeof(float)));
}

}  // namespace ballas::host

namespace ballas::host {

namespace {
void put32(std::FILE* f, uint32_t v) { std::fwrite(&v, 4, 1, f); }
void put16(std::FILE* f, uint16_t v) { std::fwrite(&v, 2, 1, f); }
void header(std::FILE* f, int rate, uint32_t frames) {
  std::fseek(f, 0, SEEK_SET);
  std::fwrite("RIFF", 1, 4, f);
  put32(f, 36 + frames * 4);
  std::fwrite("WAVEfmt ", 1, 8, f);
  put32(f, 16);
  put16(f, 1);
  put16(f, 2);
  put32(f, uint32_t(rate));
  put32(f, uint32_t(rate) * 4);
  put16(f, 4);
  put16(f, 16);
  std::fwrite("data", 1, 4, f);
  put32(f, frames * 4);
}
}  // namespace

bool WavWriter::open(const std::string& path, int rate) {
  f_ = std::fopen(path.c_str(), "wb");
  if (!f_) return false;
  header(f_, rate, 0);
  rate_ = rate;
  return true;
}

void WavWriter::write(const float* frames, int count) {
  if (!f_) return;
  std::vector<int16_t> s(size_t(count) * 2);
  for (size_t i = 0; i < s.size(); ++i) s[i] = int16_t(std::clamp(frames[i], -1.0f, 1.0f) * 32767.0f);
  std::fwrite(s.data(), 2, s.size(), f_);
  frames_ += uint32_t(count);
  // Keep the header valid in case the process is killed.
  header(f_, rate_, frames_);
  std::fseek(f_, 0, SEEK_END);
}

WavWriter::~WavWriter() {
  if (!f_) return;
  header(f_, rate_, frames_);
  std::fclose(f_);
}

}  // namespace ballas::host
