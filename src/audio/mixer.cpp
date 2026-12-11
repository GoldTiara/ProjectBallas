// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio/mixer.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace ballas::audio {

namespace {

// Band-limited resampling. Sounds are 11-24 kHz and the output is 48 kHz:
// linear interpolation leaves mirror images of the sound above its own
// Nyquist frequency (a 7 kHz tone also sounds at 17 kHz), heard as a high,
// fast-moving whine over music and speech. The SPU2 filters them with its
// 4-tap Gaussian interpolation; here a Kaiser-windowed sinc does it, with a
// cutoff just under the sound's Nyquist frequency (and under the output's
// when a voice plays faster than 48 kHz).
//
// kernel(x) for x in source samples, |x| < kHalf, cutoff 0.5 * kPass cycles
// per sample, tabulated at kSteps points per sample.
constexpr int kHalf = 8, kSteps = 512;
constexpr double kPass = 0.92, kBeta = 8.0;

double bessel_i0(double x) {
  double sum = 1, term = 1;
  for (int k = 1; k < 32; ++k) {
    term *= (x / (2 * k)) * (x / (2 * k));
    sum += term;
  }
  return sum;
}

const std::array<float, kHalf * kSteps + 2>& kernel() {
  static const auto table = [] {
    std::array<float, kHalf * kSteps + 2> t{};
    for (size_t i = 0; i < t.size(); ++i) {
      const double x = double(i) / kSteps;
      if (x >= kHalf) continue;
      const double r = x / kHalf;
      const double window = bessel_i0(kBeta * std::sqrt(1 - r * r)) / bessel_i0(kBeta);
      const double a = M_PI * kPass * x;
      t[i] = float((x == 0 ? 1.0 : std::sin(a) / a) * kPass * window);
    }
    return t;
  }();
  return table;
}

// The kernel at x source samples, stretched by 1/scale (scale <= 1 lowers
// the cutoff for voices played faster than the output rate).
inline float tap(double x, double scale) {
  const double u = std::abs(x) * scale * kSteps;
  const size_t i = size_t(u);
  if (i >= kHalf * kSteps) return 0.0f;
  const auto& k = kernel();
  const float f = float(u - double(i));
  return float(scale) * (k[i] + (k[i + 1] - k[i]) * f);
}

}  // namespace

Mixer::Mixer(int voices) : voices_(size_t(voices)) { kernel(); }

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
    const int64_t n = int64_t(s.pcm.size());
    const int64_t loop_from = s.loop_start >= 0 && s.loop_start < n ? s.loop_start : 0;
    // Sample k of the voice's stream: looping sounds continue from their
    // loop start, the others fall silent past the end.
    auto at = [&](int64_t k) -> float {
      if (k < 0) return 0.0f;
      if (k >= n) {
        if (!v.p.loop) return 0.0f;
        k = loop_from + (k - n) % std::max<int64_t>(1, n - loop_from);
      }
      return float(s.pcm[size_t(k)]);
    };
    const double scale = step > 1.0 ? 1.0 / step : 1.0;
    const int reach = int(std::ceil(kHalf / scale));
    for (int i = 0; i < frames; ++i) {
      if (v.pos >= double(n)) {
        if (!v.p.loop) {
          v.sound.reset();
          break;
        }
        v.pos = double(loop_from) + std::fmod(v.pos - double(n), std::max(1.0, double(n - loop_from)));
      }
      v.cur_l += std::clamp(tl - v.cur_l, -ramp, ramp);
      v.cur_r += std::clamp(tr - v.cur_r, -ramp, ramp);
      if (v.cur_l != 0.0f || v.cur_r != 0.0f) {
        const int64_t k = int64_t(v.pos);
        const double frac = v.pos - double(k);
        float x = 0.0f;
        if (k + 1 - reach >= 0 && k + reach < n) {
          const int16_t* d = s.pcm.data() + k;
          for (int j = 1 - reach; j <= reach; ++j) x += float(d[j]) * tap(double(j) - frac, scale);
        } else {
          for (int j = 1 - reach; j <= reach; ++j) x += at(k + j) * tap(double(j) - frac, scale);
        }
        x /= 32768.0f;
        out[2 * i] += x * v.cur_l;
        out[2 * i + 1] += x * v.cur_r;
      }
      v.pos += step;
    }
  }
}

}  // namespace ballas::audio
