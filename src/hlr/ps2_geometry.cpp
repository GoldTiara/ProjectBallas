// SPDX-License-Identifier: GPL-3.0-or-later
#include "hlr/ps2_geometry.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "game/sa_engine.h"

namespace ballas::hlr {

namespace {

namespace off = game::sa::off;

std::string hex(uint32_t v) {
  char buf[16];
  std::snprintf(buf, sizeof buf, "%08x", v);
  return buf;
}

// UNPACK formats (VN << 2 | VL).
enum Fmt : uint32_t { kS32 = 0, kS16 = 1, kS8 = 2, kV2_32 = 4, kV2_16 = 5, kV2_8 = 6,
                      kV3_32 = 8, kV3_16 = 9, kV3_8 = 10, kV4_32 = 12, kV4_16 = 13, kV4_8 = 14, kV4_5 = 15 };

uint32_t element_bytes(uint32_t fmt) {
  static const uint8_t kBytes[16] = {4, 2, 1, 0, 8, 4, 2, 0, 12, 6, 3, 0, 16, 8, 4, 2};
  return kBytes[fmt & 15];
}

// One UNPACK seen in the current batch.
struct Unpack {
  uint32_t fmt = 0, num = 0;
  bool usn = false;
  const uint8_t* data = nullptr;
};

constexpr int kSlots = 8;

struct Batch {
  Unpack slots[kSlots];
  int32_t itop = -1;
  void clear() { *this = Batch(); }
};

int16_t s16(const uint8_t* p) { int16_t v; std::memcpy(&v, p, 2); return v; }
uint16_t u16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
float f32(const uint8_t* p) { float v; std::memcpy(&v, p, 4); return v; }
uint32_t u32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

// Turns the batch's unpacked inputs into vertices and strip triangles.
bool flush_batch(const Batch& b, float scale, Mesh& out, std::string& error) {
  const Unpack& pos = b.slots[0];
  if (!pos.data) return true;  // a microprogram call with no vertices
  if (pos.fmt != kV4_16 && pos.fmt != kV4_32 && pos.fmt != kV3_32) {
    error = "unexpected position format " + std::to_string(pos.fmt);
    return false;
  }
  uint32_t n = b.itop >= 0 ? uint32_t(b.itop) : pos.num;
  n = std::min(n, pos.num);
  const uint32_t base = uint32_t(out.vertices.size());
  std::vector<bool> adc(n, false);
  out.vertices.resize(base + n);

  for (uint32_t i = 0; i < n; ++i) {
    Vertex& v = out.vertices[base + i];
    const uint8_t* p = pos.data + i * element_bytes(pos.fmt);
    if (pos.fmt == kV4_16) {
      for (int k = 0; k < 3; ++k) v.pos[k] = float(s16(p + 2 * k)) * scale;
      adc[i] = s16(p + 6) != 0;
    } else {
      for (int k = 0; k < 3; ++k) v.pos[k] = f32(p + 4 * k);
      adc[i] = pos.fmt == kV4_32 && u32(p + 12) != 0;
    }
  }

  for (int s = 1; s < kSlots; ++s) {
    const Unpack& u = b.slots[s];
    if (!u.data) continue;
    const uint32_t m = std::min(n, u.num);
    const uint32_t eb = element_bytes(u.fmt);
    if (s == 1 && (u.fmt == kV2_16 || u.fmt == kV4_16)) {  // texture coordinates
      const bool two = u.fmt == kV4_16;
      out.attrs |= kAttrUv | (two ? kAttrUv2 : 0u);
      for (uint32_t i = 0; i < m; ++i) {
        const uint8_t* p = u.data + i * eb;
        Vertex& v = out.vertices[base + i];
        v.uv[0] = float(s16(p)) / 4096.0f;
        v.uv[1] = float(s16(p + 2)) / 4096.0f;
        if (two) {
          v.uv2[0] = float(s16(p + 4)) / 4096.0f;
          v.uv2[1] = float(s16(p + 6)) / 4096.0f;
        }
      }
    } else if (s == 1 && u.fmt == kV2_32) {  // texture coordinates as floats (RenderWare's generic pipeline)
      out.attrs |= kAttrUv;
      for (uint32_t i = 0; i < m; ++i) {
        const uint8_t* p = u.data + i * eb;
        out.vertices[base + i].uv[0] = f32(p);
        out.vertices[base + i].uv[1] = f32(p + 4);
      }
    } else if (u.fmt == kV4_16 && u.usn) {  // day and night colours, byte-interleaved
      out.attrs |= kAttrColour | kAttrNightColour;
      for (uint32_t i = 0; i < m; ++i) {
        const uint8_t* p = u.data + i * eb;
        Vertex& v = out.vertices[base + i];
        for (int k = 0; k < 4; ++k) {
          const uint16_t c = u16(p + 2 * k);
          v.colour[k] = uint8_t(c);
          v.night[k] = uint8_t(c >> 8);
        }
      }
    } else if (u.fmt == kV4_8 && u.usn) {  // RGBA
      out.attrs |= kAttrColour;
      for (uint32_t i = 0; i < m; ++i) std::memcpy(out.vertices[base + i].colour, u.data + i * eb, 4);
    } else if (u.fmt == kV4_8 || u.fmt == kV3_8) {  // normal
      out.attrs |= kAttrNormal;
      for (uint32_t i = 0; i < m; ++i) {
        const uint8_t* p = u.data + i * eb;
        for (int k = 0; k < 3; ++k) out.vertices[base + i].normal[k] = float(int8_t(p[k])) / 127.0f;
      }
    } else if (u.fmt == kV4_32) {  // skin: weight with the bone index in its low bits
      out.attrs |= kAttrWeights;
      for (uint32_t i = 0; i < m; ++i) {
        const uint8_t* p = u.data + i * eb;
        Vertex& v = out.vertices[base + i];
        for (int k = 0; k < 4; ++k) {
          const uint32_t w = u32(p + 4 * k);
          const uint32_t bits = w & ~0x3FFu;
          std::memcpy(&v.weights[k], &bits, 4);
          uint32_t bone = (w & 0x3FF) >> 2;
          if (bone) --bone;
          if (v.weights[k] == 0.0f) bone = 0;
          v.bones[k] = uint8_t(bone);
        }
      }
    } else {
      error = "unexpected format " + std::to_string(u.fmt) + " in input slot " + std::to_string(s);
      return false;
    }
  }

  // Strip to triangles. A set ADC flag means the vertex does not close a
  // triangle. Winding alternates along the strip.
  for (uint32_t i = 2; i < n; ++i) {
    if (adc[i]) continue;
    const uint32_t a = base + i - 2, c = base + i - 1, d = base + i;
    if (i & 1) out.indices.insert(out.indices.end(), {c, a, d});
    else out.indices.insert(out.indices.end(), {a, c, d});
  }
  ++out.batches;
  return true;
}

}  // namespace

bool decode_mesh_template(const Guest& g, uint32_t tmpl, float scale, Mesh& out, std::string& error) {
  // Gather what VIF1 would receive: the upper half of every tag, then its
  // data. ref data lives elsewhere; cnt data follows the tag.
  std::vector<uint8_t> s;
  uint32_t t = tmpl;
  for (int n = 0;; ++n) {
    if (n == 4096) { error = "DMA template does not end"; return false; }
    const uint8_t* tag = g.ptr(t, 16);
    if (!tag) { error = "DMA tag out of memory at " + hex(t); return false; }
    const uint32_t lo = u32(tag), addr = u32(tag + 4), qwc = lo & 0xFFFF, id = (lo >> 28) & 7;
    s.insert(s.end(), tag + 8, tag + 16);
    const uint32_t src = (id == 3 || id == 4 || id == 0) ? addr : t + 16;
    const uint8_t* data = qwc ? g.ptr(src, qwc * 16) : tag;
    if (!data) { error = "DMA data out of memory at " + hex(src); return false; }
    if (qwc) s.insert(s.end(), data, data + qwc * 16);
    bool done = false;
    switch (id) {
      case 1: t += 16 + qwc * 16; break;    // cnt
      case 3: case 4: t += 16; break;       // ref, refs
      case 0: case 6: case 7: done = true; break;  // refe, ret, end
      default: error = "unexpected DMA tag " + std::to_string(id) + " at " + hex(t); return false;
    }
    if (done) break;
  }

  Batch batch;
  size_t a = 0;
  while (a + 4 <= s.size()) {
    const uint32_t code = u32(&s[a]);
    a += 4;
    const uint32_t cmd = (code >> 24) & 0x7F, num = (code >> 16) & 0xFF, imm = code & 0xFFFF;
    if ((cmd & 0x60) == 0x60) {  // UNPACK
      const uint32_t fmt = cmd & 15, n = num ? num : 256;
      const uint32_t bytes = (element_bytes(fmt) * n + 3) & ~3u;
      if (!element_bytes(fmt) || a + bytes > s.size()) { error = "bad UNPACK"; return false; }
      const uint32_t slot = imm & 0x3FF;
      if (cmd & 0x10) { error = "masked UNPACK"; return false; }
      if (slot < kSlots) batch.slots[slot] = {fmt, n, bool(imm & 0x4000), &s[a]};
      a += bytes;
      continue;
    }
    switch (cmd) {
      case 0x04: batch.itop = int32_t(imm & 0x3FF); break;        // ITOP
      case 0x14: case 0x15: case 0x17:                           // MSCAL, MSCALF, MSCNT
        if (!flush_batch(batch, scale, out, error)) return false;
        batch.clear();
        break;
      case 0x20: a += 4; break;                                  // STMASK
      case 0x30: case 0x31: a += 16; break;                      // STROW, STCOL
      case 0x4A: a += (num ? num : 256) * 8; break;              // MPG
      case 0x50: case 0x51: a += (imm ? imm : 65536) * 16; break;  // DIRECT, DIRECTHL
      default: break;  // NOP, STCYCL, OFFSET, BASE, STMOD, MARK, FLUSH*, MSKPATH3
    }
  }
  return flush_batch(batch, scale, out, error);
}

bool geometry_instanced(const Guest& g, uint32_t geometry) {
  if (!g.valid(geometry, 0x70) || !(g.u32(geometry + off::kGeometryFlags) & 0x01000000)) return false;
  const uint32_t header = g.u32(geometry + off::kGeometryMeshHeader);
  const uint32_t native = g.u32(geometry + off::kGeometryNativeData);
  if (!g.valid(header, 16) || !g.valid(native, 4)) return false;
  const uint32_t meshes = g.u32(header + off::kMeshHeaderCount) & 0xFFFF;
  if (meshes == 0 || meshes > 256 || g.u32(native) != meshes || !g.valid(native, 4 + 4 * meshes)) return false;
  for (uint32_t k = 0; k < meshes; ++k)
    if (!g.valid(g.u32(native + 4 + 4 * k), off::kResEntryTemplate + 4)) return false;
  return true;
}

bool decode_geometry(const Guest& g, uint32_t geometry, float scale, std::vector<GeometryMesh>& out,
                     std::string& error) {
  if (!g.valid(geometry, 0x70)) { error = "geometry out of memory"; return false; }
  if (!(g.u32(geometry + off::kGeometryFlags) & 0x01000000)) { error = "geometry is not native"; return false; }
  const uint32_t header = g.u32(geometry + off::kGeometryMeshHeader);
  const uint32_t native = g.u32(geometry + off::kGeometryNativeData);
  if (!g.valid(header, 16) || !g.valid(native, 4)) { error = "geometry has no mesh header or native data"; return false; }
  const uint32_t meshes = g.u32(header + off::kMeshHeaderCount) & 0xFFFF;
  if (meshes == 0 || meshes > 256 || g.u32(native) != meshes || !g.valid(native, 4 + 4 * meshes) ||
      !g.valid(header + off::kMeshHeaderMeshes, meshes * off::kMeshSize)) {
    error = "mesh count does not match the native data";
    return false;
  }
  out.clear();
  out.resize(meshes);
  for (uint32_t k = 0; k < meshes; ++k) {
    out[k].material = g.u32(header + off::kMeshHeaderMeshes + k * off::kMeshSize + off::kMeshMaterial);
    const uint32_t res = g.u32(native + 4 + 4 * k);
    if (!g.valid(res, off::kResEntryTemplate + 4)) { error = "mesh " + std::to_string(k) + ": no instance data"; return false; }
    if (!decode_mesh_template(g, g.u32(res + off::kResEntryTemplate), scale, out[k].mesh, error)) {
      error = "mesh " + std::to_string(k) + ": " + error;
      return false;
    }
  }
  return true;
}

}  // namespace ballas::hlr
