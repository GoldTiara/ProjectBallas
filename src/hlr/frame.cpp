// SPDX-License-Identifier: GPL-3.0-or-later
#include "hlr/frame.h"

#include <algorithm>
#include <cstdio>

#include "game/sa_engine.h"
#include "runtime/dispatch.h"

namespace ballas::hlr {

namespace sa = game::sa;
namespace off = sa::off;

namespace {

FrameCollector* g_collector = nullptr;

bool on_render_frame(Context&, uint32_t) {
  if (g_collector) g_collector->begin_frame();
  return false;
}

bool on_atomic_render(Context& c, uint32_t) {
  if (g_collector) g_collector->atomic(c.gpr[4].uw[0]);
  return false;
}

// FNV-1a over 32-bit words.
struct Hash {
  uint64_t h = 0xcbf29ce484222325ull;
  void add(uint32_t v) {
    for (int i = 0; i < 4; ++i) {
      h ^= (v >> (8 * i)) & 0xFF;
      h *= 0x100000001b3ull;
    }
  }
  void add_bytes(const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
      h ^= p[i];
      h *= 0x100000001b3ull;
    }
  }
};

}  // namespace

bool FrameCollector::install() {
  g_collector = this;
  return rt::set_entry_hook(0, sa::fn::kRenderFrame, on_render_frame) &&
         rt::set_entry_hook(0, sa::fn::kAtomicDefaultRender, on_atomic_render);
}

void FrameCollector::uninstall() {
  rt::set_entry_hook(0, sa::fn::kRenderFrame, nullptr);
  rt::set_entry_hook(0, sa::fn::kAtomicDefaultRender, nullptr);
  g_collector = nullptr;
}

void FrameCollector::begin_frame() {
  if (frames_) {
    building_.number = frames_;
    std::swap(complete_, building_);
  }
  ++frames_;
  building_.items.clear();
  building_.has_camera = false;
}

void FrameCollector::atomic(uint32_t addr) {
  if (!frames_) return;  // before the first frame function call
  DrawItem item;
  std::string err;
  if (!read_atomic(g_, addr, item.atomic, err)) return;
  if (!building_.has_camera) building_.has_camera = read_camera(g_, 0, building_.camera, err);
  building_.items.push_back(item);
}

uint64_t geometry_fingerprint(const Guest& g, uint32_t geo) {
  Hash h;
  for (uint32_t o = 0; o < 0x64; o += 4) h.add(g.u32(geo + o));
  const uint32_t native = g.u32(geo + off::kGeometryNativeData);
  const uint32_t n = g.u32(native);
  h.add(n);
  for (uint32_t k = 0; k < n && k < 256; ++k) {
    const uint32_t res = g.u32(native + 4 + 4 * k);
    h.add(res);
    // The template's tags: where each attribute's data lives and its size.
    uint32_t t = g.u32(res + off::kResEntryTemplate);
    h.add(t);
    for (int i = 0; i < 64; ++i) {
      const uint32_t lo = g.u32(t), hi = g.u32(t + 4);
      h.add(lo);
      h.add(hi);
      const uint32_t id = (lo >> 28) & 7;
      if (id == 1) t += 16 + (lo & 0xFFFF) * 16;
      else if (id == 3 || id == 4) t += 16;
      else break;
    }
  }
  return h.h;
}

uint64_t raster_fingerprint(const Guest& g, uint32_t raster) {
  Hash h;
  // Not the whole raster: TEX0's addresses change whenever the game's
  // texture cache moves it in GS memory.
  for (uint32_t o : {off::kRasterPixels, off::kRasterPalette, off::kRasterWidth, off::kRasterHeight,
                     off::kRasterDepth, off::kRasterUpload})
    h.add(g.u32(raster + o));
  h.add(g.u32(raster + off::kRasterTex0) & ~0x3FFFu);
  h.add(g.u32(raster + off::kRasterTex0 + 4) & ~(0x3FFFu << 5));
  // A sample of the uploaded data: the start of every transfer.
  const uint32_t packet = g.u32(raster + off::kRasterUpload);
  const uint32_t pairs = g.u32(packet);
  uint32_t t = packet + 16;
  for (uint32_t k = 0; k < 2 * pairs && k < 32; ++k) {
    const uint32_t lo = g.u32(t), qwc = lo & 0xFFFF, id = (lo >> 28) & 7;
    const uint32_t src = id == 1 ? t + 16 : g.u32(t + 4);
    h.add(lo);
    h.add(src);
    const uint32_t bytes = std::min<uint32_t>(qwc * 16, 256);
    if (const uint8_t* p = g.ptr(src, bytes)) h.add_bytes(p, bytes);
    t += id == 1 ? 16 + qwc * 16 : 16;
  }
  return h.h;
}

const GeometryEntry& SceneCache::geometry(const Guest& g, uint32_t addr, uint32_t pipeline, uint64_t frame) {
  GeometryEntry& e = geometries_[addr];
  const uint64_t fp = geometry_fingerprint(g, addr);
  if (!e.id || e.fingerprint != fp) {
    e = GeometryEntry();
    e.id = next_id_++;
    e.fingerprint = fp;
    e.ok = decode_geometry(g, addr, position_scale(pipeline), e.meshes, e.error);
    for (const GeometryMesh& m : e.meshes) {
      const uint32_t tex = g.u32(m.material + off::kMaterialTexture);
      e.rasters.push_back(tex ? g.u32(tex + off::kTextureRaster) : 0);
      e.colours.push_back(g.u32(m.material + off::kMaterialColour));
    }
  }
  e.last_used = frame;
  return e;
}

const TextureEntry& SceneCache::texture(const Guest& g, uint32_t raster, uint64_t frame) {
  TextureEntry& e = textures_[raster];
  const uint64_t fp = raster_fingerprint(g, raster);
  if (!e.id || e.fingerprint != fp) {
    e = TextureEntry();
    e.id = next_id_++;
    e.fingerprint = fp;
    e.ok = decoder_.decode(g, raster, e.image, e.error);
  }
  e.last_used = frame;
  return e;
}

void SceneCache::evict_unused_since(uint64_t frame) {
  std::erase_if(geometries_, [frame](const auto& kv) { return kv.second.last_used < frame; });
  std::erase_if(textures_, [frame](const auto& kv) { return kv.second.last_used < frame; });
}

}  // namespace ballas::hlr
