// SPDX-License-Identifier: GPL-3.0-or-later
//
// PS2 SPU ADPCM ("VAG" blocks): 16-byte frames of 28 4-bit samples, each
// frame with its own shift and prediction filter.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ballas::audio {

// Flag bits of a frame's second byte.
constexpr uint8_t kAdpcmEnd = 1;        // last frame (with kAdpcmRepeat: jump to the loop start)
constexpr uint8_t kAdpcmRepeat = 2;
constexpr uint8_t kAdpcmLoopStart = 4;

struct AdpcmState {
  int32_t h1 = 0, h2 = 0;
};

// Decodes one frame into 28 samples.
inline void decode_adpcm_frame(const uint8_t* f, int16_t* out, AdpcmState& st) {
  static constexpr int32_t kCoef[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
  const int shift = f[0] & 0xF;
  const int filter = std::min(f[0] >> 4, 4);
  for (int i = 0; i < 28; ++i) {
    const int nibble = (f[2 + i / 2] >> ((i & 1) * 4)) & 0xF;
    int32_t s = int16_t(uint16_t(nibble << 12)) >> std::min(shift, 12);
    s += (st.h1 * kCoef[filter][0] + st.h2 * kCoef[filter][1] + 32) >> 6;
    s = std::clamp(s, -32768, 32767);
    st.h2 = st.h1;
    st.h1 = s;
    out[i] = int16_t(s);
  }
}

// Decodes frames from `data` up to and including the first one flagged as the
// end (or the end of the data). Returns the samples; *loop_frame gets the
// index of the last frame flagged as a loop start (-1 if none).
inline std::vector<int16_t> decode_adpcm(const uint8_t* data, size_t size, int* loop_frame = nullptr) {
  std::vector<int16_t> pcm;
  pcm.reserve(size / 16 * 28);
  AdpcmState st;
  if (loop_frame) *loop_frame = -1;
  for (size_t off = 0, frame = 0; off + 16 <= size; off += 16, ++frame) {
    const uint8_t flags = data[off + 1];
    if ((flags & kAdpcmLoopStart) && loop_frame) *loop_frame = int(frame);
    const size_t at = pcm.size();
    pcm.resize(at + 28);
    decode_adpcm_frame(data + off, pcm.data() + at, st);
    if (flags & kAdpcmEnd) break;
  }
  return pcm;
}

}  // namespace ballas::audio
