// SPDX-License-Identifier: GPL-3.0-or-later
#include "hlr/frame.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "game/sa_engine.h"
#include "runtime/dispatch.h"
#include "runtime/memory.h"

namespace ballas::hlr {

namespace sa = game::sa;
namespace off = sa::off;

namespace {

FrameCollector* g_collector = nullptr;

bool on_render_frame(Context&, uint32_t) {
  if (g_collector) g_collector->begin_frame();
  return false;
}

bool on_world_point(Context& c, uint32_t) {
  if (!g_collector) return false;
  const uint32_t gp = c.gpr[28].uw[0];
  uint32_t ptr = 0;
  std::memcpy(&ptr, c.rdram + ((gp + sa::var::kPacketWriteGp) & 0x1FFFFFCu), 4);
  g_collector->world_marker(ptr);
  return false;
}

bool on_render_state(Context& c, uint32_t) {
  if (g_collector) g_collector->render_state(c.gpr[4].uw[0], c.gpr[5].uw[0]);
  return false;
}

bool on_sky_background(Context&, uint32_t) {
  if (g_collector) g_collector->sky_begin();
  return false;
}

bool on_scene_end(Context&, uint32_t) {
  if (g_collector) g_collector->scene_end();
  return false;
}

bool on_im3d_transform(Context& c, uint32_t) {
  if (g_collector) g_collector->im3d_transform(c.gpr[4].uw[0], c.gpr[5].uw[0], c.gpr[6].uw[0]);
  return false;
}

bool on_im3d_render(Context& c, uint32_t) {
  if (!g_collector || !g_collector->im3d_render(c.gpr[4].uw[0], c.gpr[5].uw[0], c.gpr[6].uw[0])) return false;
  c.gpr[2].ud[0] = 1;  // TRUE
  return true;
}

bool on_im3d_render_list(Context& c, uint32_t) {
  if (!g_collector || !g_collector->im3d_render_list(c.gpr[4].uw[0])) return false;
  c.gpr[2].ud[0] = 1;  // TRUE
  return true;
}

bool on_batch_flush(Context& c, uint32_t) {
  if (!g_collector) return false;
  const uint32_t batch = c.gpr[4].uw[0];
  uint32_t count = 0;
  std::memcpy(&count, c.rdram + ((batch + off::kBatchCount) & 0x1FFFFFCu), 4);
  if (!g_collector->batch_flush(batch)) return false;
  // As the flush does: the batch is emptied and the count returned.
  const uint32_t zero = 0;
  std::memcpy(c.rdram + ((batch + off::kBatchCount) & 0x1FFFFFCu), &zero, 4);
  c.gpr[2].ud[0] = count;
  return true;
}

bool on_quad_batch_render(Context& c, uint32_t) {
  const uint32_t elements = c.gpr[4].uw[0];
  if (!g_collector || elements != sa::var::kWaterBatch + off::kWaterBatchElements) return false;
  if (!g_collector->water_flush(sa::var::kWaterBatch, c.gpr[5].uw[0])) return false;
  c.gpr[2].ud[0] = 1;  // TRUE, as it returns once drawn; its caller empties the batch
  return true;
}

bool on_plant_render(Context& c, uint32_t) {
  if (!g_collector || !g_collector->plants(c.gpr[4].uw[0], c.gpr[5].uw[0], c.gpr[28].uw[0])) return false;
  c.gpr[2].ud[0] = 1;  // TRUE, as it returns once drawn
  return true;
}

bool on_atomic_render(Context& c, uint32_t) {
  if (!g_collector) return false;
  const uint32_t atomic = c.gpr[4].uw[0];
  if (!g_collector->atomic(atomic, c.gpr[28].uw[0])) return false;
  if (const auto& f = g_collector->light_flags(); f.set) {
    mem::write<uint8_t>(c, c.gpr[28].uw[0] + sa::var::kLightsChangedGp, f.changed);
    mem::write<uint8_t>(c, c.gpr[28].uw[0] + sa::var::kLightsLoadedGp, f.loaded);
  }
  c.gpr[2].ud[0] = atomic;  // AtomicDefaultRenderCallBack returns its atomic
  return true;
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

struct HookEntry {
  uint32_t addr;
  rt::EntryHook hook;
};
// The collector's hooks; it shares some functions with other hooks (the
// widescreen fix squeezes text in the batch flush).
const HookEntry kHooks[] = {
    {sa::fn::kRenderFrame, on_render_frame},          {sa::fn::kAtomicDefaultRender, on_atomic_render},
    {sa::fn::kRenderListA, on_world_point},           {sa::fn::kRenderStateSet, on_render_state},
    {sa::fn::kRenderSkyBackground, on_sky_background}, {sa::fn::kSceneEnd, on_scene_end},
    {sa::fn::kIm3DTransform, on_im3d_transform},       {sa::fn::kIm3DRenderIndexed, on_im3d_render},
    {sa::fn::kBatchFlush, on_batch_flush},            {sa::fn::kQuadBatchRender, on_quad_batch_render},
    {sa::fn::kPlantRender, on_plant_render},           {sa::fn::kIm3DRender, on_im3d_render_list},
};
}  // namespace

bool FrameCollector::install() {
  g_collector = this;
  bool ok = true;
  for (const HookEntry& h : kHooks) ok = rt::add_entry_hook(0, h.addr, h.hook) && ok;
  return ok;
}

void FrameCollector::uninstall() {
  for (const HookEntry& h : kHooks) rt::remove_entry_hook(0, h.addr, h.hook);
  g_collector = nullptr;
}

void FrameCollector::begin_frame() {
  if (frames_) {
    complete_.push_back(std::move(building_));
    if (complete_.size() > kKeep) complete_.pop_front();
  }
  building_ = Frame();
  building_.number = ++frames_;
  building_ended_ = false;
  // Clamped to 0..1 (and NaN to 0): read from memory the game may be
  // writing.
  auto unit = [](float v) { return v > 0.0f ? std::min(v, 1.0f) : 0.0f; };
  building_.night_balance = unit(g_.f32(sa::var::kGp + sa::var::kNightBalanceGp));
  building_.night_alpha = unit(1.0f - g_.f32(sa::var::kGp + sa::var::kDayAlphaGp));
  for (int k = 0; k < 3; ++k)
    building_.building_ambient[k] = float(g_.u8(sa::var::kGp + sa::var::kBuildingAmbientGp + k)) / 255.1f;
  building_.immediates = std::move(background_);
  background_.clear();
  phase_ = ImmediateBatch::kScene;
  // A world point never reached (the packet was never sent) is dropped.
  pending_.clear();
  std::erase_if(resolved_, [this](const Marker& m) { return m.frame + kKeep <= frames_; });
}

const Frame* FrameCollector::find(uint64_t number) const {
  if (building_ended_ && building_.number == number) return &building_;
  for (const Frame& f : complete_)
    if (f.number == number) return &f;
  return nullptr;
}

void FrameCollector::world_marker(uint32_t packet_write) {
  phase_ = ImmediateBatch::kWorld;
  if (!replace_ || !frames_) return;
  Marker m{frames_, packet_write};
  if ((packet_write >> 28) == 7) {
    pending_.push_back(m);  // in the scratchpad: resolved when it is copied out
  } else {
    m.addr &= 0x1FFFFFF0u;
    resolved_.push_back(m);
  }
}

void FrameCollector::scratch_copied(uint32_t spr_offset, uint32_t madr, uint32_t qwc) {
  for (auto it = pending_.begin(); it != pending_.end();) {
    const uint32_t off = it->addr & 0x3FF0u;
    if (off >= spr_offset && off - spr_offset < qwc * 16) {
      resolved_.push_back({it->frame, (madr & 0x1FFFFFF0u) + (off - spr_offset)});
      it = pending_.erase(it);
    } else {
      ++it;
    }
  }
}

const Frame* FrameCollector::vif1_tag(uint32_t tadr) {
  if (resolved_.empty()) return nullptr;
  tadr &= 0x1FFFFFF0u;
  // The packet is one run of memory: the first tag at or past the point is
  // within a tag's reach of it. The game keeps two packets and may build
  // more than one frame into the same one before the GS gets to it, so a
  // point can have several markers: the packet holds the newest frame that
  // has all its atomics (a frame still being built has not been sent).
  uint64_t number = 0;
  for (const Marker& m : resolved_)
    if (tadr >= m.addr && tadr - m.addr < 0x4000 && find(m.frame)) number = std::max(number, m.frame);
  if (!number) return nullptr;
  // Older markers at that point are frames the GS never got.
  std::erase_if(resolved_, [&](const Marker& m) {
    return m.frame <= number && tadr >= m.addr && tadr - m.addr < 0x4000;
  });
  return find(number);
}

uint32_t FrameCollector::point_after(uint32_t addr) const {
  addr &= 0x1FFFFFF0u;
  uint32_t best = 0;
  for (const Marker& m : resolved_)
    if (m.addr > addr && m.addr - addr < 0x4000 && (!best || m.addr < best)) best = m.addr;
  return best;
}

// The light setup of RenderWare's lit pipelines and the skinned peds'
// (sa::var::kLightsChangedGp): a skinned atomic drawn while the lights are
// unchanged since the last upload is lit with those, not with the lights at
// gp now (in cutscenes, the props' lights light the actors).
void FrameCollector::light_setup(DrawItem& item, uint32_t gp) {
  light_flags_ = LightFlags();
  const uint32_t pipeline = item.atomic.pipeline;
  const bool skinned = pipeline == sa::pipe::kSkinPed || pipeline == sa::pipe::kSkinGeneric;
  if (!gp || (!skinned && pipeline != sa::pipe::kGeneric)) return;
  const bool lit = g_.u32(item.atomic.geometry + off::kGeometryFlags) & 0x20;
  light_flags_.set = true;
  if (skinned && g_.u8(gp + sa::var::kLightsChangedGp) == 0 && g_.u8(gp + sa::var::kLightsLoadedGp) == 1) {
    if (lit) item.lighting = loaded_lights_;
    light_flags_.changed = 0;
    light_flags_.loaded = 1;
    return;
  }
  if (lit) loaded_lights_ = item.lighting;
  light_flags_.changed = 0;
  light_flags_.loaded = skinned || lit ? 1 : 0;
}

bool FrameCollector::atomic(uint32_t addr, uint32_t gp) {
  if (!frames_) return false;  // before the first frame function call
  DrawItem item;
  if (!read_draw_item(g_, addr, gp, item)) return false;
  light_setup(item, gp);
  std::string err;
  if (!building_.has_camera) building_.has_camera = read_camera(g_, 0, building_.camera, err);
  if (building_.items.empty()) {
    building_.fog = states_.fog;
    for (int k = 0; k < 3; ++k) building_.fog_colour[k] = float((states_.fog_colour >> (16 - 8 * k)) & 0xFF) / 255.0f;
  }
  const bool skip = replace_ && item.drawn;
  building_.items.push_back(std::move(item));
  return skip;
}

void FrameCollector::sky_begin() {
  phase_ = ImmediateBatch::kBackground;
  background_.clear();
}

void FrameCollector::im3d_transform(uint32_t vertices, uint32_t count, uint32_t matrix) {
  if (!read_im3d_vertices(g_, vertices, count, matrix, im3d_vertices_)) im3d_vertices_.clear();
}

bool FrameCollector::im3d_render(uint32_t type, uint32_t indices, uint32_t count) {
  ImmediateBatch batch;
  if (!read_im3d_primitive(g_, type, indices, count, im3d_vertices_, batch)) return false;
  return add_immediate(std::move(batch));
}

bool FrameCollector::im3d_render_list(uint32_t type) {
  ImmediateBatch batch;
  if (!read_im3d_list(type, im3d_vertices_, batch)) return false;
  return add_immediate(std::move(batch));
}

bool FrameCollector::batch_flush(uint32_t addr) {
  if (!frames_) return false;
  if (!building_.has_camera) {
    std::string err;
    building_.has_camera = read_camera(g_, 0, building_.camera, err);
  }
  ImmediateBatch batch;
  if (!building_.has_camera || !read_batch(g_, addr, building_.camera, batch)) return false;
  return add_immediate(std::move(batch));
}

bool FrameCollector::water_flush(uint32_t batch, uint32_t count) {
  if (!frames_) return false;
  ImmediateBatch b;
  if (!read_water_batch(g_, batch, count, b)) return false;
  return add_immediate(std::move(b));
}

bool FrameCollector::plants(uint32_t records, uint32_t count, uint32_t gp) {
  if (!frames_ || plants_failed_) return false;
  if (!plants_.loaded() && !plants_.load_program(g_, sa::var::kPlantProgram)) {
    plants_failed_ = true;
    return false;
  }
  PlantInputs in;
  in.records = records;
  in.count = count;
  // The cards the program has: the pipeline only sends them again when
  // they change, so the last ones sent.
  in.table = g_.u32(gp + sa::var::kPlantTableGp);
  for (int k = 0; k < 3; ++k) in.camera[k] = g_.f32(sa::var::kPlantCamera + 4 * k);
  // As 0x48BFA0 sends the fade: one within the near squared distance, down
  // to zero at the far one.
  const float near = g_.f32(gp + sa::var::kPlantFadeNearGp), far = g_.f32(gp + sa::var::kPlantFadeFarGp);
  if (!(far > near)) return false;
  in.fade[0] = far / (far - near);
  in.fade[1] = -1.0f / (far - near);
  in.wind = g_.f32(gp + sa::var::kPlantWindGp);
  ImmediateBatch b;
  if (!plants_.place(g_, in, b)) return false;
  return add_immediate(std::move(b));
}

bool FrameCollector::add_immediate(ImmediateBatch&& batch) {
  if (!frames_) return false;
  batch.phase = phase_;
  batch.states = states_;
  batch.replaced = replace_ && immediate_taken(batch);
  const bool skip = batch.replaced;
  if (phase_ == ImmediateBatch::kBackground)
    background_.push_back(std::move(batch));
  else
    building_.immediates.push_back(std::move(batch));
  return skip;
}

namespace {

// Adds a directional light that is on (flag 1) to `out`.
// `matrix`: the frame's LTM, or its modelling matrix (the same for the
// game's lights, which have no parent frame, unless the LTM is stale).
void add_directional(const Guest& g, uint32_t light, Lighting& out, uint32_t matrix = off::kFrameLTM,
                     bool check_on = true) {
  const uint32_t frame = g.u32(light + off::kLightFrame);
  if ((check_on && !((g.u32(light) >> 16) & 1)) || !g.valid(frame, matrix + 48) ||
      out.count == Lighting::kMaxDirectional)
    return;
  Lighting::Directional& d = out.directional[out.count++];
  for (int k = 0; k < 3; ++k) {
    d.colour[k] = g.f32(light + off::kLightColour + 4 * k);
    d.direction[k] = g.f32(frame + matrix + 32 + 4 * k);
  }
}

}  // namespace

bool read_draw_item(const Guest& g, uint32_t addr, uint32_t gp, DrawItem& item) {
  item = DrawItem();
  std::string err;
  if (!read_atomic(g, addr, item.atomic, err)) return false;
  read_materials(g, item.atomic.geometry, item.materials);
  const uint32_t pipeline = item.atomic.pipeline;
  if (pipeline == sa::pipe::kVehicle && gp) {
    apply_vehicle_paint(g, gp, item.materials);
    apply_vehicle_env(g, gp, item.materials);
  } else if (pipeline == sa::pipe::kGeneric || pipeline == sa::pipe::kSkinGeneric) {
    // RenderWare's own pipelines have no MatFX: a vehicle drawn through them
    // (the taxi in the intro cutscene) shows no reflection.
    for (MaterialState& m : item.materials) m.env_coefficient = 0;
  }
  item.drawn = draws_pipeline(pipeline) && geometry_instanced(g, item.atomic.geometry);
  const bool lit = g.u32(item.atomic.geometry + off::kGeometryFlags) & 0x20;
  if (pipeline == sa::pipe::kSkinPed || pipeline == sa::pipe::kSkinGeneric) {
    if (!read_skin_bones(g, addr, item.bones, err)) item.drawn = false;
    if (gp && lit) read_lighting(g, gp, item.lighting);
  } else if (pipeline == sa::pipe::kGeneric) {
    if (gp && lit) read_lighting(g, gp, item.lighting);
  } else if (pipeline == sa::pipe::kVehicle && lit) {
    read_world_lighting(g, item.lighting);
  }
  return true;
}

bool read_lighting(const Guest& g, uint32_t gp, Lighting& out) {
  out = Lighting();
  const uint32_t ambient = g.u32(gp + sa::var::kAmbientLightGp);
  const uint32_t direct = g.u32(gp + sa::var::kDirectionalLightGp);
  auto is_light = [&](uint32_t l, uint32_t kind) {
    return g.valid(l, off::kLightColour + 12) && (g.u32(l) & 0xFFFF) == (3u | (kind << 8));
  };
  if (!is_light(ambient, 2) || !is_light(direct, 1)) return false;
  for (int k = 0; k < 3; ++k) out.ambient[k] = g.f32(ambient + off::kLightColour + 4 * k);
  // As the light setup (0x3A98C0): without the directional light, ambient
  // only; with it, the extra directional lights too. It takes each light's
  // direction from its frame's modelling matrix.
  if ((g.u32(direct) >> 16) & 1) {
    add_directional(g, direct, out, off::kFrameModelling);
    const int32_t extra = int32_t(g.u32(gp + sa::var::kExtraLightCountGp));
    for (int32_t i = 0; i < extra && i < Lighting::kMaxDirectional - 1; ++i) {
      const uint32_t l = g.u32(sa::var::kExtraLights + 4 * uint32_t(i));
      if (g.valid(l, off::kLightColour + 12)) add_directional(g, l, out, off::kFrameModelling, /*check_on=*/false);
    }
  }
  out.lit = true;
  return true;
}

bool read_world_lighting(const Guest& g, Lighting& out) {
  out = Lighting();
  const uint32_t world = g.u32(sa::var::kSceneWorld);
  if (!g.valid(world, off::kWorldLights + 4)) return false;
  const uint32_t head = world + off::kWorldLights;
  uint32_t link = g.u32(head);
  for (int n = 0; link != head && n < 64; ++n, link = g.u32(link)) {
    const uint32_t l = link - off::kLightWorldLink;
    if (!g.valid(l, off::kLightWorldLink + 4)) return false;
    const uint32_t head_word = g.u32(l);
    if ((head_word & 0xFF) != 3 || !((head_word >> 16) & 1)) continue;  // not a light, or off
    const uint32_t kind = (head_word >> 8) & 0xFF;
    if (kind == 2)
      for (int k = 0; k < 3; ++k) out.ambient[k] += g.f32(l + off::kLightColour + 4 * k);
    else if (kind == 1)
      add_directional(g, l, out);
  }
  out.lit = true;
  return true;
}

void read_materials(const Guest& g, uint32_t geometry, std::vector<MaterialState>& out) {
  out.clear();
  const uint32_t header = g.u32(geometry + off::kGeometryMeshHeader);
  if (!g.valid(header, off::kMeshHeaderMeshes)) return;
  const uint32_t n = std::min<uint32_t>(g.u32(header + off::kMeshHeaderCount) & 0xFFFF, 64);
  out.resize(n);
  for (uint32_t k = 0; k < n; ++k) {
    const uint32_t mat = g.u32(header + off::kMeshHeaderMeshes + k * off::kMeshSize + off::kMeshMaterial);
    if (!g.valid(mat, off::kMaterialColour + 4)) continue;
    out[k].material = mat;
    out[k].colour = g.u32(mat + off::kMaterialColour);
    if (g.valid(mat, off::kMaterialAmbient + 4)) {
      const float ka = g.f32(mat + off::kMaterialAmbient);
      if (ka >= 0.0f && ka <= 4.0f) out[k].ambient = ka;
    }
    const uint32_t tex = g.u32(mat + off::kMaterialTexture);
    out[k].raster = tex && g.valid(tex, 4) ? g.u32(tex + off::kTextureRaster) : 0;
    const uint32_t fx = g.valid(mat, off::kMaterialMatFX + 4) ? g.u32(mat + off::kMaterialMatFX) : 0;
    if (g.valid(fx, off::kMatFXType + 4) && g.u32(fx + off::kMatFXType) == 2) {
      const uint32_t env = g.u32(fx + off::kMatFXEnvTexture);
      out[k].env_raster = env && g.valid(env, 4) ? g.u32(env + off::kTextureRaster) : 0;
      out[k].env_coefficient = g.f32(fx + off::kMatFXEnvCoefficient);
    }
  }
}

void apply_vehicle_env(const Guest& g, uint32_t gp, std::vector<MaterialState>& materials) {
  const uint32_t offset = g.u32(gp + sa::var::kEnvMapPluginGp);
  if (offset > 0x1000) return;
  for (MaterialState& m : materials) {
    if (!m.env_raster || !g.valid(m.material, offset + 4)) continue;
    uint32_t data = g.u32(m.material + offset);
    if (!data) data = sa::var::kEnvMapDefaults;
    if (!g.valid(data, off::kEnvMapShininess + 1)) continue;
    m.env_coefficient *= float(g.u8(data + off::kEnvMapShininess)) / 255.0f;
  }
}

void apply_vehicle_paint(const Guest& g, uint32_t gp, std::vector<MaterialState>& materials) {
  static constexpr uint32_t kMarkers[4] = {0x00FF3Cu, 0xAF00FFu, 0xFFFF00u, 0xFF00FFu};  // RGB, R low
  static constexpr uint32_t kLights[4] = {0x00AFFFu, 0xC8FF00u, 0x00FFB9u, 0x003CFFu};   // RGB, R low
  const uint32_t paint_job = g.u32(gp + sa::var::kVehiclePaintJobGp);
  const uint32_t lights = g.u32(gp + sa::var::kVehicleLightsOffGp);
  auto raster_of = [&](uint32_t tex) { return tex && g.valid(tex, 4) ? g.u32(tex + off::kTextureRaster) : 0u; };
  for (MaterialState& m : materials) {
    uint32_t tex = m.material ? g.u32(m.material + off::kMaterialTexture) : 0u;
    if (paint_job && tex && g.valid(tex, 0x11) && g.u8(tex + 0x10) == '#') {
      tex = paint_job;
      m.raster = raster_of(tex);
    }
    if (tex && tex == lights) {
      const uint32_t rgb = m.colour & 0xFFFFFFu;
      m.colour |= 0xFFFFFFu;
      for (uint32_t i = 0; i < 4; ++i)
        if (rgb == kLights[i] && g.u8(gp + sa::var::kVehicleLightsOnGp + i)) {
          m.raster = raster_of(g.u32(gp + sa::var::kVehicleLightsOnTextureGp));
          m.ambient = sa::var::kLitLightAmbient;
        }
      continue;
    }
    for (uint32_t i = 0; i < 4; ++i) {
      if ((m.colour & 0xFFFFFFu) != kMarkers[i]) continue;
      const uint32_t index = g.u32(gp + sa::var::kVehicleColoursGp) >> (8 * i) & 0xFF;
      const uint32_t paint = g.u32(sa::var::kVehicleColourTable + 4 * index);
      m.colour = (m.colour & 0xFF000000u) | (paint & 0xFFFFFFu);
      break;
    }
  }
}

bool draws_pipeline(uint32_t) { return true; }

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
                     off::kRasterDepth, off::kRasterUpload, off::kRasterPaletteOffset})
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
      if (tex && e.rasters.back()) raster_textures_[e.rasters.back()] = tex;
      e.colours.push_back(g.u32(m.material + off::kMaterialColour));
    }
  }
  e.last_used = frame;
  return e;
}

