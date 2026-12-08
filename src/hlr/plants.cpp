// SPDX-License-Identifier: GPL-3.0-or-later
#include "hlr/plants.h"

#include <algorithm>
#include <cstring>

#include "game/sa_engine.h"
#include "runtime/context.h"
#include "vu/vu_micro.h"

namespace ballas::hlr {

namespace off = game::sa::off;

namespace {

constexpr uint32_t kMemSize = 16384;
// VU memory the program reads (quadword addresses), as the game's pipeline
// fills it: the records from 0, the GIF tag template, the fade and wind,
// the camera and the cards; then the projection and the screen and colour
// constants.
constexpr uint32_t kGifTag = 733, kFadeWind = 734, kCamera = 735, kCards = 736, kCardQuads = 192;
constexpr uint32_t kMatrix = 1008, kScreenScale = 1015, kScreenOffset = 1016, kScreenCentre = 1017;
constexpr uint32_t kColourScale = 1019;
// At most this many records a run: their 6 quadwords each stay below the
// program's output buffers (from quadword 144).
constexpr uint32_t kRecordsPerRun = 24;
constexpr uint32_t kRecordQuads = 6;
// The projection run with (see place): world x and y times kScale over w,
// where w is kW0 plus world z times kWz, and the screen's depth kDepth
// over w. The program writes positions times 16 as integers (12.4 fixed
// point), so x and y come back in 1/256ths of a unit (times w), and w from
// the depth to about a millimetre of z.
constexpr float kScale = 16.0f;
constexpr float kW0 = 1.0f, kWz = 1.0f / 1024.0f;  // w stays above 1/2 for z above -512
constexpr float kDepth = 33554432.0f;  // 2^25: depth times 16 stays within 32 bits for w above 1/2

void put_f(uint8_t* mem, uint32_t qw, int lane, float v) { std::memcpy(mem + qw * 16 + lane * 4, &v, 4); }
void put_i(uint8_t* mem, uint32_t qw, int lane, uint32_t v) { std::memcpy(mem + qw * 16 + lane * 4, &v, 4); }

}  // namespace

struct PlantPlacer::State {
  alignas(16) uint8_t data[kMemSize];
  alignas(16) uint8_t micro[kMemSize];
  Context context;
  vu::VuRegs regs;
};

PlantPlacer::PlantPlacer() : s_(std::make_unique<State>()) {
  std::memset(s_->data, 0, kMemSize);
  std::memset(s_->micro, 0, kMemSize);
  s_->context.reset();
}

PlantPlacer::~PlantPlacer() = default;

bool PlantPlacer::load_program(const Guest& g, uint32_t packet) {
  loaded_ = false;
  // A DMA tag (its quadword count in the low 16 bits), two VIF codes in its
  // upper half, then the data: MPG codes, each followed by its instruction
  // pairs, and NOPs.
  uint32_t tag = 0;
  if (!g.read(packet, tag)) return false;
  const uint32_t qwc = tag & 0xFFFF;
  const uint32_t bytes = 8 + qwc * 16;
  const uint8_t* p = g.ptr(packet + 8, bytes);
  if (!p) return false;
  uint32_t pos = 0, pairs = 0;
  while (pos + 4 <= bytes) {
    uint32_t code;
    std::memcpy(&code, p + pos, 4);
    pos += 4;
    const uint32_t cmd = (code >> 24) & 0x7F;
    if (cmd == 0) continue;  // NOP
    if (cmd != 0x4A) break;  // MPG only
    const uint32_t n = ((code >> 16) & 0xFF) ? ((code >> 16) & 0xFF) : 256;
    const uint32_t at = (code & 0xFFFF) * 8;
    if (pos + n * 8 > bytes || at + n * 8 > kMemSize) return false;
    std::memcpy(s_->micro + at, p + pos, n * 8);
    pos += n * 8;
    pairs += n;
  }
  loaded_ = pairs > 0;
  return loaded_;
}

void PlantPlacer::kick(uint32_t addr, std::vector<Vertex>& vertices, std::vector<uint32_t>& strips) {
  const uint8_t* mem = s_->data;
  // GIF tags in packed mode: NLOOP loops of NREG registers, each a quadword.
  for (int packets = 0; packets < 64 && addr + 16 <= kMemSize; ++packets) {
    uint64_t lo, hi;
    std::memcpy(&lo, mem + addr, 8);
    std::memcpy(&hi, mem + addr + 8, 8);
    addr += 16;
    const uint32_t nloop = lo & 0x7FFF;
    const bool eop = (lo >> 15) & 1;
    const uint32_t flg = (lo >> 58) & 3;
    const uint32_t nreg = ((lo >> 60) & 0xF) ? uint32_t((lo >> 60) & 0xF) : 16;
    if (flg != 0) break;  // only packed data is expected here
    Vertex cur;
    for (uint32_t l = 0; l < nloop && addr + nreg * 16 <= kMemSize; ++l) {
      uint32_t in_strip = 0;
      for (uint32_t r = 0; r < nreg; ++r, addr += 16) {
        const uint8_t* q = mem + addr;
        switch ((hi >> (4 * r)) & 0xF) {
          case 0x1:  // RGBAQ
            for (int k = 0; k < 4; ++k) cur.rgba[k] = q[4 * k];
            break;
          case 0x2:  // ST, with Q
            std::memcpy(&cur.s, q, 4);
            std::memcpy(&cur.t, q + 4, 4);
            std::memcpy(&cur.q, q + 8, 4);
            break;
          case 0x4:  // XYZ2
          case 0x5:  // XYZF2
            std::memcpy(&cur.x, q, 4);
            std::memcpy(&cur.y, q + 4, 4);
            std::memcpy(&cur.z, q + 8, 4);
            vertices.push_back(cur);
            ++in_strip;
            break;
          default: break;
        }
      }
      strips.push_back(in_strip);
    }
    if (eop) break;
  }
}

bool PlantPlacer::run(const Guest& g, const PlantInputs& in, uint32_t first, uint32_t count,
                      const float matrix[4][4], std::vector<Vertex>& vertices, std::vector<uint32_t>& strips) {
  uint8_t* mem = s_->data;
  std::memset(mem, 0, kMemSize);
  // The records, as the pipeline's instancing lays them out (0x48BE48).
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t r = in.records + (first + i) * off::kPlantRecordSize;
    const uint32_t q = i * kRecordQuads;
    if (!g.valid(r, off::kPlantRecordSize)) return false;
    uint16_t model = 0, plants = 0;
    g.read(r + 0x24, model);
    g.read(r + 0x26, plants);
    for (int k = 0; k < 3; ++k) {
      put_f(mem, q + 0, k, g.f32(r + 0x00 + 4 * k));
      put_f(mem, q + 1, k, g.f32(r + 0x0C + 4 * k));
      put_f(mem, q + 3, k, g.f32(r + 0x18 + 4 * k));
      put_f(mem, q + 5, k, g.f32(r + 0x40 + 4 * k));
    }
    put_f(mem, q + 0, 3, g.f32(r + 0x50));
    put_i(mem, q + 1, 3, ((uint32_t(model) * 48) & 0x7FF) << 11 | (plants & 0x7FF));
    for (int k = 0; k < 4; ++k) put_i(mem, q + 2, k, g.u8(r + 0x38 + k));
    put_f(mem, q + 3, 3, g.f32(r + 0x4C));
    for (int k = 0; k < 4; ++k) put_f(mem, q + 4, k, g.f32(r + 0x28 + 4 * k));
    put_i(mem, q + 5, 3, (uint32_t(g.u8(r + 0x3D)) & 0x7FF) << 11 | (g.u8(r + 0x3C) & 0x7FF));
  }
  // What 0x48BFA0 sends with the cards: the GIF tag (a strip of four
  // textured vertices a loop), the fade and wind, the camera with a flag
  // that has the program turn the cards into floats, and the cards.
  put_i(mem, kGifTag, 1, 0x903E4000u);
  put_i(mem, kGifTag, 2, 0x24242412u);
  put_i(mem, kGifTag, 3, 4);
  put_f(mem, kFadeWind, 0, in.fade[0]);
  put_f(mem, kFadeWind, 1, in.fade[1]);
  put_f(mem, kFadeWind, 2, in.wind);
  put_f(mem, kFadeWind, 3, 1.0f);
  for (int k = 0; k < 3; ++k) put_f(mem, kCamera, k, in.camera[k]);
  put_i(mem, kCamera, 3, 1);
  const uint8_t* cards = g.ptr(in.table, kCardQuads * 8);
  if (!cards) return false;
  for (uint32_t i = 0; i < kCardQuads * 4; ++i) {
    int16_t v;
    std::memcpy(&v, cards + 2 * i, 2);
    put_i(mem, kCards + i / 4, int(i % 4), uint32_t(int32_t(v)));
  }
  // Our projection; the screen transform is left as identity, and the
  // colours are scaled as the game's pipeline does (RGB as given, alpha
  // halved into the GS's range).
  for (int r = 0; r < 4; ++r)
    for (int k = 0; k < 4; ++k) put_f(mem, kMatrix + r, k, matrix[r][k]);
  put_f(mem, kScreenScale, 0, 1.0f);
  put_f(mem, kScreenScale, 1, 1.0f);
  put_f(mem, kScreenScale, 2, kDepth);
  (void)kScreenOffset;
  (void)kScreenCentre;
  for (int k = 0; k < 3; ++k) put_f(mem, kColourScale, k, 1.0f);
  put_i(mem, kColourScale, 3, 0x3F009A35u);  // 128.1 / 255

