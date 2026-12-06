// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio/mixer.h"

#include <algorithm>
#include <cmath>

namespace ballas::audio {

Mixer::Mixer(int voices) : voices_(size_t(voices)) {}

void Mixer::start(int voice, std::shared_ptr<const Sound> sound, const VoiceParams& p, double start_sample) {
  std::lock_guard lock(mu_);
  Voice& v = voices_[size_t(voice)];
  v.sound = std::move(sound);
  v.p = p;
  v.pos = start_sample;
  v.cur_l = v.cur_r = 0;
}

void Mixer::update(int voice, const VoiceParams& p) {
  std::lock_guard lock(mu_);
  voices_[size_t(voice)].p = p;
}

void Mixer::stop(int voice) {
  std::lock_guard lock(mu_);
  voices_[size_t(voice)].sound.reset();
}

void Mixer::mix(float* out, int frames) {
  std::lock_guard lock(mu_);
  const float ramp = 1.0f / 64.0f;  // per output frame, towards the target volume
  for (Voice& v : voices_) {
    if (!v.sound || v.sound->pcm.empty()) continue;
    const Sound& s = *v.sound;
    const double step = double(v.p.speed) * double(s.rate) / kOutputRate;
    const float tl = float(v.p.left) / 32767.0f * master_, tr = float(v.p.right) / 32767.0f * master_;
    const size_t n = s.pcm.size();
    for (int i = 0; i < frames; ++i) {
      if (v.pos >= double(n)) {
        if (!v.p.loop) {
          v.sound.reset();
          break;
        }
        const double start = s.loop_start >= 0 && size_t(s.loop_start) < n ? double(s.loop_start) : 0.0;
        v.pos = start + std::fmod(v.pos - double(n), std::max(1.0, double(n) - start));
      }
      const size_t k = size_t(v.pos);
      const float frac = float(v.pos - double(k));
      size_t k1 = k + 1;
      if (k1 >= n) k1 = v.p.loop ? size_t(std::max<int32_t>(s.loop_start, 0)) : k;
      const float a = float(s.pcm[k]) / 32768.0f, b = float(s.pcm[std::min(k1, n - 1)]) / 32768.0f;
      const float x = a + (b - a) * frac;
      v.cur_l += std::clamp(tl - v.cur_l, -ramp, ramp);
      v.cur_r += std::clamp(tr - v.cur_r, -ramp, ramp);
      out[2 * i] += x * v.cur_l;
      out[2 * i + 1] += x * v.cur_r;
      v.pos += step;
    }
  }
}

}  // namespace ballas::audio
