// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the high-level renderer draws: the list of atomics the game rendered
// in one frame, with the camera, collected through entry hooks on the
// game's frame function and RenderWare's atomic render callback. With
// replace on, the game skips drawing the atomics the high-level renderer
// draws, and the collector finds the point of the game's DMA packet where
// they would have been drawn, so the high-level renderer's image can be
// merged into the PS2 renderer's frame there.
//
// Geometry and textures are decoded once and kept in SceneCache, keyed by
// their guest address and checked against a fingerprint of their data every
// time they are used, since the game streams the world in and out and reuses
// memory.
#pragma once
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "hlr/atomic.h"
#include "hlr/camera.h"
#include "hlr/guest.h"
#include "hlr/immediate.h"
#include "hlr/plants.h"
#include "hlr/ps2_geometry.h"
#include "hlr/ps2_texture.h"
#include "hlr/skin.h"

namespace ballas {
struct Context;
}

namespace ballas::hlr {

// A mesh's material as the game set it up for this draw: vehicles get their
// paint colours (and paint-job textures) written into their materials just
// before they are drawn and restored after, so they are read at draw time.
struct MaterialState {
  uint32_t colour = 0xFFFFFFFFu;  // RGBA8
  uint32_t raster = 0;            // the texture's raster, or 0
  uint32_t env_raster = 0;        // a MatFX environment map's raster, or 0
  float env_coefficient = 0;      // how much of the environment map is added
  float ambient = 1;              // how much of the ambient light the surface takes
  uint32_t material = 0;          // the RpMaterial it was read from
};

// The lights an atomic is drawn with, as the game set them for it.
struct Lighting {
  static constexpr int kMaxDirectional = 8;
  struct Directional {
    float colour[3] = {};
    float direction[3] = {};  // where it shines, in world space
  };
  bool lit = false;  // false: the atomic is drawn with its prelight only
  float ambient[3] = {};
  int count = 0;  // directional lights
  Directional directional[kMaxDirectional];
};

struct DrawItem {
  AtomicInfo atomic;
  Lighting lighting;
  std::vector<MaterialState> materials;  // one per mesh, in the geometry's mesh order
  // A skinned atomic's bones as posed for this draw (read_skin_bones); its
  // vertices are then in world space.
  std::vector<BoneMatrix> bones;
  bool drawn = true;  // the high-level renderer draws it (draws_pipeline, and the bones were read)
};

// The materials of a geometry's meshes as they are now.
void read_materials(const Guest& g, uint32_t geometry, std::vector<MaterialState>& out);

// Replaces vehicle marker colours (primary 3CFF00, secondary FF00AF,
// tertiary 00FFFF, quaternary FF00FF) with the paint of the vehicle being
// drawn, as the vehicle pipeline does: four indices into the game's colour
// table, read at gp + kVehicleColoursGp.
void apply_vehicle_paint(const Guest& g, uint32_t gp, std::vector<MaterialState>& materials);

// Scales a vehicle material's environment map by the shininess in the
// vehicle pipeline's plugin data, as its mesh callback does.
void apply_vehicle_env(const Guest& g, uint32_t gp, std::vector<MaterialState>& materials);

// The game's current ambient and directional light (gp + kAmbientLightGp,
// kDirectionalLightGp), which the skin pipeline lights peds with. False,
// with `out` unlit, when they cannot be read.
bool read_lighting(const Guest& g, uint32_t gp, Lighting& out);

// The lights of the game's world that are on (flag 1) now: what RenderWare's
// generic light setup lights other atomics (vehicles) with. The ambient
// lights add up.
bool read_world_lighting(const Guest& g, Lighting& out);

struct Frame {
  uint64_t number = 0;
  bool has_camera = false;
  CameraInfo camera;
  // The building pipeline's colour constants (sa::var::kNightBalanceGp):
  // how far the prelight is blended towards the night colours, the weight
  // of the night alpha, and the ambient colour added (0 to 1, as the game
  // scales it: byte / 255.1).
  float night_balance = 0.0f;
  float night_alpha = 1.0f;
  float building_ambient[3] = {};
  // The fog render states when the first atomic was drawn: whether the
  // world is fogged and the colour (0 to 1).
  bool fog = false;
  float fog_colour[3] = {};
  std::vector<DrawItem> items;
  // Immediate-mode batches, in the order the game drew them (the sky
  // gradient, drawn just before the frame function, first).
  std::vector<ImmediateBatch> immediates;
};

class FrameCollector {
 public:
  explicit FrameCollector(const Guest& g) : g_(g) {}

  // Installs the entry hooks (one collector at a time) or removes them.
  // Fails until the recompiled code's module tables are registered.
  bool install();
  static void uninstall();

  // With replace on, the game no longer draws the atomics the high-level
  // renderer draws (draws_pipeline): their render callback returns at once.
  void set_replace(bool on) { replace_ = on; }

  // What the hooks call: the game starts drawing a frame, or renders an
  // atomic. atomic() returns true when the game should skip drawing it.
  void begin_frame();
  // `gp` is the game's gp register (for the vehicle being drawn's paint).
  bool atomic(uint32_t addr, uint32_t gp = 0);
  // When atomic() returns true for an atomic of a lit RenderWare pipeline,
  // the light setup flags its pipeline would have left (sa::var::
  // kLightsChangedGp, kLightsLoadedGp), for the hook to write: the game's
  // next draws then decide as if it had drawn this one.
  struct LightFlags {
    bool set = false;
    uint8_t changed = 0, loaded = 0;
  };
  const LightFlags& light_flags() const { return light_flags_; }