uint32_t texture_dictionary_key(const Guest& g, uint32_t texture) {
  if (!g.valid(texture, off::kTextureDictionary + 4)) return 0;
  const uint32_t dict = g.u32(texture + off::kTextureDictionary);
  const uint32_t pool = g.u32(sa::var::kGp + sa::var::kTxdPoolGp);
  if (!dict || !g.valid(pool, off::kPoolSize + 4)) return 0;
  const uint32_t objects = g.u32(pool + off::kPoolObjects), flags = g.u32(pool + off::kPoolFlags);
  const uint32_t size = std::min<uint32_t>(g.u32(pool + off::kPoolSize), 1u << 16);
  if (!g.valid(objects, size * off::kTxdDefSize) || !g.valid(flags, size)) return 0;
  for (uint32_t i = 0; i < size; ++i) {
    const uint32_t def = objects + i * off::kTxdDefSize;
    if (!(g.u8(flags + i) & off::kPoolFree) && g.u32(def + off::kTxdDefDictionary) == dict)
      return g.u32(def + off::kTxdDefKey);
  }
  return 0;
}

const TextureEntry& SceneCache::texture(const Guest& g, uint32_t raster, uint64_t frame) {
  TextureEntry& e = textures_[raster];
  const uint64_t fp = raster_fingerprint(g, raster);
  if (!e.id || e.fingerprint != fp) {
    e = TextureEntry();
    e.id = next_id_++;
    e.fingerprint = fp;
    const auto tex = raster_textures_.find(raster);
    if (source_ && tex != raster_textures_.end() && g.valid(tex->second, off::kTextureName + 32) &&
        g.u32(tex->second + off::kTextureRaster) == raster) {
      const uint32_t key = texture_dictionary_key(g, tex->second);
      char name[33] = {};
      for (uint32_t k = 0; k < 32; ++k) name[k] = char(g.u8(tex->second + off::kTextureName + k));
      if (key) {
        const auto r = source_->find(key, name, e.image);
        if (r == TextureSource::Lookup::kFound) {
          e.ok = true;
          e.replaced = true;
        } else if (r == TextureSource::Lookup::kPending) {
          e.pending = true;
          e.source_key = key;
          e.source_name = name;
        }
      }
    }
    if (!e.ok) e.ok = decoder_.decode(g, raster, e.image, e.error);
  } else if (e.pending) {
    Image image;
    const auto r = source_ ? source_->find(e.source_key, e.source_name, image) : TextureSource::Lookup::kMissing;
    if (r != TextureSource::Lookup::kPending) e.pending = false;
    if (r == TextureSource::Lookup::kFound) {
      // A new id: the GPU copy of the game's image is not used again.
      e.image = std::move(image);
      e.ok = e.replaced = true;
      e.error.clear();
      e.id = next_id_++;
    }
  }
  e.last_used = frame;
  return e;
}

void SceneCache::evict_unused_since(uint64_t frame) {
  std::erase_if(geometries_, [frame](const auto& kv) { return kv.second.last_used < frame; });
  std::erase_if(textures_, [frame](const auto& kv) { return kv.second.last_used < frame; });
}

}  // namespace ballas::hlr
