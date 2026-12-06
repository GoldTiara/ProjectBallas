// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/audio_out.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <vector>

namespace ballas::host {

AudioOut::~AudioOut() {
  if (stream_) SDL_DestroyAudioStream(stream_);
}

bool AudioOut::open(audio::Mixer* mixer, std::string* error) {
  mixer_ = mixer;
  if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
    if (error) *error = std::string("SDL audio: ") + SDL_GetError();
    return false;
  }
  SDL_AudioSpec spec{SDL_AUDIO_F32, 2, audio::kOutputRate};
  stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &AudioOut::callback, this);
  if (!stream_) {
    if (error) *error = std::string("SDL audio device: ") + SDL_GetError();
    return false;
  }
  SDL_ResumeAudioStreamDevice(stream_);
  return true;
}

void AudioOut::callback(void* user, SDL_AudioStream* stream, int additional, int) {
  auto* self = static_cast<AudioOut*>(user);
  thread_local std::vector<float> buf;
  const int frames = additional / int(2 * sizeof(float));
  if (frames <= 0) return;
  buf.assign(size_t(frames) * 2, 0.0f);
  self->mixer_->mix(buf.data(), frames);
  for (float& x : buf) x = std::clamp(x, -1.0f, 1.0f);
  SDL_PutAudioStreamData(stream, buf.data(), int(buf.size() * sizeof(float)));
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
