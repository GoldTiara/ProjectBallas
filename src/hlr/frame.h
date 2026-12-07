// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the high-level renderer draws: the list of atomics the game rendered
// in one frame, with the camera, collected through entry hooks on the
// game's frame function and RenderWare's atomic render callback. The game
// still renders as before; this only watches.
//
// Geometry and textures are decoded once and kept in SceneCache, keyed by
// their guest address and checked against a fingerprint of their data every
// time they are used, since the game streams the world in and out and reuses
// memory.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "hlr/atomic.h"
#include "hlr/camera.h"
#include "hlr/guest.h"
#include "hlr/ps2_geometry.h"
#include "hlr/ps2_texture.h"

namespace ballas {
struct Context;
}

namespace ballas::hlr {

struct DrawItem {
  AtomicInfo atomic;
};

struct Frame {
  uint64_t number = 0;
  bool has_camera = false;
  CameraInfo camera;
  std::vector<DrawItem> items;
};

class FrameCollector {
 public:
  explicit FrameCollector(const Guest& g) : g_(g) {}

  // Installs the entry hooks (one collector at a time) or removes them.
  // Fails until the recompiled code's module tables are registered.
  bool install();
  static void uninstall();

  // What the hooks call: the game starts drawing a frame, or renders an atomic.
  void begin_frame();
  void atomic(uint32_t addr);

  // The last complete frame, or nullptr before the first one.
  const Frame* latest() const { return complete_.number ? &complete_ : nullptr; }

 private:
  Guest g_;
  Frame building_, complete_;
  uint64_t frames_ = 0;
};

// One decoded geometry. `id` changes whenever the data behind the address
// changed, so a GPU copy keyed by id is never stale.
struct GeometryEntry {
  uint64_t id = 0;
  uint64_t fingerprint = 0;
  bool ok = false;
  std::string error;
  std::vector<GeometryMesh> meshes;
  std::vector<uint32_t> rasters;  // per mesh: the material's texture raster, or 0
  std::vector<uint32_t> colours;  // per mesh: the material colour (RGBA8)
  uint64_t last_used = 0;
};

struct TextureEntry {
  uint64_t id = 0;
  uint64_t fingerprint = 0;
  bool ok = false;
  std::string error;
  Image image;
  uint64_t last_used = 0;
};

class SceneCache {
 public:
  // The geometry at `addr`, decoded with the pipeline's position scale;
  // re-decoded when its fingerprint changed. `frame` marks it as used.
  const GeometryEntry& geometry(const Guest& g, uint32_t addr, uint32_t pipeline, uint64_t frame);
  const TextureEntry& texture(const Guest& g, uint32_t raster, uint64_t frame);

  // Drops entries not used since `frame`.
  void evict_unused_since(uint64_t frame);

  size_t geometries() const { return geometries_.size(); }
  size_t textures() const { return textures_.size(); }

 private:
  std::unordered_map<uint32_t, GeometryEntry> geometries_;
  std::unordered_map<uint32_t, TextureEntry> textures_;
  TextureDecoder decoder_;
  uint64_t next_id_ = 1;
};

// Fingerprints of the guest data an entry was decoded from (exposed for tests).
uint64_t geometry_fingerprint(const Guest& g, uint32_t geometry);
uint64_t raster_fingerprint(const Guest& g, uint32_t raster);

}  // namespace ballas::hlr
