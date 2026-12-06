// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/audio_out.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <vector>

namespace ballas::host {

AudioOut::~AudioOut() {
  if (stream_) SDL_DestroyAudioStream(stream_);
}

bool AudioOut::open(std::string* error) {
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
  SDL_ResumeAudioStreamDevice(stream_);
  return true;
}

void AudioOut::push(const float* frames, int count) {
  if (!stream_ || count <= 0) return;
  constexpr int kBytesPerFrame = 2 * int(sizeof(float));
  // The device pulls in chunks of tens of milliseconds while the game
  // delivers a vblank's worth (~17 ms) at a time: keep ~100 ms queued. When
  // the queue runs low (start-up, or the game stalled), pad it with silence
  // once rather than letting every pull come up short; when the game ran
  // ahead, drop the oldest sound.
  constexpr int kTarget = audio::kOutputRate / 10, kLow = audio::kOutputRate / 40, kHigh = audio::kOutputRate * 3 / 10;
  const int queued = SDL_GetAudioStreamQueued(stream_) / kBytesPerFrame;
  if (queued < kLow) {
    const std::vector<float> silence(size_t(kTarget - queued) * 2, 0.0f);
    SDL_PutAudioStreamData(stream_, silence.data(), int(silence.size() * sizeof(float)));
  } else if (queued > kHigh) {
    std::vector<float> junk(size_t(queued - kTarget) * 2);
    SDL_GetAudioStreamData(stream_, junk.data(), int(junk.size() * sizeof(float)));
  }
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