  // Immediate-mode drawing (see immediate.h). The game sets a render state;
  // starts the sky (the background phase, before the frame function);
  // transforms Im3D vertices and draws them; flushes its primitive batch;
  // returns from the frame function. The draw calls return true when the
  // game should skip drawing: with replace on, for everything before the
  // world point that the high-level renderer can draw.
  void render_state(uint32_t state, uint32_t value) { states_.set(state, value); }
  void sky_begin();
  void im3d_transform(uint32_t vertices, uint32_t count, uint32_t matrix);
  bool im3d_render(uint32_t type, uint32_t indices, uint32_t count);
  // RwIm3DRenderPrimitive: the transformed vertices in order.
  bool im3d_render_list(uint32_t type);
  bool batch_flush(uint32_t batch);
  // The water batch at `batch` drawn with `count` elements: as batch_flush.
  bool water_flush(uint32_t batch, uint32_t count);
  // The plant pipeline drawing `count` ground triangle records (fn::kPlantRender)
  // with the gp register `gp`: as batch_flush.
  bool plants(uint32_t records, uint32_t count, uint32_t gp);
  void scene_end() {
    phase_ = ImmediateBatch::kPost;
    building_ended_ = true;
  }

  // The last complete frame, or nullptr before the first one.
  const Frame* latest() const { return complete_.empty() ? nullptr : &complete_.back(); }
  // A recent complete frame by number, or nullptr.
  const Frame* find(uint64_t number) const;

  // The world point: where the game starts drawing entities (fn::kRenderListA),
  // after the sky. world_marker() records the packet write pointer there;
  // scratch_copied() follows it out of the scratchpad into main memory;
  // vif1_tag() returns the frame whose world point the GS has just reached
  // (the VIF1 DMA read the first tag at or past it), once, or nullptr.
  void world_marker(uint32_t packet_write);
  void scratch_copied(uint32_t spr_offset, uint32_t madr, uint32_t qwc);
  const Frame* vif1_tag(uint32_t tadr);
  // The nearest world point past `addr` within a tag's reach of it, or 0: one
  // inside a tag's data (when nothing the game draws ends a tag there, as in
  // some cutscenes with only the post effects after the world), for vif1_tag()
  // when the DMA gets there.
  uint32_t point_after(uint32_t addr) const;

 private:
  static constexpr size_t kKeep = 4;  // complete frames kept for find()
  struct Marker {
    uint64_t frame = 0;
    uint32_t addr = 0;  // a scratchpad pointer until resolved, then a main-memory address
  };
  Guest g_;
  Frame building_;
  std::deque<Frame> complete_;
  uint64_t frames_ = 0;
  bool replace_ = false;
  std::vector<Marker> pending_, resolved_;
  bool building_ended_ = false;  // the frame being built has all its atomics (scene_end)
  // Immediate-mode state.
  RenderStates states_;
  ImmediateBatch::Phase phase_ = ImmediateBatch::kPost;
  std::vector<ImmediateVertex> im3d_vertices_;
  std::vector<ImmediateBatch> background_;  // drawn before the frame function: the next frame's
  PlantPlacer plants_;
  // The lights the vertex unit last got from the lit pipelines' setup,
  // which skinned atomics keep using until the game changes its lights.
  Lighting loaded_lights_;
  LightFlags light_flags_;
  void light_setup(DrawItem& item, uint32_t gp);
  bool plants_failed_ = false;  // the plant program could not be loaded
  bool add_immediate(ImmediateBatch&& batch);
};

// True for the atomic pipelines the high-level renderer draws itself
// (skinned ones when their bones can be read).
bool draws_pipeline(uint32_t pipeline);

// Reads what the high-level renderer needs to draw the atomic at `addr` as
// the game is about to: its materials (with the vehicle's paint, given the
// game's gp), a skinned atomic's bones and, for geometry that asks for
// lighting (flag 0x20) in the pipelines the high-level renderer lights
// (peds, given gp, and vehicles), the lights the game set for it. False
// when it is not an atomic.
bool read_draw_item(const Guest& g, uint32_t addr, uint32_t gp, DrawItem& item);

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
  bool replaced = false;  // the image came from the texture source
  // The texture source is still loading this texture: the game's image is
  // used meanwhile, and the source is asked again on later frames.
  bool pending = false;
  uint32_t source_key = 0;
  std::string source_name;
  uint64_t last_used = 0;
};

// Replacement textures (the PC release's, say), by the key of the name of
// the dictionary the game loaded a texture from and the texture's own name.
class TextureSource {
 public:
  enum class Lookup { kFound, kMissing, kPending };
  virtual ~TextureSource() = default;
  // kPending: the source is loading it (off the game's thread); ask again
  // on a later frame.
  virtual Lookup find(uint32_t txd_key, std::string_view name, Image& out) = 0;
};

// The key of the dictionary a texture was loaded into, from the game's
// texture store (0 when it is not there).
uint32_t texture_dictionary_key(const Guest& g, uint32_t texture);

class SceneCache {
 public:
  // Textures are taken from `source` when it has them (nullptr: never).
  // Rasters already decoded keep their image until they change.
  void set_texture_source(TextureSource* source) { source_ = source; }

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
  std::unordered_map<uint32_t, uint32_t> raster_textures_;  // raster -> the RwTexture a geometry used it through
  TextureSource* source_ = nullptr;
  TextureDecoder decoder_;
  uint64_t next_id_ = 1;
};

// Fingerprints of the guest data an entry was decoded from (exposed for tests).
uint64_t geometry_fingerprint(const Guest& g, uint32_t geometry);
uint64_t raster_fingerprint(const Guest& g, uint32_t raster);

}  // namespace ballas::hlr