  vu::VuUnit u;
  u.index = 1;
  u.data = mem;
  u.data_size = kMemSize;
  u.micro = s_->micro;
  u.micro_size = kMemSize;
  u.top = 0;
  u.itop = count;
  u.xgkick = [&](uint32_t addr) { kick(addr, vertices, strips); };
  s_->regs = vu::VuRegs();
  s_->regs.swap(s_->context);
  vu::vu_run(s_->context, u, 0);
  s_->regs.swap(s_->context);
  return true;
}

bool PlantPlacer::place(const Guest& g, const PlantInputs& in, ImmediateBatch& out) {
  if (!loaded_ || in.count == 0 || in.count > off::kPlantBatchMax) return false;
  out.primitive = ImmediateBatch::kTriangles;
  out.source = kPlantSource;
  out.vertices.clear();
  out.indices.clear();
  // One run with a projection that keeps world coordinates: x and y over w,
  // with w from z. The program takes half of w off x and y for pixel
  // centres, which the rows' x and y give back.
  static constexpr float kProjection[4][4] = {{kScale, 0, 0, 0},
                                              {0, kScale, 0, 0},
                                              {0.5f * kWz, 0.5f * kWz, 0, kWz},
                                              {0.5f * kW0, 0.5f * kW0, 0, kW0}};
  std::vector<Vertex> verts;
  std::vector<uint32_t> strips;
  for (uint32_t first = 0; first < in.count; first += kRecordsPerRun)
    if (!run(g, in, first, std::min(kRecordsPerRun, in.count - first), kProjection, verts, strips)) return false;
  out.vertices.reserve(verts.size());
  for (const Vertex& p : verts) {
    if (p.z <= 0) return false;
    const double w = 16.0 * double(kDepth) / double(p.z);
    ImmediateVertex v;
    v.pos[0] = float(double(p.x) * w / (16.0 * kScale));
    v.pos[1] = float(double(p.y) * w / (16.0 * kScale));
    v.pos[2] = float((w - kW0) / kWz);
    // The program writes S and T times Q (one over w).
    const float q = p.q != 0.0f ? p.q : 1.0f;
    v.uv[0] = p.s / q;
    v.uv[1] = p.t / q;
    // The GS's 0x80 is 1.0; ImmediateVertex's 255 is.
    uint32_t c = 0;
    for (int k = 0; k < 4; ++k) c |= uint32_t(std::min(255, p.rgba[k] * 2)) << (8 * k);
    v.colour = c;
    out.vertices.push_back(v);
  }
  // Each strip's triangles.
  uint32_t base = 0;
  for (uint32_t n : strips) {
    for (uint32_t k = 2; k < n; ++k)
      for (uint32_t j : {base + k - 2, base + k - 1, base + k}) out.indices.push_back(j);
    base += n;
  }
  return !out.indices.empty();
}

}  // namespace ballas::hlr
